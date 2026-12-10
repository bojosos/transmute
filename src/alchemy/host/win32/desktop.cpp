// Win32 host backend, area "desktop": Start Menu .lnk shortcuts via COM
// IShellLinkW / IPersistFile (include/alchemy/host/desktop.hpp).
#include "alchemy/host/desktop.hpp"
#include "alchemy/host/win32/win32.hpp"

#include <objbase.h>
#include <shlobj.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace alchemy::host::desktop {
namespace {

using win32::narrow;
using win32::widen;

std::wstring sanitize_stem(std::string_view text) {
    std::wstring wide = widen(text);
    for (auto& ch : wide) {
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' || ch == L'/' ||
            ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            ch = L'_';
        }
    }
    while (!wide.empty() && (wide.back() == L' ' || wide.back() == L'.')) wide.pop_back();
    if (wide.empty()) wide = L"AlchemyApp";
    return wide;
}

std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out;
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes) out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring join_arguments(const std::vector<std::string>& arguments) {
    std::wstring result;
    for (const auto& arg : arguments) {
        if (!result.empty()) result.push_back(L' ');
        result += quote_arg(widen(arg));
    }
    return result;
}

Result<std::filesystem::path> shortcut_directory() {
    std::wstring env_dir(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"ALCHEMY_DESKTOP_DIR", env_dir.data(), static_cast<DWORD>(env_dir.size()));
    if (length > 0 && length < env_dir.size()) {
        env_dir.resize(length);
        return std::filesystem::path(env_dir);
    }
    PWSTR programs = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs);
    if (FAILED(hr) || !programs) return Error::not_found;
    std::filesystem::path dir(programs);
    CoTaskMemFree(programs);
    return dir / L"Alchemy";
}

} // namespace

Result<std::string> create_shortcut(const Shortcut& shortcut) {
    if (shortcut.executable.empty()) return Error::invalid_argument;
    const auto dir_result = shortcut_directory();
    if (!dir_result) return dir_result.error();
    std::error_code ec;
    std::filesystem::create_directories(*dir_result, ec);
    if (ec) return Error::io;

    const std::wstring stem = sanitize_stem(shortcut.id.empty() ? shortcut.name : shortcut.id);
    const std::filesystem::path lnk_path = *dir_result / (stem + L".lnk");

    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool initialized = SUCCEEDED(init);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return Error::io;
    struct ComGuard {
        bool active{};
        ~ComGuard() { if (active) CoUninitialize(); }
    } com_guard{initialized};

    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (FAILED(hr) || !link) return Error::io;
    struct LinkGuard {
        IShellLinkW* ptr{};
        ~LinkGuard() { if (ptr) ptr->Release(); }
    } link_guard{link};

    const std::wstring exe = widen(shortcut.executable);
    if (FAILED(link->SetPath(exe.c_str()))) return Error::io;
    if (!shortcut.arguments.empty()) {
        const std::wstring args = join_arguments(shortcut.arguments);
        if (FAILED(link->SetArguments(args.c_str()))) return Error::io;
    }
    if (!shortcut.working_directory.empty()) {
        const std::wstring wd = widen(shortcut.working_directory);
        static_cast<void>(link->SetWorkingDirectory(wd.c_str()));
    }
    if (!shortcut.comment.empty()) {
        const std::wstring desc = widen(shortcut.comment);
        static_cast<void>(link->SetDescription(desc.c_str()));
    }
    if (!shortcut.icon_path.empty()) {
        const std::wstring icon = widen(shortcut.icon_path);
        static_cast<void>(link->SetIconLocation(icon.c_str(), 0));
    }
    static_cast<void>(link->SetShowCmd(SW_SHOWMINNOACTIVE));

    IPersistFile* persist = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&persist));
    if (FAILED(hr) || !persist) return Error::io;
    struct PersistGuard {
        IPersistFile* ptr{};
        ~PersistGuard() { if (ptr) ptr->Release(); }
    } persist_guard{persist};

    hr = persist->Save(lnk_path.c_str(), TRUE);
    if (FAILED(hr)) return Error::io;
    return narrow(lnk_path.native());
}

Status remove_shortcut(std::string_view path) {
    if (path.empty()) return {};
    const std::wstring wide = widen(path);
    if (DeleteFileW(wide.c_str())) return {};
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return {};
    return win32::error(err);
}

namespace {

Result<std::optional<std::string>> browse_path_sta(const BrowseRequest& request) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool initialized = SUCCEEDED(init);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return Error::io;
    struct ComGuard {
        bool active{};
        ~ComGuard() { if (active) CoUninitialize(); }
    } com_guard{initialized};

    IFileOpenDialog* dialog = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                  reinterpret_cast<void**>(&dialog));
    if (FAILED(hr) || !dialog) return Error::io;
    struct DialogGuard {
        IFileOpenDialog* ptr{};
        ~DialogGuard() { if (ptr) ptr->Release(); }
    } dialog_guard{dialog};

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        options |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST;
        if (request.kind == BrowseKind::folder) options |= FOS_PICKFOLDERS;
        else options |= FOS_FILEMUSTEXIST;
        static_cast<void>(dialog->SetOptions(options));
    }

    if (!request.title.empty()) {
        const std::wstring title = widen(request.title);
        static_cast<void>(dialog->SetTitle(title.c_str()));
    }

    if (!request.initial_directory.empty()) {
        const std::wstring init_dir = widen(request.initial_directory);
        IShellItem* folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(init_dir.c_str(), nullptr, IID_IShellItem,
                                                  reinterpret_cast<void**>(&folder))) && folder) {
            static_cast<void>(dialog->SetFolder(folder));
            folder->Release();
        }
    }

    std::vector<std::wstring> filter_strings;
    std::vector<COMDLG_FILTERSPEC> specs;
    if (request.kind == BrowseKind::file && !request.filters.empty()) {
        filter_strings.reserve(request.filters.size() * 2);
        specs.reserve(request.filters.size());
        for (const auto& f : request.filters) {
            filter_strings.push_back(widen(f.label));
            filter_strings.push_back(widen(f.pattern));
        }
        for (std::size_t i = 0; i < request.filters.size(); ++i) {
            specs.push_back({filter_strings[i * 2].c_str(), filter_strings[i * 2 + 1].c_str()});
        }
        static_cast<void>(dialog->SetFileTypes(static_cast<UINT>(specs.size()), specs.data()));
        static_cast<void>(dialog->SetFileTypeIndex(1));
    }

    hr = dialog->Show(nullptr);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::optional<std::string>{std::nullopt};
    if (FAILED(hr)) return Error::io;

    IShellItem* item = nullptr;
    hr = dialog->GetResult(&item);
    if (FAILED(hr) || !item) return Error::io;
    struct ItemGuard {
        IShellItem* ptr{};
        ~ItemGuard() { if (ptr) ptr->Release(); }
    } item_guard{item};

    PWSTR file_path = nullptr;
    hr = item->GetDisplayName(SIGDN_FILESYSPATH, &file_path);
    if (FAILED(hr) || !file_path) return Error::io;
    const std::string utf8 = narrow(file_path);
    CoTaskMemFree(file_path);
    return std::optional<std::string>{utf8};
}

} // namespace

Result<std::optional<std::string>> browse_path(const BrowseRequest& request) {
    wchar_t cloak[16]{};
    if (GetEnvironmentVariableW(L"ALCHEMY_GUI_CLOAK", cloak, 16) == 1 && cloak[0] == L'1') {
        return Error::unsupported;
    }
    // Run on a dedicated STA thread so callers on MTA worker threads always succeed.
    Result<std::optional<std::string>> result(Error::io);
    std::thread sta_thread([&] { result = browse_path_sta(request); });
    sta_thread.join();
    return result;
}

} // namespace alchemy::host::desktop
