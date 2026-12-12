#include "alchemy/host/webview.hpp"

#include <dlfcn.h>

#include <cstddef>
#include <string_view>
#include <utility>

namespace alchemy::host::webview {
using Kind = Event::Kind;
using Object = void*;
using Callback = void (*)();
using Ready = void (*)(Object, Object, Object);
using Write = int (*)(Object, const unsigned char*, unsigned);

// WebKitGTK 4.1 (GTK3) is optional. Load the complete interface before
// initializing GTK so older installations fail without partially running.
struct Api {
    void* lib = dlopen("libwebkit2gtk-4.1.so.0", RTLD_NOW | RTLD_LOCAL);
    bool available = lib != nullptr;
    template<class T> T symbol(const char* name) {
        const auto address = available ? dlsym(lib, name) : nullptr;
        if (!address) available = false;
        return reinterpret_cast<T>(address);
    }
#define WEBKIT_FN(type, name) decltype(static_cast<type>(nullptr)) name = symbol<type>(#name)
    WEBKIT_FN(int (*)(int*, char***), gtk_init_check);
    WEBKIT_FN(Object (*)(), gtk_offscreen_window_new);
    WEBKIT_FN(void (*)(Object, Object), gtk_container_add);
    WEBKIT_FN(void (*)(Object, int, int), gtk_widget_set_size_request);
    WEBKIT_FN(void (*)(Object, int, int), gtk_window_resize);
    WEBKIT_FN(void (*)(Object), gtk_widget_show_all);
    WEBKIT_FN(void (*)(Object), gtk_widget_destroy);
    WEBKIT_FN(Object (*)(), webkit_web_context_new_ephemeral);
    WEBKIT_FN(Object (*)(Object), webkit_web_view_new_with_context);
    WEBKIT_FN(Object (*)(Object), webkit_web_view_get_settings);
    WEBKIT_FN(void (*)(Object, int), webkit_settings_set_enable_javascript);
    WEBKIT_FN(void (*)(Object, int), webkit_settings_set_hardware_acceleration_policy);
    WEBKIT_FN(void (*)(Object, const char*, const char*), webkit_web_view_load_html);
    WEBKIT_FN(void (*)(Object, const char*), webkit_web_view_load_uri);
    WEBKIT_FN(const char* (*)(Object), webkit_web_view_get_title);
    WEBKIT_FN(const char* (*)(Object), webkit_web_view_get_uri);
    WEBKIT_FN(void (*)(Object), webkit_web_view_stop_loading);
    WEBKIT_FN(void (*)(Object, int, int, Object, Ready, Object), webkit_web_view_get_snapshot);
    WEBKIT_FN(Object (*)(Object, Object, Object*), webkit_web_view_get_snapshot_finish);
    WEBKIT_FN(void (*)(Object, const char*, std::ptrdiff_t, const char*, const char*, Object, Ready, Object), webkit_web_view_evaluate_javascript);
    WEBKIT_FN(Object (*)(Object, Object, Object*), webkit_web_view_evaluate_javascript_finish);
    WEBKIT_FN(void (*)(Object), webkit_permission_request_deny);
    WEBKIT_FN(void (*)(Object), webkit_file_chooser_request_cancel);
    WEBKIT_FN(void (*)(Object), webkit_download_cancel);
    WEBKIT_FN(void (*)(Object), webkit_policy_decision_ignore);
    WEBKIT_FN(Object (*)(Object), webkit_navigation_policy_decision_get_navigation_action);
    WEBKIT_FN(Object (*)(Object), webkit_navigation_action_get_request);
    WEBKIT_FN(const char* (*)(Object), webkit_uri_request_get_uri);
    WEBKIT_FN(char* (*)(Object, unsigned), jsc_value_to_json);
    WEBKIT_FN(int (*)(Object, Write, Object), cairo_surface_write_to_png_stream);
    WEBKIT_FN(void (*)(Object), cairo_surface_destroy);
    WEBKIT_FN(unsigned long (*)(Object, const char*, Callback, Object, Callback, int), g_signal_connect_data);
    WEBKIT_FN(void (*)(Object, unsigned long), g_signal_handler_disconnect);
    WEBKIT_FN(void (*)(Object), g_object_unref);
    WEBKIT_FN(void (*)(Object), g_free);
    WEBKIT_FN(int (*)(Object, int), g_main_context_iteration);
#undef WEBKIT_FN
};

struct Page {
    // Signal handlers are disconnected synchronously. An asynchronous call
    // can finish later and only holds a weak reference to its destination.
    struct State {
        std::vector<Event> events;
        bool loaded{}, failed{}, pending{}, dirty{};
    };
    struct Job {
        Api& api;
        std::weak_ptr<State> state;
        std::uint64_t token{};
    };
    Api& api;
    std::shared_ptr<State> state = std::make_shared<State>();
    Object window{}, context{}, view{};
    std::vector<unsigned long> handlers;
    unsigned long download{};

    explicit Page(Api& api) : api(api) {}
    ~Page() {
        state.reset();
        if (view) {
            for (const auto id : handlers) api.g_signal_handler_disconnect(view, id);
            api.webkit_web_view_stop_loading(view);
        }
        if (context && download) api.g_signal_handler_disconnect(context, download);
        if (window) api.gtk_widget_destroy(window);
        if (context) api.g_object_unref(context);
    }
    template<class F> void connect(const char* signal, F fn) {
        handlers.push_back(api.g_signal_connect_data(view, signal, reinterpret_cast<Callback>(fn), this, nullptr, 0));
    }
    bool start(const Request& request) {
        window = api.gtk_offscreen_window_new();
        context = api.webkit_web_context_new_ephemeral();
        if (!window || !context) return false;
        view = api.webkit_web_view_new_with_context(context);
        if (!view) return false;
        const auto settings = api.webkit_web_view_get_settings(view);
        api.webkit_settings_set_enable_javascript(settings, request.javascript);
        // A GtkOffscreenWindow has no native surface to accelerate into.
        api.webkit_settings_set_hardware_acceleration_policy(settings, 2); // NEVER
        api.gtk_container_add(window, view);
        resize(request.width, request.height);
        api.gtk_widget_show_all(window);
        connect("load-changed", +[](Object view, int event, Page* self) {
            if (event != 3 || self->state->failed) return; // WEBKIT_LOAD_FINISHED
            const auto title = self->api.webkit_web_view_get_title(view);
            const auto url = self->api.webkit_web_view_get_uri(view);
            self->state->events.push_back({Kind::loaded, title ? title : "", url ? url : ""});
            self->state->loaded = self->state->dirty = true;
        });
        connect("load-failed", +[](Object, int, const char*, Object, Page* self) -> int {
            self->state->failed = true;
            self->state->events.push_back({Kind::failed, "WebKitGTK navigation failed", {}});
            return 1;
        });
        connect("permission-request", +[](Object, Object permission, Page* self) -> int {
            self->api.webkit_permission_request_deny(permission);
            return 1;
        });
        connect("script-dialog", +[](Object, Object, Page*) -> int { return 1; });
        connect("run-file-chooser", +[](Object, Object request, Page* self) -> int {
            self->api.webkit_file_chooser_request_cancel(request);
            return 1;
        });
        connect("decide-policy", +[](Object, Object decision, int kind, Page* self) -> int {
            if (kind == 2) return 0; // response
            if (kind == 0) {
                const auto action = self->api.webkit_navigation_policy_decision_get_navigation_action(decision);
                const auto target = self->api.webkit_navigation_action_get_request(action);
                const auto raw = self->api.webkit_uri_request_get_uri(target);
                const std::string_view uri(raw ? raw : "");
                if (uri == "about:blank" || uri.starts_with("https://") || uri.starts_with("http://")) return 0;
            }
            self->api.webkit_policy_decision_ignore(decision);
            return 1;
        });
        download = api.g_signal_connect_data(context, "download-started", reinterpret_cast<Callback>(
            +[](Object, Object transfer, Page* self) { self->api.webkit_download_cancel(transfer); }), this, nullptr, 0);
        if (request.url.empty())
            api.webkit_web_view_load_html(view, request.html.c_str(), request.base_url.empty() ? nullptr : request.base_url.c_str());
        else api.webkit_web_view_load_uri(view, request.url.c_str());
        return true;
    }
    void resize(int width, int height) {
        api.gtk_widget_set_size_request(view, width, height);
        api.gtk_window_resize(window, width, height);
        state->dirty = true;
    }
    void evaluate(std::uint64_t token, std::string script) {
        api.webkit_web_view_evaluate_javascript(view, script.c_str(), -1, nullptr, nullptr, nullptr,
            [](Object source, Object result, Object data) {
                const std::unique_ptr<Job> job(static_cast<Job*>(data));
                const auto value = job->api.webkit_web_view_evaluate_javascript_finish(source, result, nullptr);
                const auto json = value ? job->api.jsc_value_to_json(value, 0) : nullptr;
                if (const auto dest = job->state.lock()) {
                    if (json && *json == '[') dest->events.push_back({Kind::result, json, {}, job->token});
                    else dest->events.push_back({Kind::exception, "WebKitGTK script evaluation failed", {}, job->token});
                    dest->dirty = true;
                }
                if (json) job->api.g_free(json);
                if (value) job->api.g_object_unref(value);
            }, new Job{api, state, token});
    }
    std::vector<Event> poll() {
        for (int n = 0; n < 16 && api.g_main_context_iteration(nullptr, 0); ++n) {}
        if (state->loaded && state->dirty && !state->pending) {
            state->pending = true;
            state->dirty = false;
            api.webkit_web_view_get_snapshot(view, 0, 0, nullptr, [](Object source, Object result, Object data) {
                const std::unique_ptr<Job> job(static_cast<Job*>(data));
                const auto surface = job->api.webkit_web_view_get_snapshot_finish(source, result, nullptr);
                if (const auto dest = job->state.lock()) {
                    dest->pending = false;
                    std::string png;
                    const auto write = [](Object out, const unsigned char* bytes, unsigned size) -> int {
                        auto& buffer = *static_cast<std::string*>(out);
                        if (buffer.size() + size > 64 * 1024 * 1024) return 11; // CAIRO_STATUS_WRITE_ERROR
                        buffer.append(reinterpret_cast<const char*>(bytes), size);
                        return 0;
                    };
                    if (surface && job->api.cairo_surface_write_to_png_stream(surface, write, &png) == 0)
                        dest->events.push_back({Kind::image, std::move(png), {}});
                    else dest->events.push_back({Kind::failed, "WebKitGTK capture unavailable", {}});
                }
                if (surface) job->api.cairo_surface_destroy(surface);
            }, new Job{api, state});
        }
        return std::exchange(state->events, {});
    }
};
std::vector<Event> poll(Page& page) { return page.poll(); }
void evaluate(Page& page, std::uint64_t token, std::string script) { page.evaluate(token, std::move(script)); }
void resize(Page& page, int width, int height) { page.resize(width, height); }
std::shared_ptr<Page> open(Request request) {
    static Api api;
    if (!api.available || !api.gtk_init_check(nullptr, nullptr)) return nullptr;
    auto page = std::make_shared<Page>(api);
    if (!page->start(request)) return nullptr;
    return page;
}
} // namespace alchemy::host::webview
