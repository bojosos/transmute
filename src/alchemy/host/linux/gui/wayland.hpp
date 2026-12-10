#pragma once

// Linux host backend, GUI areas: the Wayland connection and surface registry
// shared by the Wayland window server (wayland_window_server.cpp), backend
// dispatch (window_server.cpp), the run loop's waits (run_loop.cpp), and
// Vulkan surface creation (gpu.cpp). Never included outside
// src/alchemy/host/linux/gui/.

#include "alchemy/host/ui.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

struct wl_display;
struct wl_surface;

namespace alchemy::host::linux_gui::wayland {

struct SurfaceHandle {
    wl_display* display{};
    wl_surface* surface{};
};

// True while a Wayland WindowSystem is currently open and active.
[[nodiscard]] bool active() noexcept;

// Backend selection policy honoring ALCHEMY_LINUX_BACKEND ("wayland" / "x11")
// and WAYLAND_DISPLAY:
//   - force_wayland():  ALCHEMY_LINUX_BACKEND == "wayland"
//   - prefer_wayland(): ALCHEMY_LINUX_BACKEND unset/empty and WAYLAND_DISPLAY non-empty
[[nodiscard]] bool force_wayland() noexcept;
[[nodiscard]] bool prefer_wayland() noexcept;

// Creates a native Wayland WindowSystem (loads libwayland-client.so.0 and
// libwayland-cursor.so.0 at run time via dlopen).
[[nodiscard]] std::unique_ptr<ui::WindowSystem> create_window_server();

// File descriptor of the active Wayland display (-1 when inactive).
[[nodiscard]] int display_fd() noexcept;

// Run-loop integration for poll(2):
// - events_queued(): true if Wayland or synthetic events are already queued.
// - prepare_read(): prepares the Wayland display for polling. Returns true
//   when the read lock was acquired (the caller MUST call read_events() or
//   cancel_read() after poll(2)); returns false when events are already queued
//   and ready to dispatch immediately.
[[nodiscard]] bool events_queued() noexcept;
[[nodiscard]] bool prepare_read() noexcept;
void read_events() noexcept;
void cancel_read() noexcept;

// Looks up the (wl_display*, wl_surface*) backing a WindowServer::native_handle
// for VK_KHR_wayland_surface creation. Thread-safe.
[[nodiscard]] std::optional<SurfaceHandle> surface_of(std::uintptr_t native_window) noexcept;

// Queries the client pixel size of a Wayland native_handle. Returns nullopt
// when Wayland is inactive and the handle is not a registered Wayland surface,
// so the caller can fall back to X11.
[[nodiscard]] std::optional<Result<ui::PixelSize>> window_client_size(std::uintptr_t native_window);

// Monitors from the active Wayland server, or a short-lived Wayland probe when
// no Wayland window server is open yet.
[[nodiscard]] Result<std::vector<ui::Monitor>> monitors();

// The active Wayland display connection (nullptr when Wayland is inactive).
[[nodiscard]] wl_display* display() noexcept;
// True when called on the thread that opened the active Wayland window server.
[[nodiscard]] bool is_window_thread() noexcept;

// Desync child wl_subsurface (input-transparent) for direct EGL OpenGL presentation.
struct Subsurface;
[[nodiscard]] Subsurface* create_subsurface(std::uintptr_t parent_native_window,
                                            std::int32_t px_x, std::int32_t px_y,
                                            std::int32_t px_w, std::int32_t px_h) noexcept;
void resize_subsurface(Subsurface* sub,
                       std::int32_t px_x, std::int32_t px_y,
                       std::int32_t px_w, std::int32_t px_h) noexcept;
[[nodiscard]] bool subsurface_alive(const Subsurface* sub) noexcept;
[[nodiscard]] wl_surface* subsurface_wl_surface(const Subsurface* sub) noexcept;
void destroy_subsurface(Subsurface* sub) noexcept;

} // namespace alchemy::host::linux_gui::wayland
