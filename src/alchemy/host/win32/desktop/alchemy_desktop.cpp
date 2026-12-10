// Native Windows GUI-subsystem desktop launcher (Alchemy.exe).
// Lives under src/alchemy/host/win32/ per the host-boundary rules.
// Starts the co-located `alchemy-fx.exe ui --desktop` without flashing a
// console window, and forwards any dragged .dmg/.zip/.pkg/.app via `--open`.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace {

std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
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

std::wstring directory_of(const std::wstring& path) {
    const auto sep = path.find_last_of(L"\\/");
    return sep == std::wstring::npos ? L"." : path.substr(0, sep);
}

bool file_exists(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::wstring self(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (len == 0 || len >= self.size()) {
        MessageBoxW(nullptr, L"Unable to locate Alchemy executable path.", L"Alchemy", MB_ICONERROR | MB_OK);
        return 1;
    }
    self.resize(len);
    const std::wstring dir = directory_of(self);
    std::wstring engine = dir + L"\\alchemy-fx.exe";
    if (!file_exists(engine)) {
        MessageBoxW(nullptr,
                    (L"Could not find alchemy-fx.exe next to Alchemy.exe:\n" + engine).c_str(),
                    L"Alchemy", MB_ICONERROR | MB_OK);
        return 1;
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> cmd_args;
    cmd_args.push_back(engine);
    cmd_args.push_back(L"ui");
    cmd_args.push_back(L"--desktop");
    if (argv && argc > 1) {
        if (argc == 2 && argv[1][0] != L'-') {
            // Drag-and-drop or file-open of a .dmg / .zip / .pkg / .app bundle.
            cmd_args.push_back(L"--open");
            cmd_args.push_back(argv[1]);
        } else {
            for (int i = 1; i < argc; ++i) cmd_args.emplace_back(argv[i]);
        }
    }
    if (argv) LocalFree(argv);

    std::wstring cmdline;
    for (size_t i = 0; i < cmd_args.size(); ++i) {
        if (i) cmdline.push_back(L' ');
        cmdline += quote_arg(cmd_args[i]);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(engine.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, dir.c_str(), &si, &pi)) {
        const DWORD err = GetLastError();
        MessageBoxW(nullptr,
                    (L"Failed to start Alchemy Desktop UI (Win32 error " + std::to_wstring(err) + L").").c_str(),
                    L"Alchemy", MB_ICONERROR | MB_OK);
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
