// Linux host backend, area "gpu": the Vulkan loader, Wayland / X11 (XCB) window
// surfaces and the AIR translator library (include/alchemy/host/gpu.hpp).
// Only this file sees vulkan_xcb.h.
//
// - The loader is the system's libvulkan.so.1, from the dynamic linker's
//   own search (never a directory the guest controls). Its drivers are the
//   system's ICDs; on WSL that is Mesa's lavapipe (llvmpipe) unless a GPU
//   driver is installed.
// - A surface is VK_KHR_wayland_surface when the active window belongs to the
//   native Wayland server (gui/wayland.hpp; defined without <wayland-client.h>
//   so builds need no libwayland-dev), else VK_KHR_xcb_surface on the X11
//   connection (gui/x11.hpp).
// - The AIR translator is libm2v_capi.so (the LGPL wrapper, built apart from
//   Alchemy and loaded only at run time): the file ALCHEMY_M2V_CAPI names,
//   else libm2v_capi.so next to the running executable.
// Without the Vulkan-Headers (cmake/darwin/metal.cmake) Metal has no device
// and nothing creates a surface; the loader lookup works either way.
#include "alchemy/host/gpu.hpp"
#include "alchemy/host/linux/gui/wayland.hpp"
#include "alchemy/host/linux/gui/x11.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

#ifdef ALCHEMY_HAVE_VULKAN_HEADERS
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_XCB_KHR 1
#include <vulkan/vulkan.h>
#endif

namespace alchemy::host::gpu {

Result<void*> vulkan_get_instance_proc_addr() {
    static void* const module = [] {
        void* handle = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return handle ? handle : dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }();
    if (!module) return Error::not_found;
    void* const entry = dlsym(module, "vkGetInstanceProcAddr");
    if (!entry) return Error::unsupported;
    return entry;
}

Result<void*> air_translator_symbol(const char* name) {
    static void* const module = []() -> void* {
        auto try_load = [](const std::string& path) -> void* {
            if (path.empty() || path.find('/') == std::string::npos) return nullptr;
            // A path with a slash: dlopen loads that file, no search.
            return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        };
        if (const char* named = std::getenv("ALCHEMY_M2V_CAPI"); named && *named) {
            return try_load(named);
        }
        std::string executable(4096, '\0');
        const auto length = readlink("/proc/self/exe", executable.data(), executable.size());
        if (length > 0 && static_cast<std::size_t>(length) < executable.size()) {
            executable.resize(static_cast<std::size_t>(length));
            const auto slash = executable.find_last_of('/');
            if (slash != std::string::npos) {
                const std::string exe_dir = executable.substr(0, slash + 1);
                if (void* h = try_load(exe_dir + "libm2v_capi.so")) return h;
                if (void* h = try_load(exe_dir + "runtimes/m2v-capi/libm2v_capi.so")) return h;
            }
        }
        std::string data_dir;
        if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/') {
            data_dir = std::string(xdg) + "/alchemy/";
        } else if (const char* home = std::getenv("HOME"); home && home[0] == '/') {
            data_dir = std::string(home) + "/.local/share/alchemy/";
        }
        if (!data_dir.empty()) {
            if (void* h = try_load(data_dir + "runtimes/m2v-capi/libm2v_capi.so")) return h;
            if (void* h = try_load(data_dir + "libm2v_capi.so")) return h;
        }
        return nullptr;
    }();
    if (!module) return Error::not_found;
    void* const entry = dlsym(module, name);
    if (!entry) return Error::unsupported;
    return entry;
}

#ifdef ALCHEMY_HAVE_VULKAN_HEADERS
std::string_view vulkan_surface_extension() noexcept {
    return linux_gui::wayland::active() ? std::string_view("VK_KHR_wayland_surface")
                                        : std::string_view(VK_KHR_XCB_SURFACE_EXTENSION_NAME);
}

std::int32_t create_vulkan_surface(void* instance, void* get_instance_proc_addr, std::uintptr_t window, std::uint64_t& surface) {
    surface = 0;
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(get_instance_proc_addr);
    if (!get) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (const auto wl = linux_gui::wayland::surface_of(window)) {
        // Matches VkWaylandSurfaceCreateInfoKHR without pulling in <wayland-client.h>.
        struct WaylandSurfaceCreateInfoKhr {
            VkStructureType sType;
            const void* pNext;
            VkFlags flags;
            wl_display* display;
            wl_surface* surface;
        };
        using PfnCreateWaylandSurfaceKhr = VkResult(VKAPI_PTR*)(
            VkInstance, const WaylandSurfaceCreateInfoKhr*, const VkAllocationCallbacks*, VkSurfaceKHR*);
        const auto create = reinterpret_cast<PfnCreateWaylandSurfaceKhr>(
            get(static_cast<VkInstance>(instance), "vkCreateWaylandSurfaceKHR"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        WaylandSurfaceCreateInfoKhr info{
            static_cast<VkStructureType>(1000006000),   // VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR
            nullptr,
            0,
            wl->display,
            wl->surface,
        };
        VkSurfaceKHR created{};
        const auto result = create(static_cast<VkInstance>(instance), &info, nullptr, &created);
        surface = reinterpret_cast<std::uint64_t>(created);
        return result;
    }
    const auto create = reinterpret_cast<PFN_vkCreateXcbSurfaceKHR>(get(static_cast<VkInstance>(instance), "vkCreateXcbSurfaceKHR"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    auto* connection = linux_gui::connection();
    if (!connection) return VK_ERROR_INITIALIZATION_FAILED;   // no window server, so no such window
    VkXcbSurfaceCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR;
    info.connection = connection;
    info.window = static_cast<xcb_window_t>(window);
    VkSurfaceKHR created{};
    const auto result = create(static_cast<VkInstance>(instance), &info, nullptr, &created);
    surface = reinterpret_cast<std::uint64_t>(created);
    return result;
}
#else
std::string_view vulkan_surface_extension() noexcept {
    return linux_gui::wayland::active() ? std::string_view("VK_KHR_wayland_surface")
                                        : std::string_view("VK_KHR_xcb_surface");
}

std::int32_t create_vulkan_surface(void*, void*, std::uintptr_t, std::uint64_t& surface) {
    surface = 0;
    return -7;   // VK_ERROR_EXTENSION_NOT_PRESENT
}
#endif

} // namespace alchemy::host::gpu
