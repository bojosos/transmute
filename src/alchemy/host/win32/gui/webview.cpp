#include "alchemy/host/webview.hpp"

#if __has_include(<WebView2.h>)
#include "alchemy/host/win32/win32.hpp"

#include <objbase.h>
#include <wrl.h>
#pragma warning(push, 0)
#include <WebView2.h>
#pragma warning(pop)

#include <array>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace alchemy::host::webview {
namespace {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Kind = Event::Kind;
using Create = decltype(&CreateCoreWebView2EnvironmentWithOptions);

Create loader() {
    // Load only the exact path the host user selected. Never search the
    // guest bundle or the current directory for a browser loader.
    static const auto create = []() -> Create {
        std::array<wchar_t, 32768> path{};
        const auto count = GetEnvironmentVariableW(L"ALCHEMY_WEBVIEW2_LOADER", path.data(), static_cast<DWORD>(path.size()));
        if (count < 4 || count >= path.size() || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return nullptr;
        const auto module = LoadLibraryExW(path.data(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return nullptr;
        const auto proc = GetProcAddress(module, "CreateCoreWebView2EnvironmentWithOptions");
        Create result{};
        static_assert(sizeof(proc) == sizeof(result));
        std::memcpy(&result, &proc, sizeof(result));
        if (!result) FreeLibrary(module);
        return result;
    }();
    return create;
}

struct Command {
    std::uint64_t token{};
    std::string script;
    int width{}, height{};
};
struct Mailbox {
    std::mutex mutex;
    std::vector<Event> events;
    std::vector<Command> commands;
    HANDLE wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    ~Mailbox() { if (wake) CloseHandle(wake); }
    void post(Event event) {
        std::lock_guard lock(mutex);
        events.push_back(std::move(event));
    }
    void submit(Command command) {
        std::lock_guard lock(mutex);
        commands.push_back(std::move(command));
        SetEvent(wake);
    }
};

// All COM objects, the hidden parent and callbacks stay in this STA. The
// guest may already be in an MTA. No guest calls are made while pumping COM.
struct Browser : std::enable_shared_from_this<Browser> {
    Request request;
    std::shared_ptr<Mailbox> box;
    HWND parent{};
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    bool capture_pending{}, dirty{}, loaded{};

    ~Browser() {
        if (controller) controller->Close();
        web.Reset();
        controller.Reset();
        if (parent) DestroyWindow(parent);
    }
    void fail(std::string message) { box->post({Kind::failed, std::move(message), {}}); }
    void capture() {
        if (!loaded || !web) return;
        if (capture_pending) { dirty = true; return; }
        ComPtr<IStream> stream;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return fail("Cannot allocate WebView2 capture stream");
        capture_pending = true;
        const auto done = Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [weak = weak_from_this(), stream](HRESULT hr) -> HRESULT {
                const auto self = weak.lock();
                if (!self) return S_OK;
                self->capture_pending = false;
                STATSTG stat{};
                if (FAILED(hr) || FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0 ||
                    stat.cbSize.QuadPart > 64 * 1024 * 1024 || FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) {
                    self->fail("WebView2 could not capture the rendered page");
                    return S_OK;
                }
                std::string png(stat.cbSize.LowPart, '\0');
                ULONG read{};
                if (SUCCEEDED(stream->Read(png.data(), stat.cbSize.LowPart, &read)) && read == stat.cbSize.LowPart)
                    self->box->post({Kind::image, std::move(png), {}});
                else self->fail("Incomplete WebView2 capture");
                if (std::exchange(self->dirty, false)) self->capture();
                return S_OK;
            });
        if (FAILED(web->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.Get(), done.Get()))) {
            capture_pending = false;
            fail("WebView2 CapturePreview unavailable");
        }
    }

    void command(const Command& cmd) {
        if (cmd.width) {
            request.width = cmd.width;
            request.height = cmd.height;
            if (controller) {
                controller->put_Bounds({0, 0, cmd.width, cmd.height});
                capture();
            }
            return;
        }
        const auto done = Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
            [weak = weak_from_this(), token = cmd.token](HRESULT hr, LPCWSTR result) -> HRESULT {
                const auto self = weak.lock();
                if (!self) return S_OK;
                if (SUCCEEDED(hr) && result && *result == L'[')
                    self->box->post({Kind::result, win32::narrow(result), {}, token});
                else self->box->post({Kind::exception, "WebView2 script evaluation failed", {}, token});
                self->capture();
                return S_OK;
            });
        if (!web || FAILED(web->ExecuteScript(win32::widen(cmd.script).c_str(), done.Get())))
            box->post({Kind::exception, "WebView2 script unavailable", {}, cmd.token});
    }

    void navigate(ICoreWebView2Controller* created) {
        controller = created;
        if (FAILED(controller->get_CoreWebView2(&web)) || !web ||
            FAILED(controller->put_Bounds({0, 0, request.width, request.height})) ||
            FAILED(controller->put_IsVisible(TRUE))) return fail("Could not configure WebView2");
        ComPtr<ICoreWebView2Settings> settings;
        if (FAILED(web->get_Settings(&settings)) || FAILED(settings->put_IsScriptEnabled(request.javascript)) ||
            FAILED(settings->put_AreDefaultScriptDialogsEnabled(FALSE)) || FAILED(settings->put_AreHostObjectsAllowed(FALSE)))
            return fail("Could not configure WebView2 settings");
        EventRegistrationToken token{};
        const auto policy = Callback<ICoreWebView2NavigationStartingEventHandler>(
            [html = request.url.empty()](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                LPWSTR uri{};
                if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                    const std::wstring_view url(uri);
                    const bool allow = url.starts_with(L"https://") || url.starts_with(L"http://") || url == L"about:blank" ||
                                       (html && url.starts_with(L"data:text/html"));
                    CoTaskMemFree(uri);
                    if (allow) return S_OK;
                }
                return args->put_Cancel(TRUE);
            });
        const auto popup = Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT { return args->put_Handled(TRUE); });
        const auto permission = Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                return args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            });
        const auto download = Callback<ICoreWebView2DownloadStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT { return args->put_Cancel(TRUE); });
        ComPtr<ICoreWebView2_4> downloads;
        if (FAILED(web->add_NavigationStarting(policy.Get(), &token)) || FAILED(web->add_NewWindowRequested(popup.Get(), &token)) ||
            FAILED(web->add_PermissionRequested(permission.Get(), &token)) || FAILED(web.As(&downloads)) ||
            FAILED(downloads->add_DownloadStarting(download.Get(), &token))) return fail("WebView2 policy unavailable");
        const auto done = Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [weak = weak_from_this()](ICoreWebView2* view, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                const auto self = weak.lock();
                if (!self) return S_OK;
                BOOL ok{};
                if (FAILED(args->get_IsSuccess(&ok)) || !ok) {
                    COREWEBVIEW2_WEB_ERROR_STATUS status{};
                    args->get_WebErrorStatus(&status);
                    self->fail("WebView2 navigation failed with status " + std::to_string(status));
                    return S_OK;
                }
                LPWSTR title{}, uri{};
                view->get_DocumentTitle(&title);
                view->get_Source(&uri);
                self->box->post({Kind::loaded, title ? win32::narrow(title) : "", uri ? win32::narrow(uri) : ""});
                CoTaskMemFree(title);
                CoTaskMemFree(uri);
                self->loaded = true;
                self->capture();
                return S_OK;
            });
        if (FAILED(web->add_NavigationCompleted(done.Get(), &token))) return fail("WebView2 event registration failed");
        if (!request.url.empty()) {
            if (FAILED(web->Navigate(win32::widen(request.url).c_str()))) fail("WebView2 rejected URL");
        } else {
            auto html = request.html;
            if (!request.base_url.empty()) {
                std::string escaped;
                for (const char c : request.base_url)
                    if (c == '"') escaped += "&quot;";
                    else if (c == '&') escaped += "&amp;";
                    else if (c == '<') escaped += "&lt;";
                    else escaped += c;
                html.insert(0, "<base href=\"" + escaped + "\">");
            }
            if (FAILED(web->NavigateToString(win32::widen(html).c_str()))) fail("WebView2 rejected HTML");
        }
    }

    void start() {
        parent = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0,
                                 request.width, request.height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!parent) return fail("Cannot create WebView2 parent");
        const auto ready = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [weak = weak_from_this()](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
                const auto self = weak.lock();
                if (!self) return S_OK;
                ComPtr<ICoreWebView2Environment10> profiles;
                ComPtr<ICoreWebView2ControllerOptions> options;
                if (FAILED(hr) || !env || FAILED(env->QueryInterface(IID_PPV_ARGS(&profiles))) ||
                    FAILED(profiles->CreateCoreWebView2ControllerOptions(&options)) ||
                    FAILED(options->put_IsInPrivateModeEnabled(TRUE))) {
                    self->fail("WebView2 InPrivate environment unavailable");
                    return S_OK;
                }
                const auto done = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [weak](HRESULT result, ICoreWebView2Controller* made) -> HRESULT {
                        if (const auto browser = weak.lock()) {
                            if (FAILED(result) || !made) browser->fail("Could not create WebView2 controller");
                            else browser->navigate(made);
                        }
                        return S_OK;
                    });
                if (FAILED(profiles->CreateCoreWebView2ControllerWithOptions(self->parent, options.Get(), done.Get())))
                    self->fail("Cannot start WebView2 controller");
                return S_OK;
            });
        std::array<wchar_t, MAX_PATH> temp{};
        const auto count = GetTempPathW(static_cast<DWORD>(temp.size()), temp.data());
        if (!count || count >= temp.size()) return fail("WebView2 temporary directory unavailable");
        const auto profile = std::wstring(temp.data()) + L"Alchemy-WebView2";
        if (FAILED(loader()(nullptr, profile.c_str(), nullptr, ready.Get()))) fail("Cannot start WebView2 runtime");
    }
};

} // namespace
struct Page {
    std::shared_ptr<Mailbox> box = std::make_shared<Mailbox>();
    std::jthread thread;
    explicit Page(Request request) : thread([mail = box, request = std::move(request)](std::stop_token stop) mutable {
        if (!mail->wake || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
            mail->post({Kind::failed, "WebView2 STA unavailable", {}});
            return;
        }
        auto browser = std::make_shared<Browser>();
        browser->box = mail;
        browser->request = std::move(request);
        browser->start();
        while (!stop.stop_requested()) {
            const auto code = MsgWaitForMultipleObjectsEx(1, &mail->wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (code == WAIT_FAILED) { browser->fail("WebView2 message wait failed"); break; }
            std::vector<Command> work;
            { std::lock_guard lock(mail->mutex); work.swap(mail->commands); }
            for (const auto& cmd : work) browser->command(cmd);
            MSG msg{};
            while (!stop.stop_requested() && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        browser.reset();
        CoUninitialize();
    }) {}
    ~Page() { thread.request_stop(); if (box->wake) SetEvent(box->wake); }
};
std::vector<Event> poll(Page& page) {
    std::lock_guard lock(page.box->mutex);
    return std::exchange(page.box->events, {});
}
void evaluate(Page& page, std::uint64_t token, std::string script) { page.box->submit({token, std::move(script)}); }
void resize(Page& page, int width, int height) { page.box->submit({0, {}, width, height}); }
std::shared_ptr<Page> open(Request request) {
    return loader() ? std::make_shared<Page>(std::move(request)) : nullptr;
}
} // namespace alchemy::host::webview
#else
namespace alchemy::host::webview {
std::shared_ptr<Page> open(Request) { return {}; }
std::vector<Event> poll(Page&) { return {}; }
void evaluate(Page&, std::uint64_t, std::string) {}
void resize(Page&, int, int) {}
} // namespace alchemy::host::webview
#endif
