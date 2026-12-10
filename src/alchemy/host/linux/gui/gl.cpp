// Linux host backend, area "gl" (include/alchemy/host/gl.hpp): EGL OpenGL contexts
// and optional direct GPU presentation surfaces (X11 child XCB windows + Wayland
// desync wl_subsurface / libwayland-egl).
//
// libEGL.so.1, libGL.so.1/libOpenGL.so.0, libwayland-egl.so.1, and libX11.so.6 (only
// as fallback when EGL_EXT_platform_xcb is absent) are loaded at run time through
// dlopen, so there is no compile-time or link-time dependency on EGL, OpenGL,
// Wayland-EGL, or Xlib development packages.
//
// When a Wayland or X11 window server is open, contexts prefer a matching native
// EGLDisplay with EGL_WINDOW_BIT so create_surface() / present_surface() can blit
// directly to the GPU swapchain with zero CPU glReadPixels readback. In headless
// sessions (or if native window EGL is unavailable), contexts seamlessly fall back
// to EGL_PLATFORM_SURFACELESS_MESA / EGL_DEFAULT_DISPLAY / EGL_PLATFORM_DEVICE_EXT.
#include "alchemy/host/gl.hpp"
#include "alchemy/host/linux/gui/wayland.hpp"
#include "alchemy/host/linux/gui/x11.hpp"

#include <dlfcn.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

struct wl_egl_window;

namespace alchemy::host::gl {

namespace {

// EGL 1.5 / EGL_KHR_create_context / platform ABI types and constants.
using EGLBoolean = unsigned int;
using EGLint = std::int32_t;
using EGLenum = unsigned int;
using EGLAttrib = std::intptr_t;
using EGLDisplay = void*;
using EGLConfig = void*;
using EGLSurface = void*;
using EGLContext = void*;
using EGLDeviceEXT = void*;
using EGLProc = void (*)();

constexpr EGLBoolean egl_true = 1;
constexpr EGLDisplay egl_no_display = nullptr;
constexpr EGLSurface egl_no_surface = nullptr;
constexpr EGLContext egl_no_context = nullptr;

// EGL errors.
constexpr EGLint egl_success = 0x3000;
constexpr EGLint egl_bad_access = 0x3002;
constexpr EGLint egl_bad_alloc = 0x3003;
constexpr EGLint egl_bad_attribute = 0x3004;
constexpr EGLint egl_bad_config = 0x3005;
constexpr EGLint egl_bad_context = 0x3006;
constexpr EGLint egl_bad_current_surface = 0x3007;
constexpr EGLint egl_bad_display = 0x3008;
constexpr EGLint egl_bad_match = 0x3009;
constexpr EGLint egl_bad_parameter = 0x300C;
constexpr EGLint egl_bad_surface = 0x300D;
constexpr EGLint egl_context_lost = 0x300E;

// EGL config, surface, and query attributes.
constexpr EGLint egl_alpha_size = 0x3021;
constexpr EGLint egl_blue_size = 0x3022;
constexpr EGLint egl_green_size = 0x3023;
constexpr EGLint egl_red_size = 0x3024;
constexpr EGLint egl_depth_size = 0x3025;
constexpr EGLint egl_stencil_size = 0x3026;
constexpr EGLint egl_native_visual_id = 0x302E;
constexpr EGLint egl_samples = 0x3031;
constexpr EGLint egl_sample_buffers = 0x3032;
constexpr EGLint egl_surface_type = 0x3033;
constexpr EGLint egl_none = 0x3038;
constexpr EGLint egl_color_buffer_type = 0x303F;
constexpr EGLint egl_renderable_type = 0x3040;
constexpr EGLint egl_extensions = 0x3055;
constexpr EGLint egl_height = 0x3056;
constexpr EGLint egl_width = 0x3057;
constexpr EGLint egl_draw = 0x3059;
constexpr EGLint egl_read = 0x305A;
constexpr EGLint egl_client_apis = 0x308D;
constexpr EGLint egl_rgb_buffer = 0x308E;
constexpr EGLint egl_pbuffer_bit = 0x0001;
constexpr EGLint egl_window_bit = 0x0004;
constexpr EGLint egl_opengl_bit = 0x0008;

// EGL API and context creation attributes (EGL 1.5 and EGL_KHR_create_context).
constexpr EGLenum egl_opengl_api = 0x30A2;
constexpr EGLint egl_context_major_version = 0x3098;
constexpr EGLint egl_context_minor_version = 0x30FB;
constexpr EGLint egl_context_flags_khr = 0x30FC;
constexpr EGLint egl_context_opengl_profile_mask = 0x30FD;
constexpr EGLint egl_context_opengl_core_profile_bit = 0x00000001;
constexpr EGLint egl_context_opengl_compatibility_profile_bit = 0x00000002;
constexpr EGLint egl_context_opengl_forward_compatible_bit_khr = 0x00000002;
constexpr EGLint egl_context_opengl_forward_compatible = 0x31B1;

// EGL platforms.
constexpr EGLenum egl_platform_device_ext = 0x313F;
constexpr EGLenum egl_platform_x11_khr = 0x31D5;
constexpr EGLenum egl_platform_wayland_khr = 0x31D8;
constexpr EGLenum egl_platform_xcb_ext = 0x31DC;
constexpr EGLenum egl_platform_surfaceless_mesa = 0x31DD;
constexpr EGLint egl_platform_xcb_screen_ext = 0x31DE;

// OpenGL constants used for driver probe and FBO blit presentation.
constexpr std::uint32_t gl_vendor = 0x1F00;
constexpr std::uint32_t gl_renderer = 0x1F01;
constexpr std::uint32_t gl_version = 0x1F02;
constexpr std::uint32_t gl_major_version = 0x821B;
constexpr std::uint32_t gl_minor_version = 0x821C;
constexpr std::uint32_t gl_back = 0x0405;
constexpr std::uint32_t gl_scissor_test = 0x0C11;
constexpr std::uint32_t gl_draw_buffer = 0x0C01;
constexpr std::uint32_t gl_read_buffer = 0x0C02;
constexpr std::uint32_t gl_nearest = 0x2600;
constexpr std::uint32_t gl_linear = 0x2601;
constexpr std::uint32_t gl_color_buffer_bit = 0x00004000;
constexpr std::uint32_t gl_framebuffer_srgb = 0x8DB9;
constexpr std::uint32_t gl_draw_framebuffer_binding = 0x8CA6;
constexpr std::uint32_t gl_read_framebuffer_binding = 0x8CAA;
constexpr std::uint32_t gl_read_framebuffer = 0x8CA8;
constexpr std::uint32_t gl_draw_framebuffer = 0x8CA9;
constexpr std::uint32_t gl_color_attachment0 = 0x8CE0;

using EglGetError = EGLint (*)();
using EglQueryString = const char* (*)(EGLDisplay, EGLint);
using EglGetProcAddress = EGLProc (*)(const char*);
using EglGetDisplay = EGLDisplay (*)(void*);
using EglGetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLAttrib*);
using EglGetPlatformDisplayExt = EGLDisplay (*)(EGLenum, void*, const EGLint*);
using EglQueryDevicesExt = EGLBoolean (*)(EGLint, EGLDeviceEXT*, EGLint*);
using EglInitialize = EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*);
using EglTerminate = EGLBoolean (*)(EGLDisplay);
using EglBindApi = EGLBoolean (*)(EGLenum);
using EglChooseConfig = EGLBoolean (*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
using EglGetConfigAttrib = EGLBoolean (*)(EGLDisplay, EGLConfig, EGLint, EGLint*);
using EglCreatePbufferSurface = EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint*);
using EglCreateWindowSurface = EGLSurface (*)(EGLDisplay, EGLConfig, std::uintptr_t, const EGLint*);
using EglCreatePlatformWindowSurface = EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLAttrib*);
using EglCreatePlatformWindowSurfaceExt = EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLint*);
using EglDestroySurface = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EglCreateContext = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
using EglDestroyContext = EGLBoolean (*)(EGLDisplay, EGLContext);
using EglMakeCurrent = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using EglSwapBuffers = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EglSwapInterval = EGLBoolean (*)(EGLDisplay, EGLint);
using EglGetCurrentDisplay = EGLDisplay (*)();
using EglGetCurrentSurface = EGLSurface (*)(EGLint);
using EglGetCurrentContext = EGLContext (*)();
using EglReleaseThread = EGLBoolean (*)();

using GlGetString = const unsigned char* (*)(std::uint32_t);
using GlGetIntegerv = void (*)(std::uint32_t, std::int32_t*);
using GlIsEnabled = unsigned char (*)(std::uint32_t);
using GlEnable = void (*)(std::uint32_t);
using GlDisable = void (*)(std::uint32_t);
using GlReadBuffer = void (*)(std::uint32_t);
using GlDrawBuffer = void (*)(std::uint32_t);
using GlBindFramebuffer = void (*)(std::uint32_t, std::uint32_t);
using GlBlitFramebuffer = void (*)(std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                                   std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                                   std::uint32_t, std::uint32_t);

struct WaylandEglApi {
    void* module{};
    wl_egl_window* (*create)(wl_surface*, int, int){};
    void (*resize)(wl_egl_window*, int, int, int, int){};
    void (*destroy)(wl_egl_window*){};
    [[nodiscard]] bool ok() const noexcept { return create && resize && destroy; }
};

struct XlibApi {
    void* module{};
    void* (*open_display)(const char*){};
    int (*close_display)(void*){};
    [[nodiscard]] bool ok() const noexcept { return open_display && close_display; }
};

// Core profile versions, newest first.
constexpr std::pair<int, int> core_versions[] = {
    {4, 6}, {4, 5}, {4, 4}, {4, 3}, {4, 2}, {4, 1}, {4, 0}, {3, 3}, {3, 2},
};

template <class Fn>
Fn load_symbol(void* module, const char* name) noexcept {
    return reinterpret_cast<Fn>(dlsym(module, name));
}

bool has_token(const char* list, std::string_view token) noexcept {
    if (!list || token.empty()) return false;
    std::string_view view(list);
    while (!view.empty()) {
        const auto pos = view.find_first_not_of(' ');
        if (pos == std::string_view::npos) return false;
        view.remove_prefix(pos);
        const auto end = view.find(' ');
        const auto item = end == std::string_view::npos ? view : view.substr(0, end);
        if (item == token) return true;
        if (end == std::string_view::npos) return false;
        view.remove_prefix(end);
    }
    return false;
}

Error egl_error_to_host(EGLint code) noexcept {
    switch (code) {
    case egl_success: return Error::none;
    case egl_bad_alloc: return Error::no_memory;
    case egl_bad_access: return Error::busy;
    case egl_bad_attribute:
    case egl_bad_config:
    case egl_bad_context:
    case egl_bad_current_surface:
    case egl_bad_display:
    case egl_bad_match:
    case egl_bad_parameter:
    case egl_bad_surface: return Error::invalid_argument;
    case egl_context_lost: return Error::io;
    default: return Error::other;
    }
}

struct Libraries {
    void* egl_module{};
    EglGetError get_error{};
    EglQueryString query_string{};
    EglGetProcAddress get_proc_address{};
    EglGetDisplay get_display{};
    EglGetPlatformDisplay get_platform_display{};
    EglGetPlatformDisplayExt get_platform_display_ext{};
    EglQueryDevicesExt query_devices_ext{};
    EglInitialize initialize{};
    EglTerminate terminate{};
    EglBindApi bind_api{};
    EglChooseConfig choose_config{};
    EglGetConfigAttrib get_config_attrib{};
    EglCreatePbufferSurface create_pbuffer_surface{};
    EglCreateWindowSurface create_window_surface{};
    EglCreatePlatformWindowSurface create_platform_window_surface{};
    EglCreatePlatformWindowSurfaceExt create_platform_window_surface_ext{};
    EglDestroySurface destroy_surface{};
    EglCreateContext create_context{};
    EglDestroyContext destroy_context{};
    EglMakeCurrent make_current{};
    EglSwapBuffers swap_buffers{};
    EglSwapInterval swap_interval{};
    EglGetCurrentDisplay get_current_display{};
    EglGetCurrentSurface get_current_surface{};
    EglGetCurrentContext get_current_context{};
    EglReleaseThread release_thread{};

    [[nodiscard]] bool ok() const noexcept {
        return egl_module && get_error && query_string && get_proc_address && get_display &&
               initialize && terminate && bind_api && choose_config && get_config_attrib &&
               create_pbuffer_surface && destroy_surface && create_context && destroy_context &&
               make_current && swap_buffers;
    }
};

const Libraries& libraries() noexcept {
    static const Libraries loaded = []() noexcept {
        Libraries out;
        out.egl_module = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!out.egl_module) out.egl_module = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
        if (!out.egl_module) return out;
        out.get_error = load_symbol<EglGetError>(out.egl_module, "eglGetError");
        out.query_string = load_symbol<EglQueryString>(out.egl_module, "eglQueryString");
        out.get_proc_address = load_symbol<EglGetProcAddress>(out.egl_module, "eglGetProcAddress");
        out.get_display = load_symbol<EglGetDisplay>(out.egl_module, "eglGetDisplay");
        out.get_platform_display = load_symbol<EglGetPlatformDisplay>(out.egl_module, "eglGetPlatformDisplay");
        out.initialize = load_symbol<EglInitialize>(out.egl_module, "eglInitialize");
        out.terminate = load_symbol<EglTerminate>(out.egl_module, "eglTerminate");
        out.bind_api = load_symbol<EglBindApi>(out.egl_module, "eglBindAPI");
        out.choose_config = load_symbol<EglChooseConfig>(out.egl_module, "eglChooseConfig");
        out.get_config_attrib = load_symbol<EglGetConfigAttrib>(out.egl_module, "eglGetConfigAttrib");
        out.create_pbuffer_surface = load_symbol<EglCreatePbufferSurface>(out.egl_module, "eglCreatePbufferSurface");
        out.create_window_surface = load_symbol<EglCreateWindowSurface>(out.egl_module, "eglCreateWindowSurface");
        out.create_platform_window_surface =
            load_symbol<EglCreatePlatformWindowSurface>(out.egl_module, "eglCreatePlatformWindowSurface");
        out.destroy_surface = load_symbol<EglDestroySurface>(out.egl_module, "eglDestroySurface");
        out.create_context = load_symbol<EglCreateContext>(out.egl_module, "eglCreateContext");
        out.destroy_context = load_symbol<EglDestroyContext>(out.egl_module, "eglDestroyContext");
        out.make_current = load_symbol<EglMakeCurrent>(out.egl_module, "eglMakeCurrent");
        out.swap_buffers = load_symbol<EglSwapBuffers>(out.egl_module, "eglSwapBuffers");
        out.swap_interval = load_symbol<EglSwapInterval>(out.egl_module, "eglSwapInterval");
        out.get_current_display = load_symbol<EglGetCurrentDisplay>(out.egl_module, "eglGetCurrentDisplay");
        out.get_current_surface = load_symbol<EglGetCurrentSurface>(out.egl_module, "eglGetCurrentSurface");
        out.get_current_context = load_symbol<EglGetCurrentContext>(out.egl_module, "eglGetCurrentContext");
        out.release_thread = load_symbol<EglReleaseThread>(out.egl_module, "eglReleaseThread");
        if (out.get_proc_address) {
            if (!out.get_platform_display) {
                out.get_platform_display = reinterpret_cast<EglGetPlatformDisplay>(out.get_proc_address("eglGetPlatformDisplay"));
            }
            out.get_platform_display_ext = reinterpret_cast<EglGetPlatformDisplayExt>(out.get_proc_address("eglGetPlatformDisplayEXT"));
            out.query_devices_ext = reinterpret_cast<EglQueryDevicesExt>(out.get_proc_address("eglQueryDevicesEXT"));
            if (!out.create_platform_window_surface) {
                out.create_platform_window_surface =
                    reinterpret_cast<EglCreatePlatformWindowSurface>(out.get_proc_address("eglCreatePlatformWindowSurface"));
            }
            out.create_platform_window_surface_ext =
                reinterpret_cast<EglCreatePlatformWindowSurfaceExt>(out.get_proc_address("eglCreatePlatformWindowSurfaceEXT"));
        }
        return out;
    }();
    return loaded;
}

const WaylandEglApi& wayland_egl_api() noexcept {
    static const WaylandEglApi api = []() noexcept {
        WaylandEglApi out;
        out.module = dlopen("libwayland-egl.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!out.module) out.module = dlopen("libwayland-egl.so", RTLD_LAZY | RTLD_LOCAL);
        if (!out.module) return out;
        out.create = load_symbol<wl_egl_window* (*)(wl_surface*, int, int)>(out.module, "wl_egl_window_create");
        out.resize = load_symbol<void (*)(wl_egl_window*, int, int, int, int)>(out.module, "wl_egl_window_resize");
        out.destroy = load_symbol<void (*)(wl_egl_window*)>(out.module, "wl_egl_window_destroy");
        return out;
    }();
    return api;
}

const XlibApi& xlib_api() noexcept {
    static const XlibApi api = []() noexcept {
        XlibApi out;
        out.module = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (!out.module) out.module = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
        if (!out.module) return out;
        out.open_display = load_symbol<void* (*)(const char*)>(out.module, "XOpenDisplay");
        out.close_display = load_symbol<int (*)(void*)>(out.module, "XCloseDisplay");
        return out;
    }();
    return api;
}

void* gl_library() noexcept {
    static void* const module = []() noexcept -> void* {
        if (void* handle = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL)) return handle;
        if (void* handle = dlopen("libOpenGL.so.0", RTLD_LAZY | RTLD_LOCAL)) return handle;
        return dlopen("libGL.so", RTLD_LAZY | RTLD_LOCAL);
    }();
    return module;
}

void* lookup_proc(const Libraries& lib, const char* name) noexcept {
    if (!lib.ok() || !name || !*name) return nullptr;
    if (const auto found = lib.get_proc_address(name)) return reinterpret_cast<void*>(found);
    if (void* gl = gl_library()) return dlsym(gl, name);
    return nullptr;
}

enum class DisplayKind : std::uint8_t { surfaceless, xcb, x11, wayland };

struct DisplaySession {
    EGLDisplay display{egl_no_display};
    DisplayKind kind{DisplayKind::surfaceless};
    EGLint egl_major{};
    EGLint egl_minor{};
    bool surfaceless_context{};
    bool khr_create_context{};
    wl_display* wl_dpy{};
    xcb_connection_t* xcb_conn{};
    void* xlib_dpy{};

    [[nodiscard]] bool is_egl_1_5() const noexcept {
        return egl_major > 1 || (egl_major == 1 && egl_minor >= 5);
    }
    [[nodiscard]] bool supports_core_profile() const noexcept {
        return is_egl_1_5() || khr_create_context;
    }
};

EGLDisplay platform_display(const Libraries& lib, EGLenum platform, void* native_display,
                            const EGLAttrib* attribs15 = nullptr, const EGLint* attribs_ext = nullptr) noexcept {
    if (lib.get_platform_display) {
        if (EGLDisplay dpy = lib.get_platform_display(platform, native_display, attribs15); dpy != egl_no_display) {
            return dpy;
        }
    }
    if (lib.get_platform_display_ext) {
        return lib.get_platform_display_ext(platform, native_display, attribs_ext);
    }
    return egl_no_display;
}

bool init_session(const Libraries& lib, EGLDisplay candidate, DisplayKind kind, DisplaySession& out) noexcept {
    if (candidate == egl_no_display) return false;
    EGLint major = 0;
    EGLint minor = 0;
    if (!lib.initialize(candidate, &major, &minor)) return false;
    const char* apis = lib.query_string(candidate, egl_client_apis);
    if (!has_token(apis, "OpenGL")) {
        lib.terminate(candidate);
        return false;
    }
    const char* exts = lib.query_string(candidate, egl_extensions);
    out.display = candidate;
    out.kind = kind;
    out.egl_major = major;
    out.egl_minor = minor;
    out.surfaceless_context = has_token(exts, "EGL_KHR_surfaceless_context");
    out.khr_create_context = has_token(exts, "EGL_KHR_create_context");
    return true;
}

EGLConfig try_choose_config(const Libraries& lib, EGLDisplay display, EGLint surface_bits,
                            int rgb_bits, int alpha, int depth, int stencil, int samples) {
    std::vector<EGLint> attrs;
    attrs.reserve(24);
    if (surface_bits != 0) {
        attrs.push_back(egl_surface_type);
        attrs.push_back(surface_bits);
    }
    attrs.push_back(egl_renderable_type);
    attrs.push_back(egl_opengl_bit);
    attrs.push_back(egl_color_buffer_type);
    attrs.push_back(egl_rgb_buffer);
    if (rgb_bits > 0) {
        attrs.push_back(egl_red_size);
        attrs.push_back(rgb_bits);
        attrs.push_back(egl_green_size);
        attrs.push_back(rgb_bits);
        attrs.push_back(egl_blue_size);
        attrs.push_back(rgb_bits);
    }
    if (alpha > 0) {
        attrs.push_back(egl_alpha_size);
        attrs.push_back(alpha);
    }
    if (depth > 0) {
        attrs.push_back(egl_depth_size);
        attrs.push_back(depth);
    }
    if (stencil > 0) {
        attrs.push_back(egl_stencil_size);
        attrs.push_back(stencil);
    }
    if (samples > 1) {
        attrs.push_back(egl_sample_buffers);
        attrs.push_back(1);
        attrs.push_back(egl_samples);
        attrs.push_back(samples);
    }
    attrs.push_back(egl_none);

    EGLConfig config{};
    EGLint count{};
    if (lib.choose_config(display, attrs.data(), &config, 1, &count) && count > 0) return config;
    return nullptr;
}

EGLConfig pick_config_for_bits(const Libraries& lib, EGLDisplay display, EGLint surface_bits,
                               const Format& requested) {
    const int rgb = 8;
    const int alpha = static_cast<int>(requested.alpha_bits);
    const int depth = static_cast<int>(requested.depth_bits);
    const int stencil = static_cast<int>(requested.stencil_bits);
    const int samples = requested.samples > 1 ? static_cast<int>(requested.samples) : 0;

    if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, rgb, alpha, depth, stencil, samples)) return cfg;
    if (samples > 0) {
        if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, rgb, alpha, depth, stencil, 0)) return cfg;
    }
    if (depth > 24) {
        if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, rgb, alpha, 24, stencil, 0)) return cfg;
    }
    if (depth > 0 || stencil > 0) {
        if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, rgb, alpha, 0, 0, 0)) return cfg;
    }
    if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, 1, 0, 0, 0, 0)) return cfg;
    if (EGLConfig cfg = try_choose_config(lib, display, surface_bits, 0, 0, 0, 0, 0)) return cfg;
    return nullptr;
}

EGLConfig pick_config(const Libraries& lib, const DisplaySession& session, const Format& requested,
                      bool& uses_pbuffer, bool& has_window_bit) {
    const bool want_window = session.kind != DisplayKind::surfaceless;
    if (want_window) {
        if (EGLConfig cfg = pick_config_for_bits(lib, session.display, egl_window_bit | egl_pbuffer_bit, requested)) {
            uses_pbuffer = true;
            has_window_bit = true;
            return cfg;
        }
        if (session.surfaceless_context) {
            if (EGLConfig cfg = pick_config_for_bits(lib, session.display, egl_window_bit, requested)) {
                uses_pbuffer = false;
                has_window_bit = true;
                return cfg;
            }
        }
    }
    has_window_bit = false;
    uses_pbuffer = true;
    if (EGLConfig cfg = pick_config_for_bits(lib, session.display, egl_pbuffer_bit, requested)) {
        EGLint st = 0;
        if (lib.get_config_attrib(session.display, cfg, egl_surface_type, &st) && (st & egl_window_bit) != 0) {
            has_window_bit = true;
        }
        return cfg;
    }
    if (session.surfaceless_context) {
        uses_pbuffer = false;
        if (EGLConfig cfg = pick_config_for_bits(lib, session.display, 0, requested)) {
            EGLint st = 0;
            if (lib.get_config_attrib(session.display, cfg, egl_surface_type, &st) && (st & egl_window_bit) != 0) {
                has_window_bit = true;
            }
            return cfg;
        }
    }
    return nullptr;
}

Format describe_config(const Libraries& lib, EGLDisplay display, EGLConfig config, const Format& requested) noexcept {
    Format out;
    out.core = requested.core;
    out.double_buffer = requested.double_buffer;
    const auto attrib = [&](EGLint name) noexcept -> std::uint32_t {
        EGLint value = 0;
        if (lib.get_config_attrib(display, config, name, &value) && value > 0) {
            return static_cast<std::uint32_t>(value);
        }
        return 0;
    };
    out.color_bits = attrib(egl_red_size) + attrib(egl_green_size) + attrib(egl_blue_size);
    out.alpha_bits = attrib(egl_alpha_size);
    out.depth_bits = attrib(egl_depth_size);
    out.stencil_bits = attrib(egl_stencil_size);
    if (attrib(egl_sample_buffers) > 0) out.samples = attrib(egl_samples);
    return out;
}

EGLContext create_core_context_version(const Libraries& lib, const DisplaySession& session, EGLConfig config,
                                       EGLContext share, int major, int minor) noexcept {
    if (!session.supports_core_profile()) return egl_no_context;
    if (session.is_egl_1_5()) {
        const EGLint attrs[] = {
            egl_context_major_version, major,
            egl_context_minor_version, minor,
            egl_context_opengl_profile_mask, egl_context_opengl_core_profile_bit,
            egl_context_opengl_forward_compatible, egl_true,
            egl_none,
        };
        return lib.create_context(session.display, config, share, attrs);
    }
    const EGLint attrs[] = {
        egl_context_major_version, major,
        egl_context_minor_version, minor,
        egl_context_opengl_profile_mask, egl_context_opengl_core_profile_bit,
        egl_context_flags_khr, egl_context_opengl_forward_compatible_bit_khr,
        egl_none,
    };
    return lib.create_context(session.display, config, share, attrs);
}

EGLContext create_compat_context(const Libraries& lib, const DisplaySession& session, EGLConfig config,
                                 EGLContext share) noexcept {
    if (session.supports_core_profile()) {
        const EGLint compat_2_1[] = {
            egl_context_major_version, 2,
            egl_context_minor_version, 1,
            egl_context_opengl_profile_mask, egl_context_opengl_compatibility_profile_bit,
            egl_none,
        };
        if (EGLContext ctx = lib.create_context(session.display, config, share, compat_2_1)) return ctx;

        const EGLint compat_mask[] = {
            egl_context_opengl_profile_mask, egl_context_opengl_compatibility_profile_bit,
            egl_none,
        };
        if (EGLContext ctx = lib.create_context(session.display, config, share, compat_mask)) return ctx;
    }
    const EGLint defaults[] = {egl_none};
    return lib.create_context(session.display, config, share, defaults);
}

const DisplaySession* headless_session() {
    static const DisplaySession session = [] {
        DisplaySession out;
        const auto& lib = libraries();
        if (!lib.ok()) return out;
        const char* client_exts = lib.query_string(egl_no_display, egl_extensions);
        bool initialized = false;
        if (has_token(client_exts, "EGL_MESA_platform_surfaceless")) {
            initialized = init_session(lib, platform_display(lib, egl_platform_surfaceless_mesa, nullptr),
                                       DisplayKind::surfaceless, out);
        }
        if (!initialized) {
            initialized = init_session(lib, lib.get_display(nullptr), DisplayKind::surfaceless, out);
        }
        if (!initialized && lib.query_devices_ext &&
            has_token(client_exts, "EGL_EXT_platform_device") &&
            has_token(client_exts, "EGL_EXT_device_enumeration")) {
            std::array<EGLDeviceEXT, 8> devices{};
            EGLint count = 0;
            if (lib.query_devices_ext(static_cast<EGLint>(devices.size()), devices.data(), &count)) {
                for (EGLint i = 0; i < count && !initialized; ++i) {
                    initialized = init_session(
                        lib, platform_display(lib, egl_platform_device_ext, devices[static_cast<std::size_t>(i)]),
                        DisplayKind::surfaceless, out);
                }
            }
        }
        return out;
    }();
    return session.display != egl_no_display ? &session : nullptr;
}

const DisplaySession* active_window_session() {
    const auto& lib = libraries();
    if (!lib.ok()) return nullptr;
    const char* client_exts = lib.query_string(egl_no_display, egl_extensions);

    static std::mutex session_mutex;
    static std::vector<std::unique_ptr<DisplaySession>> cached_sessions;
    std::lock_guard lock(session_mutex);

    if (linux_gui::wayland::active()) {
        wl_display* wl_dpy = linux_gui::wayland::display();
        if (!wl_dpy) return nullptr;
        for (const auto& s : cached_sessions) {
            if (s->kind == DisplayKind::wayland && s->wl_dpy == wl_dpy) return s.get();
        }
        if (has_token(client_exts, "EGL_KHR_platform_wayland") ||
            has_token(client_exts, "EGL_EXT_platform_wayland")) {
            auto created = std::make_unique<DisplaySession>();
            if (init_session(lib, platform_display(lib, egl_platform_wayland_khr, wl_dpy),
                             DisplayKind::wayland, *created)) {
                created->wl_dpy = wl_dpy;
                auto* ptr = created.get();
                cached_sessions.push_back(std::move(created));
                return ptr;
            }
        }
        return nullptr;
    }

    if (xcb_connection_t* conn = linux_gui::connection()) {
        for (const auto& s : cached_sessions) {
            if ((s->kind == DisplayKind::xcb || s->kind == DisplayKind::x11) && s->xcb_conn == conn) {
                return s.get();
            }
        }
        if (has_token(client_exts, "EGL_EXT_platform_xcb")) {
            const int scr = linux_gui::screen_number();
            const EGLAttrib attribs15[] = {egl_platform_xcb_screen_ext, static_cast<EGLAttrib>(scr), egl_none};
            const EGLint attribs_ext[] = {egl_platform_xcb_screen_ext, static_cast<EGLint>(scr), egl_none};
            auto created = std::make_unique<DisplaySession>();
            if (init_session(lib, platform_display(lib, egl_platform_xcb_ext, conn, attribs15, attribs_ext),
                             DisplayKind::xcb, *created)) {
                created->xcb_conn = conn;
                auto* ptr = created.get();
                cached_sessions.push_back(std::move(created));
                return ptr;
            }
        }
        // Fallback for EGL drivers (e.g. NVIDIA) that expose EGL_KHR_platform_x11 without EGL_EXT_platform_xcb.
        const auto& xlib = xlib_api();
        if (xlib.ok() && (has_token(client_exts, "EGL_KHR_platform_x11") ||
                          has_token(client_exts, "EGL_EXT_platform_x11"))) {
            if (void* xlib_dpy = xlib.open_display(nullptr)) {
                auto created = std::make_unique<DisplaySession>();
                EGLDisplay egl_dpy = platform_display(lib, egl_platform_x11_khr, xlib_dpy);
                if (egl_dpy == egl_no_display) egl_dpy = lib.get_display(xlib_dpy);
                if (init_session(lib, egl_dpy, DisplayKind::x11, *created)) {
                    created->xcb_conn = conn;
                    created->xlib_dpy = xlib_dpy;
                    auto* ptr = created.get();
                    cached_sessions.push_back(std::move(created));
                    return ptr;
                }
                xlib.close_display(xlib_dpy);
            }
        }
    }
    return nullptr;
}

const Result<Renderer>& probed_renderer() {
    static const Result<Renderer> info = []() -> Result<Renderer> {
        const auto& lib = libraries();
        if (!lib.ok()) return Error::unsupported;
        const DisplaySession* session = headless_session();
        if (!session) session = active_window_session();
        if (!session) return Error::unsupported;

        Result<Renderer> out{Error::unsupported};
        std::thread([&] {
            if (!lib.bind_api(egl_opengl_api)) return;
            bool uses_pbuffer = true;
            bool has_window = false;
            EGLConfig config = pick_config(lib, *session, Format{}, uses_pbuffer, has_window);
            if (!config) return;
            EGLSurface surface = egl_no_surface;
            if (uses_pbuffer) {
                const EGLint pbuffer_attrs[] = {egl_width, 16, egl_height, 16, egl_none};
                surface = lib.create_pbuffer_surface(session->display, config, pbuffer_attrs);
                if (surface == egl_no_surface && !session->surfaceless_context) return;
            }

            Renderer r;
            bool have_driver = false;
            const auto read_strings = [&] {
                if (auto* get_string = reinterpret_cast<GlGetString>(lookup_proc(lib, "glGetString"))) {
                    const auto text = [get_string](std::uint32_t name) {
                        const auto* value = reinterpret_cast<const char*>(get_string(name));
                        return std::string(value ? value : "");
                    };
                    r.vendor = text(gl_vendor);
                    r.renderer = text(gl_renderer);
                    r.version = text(gl_version);
                }
            };

            if (EGLContext compat = create_compat_context(lib, *session, config, egl_no_context)) {
                if (lib.make_current(session->display, surface, surface, compat)) {
                    read_strings();
                    have_driver = true;
                    lib.make_current(session->display, egl_no_surface, egl_no_surface, egl_no_context);
                }
                lib.destroy_context(session->display, compat);
            }

            if (session->supports_core_profile()) {
                for (const auto [major, minor] : core_versions) {
                    EGLContext core = create_core_context_version(lib, *session, config, egl_no_context, major, minor);
                    if (!core) continue;
                    bool bound = false;
                    if (lib.make_current(session->display, surface, surface, core)) {
                        bound = true;
                        if (!have_driver) {
                            read_strings();
                            have_driver = true;
                        }
                        std::int32_t got_major = 0;
                        std::int32_t got_minor = 0;
                        if (auto* get_int = reinterpret_cast<GlGetIntegerv>(lookup_proc(lib, "glGetIntegerv"))) {
                            get_int(gl_major_version, &got_major);
                            get_int(gl_minor_version, &got_minor);
                        }
                        r.major = static_cast<std::uint32_t>(got_major > 0 ? got_major : major);
                        r.minor = static_cast<std::uint32_t>(got_major > 0 ? got_minor : minor);
                        lib.make_current(session->display, egl_no_surface, egl_no_surface, egl_no_context);
                    }
                    lib.destroy_context(session->display, core);
                    if (bound) break;
                }
            }

            if (surface != egl_no_surface) lib.destroy_surface(session->display, surface);
            if (lib.release_thread) lib.release_thread();
            if (have_driver) out = std::move(r);
        }).join();
        return out;
    }();
    return info;
}

EGLContext create_core_context(const Libraries& lib, const DisplaySession& session, EGLConfig config,
                               EGLContext share) noexcept {
    const auto& r = probed_renderer();
    if (!r || r->major < 3) return egl_no_context;
    const int max_major = static_cast<int>(r->major);
    const int max_minor = static_cast<int>(r->minor);
    if (max_major > core_versions[0].first ||
        (max_major == core_versions[0].first && max_minor > core_versions[0].second)) {
        if (EGLContext ctx = create_core_context_version(lib, session, config, share, max_major, max_minor)) return ctx;
    }
    for (const auto [major, minor] : core_versions) {
        if (major > max_major || (major == max_major && minor > max_minor)) continue;
        if (EGLContext ctx = create_core_context_version(lib, session, config, share, major, minor)) return ctx;
    }
    return egl_no_context;
}

xcb_screen_t* xcb_screen_at(xcb_connection_t* conn, int screen_idx) noexcept {
    auto it = xcb_setup_roots_iterator(xcb_get_setup(conn));
    for (int i = 0; i < screen_idx && it.rem; ++i) xcb_screen_next(&it);
    return it.data;
}

std::uint8_t find_visual_depth(xcb_screen_t* screen, xcb_visualid_t visual_id) noexcept {
    if (!screen || visual_id == 0) return 0;
    for (auto depth_it = xcb_screen_allowed_depths_iterator(screen); depth_it.rem; xcb_depth_next(&depth_it)) {
        for (auto vis_it = xcb_depth_visuals_iterator(depth_it.data); vis_it.rem; xcb_visualtype_next(&vis_it)) {
            if (vis_it.data->visual_id == visual_id) return depth_it.data->depth;
        }
    }
    return 0;
}

thread_local Context* current_context{};

} // namespace

struct Surface {
    Context* owner{};
    const DisplaySession* session{};
    DisplayKind kind{DisplayKind::surfaceless};
    EGLSurface egl_surface{egl_no_surface};
    std::int32_t x{}, y{}, width{1}, height{1};
    std::int32_t swap_interval{-1};

    // X11 child window resources.
    xcb_window_t parent_xid{XCB_NONE};
    xcb_window_t child_xid{XCB_NONE};
    xcb_colormap_t colormap{XCB_NONE};

    // Wayland subsurface + EGL window resources.
    linux_gui::wayland::Subsurface* wl_sub{};
    wl_egl_window* wl_egl_win{};
};

struct Context {
    const DisplaySession* session{};
    EGLConfig config{};
    EGLSurface surface{egl_no_surface};
    EGLContext context{egl_no_context};
    Format format;
    bool has_window_bit{};
    std::uint32_t native_visual_id{};
    Surface* attached_surface{};

    // Cached GL entry points for present_surface FBO blits.
    bool blit_procs_resolved{};
    GlGetIntegerv gl_get_integerv{};
    GlIsEnabled gl_is_enabled{};
    GlEnable gl_enable{};
    GlDisable gl_disable{};
    GlReadBuffer gl_read_buffer{};
    GlDrawBuffer gl_draw_buffer{};
    GlBindFramebuffer gl_bind_framebuffer{};
    GlBlitFramebuffer gl_blit_framebuffer{};
};

Result<Context*> create_context(const Format& format, Context* share) {
    const auto& r = probed_renderer();
    if (!r) return Error::unsupported;
    if (format.core && r->major < 3) return Error::unsupported;
    if (share && share->format.core != format.core) return Error::invalid_argument;

    const auto& lib = libraries();
    if (!lib.bind_api(egl_opengl_api)) return Error::unsupported;

    std::vector<const DisplaySession*> candidates;
    if (share && share->session) {
        candidates.push_back(share->session);
    } else {
        if (const auto* win_session = active_window_session()) candidates.push_back(win_session);
        if (const auto* head_session = headless_session()) {
            if (candidates.empty() || candidates.front() != head_session) candidates.push_back(head_session);
        }
    }
    if (candidates.empty()) return Error::unsupported;

    EGLint last_error = egl_success;
    for (const DisplaySession* session : candidates) {
        bool uses_pbuffer = true;
        bool has_window = false;
        EGLConfig config = pick_config(lib, *session, format, uses_pbuffer, has_window);
        if (!config) continue;

        const auto build = [&](EGLConfig cfg, bool try_pbuffer, bool cfg_window_bit) -> std::unique_ptr<Context> {
            EGLSurface surface = egl_no_surface;
            if (try_pbuffer) {
                const EGLint pbuffer_attrs[] = {egl_width, 16, egl_height, 16, egl_none};
                surface = lib.create_pbuffer_surface(session->display, cfg, pbuffer_attrs);
                if (surface == egl_no_surface) {
                    last_error = lib.get_error();
                    if (!session->surfaceless_context) return nullptr;
                }
            }
            EGLContext share_ctx = share ? share->context : egl_no_context;
            EGLContext ctx = format.core ? create_core_context(lib, *session, cfg, share_ctx)
                                         : create_compat_context(lib, *session, cfg, share_ctx);
            if (ctx == egl_no_context) {
                last_error = lib.get_error();
                if (surface != egl_no_surface) lib.destroy_surface(session->display, surface);
                return nullptr;
            }
            EGLint vis_id = 0;
            lib.get_config_attrib(session->display, cfg, egl_native_visual_id, &vis_id);
            auto out = std::make_unique<Context>();
            out->session = session;
            out->config = cfg;
            out->surface = surface;
            out->context = ctx;
            out->format = describe_config(lib, session->display, cfg, format);
            out->has_window_bit = cfg_window_bit;
            out->native_visual_id = static_cast<std::uint32_t>(vis_id);
            return out;
        };

        auto created = build(config, uses_pbuffer, has_window);
        if (!created && share && share->config && share->config != config) {
            created = build(share->config, share->surface != egl_no_surface, share->has_window_bit);
        }
        if (created) return created.release();
    }

    if (last_error == egl_bad_alloc) return Error::no_memory;
    if (last_error == egl_bad_match && share) return Error::invalid_argument;
    return Error::unsupported;
}

void destroy_context(Context* context) noexcept {
    if (!context) return;
    if (context->attached_surface) {
        context->attached_surface->owner = nullptr;
        context->attached_surface = nullptr;
    }
    if (current_context == context) static_cast<void>(make_current(nullptr));
    const auto& lib = libraries();
    if (lib.ok() && context->session && context->session->display != egl_no_display) {
        if (context->context != egl_no_context) lib.destroy_context(context->session->display, context->context);
        if (context->surface != egl_no_surface) lib.destroy_surface(context->session->display, context->surface);
    }
    delete context;
}

Status make_current(Context* context) {
    const auto& lib = libraries();
    if (!context) {
        if (!current_context) return {};
        const DisplaySession* prev_session = current_context->session;
        if (!lib.ok() || !prev_session || prev_session->display == egl_no_display) {
            current_context = nullptr;
            return {};
        }
        if (!lib.bind_api(egl_opengl_api)) return egl_error_to_host(lib.get_error());
        if (!lib.make_current(prev_session->display, egl_no_surface, egl_no_surface, egl_no_context)) {
            return egl_error_to_host(lib.get_error());
        }
        current_context = nullptr;
        return {};
    }
    if (!lib.ok() || !context->session || context->session->display == egl_no_display) return Error::unsupported;
    if (!lib.bind_api(egl_opengl_api)) return egl_error_to_host(lib.get_error());

    EGLSurface target_surface = context->surface;
    if (context->attached_surface && context->attached_surface->egl_surface != egl_no_surface) {
        const auto* att = context->attached_surface;
        const bool alive = (att->kind == DisplayKind::wayland)
                               ? linux_gui::wayland::subsurface_alive(att->wl_sub)
                               : linux_gui::window_alive(att->parent_xid);
        if (alive) target_surface = att->egl_surface;
    }
    if (!lib.make_current(context->session->display, target_surface, target_surface, context->context)) {
        if (target_surface != context->surface &&
            lib.make_current(context->session->display, context->surface, context->surface, context->context)) {
            current_context = context;
            return {};
        }
        return egl_error_to_host(lib.get_error());
    }
    current_context = context;
    return {};
}

Context* current() noexcept { return current_context; }

Format format(const Context* context) noexcept { return context ? context->format : Format{}; }

void swap_buffers(Context* context) noexcept {
    if (!context || !context->format.double_buffer || !context->session) return;
    const auto& lib = libraries();
    if (!lib.ok()) return;
    EGLSurface target = context->surface;
    if (context->attached_surface && context->attached_surface->egl_surface != egl_no_surface) {
        target = context->attached_surface->egl_surface;
    }
    if (target != egl_no_surface) lib.swap_buffers(context->session->display, target);
}

Result<Surface*> create_surface(Context* context, void* parent_native_window,
                                std::int32_t x, std::int32_t y,
                                std::int32_t width, std::int32_t height) {
    if (!context || !context->session || !parent_native_window) return Error::invalid_argument;
    if (!context->format.double_buffer || !context->has_window_bit) return Error::unsupported;
    const auto& lib = libraries();
    if (!lib.ok()) return Error::unsupported;

    const std::int32_t w = std::max<std::int32_t>(1, width);
    const std::int32_t h = std::max<std::int32_t>(1, height);
    const auto parent_key = reinterpret_cast<std::uintptr_t>(parent_native_window);

    // ---- Wayland direct EGL subsurface path ----
    if (const auto wl_parent = linux_gui::wayland::surface_of(parent_key)) {
        if (context->session->kind != DisplayKind::wayland ||
            context->session->wl_dpy != wl_parent->display ||
            !linux_gui::wayland::is_window_thread()) {
            return Error::unsupported;
        }
        const auto& wl_egl = wayland_egl_api();
        if (!wl_egl.ok()) return Error::unsupported;

        auto* sub = linux_gui::wayland::create_subsurface(parent_key, x, y, w, h);
        if (!sub) return Error::unsupported;
        wl_surface* child_wl = linux_gui::wayland::subsurface_wl_surface(sub);
        wl_egl_window* egl_win = child_wl ? wl_egl.create(child_wl, w, h) : nullptr;
        if (!egl_win) {
            linux_gui::wayland::destroy_subsurface(sub);
            return Error::unsupported;
        }

        EGLSurface egl_surf = egl_no_surface;
        if (lib.create_platform_window_surface) {
            egl_surf = lib.create_platform_window_surface(context->session->display, context->config, egl_win, nullptr);
        }
        if (egl_surf == egl_no_surface && lib.create_platform_window_surface_ext) {
            egl_surf = lib.create_platform_window_surface_ext(context->session->display, context->config, egl_win, nullptr);
        }
        if (egl_surf == egl_no_surface && lib.create_window_surface) {
            egl_surf = lib.create_window_surface(context->session->display, context->config,
                                                 reinterpret_cast<std::uintptr_t>(egl_win), nullptr);
        }
        if (egl_surf == egl_no_surface) {
            wl_egl.destroy(egl_win);
            linux_gui::wayland::destroy_subsurface(sub);
            return Error::unsupported;
        }

        auto out = std::make_unique<Surface>();
        out->owner = context;
        out->session = context->session;
        out->kind = DisplayKind::wayland;
        out->egl_surface = egl_surf;
        out->x = x;
        out->y = y;
        out->width = w;
        out->height = h;
        out->wl_sub = sub;
        out->wl_egl_win = egl_win;
        context->attached_surface = out.get();
        return out.release();
    }

    // ---- X11 direct EGL child window path ----
    if (!linux_gui::wayland::active() && linux_gui::connection() != nullptr) {
        if ((context->session->kind != DisplayKind::xcb && context->session->kind != DisplayKind::x11) ||
            !linux_gui::is_window_thread()) {
            return Error::unsupported;
        }
        xcb_connection_t* conn = linux_gui::connection();
        const auto parent_xid = static_cast<xcb_window_t>(parent_key);
        if (!linux_gui::window_alive(parent_xid)) return Error::not_found;
        xcb_screen_t* screen = xcb_screen_at(conn, linux_gui::screen_number());
        if (!screen) return Error::unsupported;

        xcb_visualid_t visual = context->native_visual_id ? context->native_visual_id : screen->root_visual;
        std::uint8_t depth = find_visual_depth(screen, visual);
        if (depth == 0) {
            visual = screen->root_visual;
            depth = screen->root_depth;
        }

        xcb_colormap_t cmap = XCB_NONE;
        const xcb_window_t child_xid = xcb_generate_id(conn);
        if (depth != screen->root_depth) {
            cmap = xcb_generate_id(conn);
            xcb_create_colormap(conn, XCB_COLORMAP_ALLOC_NONE, cmap, screen->root, visual);
            const std::uint32_t mask =
                XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP | XCB_CW_CURSOR;
            const std::uint32_t values[] = {0u, 0u, 0u, cmap, XCB_NONE};
            xcb_create_window(conn, depth, child_xid, parent_xid,
                              static_cast<std::int16_t>(x), static_cast<std::int16_t>(y),
                              static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h),
                              0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual, mask, values);
        } else {
            const std::uint32_t mask = XCB_CW_EVENT_MASK | XCB_CW_CURSOR;
            const std::uint32_t values[] = {0u, XCB_NONE};
            xcb_create_window(conn, XCB_COPY_FROM_PARENT, child_xid, parent_xid,
                              static_cast<std::int16_t>(x), static_cast<std::int16_t>(y),
                              static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h),
                              0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual, mask, values);
        }

        // Empty input shape so mouse events, hover cursors, and XDND pass through to the parent window.
        if (linux_gui::xfixes_available()) {
            const xcb_xfixes_region_t region = xcb_generate_id(conn);
            xcb_xfixes_create_region(conn, region, 0, nullptr);
            xcb_xfixes_set_window_shape_region(conn, child_xid, 2 /* XCB_SHAPE_SK_INPUT */, 0, 0, region);
            xcb_xfixes_destroy_region(conn, region);
        }

        xcb_map_window(conn, child_xid);
        xcb_flush(conn);
        // When EGL uses a separate Xlib Display*, sync the XCB connection so the server has created child_xid.
        if (context->session->kind == DisplayKind::x11) {
            if (auto* sync = xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), nullptr)) {
                std::free(sync);
            }
        }

        EGLSurface egl_surf = egl_no_surface;
        xcb_window_t xcb_handle = child_xid;
        unsigned long xlib_handle = static_cast<unsigned long>(child_xid);
        void* native_ptr = (context->session->kind == DisplayKind::xcb)
                               ? static_cast<void*>(&xcb_handle)
                               : static_cast<void*>(&xlib_handle);
        if (lib.create_platform_window_surface) {
            egl_surf = lib.create_platform_window_surface(context->session->display, context->config, native_ptr, nullptr);
        }
        if (egl_surf == egl_no_surface && lib.create_platform_window_surface_ext) {
            egl_surf = lib.create_platform_window_surface_ext(context->session->display, context->config, native_ptr, nullptr);
        }
        if (egl_surf == egl_no_surface && lib.create_window_surface) {
            egl_surf = lib.create_window_surface(context->session->display, context->config,
                                                 static_cast<std::uintptr_t>(child_xid), nullptr);
        }
        if (egl_surf == egl_no_surface) {
            xcb_destroy_window(conn, child_xid);
            if (cmap != XCB_NONE) xcb_free_colormap(conn, cmap);
            xcb_flush(conn);
            return Error::unsupported;
        }

        auto out = std::make_unique<Surface>();
        out->owner = context;
        out->session = context->session;
        out->kind = context->session->kind;
        out->egl_surface = egl_surf;
        out->x = x;
        out->y = y;
        out->width = w;
        out->height = h;
        out->parent_xid = parent_xid;
        out->child_xid = child_xid;
        out->colormap = cmap;
        context->attached_surface = out.get();
        return out.release();
    }

    return Error::unsupported;
}

void resize_surface(Surface* surface, std::int32_t x, std::int32_t y,
                    std::int32_t width, std::int32_t height) noexcept {
    if (!surface) return;
    const std::int32_t w = std::max<std::int32_t>(1, width);
    const std::int32_t h = std::max<std::int32_t>(1, height);
    if (surface->x == x && surface->y == y && surface->width == w && surface->height == h) return;

    if (surface->kind == DisplayKind::wayland) {
        if (!linux_gui::wayland::is_window_thread() || !linux_gui::wayland::subsurface_alive(surface->wl_sub)) return;
        linux_gui::wayland::resize_subsurface(surface->wl_sub, x, y, w, h);
        const auto& wl_egl = wayland_egl_api();
        if (wl_egl.ok() && surface->wl_egl_win) wl_egl.resize(surface->wl_egl_win, w, h, 0, 0);
        surface->x = x;
        surface->y = y;
        surface->width = w;
        surface->height = h;
        return;
    }

    if (surface->child_xid != XCB_NONE && linux_gui::is_window_thread() &&
        linux_gui::window_alive(surface->parent_xid)) {
        if (xcb_connection_t* conn = linux_gui::connection()) {
            const std::uint32_t values[] = {
                static_cast<std::uint32_t>(x),
                static_cast<std::uint32_t>(y),
                static_cast<std::uint32_t>(w),
                static_cast<std::uint32_t>(h),
            };
            xcb_configure_window(conn, surface->child_xid,
                                 XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                                     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                                 values);
            xcb_flush(conn);
            surface->x = x;
            surface->y = y;
            surface->width = w;
            surface->height = h;
        }
    }
}

Status present_surface(Context* context, Surface* surface, std::uint32_t read_framebuffer,
                       std::int32_t src_width, std::int32_t src_height,
                       std::int32_t swap_interval) noexcept {
    if (!context || !context->session || !surface || surface->egl_surface == egl_no_surface) {
        return Error::invalid_argument;
    }
    if (src_width <= 0 || src_height <= 0 || surface->width <= 0 || surface->height <= 0) {
        return Error::invalid_argument;
    }
    const bool alive = (surface->kind == DisplayKind::wayland)
                           ? linux_gui::wayland::subsurface_alive(surface->wl_sub)
                           : linux_gui::window_alive(surface->parent_xid);
    if (!alive) return Error::not_found;

    const auto& lib = libraries();
    if (!lib.ok()) return Error::unsupported;
    if (!lib.bind_api(egl_opengl_api)) return egl_error_to_host(lib.get_error());

    EGLDisplay prev_dpy = lib.get_current_display ? lib.get_current_display() : egl_no_display;
    EGLSurface prev_draw = lib.get_current_surface ? lib.get_current_surface(egl_draw) : egl_no_surface;
    EGLSurface prev_read = lib.get_current_surface ? lib.get_current_surface(egl_read) : egl_no_surface;
    EGLContext prev_ctx = lib.get_current_context ? lib.get_current_context() : egl_no_context;

    const bool switched = (prev_dpy != context->session->display ||
                           prev_draw != surface->egl_surface ||
                           prev_read != surface->egl_surface ||
                           prev_ctx != context->context);
    if (switched) {
        if (!lib.make_current(context->session->display, surface->egl_surface, surface->egl_surface, context->context)) {
            return egl_error_to_host(lib.get_error());
        }
    }

    if (!context->blit_procs_resolved) {
        context->blit_procs_resolved = true;
        context->gl_get_integerv = reinterpret_cast<GlGetIntegerv>(lookup_proc(lib, "glGetIntegerv"));
        context->gl_is_enabled = reinterpret_cast<GlIsEnabled>(lookup_proc(lib, "glIsEnabled"));
        context->gl_enable = reinterpret_cast<GlEnable>(lookup_proc(lib, "glEnable"));
        context->gl_disable = reinterpret_cast<GlDisable>(lookup_proc(lib, "glDisable"));
        context->gl_read_buffer = reinterpret_cast<GlReadBuffer>(lookup_proc(lib, "glReadBuffer"));
        context->gl_draw_buffer = reinterpret_cast<GlDrawBuffer>(lookup_proc(lib, "glDrawBuffer"));
        context->gl_bind_framebuffer = reinterpret_cast<GlBindFramebuffer>(lookup_proc(lib, "glBindFramebuffer"));
        if (!context->gl_bind_framebuffer) {
            context->gl_bind_framebuffer = reinterpret_cast<GlBindFramebuffer>(lookup_proc(lib, "glBindFramebufferEXT"));
        }
        context->gl_blit_framebuffer = reinterpret_cast<GlBlitFramebuffer>(lookup_proc(lib, "glBlitFramebuffer"));
        if (!context->gl_blit_framebuffer) {
            context->gl_blit_framebuffer = reinterpret_cast<GlBlitFramebuffer>(lookup_proc(lib, "glBlitFramebufferEXT"));
        }
    }

    Status status{};
    if (!context->gl_get_integerv || !context->gl_bind_framebuffer || !context->gl_blit_framebuffer) {
        status = Error::unsupported;
    } else {
        std::int32_t prev_read_fb = 0;
        std::int32_t prev_draw_fb = 0;
        std::int32_t prev_read_buf = 0;
        std::int32_t prev_draw_buf = 0;
        context->gl_get_integerv(gl_read_framebuffer_binding, &prev_read_fb);
        context->gl_get_integerv(gl_draw_framebuffer_binding, &prev_draw_fb);
        context->gl_get_integerv(gl_read_buffer, &prev_read_buf);
        context->gl_get_integerv(gl_draw_buffer, &prev_draw_buf);
        const bool had_scissor = context->gl_is_enabled && context->gl_is_enabled(gl_scissor_test) != 0;
        const bool had_srgb = context->gl_is_enabled && context->gl_is_enabled(gl_framebuffer_srgb) != 0;

        if (had_scissor && context->gl_disable) context->gl_disable(gl_scissor_test);
        if (had_srgb && context->gl_disable) context->gl_disable(gl_framebuffer_srgb);

        context->gl_bind_framebuffer(gl_read_framebuffer, read_framebuffer);
        context->gl_bind_framebuffer(gl_draw_framebuffer, 0);
        if (context->gl_read_buffer) context->gl_read_buffer(read_framebuffer ? gl_color_attachment0 : gl_back);
        if (context->gl_draw_buffer) context->gl_draw_buffer(gl_back);

        const std::uint32_t filter =
            (context->format.samples > 1 || (src_width == surface->width && src_height == surface->height))
                ? gl_nearest
                : gl_linear;
        context->gl_blit_framebuffer(0, 0, src_width, src_height,
                                     0, 0, surface->width, surface->height,
                                     gl_color_buffer_bit, filter);

        context->gl_bind_framebuffer(gl_read_framebuffer, static_cast<std::uint32_t>(prev_read_fb));
        context->gl_bind_framebuffer(gl_draw_framebuffer, static_cast<std::uint32_t>(prev_draw_fb));
        if (context->gl_read_buffer && prev_read_buf != 0) {
            context->gl_read_buffer(static_cast<std::uint32_t>(prev_read_buf));
        }
        if (context->gl_draw_buffer && prev_draw_buf != 0) {
            context->gl_draw_buffer(static_cast<std::uint32_t>(prev_draw_buf));
        }
        if (had_scissor && context->gl_enable) context->gl_enable(gl_scissor_test);
        if (had_srgb && context->gl_enable) context->gl_enable(gl_framebuffer_srgb);

        const EGLint clamped_interval = swap_interval > 0 ? 1 : 0;
        if (lib.swap_interval && surface->swap_interval != clamped_interval) {
            if (lib.swap_interval(context->session->display, clamped_interval)) {
                surface->swap_interval = clamped_interval;
            }
        }
        if (!lib.swap_buffers(context->session->display, surface->egl_surface)) {
            status = egl_error_to_host(lib.get_error());
        }
    }

    if (switched && prev_ctx != context->context) {
        if (prev_dpy != egl_no_display && prev_ctx != egl_no_context) {
            lib.make_current(prev_dpy, prev_draw, prev_read, prev_ctx);
        } else {
            lib.make_current(context->session->display, egl_no_surface, egl_no_surface, egl_no_context);
        }
    }
    return status;
}

void destroy_surface(Surface* surface) noexcept {
    if (!surface) return;
    const auto& lib = libraries();
    const DisplaySession* session = surface->session;
    if (surface->owner && surface->owner->attached_surface == surface) {
        surface->owner->attached_surface = nullptr;
    }
    if (lib.ok() && session && session->display != egl_no_display) {
        if (lib.get_current_surface &&
            (lib.get_current_surface(egl_draw) == surface->egl_surface ||
             lib.get_current_surface(egl_read) == surface->egl_surface)) {
            if (surface->owner && surface->owner->context != egl_no_context) {
                lib.make_current(session->display, surface->owner->surface, surface->owner->surface,
                                 surface->owner->context);
            } else {
                lib.make_current(session->display, egl_no_surface, egl_no_surface, egl_no_context);
            }
        }
        if (surface->egl_surface != egl_no_surface) {
            lib.destroy_surface(session->display, surface->egl_surface);
            surface->egl_surface = egl_no_surface;
        }
    }

    if (surface->kind == DisplayKind::wayland) {
        if (surface->wl_egl_win) {
            const auto& wl_egl = wayland_egl_api();
            if (wl_egl.ok()) wl_egl.destroy(surface->wl_egl_win);
            surface->wl_egl_win = nullptr;
        }
        if (surface->wl_sub) {
            linux_gui::wayland::destroy_subsurface(surface->wl_sub);
            surface->wl_sub = nullptr;
        }
    } else if (surface->child_xid != XCB_NONE) {
        if (xcb_connection_t* conn = linux_gui::connection()) {
            if (linux_gui::window_alive(surface->parent_xid)) {
                xcb_destroy_window(conn, surface->child_xid);
            }
            if (surface->colormap != XCB_NONE) xcb_free_colormap(conn, surface->colormap);
            xcb_flush(conn);
        }
        surface->child_xid = XCB_NONE;
        surface->colormap = XCB_NONE;
    }
    delete surface;
}

void* proc(const char* name) noexcept { return lookup_proc(libraries(), name); }

Result<Renderer> renderer() { return probed_renderer(); }

} // namespace alchemy::host::gl
