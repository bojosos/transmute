// Linux host backend, area "gl" (include/alchemy/host/gl.hpp): EGL OpenGL contexts.
// libEGL.so.1 (and libGL.so.1 as a fallback for core entry points when eglGetProcAddress
// answers null) are loaded at run time through dlopen, so there is no compile-time or
// link-time dependency on EGL or OpenGL development packages.
//
// Display initialization prefers EGL_PLATFORM_SURFACELESS_MESA so OpenGL works headless
// without a display server (both in headless CI and under Xvfb/desktop sessions), falling
// back to EGL_DEFAULT_DISPLAY and EGL_PLATFORM_DEVICE_EXT. Each context owns a 16x16 hidden
// pbuffer surface (or EGL_NO_SURFACE when EGL_KHR_surfaceless_context is available and
// pbuffer creation fails). The one-time driver probe runs on a short-lived helper thread so
// it never disturbs the calling thread's current context or bound EGL API.
#include "alchemy/host/gl.hpp"

#include <dlfcn.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace alchemy::host::gl {

namespace {

// EGL 1.5 / EGL_KHR_create_context / EGL_MESA_platform_surfaceless ABI types and constants.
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
constexpr EGLint egl_samples = 0x3031;
constexpr EGLint egl_sample_buffers = 0x3032;
constexpr EGLint egl_surface_type = 0x3033;
constexpr EGLint egl_none = 0x3038;
constexpr EGLint egl_color_buffer_type = 0x303F;
constexpr EGLint egl_renderable_type = 0x3040;
constexpr EGLint egl_extensions = 0x3055;
constexpr EGLint egl_height = 0x3056;
constexpr EGLint egl_width = 0x3057;
constexpr EGLint egl_client_apis = 0x308D;
constexpr EGLint egl_rgb_buffer = 0x308E;
constexpr EGLint egl_pbuffer_bit = 0x0001;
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
constexpr EGLenum egl_platform_surfaceless_mesa = 0x31DD;

// OpenGL queries used during the one-time driver probe.
constexpr std::uint32_t gl_vendor = 0x1F00;
constexpr std::uint32_t gl_renderer = 0x1F01;
constexpr std::uint32_t gl_version = 0x1F02;
constexpr std::uint32_t gl_major_version = 0x821B;
constexpr std::uint32_t gl_minor_version = 0x821C;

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
using EglDestroySurface = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EglCreateContext = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
using EglDestroyContext = EGLBoolean (*)(EGLDisplay, EGLContext);
using EglMakeCurrent = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using EglSwapBuffers = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EglReleaseThread = EGLBoolean (*)();

using GlGetString = const unsigned char* (*)(std::uint32_t);
using GlGetIntegerv = void (*)(std::uint32_t, std::int32_t*);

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
    EglDestroySurface destroy_surface{};
    EglCreateContext create_context{};
    EglDestroyContext destroy_context{};
    EglMakeCurrent make_current{};
    EglSwapBuffers swap_buffers{};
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
        out.destroy_surface = load_symbol<EglDestroySurface>(out.egl_module, "eglDestroySurface");
        out.create_context = load_symbol<EglCreateContext>(out.egl_module, "eglCreateContext");
        out.destroy_context = load_symbol<EglDestroyContext>(out.egl_module, "eglDestroyContext");
        out.make_current = load_symbol<EglMakeCurrent>(out.egl_module, "eglMakeCurrent");
        out.swap_buffers = load_symbol<EglSwapBuffers>(out.egl_module, "eglSwapBuffers");
        out.release_thread = load_symbol<EglReleaseThread>(out.egl_module, "eglReleaseThread");
        if (out.get_proc_address) {
            if (!out.get_platform_display) {
                out.get_platform_display = reinterpret_cast<EglGetPlatformDisplay>(out.get_proc_address("eglGetPlatformDisplay"));
            }
            out.get_platform_display_ext = reinterpret_cast<EglGetPlatformDisplayExt>(out.get_proc_address("eglGetPlatformDisplayEXT"));
            out.query_devices_ext = reinterpret_cast<EglQueryDevicesExt>(out.get_proc_address("eglQueryDevicesEXT"));
        }
        return out;
    }();
    return loaded;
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

struct Driver {
    EGLDisplay display{egl_no_display};
    EGLint egl_major{};
    EGLint egl_minor{};
    bool surfaceless_context{};
    bool khr_create_context{};
    Result<Renderer> renderer{Error::unsupported};

    [[nodiscard]] bool is_egl_1_5() const noexcept {
        return egl_major > 1 || (egl_major == 1 && egl_minor >= 5);
    }
    [[nodiscard]] bool supports_core_profile() const noexcept {
        return is_egl_1_5() || khr_create_context;
    }
};

EGLConfig try_choose_config(const Libraries& lib, EGLDisplay display, bool pbuffer,
                            int rgb_bits, int alpha, int depth, int stencil, int samples) {
    std::vector<EGLint> attrs;
    attrs.reserve(24);
    if (pbuffer) {
        attrs.push_back(egl_surface_type);
        attrs.push_back(egl_pbuffer_bit);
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

EGLConfig pick_config(const Libraries& lib, const Driver& drv, const Format& requested, bool& uses_pbuffer) {
    const int rgb = 8;
    const int alpha = static_cast<int>(requested.alpha_bits);
    const int depth = static_cast<int>(requested.depth_bits);
    const int stencil = static_cast<int>(requested.stencil_bits);
    const int samples = requested.samples > 1 ? static_cast<int>(requested.samples) : 0;

    uses_pbuffer = true;
    if (EGLConfig cfg = try_choose_config(lib, drv.display, true, rgb, alpha, depth, stencil, samples)) return cfg;
    if (samples > 0) {
        if (EGLConfig cfg = try_choose_config(lib, drv.display, true, rgb, alpha, depth, stencil, 0)) return cfg;
    }
    if (depth > 24) {
        if (EGLConfig cfg = try_choose_config(lib, drv.display, true, rgb, alpha, 24, stencil, 0)) return cfg;
    }
    if (depth > 0 || stencil > 0) {
        if (EGLConfig cfg = try_choose_config(lib, drv.display, true, rgb, alpha, 0, 0, 0)) return cfg;
    }
    if (EGLConfig cfg = try_choose_config(lib, drv.display, true, 1, 0, 0, 0, 0)) return cfg;
    if (EGLConfig cfg = try_choose_config(lib, drv.display, true, 0, 0, 0, 0, 0)) return cfg;

    if (drv.surfaceless_context) {
        uses_pbuffer = false;
        if (EGLConfig cfg = try_choose_config(lib, drv.display, false, rgb, alpha, depth, stencil, 0)) return cfg;
        if (EGLConfig cfg = try_choose_config(lib, drv.display, false, 0, 0, 0, 0, 0)) return cfg;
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

EGLContext create_core_context_version(const Libraries& lib, const Driver& drv, EGLConfig config,
                                       EGLContext share, int major, int minor) noexcept {
    if (!drv.supports_core_profile()) return egl_no_context;
    if (drv.is_egl_1_5()) {
        const EGLint attrs[] = {
            egl_context_major_version, major,
            egl_context_minor_version, minor,
            egl_context_opengl_profile_mask, egl_context_opengl_core_profile_bit,
            egl_context_opengl_forward_compatible, egl_true,
            egl_none,
        };
        return lib.create_context(drv.display, config, share, attrs);
    }
    const EGLint attrs[] = {
        egl_context_major_version, major,
        egl_context_minor_version, minor,
        egl_context_opengl_profile_mask, egl_context_opengl_core_profile_bit,
        egl_context_flags_khr, egl_context_opengl_forward_compatible_bit_khr,
        egl_none,
    };
    return lib.create_context(drv.display, config, share, attrs);
}

EGLContext create_core_context(const Libraries& lib, const Driver& drv, EGLConfig config, EGLContext share) noexcept {
    if (!drv.renderer || drv.renderer->major < 3) return egl_no_context;
    const int max_major = static_cast<int>(drv.renderer->major);
    const int max_minor = static_cast<int>(drv.renderer->minor);
    if (max_major > core_versions[0].first ||
        (max_major == core_versions[0].first && max_minor > core_versions[0].second)) {
        if (EGLContext ctx = create_core_context_version(lib, drv, config, share, max_major, max_minor)) return ctx;
    }
    for (const auto [major, minor] : core_versions) {
        if (major > max_major || (major == max_major && minor > max_minor)) continue;
        if (EGLContext ctx = create_core_context_version(lib, drv, config, share, major, minor)) return ctx;
    }
    return egl_no_context;
}

EGLContext create_compat_context(const Libraries& lib, const Driver& drv, EGLConfig config, EGLContext share) noexcept {
    if (drv.supports_core_profile()) {
        const EGLint compat_2_1[] = {
            egl_context_major_version, 2,
            egl_context_minor_version, 1,
            egl_context_opengl_profile_mask, egl_context_opengl_compatibility_profile_bit,
            egl_none,
        };
        if (EGLContext ctx = lib.create_context(drv.display, config, share, compat_2_1)) return ctx;

        const EGLint compat_mask[] = {
            egl_context_opengl_profile_mask, egl_context_opengl_compatibility_profile_bit,
            egl_none,
        };
        if (EGLContext ctx = lib.create_context(drv.display, config, share, compat_mask)) return ctx;
    }
    const EGLint defaults[] = {egl_none};
    return lib.create_context(drv.display, config, share, defaults);
}

EGLDisplay platform_display(const Libraries& lib, EGLenum platform, void* native_display) noexcept {
    if (lib.get_platform_display) {
        if (EGLDisplay dpy = lib.get_platform_display(platform, native_display, nullptr); dpy != egl_no_display) {
            return dpy;
        }
    }
    if (lib.get_platform_display_ext) {
        return lib.get_platform_display_ext(platform, native_display, nullptr);
    }
    return egl_no_display;
}

const Driver& driver() {
    static const Driver result = [] {
        Driver out;
        const auto& lib = libraries();
        if (!lib.ok()) return out;

        const auto try_display = [&](EGLDisplay candidate) -> bool {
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
            out.egl_major = major;
            out.egl_minor = minor;
            out.surfaceless_context = has_token(exts, "EGL_KHR_surfaceless_context");
            out.khr_create_context = has_token(exts, "EGL_KHR_create_context");
            return true;
        };

        const char* client_exts = lib.query_string(egl_no_display, egl_extensions);
        bool initialized = false;
        if (has_token(client_exts, "EGL_MESA_platform_surfaceless")) {
            initialized = try_display(platform_display(lib, egl_platform_surfaceless_mesa, nullptr));
        }
        if (!initialized) {
            initialized = try_display(lib.get_display(nullptr));
        }
        if (!initialized && lib.query_devices_ext &&
            has_token(client_exts, "EGL_EXT_platform_device") &&
            has_token(client_exts, "EGL_EXT_device_enumeration")) {
            std::array<EGLDeviceEXT, 8> devices{};
            EGLint count = 0;
            if (lib.query_devices_ext(static_cast<EGLint>(devices.size()), devices.data(), &count)) {
                for (EGLint i = 0; i < count && !initialized; ++i) {
                    initialized = try_display(platform_display(lib, egl_platform_device_ext, devices[static_cast<std::size_t>(i)]));
                }
            }
        }
        if (!initialized) return out;

        // Run the probe on a short-lived thread so the caller's current context and bound API stay intact.
        std::thread([&] {
            if (!lib.bind_api(egl_opengl_api)) return;
            bool uses_pbuffer = true;
            EGLConfig config = pick_config(lib, out, Format{}, uses_pbuffer);
            if (!config) return;
            EGLSurface surface = egl_no_surface;
            if (uses_pbuffer) {
                const EGLint pbuffer_attrs[] = {egl_width, 16, egl_height, 16, egl_none};
                surface = lib.create_pbuffer_surface(out.display, config, pbuffer_attrs);
                if (surface == egl_no_surface && !out.surfaceless_context) return;
            }

            Renderer info;
            bool have_driver = false;
            const auto read_strings = [&] {
                if (auto* get_string = reinterpret_cast<GlGetString>(lookup_proc(lib, "glGetString"))) {
                    const auto text = [get_string](std::uint32_t name) {
                        const auto* value = reinterpret_cast<const char*>(get_string(name));
                        return std::string(value ? value : "");
                    };
                    info.vendor = text(gl_vendor);
                    info.renderer = text(gl_renderer);
                    info.version = text(gl_version);
                }
            };

            if (EGLContext compat = create_compat_context(lib, out, config, egl_no_context)) {
                if (lib.make_current(out.display, surface, surface, compat)) {
                    read_strings();
                    have_driver = true;
                    lib.make_current(out.display, egl_no_surface, egl_no_surface, egl_no_context);
                }
                lib.destroy_context(out.display, compat);
            }

            if (out.supports_core_profile()) {
                for (const auto [major, minor] : core_versions) {
                    EGLContext core = create_core_context_version(lib, out, config, egl_no_context, major, minor);
                    if (!core) continue;
                    bool bound = false;
                    if (lib.make_current(out.display, surface, surface, core)) {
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
                        info.major = static_cast<std::uint32_t>(got_major > 0 ? got_major : major);
                        info.minor = static_cast<std::uint32_t>(got_major > 0 ? got_minor : minor);
                        lib.make_current(out.display, egl_no_surface, egl_no_surface, egl_no_context);
                    }
                    lib.destroy_context(out.display, core);
                    if (bound) break;
                }
            }

            if (surface != egl_no_surface) lib.destroy_surface(out.display, surface);
            if (lib.release_thread) lib.release_thread();
            if (have_driver) out.renderer = std::move(info);
        }).join();

        return out;
    }();
    return result;
}

thread_local Context* current_context{};

} // namespace

struct Context {
    EGLConfig config{};
    EGLSurface surface{egl_no_surface};
    EGLContext context{egl_no_context};
    Format format;
};

Result<Context*> create_context(const Format& format, Context* share) {
    const auto& drv = driver();
    if (!drv.renderer) return Error::unsupported;
    if (format.core && drv.renderer->major < 3) return Error::unsupported;
    if (share && share->format.core != format.core) return Error::invalid_argument;

    const auto& lib = libraries();
    if (!lib.bind_api(egl_opengl_api)) return Error::unsupported;

    bool uses_pbuffer = true;
    EGLConfig config = pick_config(lib, drv, format, uses_pbuffer);
    if (!config) return Error::unsupported;

    EGLint last_error = egl_success;
    const auto build = [&](EGLConfig cfg, bool try_pbuffer) -> std::unique_ptr<Context> {
        EGLSurface surface = egl_no_surface;
        if (try_pbuffer) {
            const EGLint pbuffer_attrs[] = {egl_width, 16, egl_height, 16, egl_none};
            surface = lib.create_pbuffer_surface(drv.display, cfg, pbuffer_attrs);
            if (surface == egl_no_surface) {
                last_error = lib.get_error();
                if (!drv.surfaceless_context) return nullptr;
            }
        }
        EGLContext share_ctx = share ? share->context : egl_no_context;
        EGLContext ctx = format.core ? create_core_context(lib, drv, cfg, share_ctx)
                                     : create_compat_context(lib, drv, cfg, share_ctx);
        if (ctx == egl_no_context) {
            last_error = lib.get_error();
            if (surface != egl_no_surface) lib.destroy_surface(drv.display, surface);
            return nullptr;
        }
        auto out = std::make_unique<Context>();
        out->config = cfg;
        out->surface = surface;
        out->context = ctx;
        out->format = describe_config(lib, drv.display, cfg, format);
        return out;
    };

    auto created = build(config, uses_pbuffer);
    if (!created && share && share->config && share->config != config) {
        created = build(share->config, share->surface != egl_no_surface);
    }
    if (!created) {
        if (last_error == egl_bad_alloc) return Error::no_memory;
        if (last_error == egl_bad_match && share) return Error::invalid_argument;
        return Error::unsupported;
    }
    return created.release();
}

void destroy_context(Context* context) noexcept {
    if (!context) return;
    if (current_context == context) static_cast<void>(make_current(nullptr));
    const auto& lib = libraries();
    const auto& drv = driver();
    if (lib.ok() && drv.display != egl_no_display) {
        if (context->context != egl_no_context) lib.destroy_context(drv.display, context->context);
        if (context->surface != egl_no_surface) lib.destroy_surface(drv.display, context->surface);
    }
    delete context;
}

Status make_current(Context* context) {
    if (!context) {
        if (!current_context) return {};
        const auto& lib = libraries();
        const auto& drv = driver();
        if (!lib.ok() || drv.display == egl_no_display) {
            current_context = nullptr;
            return {};
        }
        if (!lib.bind_api(egl_opengl_api)) return egl_error_to_host(lib.get_error());
        if (!lib.make_current(drv.display, egl_no_surface, egl_no_surface, egl_no_context)) {
            return egl_error_to_host(lib.get_error());
        }
        current_context = nullptr;
        return {};
    }
    const auto& lib = libraries();
    const auto& drv = driver();
    if (!lib.ok() || drv.display == egl_no_display) return Error::unsupported;
    if (!lib.bind_api(egl_opengl_api)) return egl_error_to_host(lib.get_error());
    if (!lib.make_current(drv.display, context->surface, context->surface, context->context)) {
        return egl_error_to_host(lib.get_error());
    }
    current_context = context;
    return {};
}

Context* current() noexcept { return current_context; }

Format format(const Context* context) noexcept { return context ? context->format : Format{}; }

void swap_buffers(Context* context) noexcept {
    if (!context || !context->format.double_buffer || context->surface == egl_no_surface) return;
    const auto& lib = libraries();
    const auto& drv = driver();
    if (lib.ok() && drv.display != egl_no_display) lib.swap_buffers(drv.display, context->surface);
}

Result<Surface*> create_surface(Context*, void*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {
    return Error::unsupported;
}

void resize_surface(Surface*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) noexcept {}

Status present_surface(Context*, Surface*, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) noexcept {
    return Error::unsupported;
}

void destroy_surface(Surface*) noexcept {}

void* proc(const char* name) noexcept { return lookup_proc(libraries(), name); }

Result<Renderer> renderer() { return driver().renderer; }

} // namespace alchemy::host::gl
