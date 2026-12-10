// Linux host backend, area "ui": native Wayland window server implementing
// alchemy::host::ui::WindowSystem (include/alchemy/gui/window_server.hpp).
//
// - Zero compile-time or link-time Wayland dependencies: libwayland-client.so.0
//   and libwayland-cursor.so.0 are loaded at run time via dlopen(3). Core
//   wl_*_interface descriptors are resolved from libwayland-client.so.0;
//   extension protocol descriptors (xdg-shell, xdg-decoration, fractional-scale,
//   viewporter, pointer-constraints, relative-pointer) are defined directly
//   against the stable Wayland C ABI.
// - Top-level windows use xdg_wm_base + xdg_surface + xdg_toplevel with
//   optional zxdg_decoration_manager_v1 server-side decorations.
// - present_bitmap uses memfd_create + wl_shm_pool + wl_buffer (ARGB8888 /
//   XRGB8888) with double-buffered wl_buffer.release tracking.
// - HiDPI scaling uses wl_output.scale, wl_surface.preferred_buffer_scale,
//   wp_fractional_scale_v1, wl_surface.set_buffer_scale, and wp_viewporter.
// - Keyboard input uses wl_keyboard SHM keymaps with xkbcommon +
//   xkbcommon-compose (matching the macOS kVK_* table and dead-key behavior of
//   window_server.cpp).
// - Pointer input uses wl_pointer, libwayland-cursor.so.0 + SHM custom ARGB
//   cursors, zwp_pointer_constraints_v1 confinement/locking, and
//   zwp_relative_pointer_manager_v1 raw deltas.
// - Clipboard and drag-and-drop use wl_data_device_manager / wl_data_device /
//   wl_data_source / wl_data_offer (UTF-8 text, PNG images, text/uri-list).
// - native_handle() registers (wl_display*, wl_surface*) in a thread-safe
//   registry so gpu.cpp can create VK_KHR_wayland_surface swapchains.
#include "alchemy/host/linux/gui/wayland.hpp"
#include "alchemy/gui/runloop.hpp"
#include "alchemy/host/gpu.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// Forward declarations matching the Wayland C ABI.
struct wl_proxy;
struct wl_display;
struct wl_registry;
struct wl_compositor;
struct wl_subcompositor;
struct wl_subsurface;
struct wl_shm;
struct wl_shm_pool;
struct wl_buffer;
struct wl_surface;
struct wl_region;
struct wl_callback;
struct wl_output;
struct wl_seat;
struct wl_pointer;
struct wl_keyboard;
struct wl_data_device_manager;
struct wl_data_device;
struct wl_data_source;
struct wl_data_offer;

struct xdg_wm_base;
struct xdg_positioner;
struct xdg_surface;
struct xdg_toplevel;
struct xdg_popup;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_viewporter;
struct wp_viewport;
struct zwp_pointer_constraints_v1;
struct zwp_confined_pointer_v1;
struct zwp_locked_pointer_v1;
struct zwp_relative_pointer_manager_v1;
struct zwp_relative_pointer_v1;

struct wl_cursor_theme;

namespace alchemy::host::linux_gui::wayland {

struct Subsurface {
    wl_surface* child_surface{};
    wl_subsurface* subsurface{};
    wp_viewport* viewport{};
    wl_surface* parent_surface{};
    double scale{1.0};
    std::int32_t px_x{}, px_y{}, px_w{1}, px_h{1};
    bool alive{};
};

namespace {

using namespace alchemy::gui;

// ---- Minimal Wayland C ABI structs ----
using wl_fixed_t = std::int32_t;

struct wl_message {
    const char* name;
    const char* signature;
    const struct wl_interface** types;
};

struct wl_interface {
    const char* name;
    int version;
    int method_count;
    const wl_message* methods;
    int event_count;
    const wl_message* events;
};

struct wl_array {
    std::size_t size;
    std::size_t alloc;
    void* data;
};

struct wl_cursor_image {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t hotspot_x;
    std::uint32_t hotspot_y;
    std::uint32_t delay;
};

struct wl_cursor {
    unsigned int image_count;
    wl_cursor_image** images;
    char* name;
};

constexpr std::uint32_t kWlMarshalFlagDestroy = 1u << 0;

constexpr std::uint32_t kWlShmFormatArgb8888 = 0;
constexpr std::uint32_t kWlShmFormatXrgb8888 = 1;

constexpr std::uint32_t kWlOutputModeCurrent = 0x1u;
constexpr std::uint32_t kWlSeatCapabilityPointer = 1u;
constexpr std::uint32_t kWlSeatCapabilityKeyboard = 2u;

constexpr std::uint32_t kWlPointerButtonStatePressed = 1u;
constexpr std::uint32_t kWlPointerAxisVertical = 0u;
constexpr std::uint32_t kWlPointerAxisHorizontal = 1u;
constexpr std::uint32_t kWlPointerAxisSourceFinger = 1u;
constexpr std::uint32_t kWlPointerAxisSourceContinuous = 2u;

constexpr std::uint32_t kWlKeyboardKeymapFormatXkbV1 = 1u;
constexpr std::uint32_t kWlKeyboardKeyStatePressed = 1u;
constexpr std::uint32_t kWlKeyboardKeyStateRepeated = 2u;

constexpr std::uint32_t kWlDndActionNone = 0u;
constexpr std::uint32_t kWlDndActionCopy = 1u;
constexpr std::uint32_t kWlDndActionMove = 2u;
constexpr std::uint32_t kWlDndActionAsk = 4u;

constexpr std::uint32_t kXdgToplevelStateMaximized = 1u;
constexpr std::uint32_t kXdgToplevelStateFullscreen = 2u;
constexpr std::uint32_t kXdgToplevelStateResizing = 3u;
constexpr std::uint32_t kXdgToplevelStateActivated = 4u;

constexpr std::uint32_t kZxdgDecorationModeClientSide = 1u;
constexpr std::uint32_t kZxdgDecorationModeServerSide = 2u;

constexpr std::uint32_t kZwpPointerConstraintsLifetimePersistent = 2u;

// Linux evdev mouse button codes (<linux/input-event-codes.h>).
constexpr std::uint32_t kBtnLeft = 0x110u;
constexpr std::uint32_t kBtnRight = 0x111u;
constexpr std::uint32_t kBtnMiddle = 0x112u;
constexpr std::uint32_t kBtnSide = 0x113u;
constexpr std::uint32_t kBtnExtra = 0x114u;
constexpr std::uint32_t kBtnForward = 0x115u;
constexpr std::uint32_t kBtnBack = 0x116u;
constexpr std::uint32_t kBtnTask = 0x117u;

double wl_fixed_to_double(wl_fixed_t f) noexcept { return static_cast<double>(f) / 256.0; }

// ---- Dynamic libwayland-client.so.0 + extension protocol descriptors ----
struct ExtensionInterfaces {
    wl_interface xdg_wm_base{};
    wl_interface xdg_positioner{};
    wl_interface xdg_surface{};
    wl_interface xdg_toplevel{};
    wl_interface xdg_popup{};
    wl_interface zxdg_decoration_manager_v1{};
    wl_interface zxdg_toplevel_decoration_v1{};
    wl_interface wp_fractional_scale_manager_v1{};
    wl_interface wp_fractional_scale_v1{};
    wl_interface wp_viewporter{};
    wl_interface wp_viewport{};
    wl_interface zwp_pointer_constraints_v1{};
    wl_interface zwp_confined_pointer_v1{};
    wl_interface zwp_locked_pointer_v1{};
    wl_interface zwp_relative_pointer_manager_v1{};
    wl_interface zwp_relative_pointer_v1{};
};

struct WlClientApi {
    wl_display* (*display_connect)(const char* name) = nullptr;
    void (*display_disconnect)(wl_display* display) = nullptr;
    int (*display_get_fd)(wl_display* display) = nullptr;
    int (*display_dispatch)(wl_display* display) = nullptr;
    int (*display_dispatch_pending)(wl_display* display) = nullptr;
    int (*display_flush)(wl_display* display) = nullptr;
    int (*display_roundtrip)(wl_display* display) = nullptr;
    int (*display_prepare_read)(wl_display* display) = nullptr;
    void (*display_cancel_read)(wl_display* display) = nullptr;
    int (*display_read_events)(wl_display* display) = nullptr;
    int (*display_get_error)(wl_display* display) = nullptr;

    wl_proxy* (*proxy_marshal_flags)(wl_proxy* proxy, std::uint32_t opcode, const wl_interface* iface,
                                     std::uint32_t version, std::uint32_t flags, ...) = nullptr;
    int (*proxy_add_listener)(wl_proxy* proxy, void (**implementation)(void), void* data) = nullptr;
    void (*proxy_destroy)(wl_proxy* proxy) = nullptr;
    std::uint32_t (*proxy_get_version)(wl_proxy* proxy) = nullptr;
    void (*proxy_set_user_data)(wl_proxy* proxy, void* user_data) = nullptr;
    void* (*proxy_get_user_data)(wl_proxy* proxy) = nullptr;

    // Core interfaces resolved directly from libwayland-client.so.0.
    const wl_interface* wl_registry_interface = nullptr;
    const wl_interface* wl_compositor_interface = nullptr;
    const wl_interface* wl_subcompositor_interface = nullptr;
    const wl_interface* wl_subsurface_interface = nullptr;
    const wl_interface* wl_shm_interface = nullptr;
    const wl_interface* wl_shm_pool_interface = nullptr;
    const wl_interface* wl_buffer_interface = nullptr;
    const wl_interface* wl_surface_interface = nullptr;
    const wl_interface* wl_region_interface = nullptr;
    const wl_interface* wl_output_interface = nullptr;
    const wl_interface* wl_seat_interface = nullptr;
    const wl_interface* wl_pointer_interface = nullptr;
    const wl_interface* wl_keyboard_interface = nullptr;
    const wl_interface* wl_data_device_manager_interface = nullptr;
    const wl_interface* wl_data_device_interface = nullptr;
    const wl_interface* wl_data_source_interface = nullptr;
    const wl_interface* wl_data_offer_interface = nullptr;

    ExtensionInterfaces ext;
};

struct WlCursorApi {
    wl_cursor_theme* (*theme_load)(const char* name, int size, wl_shm* shm) = nullptr;
    void (*theme_destroy)(wl_cursor_theme* theme) = nullptr;
    wl_cursor* (*theme_get_cursor)(wl_cursor_theme* theme, const char* name) = nullptr;
    wl_buffer* (*image_get_buffer)(wl_cursor_image* image) = nullptr;
};

void init_extension_interfaces(WlClientApi& api) {
    auto& e = api.ext;

    static const wl_interface* kNullTypes[10] = {};

    // Cross-interface type tables (populated using resolved core interfaces).
    static const wl_interface* t_create_positioner[] = {&e.xdg_positioner};
    static const wl_interface* t_get_xdg_surface[2] = {};
    t_get_xdg_surface[0] = &e.xdg_surface;
    t_get_xdg_surface[1] = api.wl_surface_interface;

    static const wl_interface* t_get_toplevel[] = {&e.xdg_toplevel};
    static const wl_interface* t_get_popup[] = {&e.xdg_popup, &e.xdg_surface, &e.xdg_positioner};

    static const wl_interface* t_toplevel_parent[] = {&e.xdg_toplevel};
    static const wl_interface* t_toplevel_seat_u[2] = {};
    t_toplevel_seat_u[0] = api.wl_seat_interface;
    static const wl_interface* t_toplevel_seat_uu[3] = {};
    t_toplevel_seat_uu[0] = api.wl_seat_interface;
    static const wl_interface* t_toplevel_menu[4] = {};
    t_toplevel_menu[0] = api.wl_seat_interface;
    static const wl_interface* t_toplevel_fullscreen[1] = {};
    t_toplevel_fullscreen[0] = api.wl_output_interface;

    static const wl_interface* t_popup_grab[2] = {};
    t_popup_grab[0] = api.wl_seat_interface;
    static const wl_interface* t_popup_reposition[] = {&e.xdg_positioner, nullptr};

    static const wl_interface* t_get_decoration[] = {&e.zxdg_toplevel_decoration_v1, &e.xdg_toplevel};
    static const wl_interface* t_get_fractional_scale[2] = {};
    t_get_fractional_scale[0] = &e.wp_fractional_scale_v1;
    t_get_fractional_scale[1] = api.wl_surface_interface;

    static const wl_interface* t_get_viewport[2] = {};
    t_get_viewport[0] = &e.wp_viewport;
    t_get_viewport[1] = api.wl_surface_interface;

    static const wl_interface* t_lock_pointer[5] = {};
    t_lock_pointer[0] = &e.zwp_locked_pointer_v1;
    t_lock_pointer[1] = api.wl_surface_interface;
    t_lock_pointer[2] = api.wl_pointer_interface;
    t_lock_pointer[3] = api.wl_region_interface;

    static const wl_interface* t_confine_pointer[5] = {};
    t_confine_pointer[0] = &e.zwp_confined_pointer_v1;
    t_confine_pointer[1] = api.wl_surface_interface;
    t_confine_pointer[2] = api.wl_pointer_interface;
    t_confine_pointer[3] = api.wl_region_interface;

    static const wl_interface* t_region_opt[1] = {};
    t_region_opt[0] = api.wl_region_interface;

    static const wl_interface* t_get_relative_pointer[2] = {};
    t_get_relative_pointer[0] = &e.zwp_relative_pointer_v1;
    t_get_relative_pointer[1] = api.wl_pointer_interface;

    // xdg_wm_base
    static const wl_message xdg_wm_base_reqs[] = {
        {"destroy", "", kNullTypes},
        {"create_positioner", "n", t_create_positioner},
        {"get_xdg_surface", "no", t_get_xdg_surface},
        {"pong", "u", kNullTypes},
    };
    static const wl_message xdg_wm_base_evts[] = {
        {"ping", "u", kNullTypes},
    };
    e.xdg_wm_base = {"xdg_wm_base", 7, 4, xdg_wm_base_reqs, 1, xdg_wm_base_evts};

    // xdg_positioner
    static const wl_message xdg_positioner_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_size", "ii", kNullTypes},
        {"set_anchor_rect", "iiii", kNullTypes},
        {"set_anchor", "u", kNullTypes},
        {"set_gravity", "u", kNullTypes},
        {"set_constraint_adjustment", "u", kNullTypes},
        {"set_offset", "ii", kNullTypes},
        {"set_reactive", "3", kNullTypes},
        {"set_parent_size", "3ii", kNullTypes},
        {"set_parent_configure", "3u", kNullTypes},
    };
    e.xdg_positioner = {"xdg_positioner", 7, 10, xdg_positioner_reqs, 0, nullptr};

    // xdg_surface
    static const wl_message xdg_surface_reqs[] = {
        {"destroy", "", kNullTypes},
        {"get_toplevel", "n", t_get_toplevel},
        {"get_popup", "n?oo", t_get_popup},
        {"set_window_geometry", "iiii", kNullTypes},
        {"ack_configure", "u", kNullTypes},
    };
    static const wl_message xdg_surface_evts[] = {
        {"configure", "u", kNullTypes},
    };
    e.xdg_surface = {"xdg_surface", 7, 5, xdg_surface_reqs, 1, xdg_surface_evts};

    // xdg_toplevel
    static const wl_message xdg_toplevel_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_parent", "?o", t_toplevel_parent},
        {"set_title", "s", kNullTypes},
        {"set_app_id", "s", kNullTypes},
        {"show_window_menu", "ouii", t_toplevel_menu},
        {"move", "ou", t_toplevel_seat_u},
        {"resize", "ouu", t_toplevel_seat_uu},
        {"set_max_size", "ii", kNullTypes},
        {"set_min_size", "ii", kNullTypes},
        {"set_maximized", "", kNullTypes},
        {"unset_maximized", "", kNullTypes},
        {"set_fullscreen", "?o", t_toplevel_fullscreen},
        {"unset_fullscreen", "", kNullTypes},
        {"set_minimized", "", kNullTypes},
    };
    static const wl_message xdg_toplevel_evts[] = {
        {"configure", "iia", kNullTypes},
        {"close", "", kNullTypes},
        {"configure_bounds", "4ii", kNullTypes},
        {"wm_capabilities", "5a", kNullTypes},
    };
    e.xdg_toplevel = {"xdg_toplevel", 7, 14, xdg_toplevel_reqs, 4, xdg_toplevel_evts};

    // xdg_popup
    static const wl_message xdg_popup_reqs[] = {
        {"destroy", "", kNullTypes},
        {"grab", "ou", t_popup_grab},
        {"reposition", "3ou", t_popup_reposition},
    };
    static const wl_message xdg_popup_evts[] = {
        {"configure", "iiii", kNullTypes},
        {"popup_done", "", kNullTypes},
        {"repositioned", "3u", kNullTypes},
    };
    e.xdg_popup = {"xdg_popup", 7, 3, xdg_popup_reqs, 3, xdg_popup_evts};

    // zxdg_decoration_manager_v1 & zxdg_toplevel_decoration_v1
    static const wl_message zxdg_deco_mgr_reqs[] = {
        {"destroy", "", kNullTypes},
        {"get_toplevel_decoration", "no", t_get_decoration},
    };
    e.zxdg_decoration_manager_v1 = {"zxdg_decoration_manager_v1", 1, 2, zxdg_deco_mgr_reqs, 0, nullptr};

    static const wl_message zxdg_deco_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_mode", "u", kNullTypes},
        {"unset_mode", "", kNullTypes},
    };
    static const wl_message zxdg_deco_evts[] = {
        {"configure", "u", kNullTypes},
    };
    e.zxdg_toplevel_decoration_v1 = {"zxdg_toplevel_decoration_v1", 1, 3, zxdg_deco_reqs, 1, zxdg_deco_evts};

    // wp_fractional_scale_manager_v1 & wp_fractional_scale_v1
    static const wl_message wp_frac_mgr_reqs[] = {
        {"destroy", "", kNullTypes},
        {"get_fractional_scale", "no", t_get_fractional_scale},
    };
    e.wp_fractional_scale_manager_v1 = {"wp_fractional_scale_manager_v1", 1, 2, wp_frac_mgr_reqs, 0, nullptr};

    static const wl_message wp_frac_reqs[] = {
        {"destroy", "", kNullTypes},
    };
    static const wl_message wp_frac_evts[] = {
        {"preferred_scale", "u", kNullTypes},
    };
    e.wp_fractional_scale_v1 = {"wp_fractional_scale_v1", 1, 1, wp_frac_reqs, 1, wp_frac_evts};

    // wp_viewporter & wp_viewport
    static const wl_message wp_viewporter_reqs[] = {
        {"destroy", "", kNullTypes},
        {"get_viewport", "no", t_get_viewport},
    };
    e.wp_viewporter = {"wp_viewporter", 1, 2, wp_viewporter_reqs, 0, nullptr};

    static const wl_message wp_viewport_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_source", "ffff", kNullTypes},
        {"set_destination", "ii", kNullTypes},
    };
    e.wp_viewport = {"wp_viewport", 1, 3, wp_viewport_reqs, 0, nullptr};

    // zwp_pointer_constraints_v1 / zwp_locked_pointer_v1 / zwp_confined_pointer_v1
    static const wl_message zwp_pc_reqs[] = {
        {"destroy", "", kNullTypes},
        {"lock_pointer", "noo?ou", t_lock_pointer},
        {"confine_pointer", "noo?ou", t_confine_pointer},
    };
    e.zwp_pointer_constraints_v1 = {"zwp_pointer_constraints_v1", 1, 3, zwp_pc_reqs, 0, nullptr};

    static const wl_message zwp_locked_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_cursor_position_hint", "ff", kNullTypes},
        {"set_region", "?o", t_region_opt},
    };
    static const wl_message zwp_locked_evts[] = {
        {"locked", "", kNullTypes},
        {"unlocked", "", kNullTypes},
    };
    e.zwp_locked_pointer_v1 = {"zwp_locked_pointer_v1", 1, 3, zwp_locked_reqs, 2, zwp_locked_evts};

    static const wl_message zwp_confined_reqs[] = {
        {"destroy", "", kNullTypes},
        {"set_region", "?o", t_region_opt},
    };
    static const wl_message zwp_confined_evts[] = {
        {"confined", "", kNullTypes},
        {"unconfined", "", kNullTypes},
    };
    e.zwp_confined_pointer_v1 = {"zwp_confined_pointer_v1", 1, 2, zwp_confined_reqs, 2, zwp_confined_evts};

    // zwp_relative_pointer_manager_v1 & zwp_relative_pointer_v1
    static const wl_message zwp_rel_mgr_reqs[] = {
        {"destroy", "", kNullTypes},
        {"get_relative_pointer", "no", t_get_relative_pointer},
    };
    e.zwp_relative_pointer_manager_v1 = {"zwp_relative_pointer_manager_v1", 1, 2, zwp_rel_mgr_reqs, 0, nullptr};

    static const wl_message zwp_rel_reqs[] = {
        {"destroy", "", kNullTypes},
    };
    static const wl_message zwp_rel_evts[] = {
        {"relative_motion", "uuffff", kNullTypes},
    };
    e.zwp_relative_pointer_v1 = {"zwp_relative_pointer_v1", 1, 1, zwp_rel_reqs, 1, zwp_rel_evts};
}

const WlClientApi* wl_client_api() noexcept {
    static const WlClientApi* const api = []() -> const WlClientApi* {
        void* lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        auto* loaded = new WlClientApi;
        const auto bind = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            return slot != nullptr;
        };
        if (!bind(loaded->display_connect, "wl_display_connect") ||
            !bind(loaded->display_disconnect, "wl_display_disconnect") ||
            !bind(loaded->display_get_fd, "wl_display_get_fd") ||
            !bind(loaded->display_dispatch, "wl_display_dispatch") ||
            !bind(loaded->display_dispatch_pending, "wl_display_dispatch_pending") ||
            !bind(loaded->display_flush, "wl_display_flush") ||
            !bind(loaded->display_roundtrip, "wl_display_roundtrip") ||
            !bind(loaded->display_prepare_read, "wl_display_prepare_read") ||
            !bind(loaded->display_cancel_read, "wl_display_cancel_read") ||
            !bind(loaded->display_read_events, "wl_display_read_events") ||
            !bind(loaded->display_get_error, "wl_display_get_error") ||
            !bind(loaded->proxy_marshal_flags, "wl_proxy_marshal_flags") ||
            !bind(loaded->proxy_add_listener, "wl_proxy_add_listener") ||
            !bind(loaded->proxy_destroy, "wl_proxy_destroy") ||
            !bind(loaded->proxy_get_version, "wl_proxy_get_version") ||
            !bind(loaded->proxy_set_user_data, "wl_proxy_set_user_data") ||
            !bind(loaded->proxy_get_user_data, "wl_proxy_get_user_data") ||
            !bind(loaded->wl_registry_interface, "wl_registry_interface") ||
            !bind(loaded->wl_compositor_interface, "wl_compositor_interface") ||
            !bind(loaded->wl_shm_interface, "wl_shm_interface") ||
            !bind(loaded->wl_shm_pool_interface, "wl_shm_pool_interface") ||
            !bind(loaded->wl_buffer_interface, "wl_buffer_interface") ||
            !bind(loaded->wl_surface_interface, "wl_surface_interface") ||
            !bind(loaded->wl_region_interface, "wl_region_interface") ||
            !bind(loaded->wl_output_interface, "wl_output_interface") ||
            !bind(loaded->wl_seat_interface, "wl_seat_interface") ||
            !bind(loaded->wl_pointer_interface, "wl_pointer_interface") ||
            !bind(loaded->wl_keyboard_interface, "wl_keyboard_interface") ||
            !bind(loaded->wl_data_device_manager_interface, "wl_data_device_manager_interface") ||
            !bind(loaded->wl_data_device_interface, "wl_data_device_interface") ||
            !bind(loaded->wl_data_source_interface, "wl_data_source_interface") ||
            !bind(loaded->wl_data_offer_interface, "wl_data_offer_interface")) {
            delete loaded;
            return nullptr;
        }
        init_extension_interfaces(*loaded);
        loaded->wl_subcompositor_interface = reinterpret_cast<const wl_interface*>(dlsym(lib, "wl_subcompositor_interface"));
        loaded->wl_subsurface_interface = reinterpret_cast<const wl_interface*>(dlsym(lib, "wl_subsurface_interface"));
        return loaded;
    }();
    return api;
}

const WlCursorApi* wl_cursor_api() noexcept {
    static const WlCursorApi* const api = []() -> const WlCursorApi* {
        void* lib = dlopen("libwayland-cursor.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        auto* loaded = new WlCursorApi;
        const auto bind = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            return slot != nullptr;
        };
        if (!bind(loaded->theme_load, "wl_cursor_theme_load") ||
            !bind(loaded->theme_destroy, "wl_cursor_theme_destroy") ||
            !bind(loaded->theme_get_cursor, "wl_cursor_theme_get_cursor") ||
            !bind(loaded->image_get_buffer, "wl_cursor_image_get_buffer")) {
            delete loaded;
            return nullptr;
        }
        return loaded;
    }();
    return api;
}

// ---- Listener structs matching Wayland event tables ----
struct wl_registry_listener {
    void (*global)(void*, wl_registry*, std::uint32_t, const char*, std::uint32_t);
    void (*global_remove)(void*, wl_registry*, std::uint32_t);
};

struct wl_shm_listener {
    void (*format)(void*, wl_shm*, std::uint32_t);
};

struct wl_buffer_listener {
    void (*release)(void*, wl_buffer*);
};

struct wl_surface_listener {
    void (*enter)(void*, wl_surface*, wl_output*);
    void (*leave)(void*, wl_surface*, wl_output*);
    void (*preferred_buffer_scale)(void*, wl_surface*, std::int32_t);
    void (*preferred_buffer_transform)(void*, wl_surface*, std::uint32_t);
};

struct wl_output_listener {
    void (*geometry)(void*, wl_output*, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                     const char*, const char*, std::int32_t);
    void (*mode)(void*, wl_output*, std::uint32_t, std::int32_t, std::int32_t, std::int32_t);
    void (*done)(void*, wl_output*);
    void (*scale)(void*, wl_output*, std::int32_t);
    void (*name)(void*, wl_output*, const char*);
    void (*description)(void*, wl_output*, const char*);
};

struct wl_seat_listener {
    void (*capabilities)(void*, wl_seat*, std::uint32_t);
    void (*name)(void*, wl_seat*, const char*);
};

struct wl_pointer_listener {
    void (*enter)(void*, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t);
    void (*leave)(void*, wl_pointer*, std::uint32_t, wl_surface*);
    void (*motion)(void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t);
    void (*button)(void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
    void (*axis)(void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t);
    void (*frame)(void*, wl_pointer*);
    void (*axis_source)(void*, wl_pointer*, std::uint32_t);
    void (*axis_stop)(void*, wl_pointer*, std::uint32_t, std::uint32_t);
    void (*axis_discrete)(void*, wl_pointer*, std::uint32_t, std::int32_t);
    void (*axis_value120)(void*, wl_pointer*, std::uint32_t, std::int32_t);
    void (*axis_relative_direction)(void*, wl_pointer*, std::uint32_t, std::uint32_t);
};

struct wl_keyboard_listener {
    void (*keymap)(void*, wl_keyboard*, std::uint32_t, std::int32_t, std::uint32_t);
    void (*enter)(void*, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*);
    void (*leave)(void*, wl_keyboard*, std::uint32_t, wl_surface*);
    void (*key)(void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
    void (*modifiers)(void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
    void (*repeat_info)(void*, wl_keyboard*, std::int32_t, std::int32_t);
};

struct wl_data_device_listener {
    void (*data_offer)(void*, wl_data_device*, wl_data_offer*);
    void (*enter)(void*, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*);
    void (*leave)(void*, wl_data_device*);
    void (*motion)(void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t);
    void (*drop)(void*, wl_data_device*);
    void (*selection)(void*, wl_data_device*, wl_data_offer*);
};

struct wl_data_offer_listener {
    void (*offer)(void*, wl_data_offer*, const char*);
    void (*source_actions)(void*, wl_data_offer*, std::uint32_t);
    void (*action)(void*, wl_data_offer*, std::uint32_t);
};

struct wl_data_source_listener {
    void (*target)(void*, wl_data_source*, const char*);
    void (*send)(void*, wl_data_source*, const char*, std::int32_t);
    void (*cancelled)(void*, wl_data_source*);
    void (*dnd_drop_performed)(void*, wl_data_source*);
    void (*dnd_finished)(void*, wl_data_source*);
    void (*action)(void*, wl_data_source*, std::uint32_t);
};

struct xdg_wm_base_listener {
    void (*ping)(void*, xdg_wm_base*, std::uint32_t);
};

struct xdg_surface_listener {
    void (*configure)(void*, xdg_surface*, std::uint32_t);
};

struct xdg_toplevel_listener {
    void (*configure)(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*);
    void (*close)(void*, xdg_toplevel*);
    void (*configure_bounds)(void*, xdg_toplevel*, std::int32_t, std::int32_t);
    void (*wm_capabilities)(void*, xdg_toplevel*, wl_array*);
};

struct zxdg_toplevel_decoration_v1_listener {
    void (*configure)(void*, zxdg_toplevel_decoration_v1*, std::uint32_t);
};

struct wp_fractional_scale_v1_listener {
    void (*preferred_scale)(void*, wp_fractional_scale_v1*, std::uint32_t);
};

struct zwp_confined_pointer_v1_listener {
    void (*confined)(void*, zwp_confined_pointer_v1*);
    void (*unconfined)(void*, zwp_confined_pointer_v1*);
};

struct zwp_locked_pointer_v1_listener {
    void (*locked)(void*, zwp_locked_pointer_v1*);
    void (*unlocked)(void*, zwp_locked_pointer_v1*);
};

struct zwp_relative_pointer_v1_listener {
    void (*relative_motion)(void*, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, wl_fixed_t, wl_fixed_t,
                            wl_fixed_t, wl_fixed_t);
};

template <class T, class Listener>
void add_listener(const WlClientApi& api, T* proxy, const Listener& listener, void* data) {
    api.proxy_add_listener(reinterpret_cast<wl_proxy*>(proxy),
                           reinterpret_cast<void (**)(void)>(const_cast<Listener*>(&listener)), data);
}

// ---- Keyboard / URI helpers (matching window_server.cpp) ----
constexpr std::uint16_t kNoKey = 0xffff;

std::uint16_t mac_key_code(std::uint32_t evdev) noexcept {
    static constexpr std::uint16_t table[] = {
        kNoKey, 0x35, 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1a, 0x1c,   // 0 none, esc, 1..8
        0x19, 0x1d, 0x1b, 0x18, 0x33, 0x30, 0x0c, 0x0d, 0x0e, 0x0f,     // 9 0 - = bksp tab q w e r
        0x11, 0x10, 0x20, 0x22, 0x1f, 0x23, 0x21, 0x1e, 0x24, 0x3b,     // t y u i o p [ ] enter lctrl
        0x00, 0x01, 0x02, 0x03, 0x05, 0x04, 0x26, 0x28, 0x25, 0x29,     // a s d f g h j k l ;
        0x27, 0x32, 0x38, 0x2a, 0x06, 0x07, 0x08, 0x09, 0x0b, 0x2d,     // ' ` lshift \ z x c v b n
        0x2e, 0x2b, 0x2f, 0x2c, 0x3c, 0x43, 0x3a, 0x31, 0x39, 0x7a,     // m , . / rshift kp* lalt space caps f1
        0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6d, 0x47,     // f2..f10 numlock(clear)
        0x6b, 0x59, 0x5b, 0x5c, 0x4e, 0x56, 0x57, 0x58, 0x45, 0x53,     // scroll(f14) kp7..kp9 kp- kp4..kp6 kp+ kp1
        0x54, 0x55, 0x52, 0x41, kNoKey, kNoKey, 0x0a, 0x67, 0x6f,       // kp2 kp3 kp0 kp. - - 102nd f11 f12
    };
    if (evdev < sizeof(table) / sizeof(table[0])) return table[evdev];
    switch (evdev) {
    case 96: return 0x4c;    // KEY_KPENTER
    case 97: return 0x3e;    // KEY_RIGHTCTRL
    case 98: return 0x4b;    // KEY_KPSLASH
    case 99: return 0x69;    // KEY_SYSRQ
    case 100: return 0x3d;   // KEY_RIGHTALT
    case 102: return 0x73;   // KEY_HOME
    case 103: return 0x7e;   // KEY_UP
    case 104: return 0x74;   // KEY_PAGEUP
    case 105: return 0x7b;   // KEY_LEFT
    case 106: return 0x7c;   // KEY_RIGHT
    case 107: return 0x77;   // KEY_END
    case 108: return 0x7d;   // KEY_DOWN
    case 109: return 0x79;   // KEY_PAGEDOWN
    case 110: return 0x72;   // KEY_INSERT
    case 111: return 0x75;   // KEY_DELETE
    case 113: return 0x4a;   // KEY_MUTE
    case 114: return 0x49;   // KEY_VOLUMEDOWN
    case 115: return 0x48;   // KEY_VOLUMEUP
    case 117: return 0x51;   // KEY_KPEQUAL
    case 119: return 0x71;   // KEY_PAUSE
    case 121: return 0x5f;   // KEY_KPCOMMA
    case 125: return 0x37;   // KEY_LEFTMETA -> Command
    case 126: return 0x36;   // KEY_RIGHTMETA
    case 127: return 0x6e;   // KEY_COMPOSE
    default: return kNoKey;
    }
}

std::uint32_t evdev_for_mac_key(std::uint16_t key) noexcept {
    for (std::uint32_t code = 1; code < 128; ++code)
        if (mac_key_code(code) == key) return code;
    return 0;
}

std::optional<char32_t> special_character(std::uint16_t key) noexcept {
    switch (key) {
    case 0x7e: return 0xf700;
    case 0x7d: return 0xf701;
    case 0x7b: return 0xf702;
    case 0x7c: return 0xf703;
    case 0x7a: return 0xf704;
    case 0x78: return 0xf705;
    case 0x63: return 0xf706;
    case 0x76: return 0xf707;
    case 0x60: return 0xf708;
    case 0x61: return 0xf709;
    case 0x62: return 0xf70a;
    case 0x64: return 0xf70b;
    case 0x65: return 0xf70c;
    case 0x6d: return 0xf70d;
    case 0x67: return 0xf70e;
    case 0x6f: return 0xf70f;
    case 0x75: return 0xf728;
    case 0x73: return 0xf729;
    case 0x77: return 0xf72b;
    case 0x74: return 0xf72c;
    case 0x79: return 0xf72d;
    case 0x72: return 0xf746;
    case 0x24: case 0x4c: return U'\r';
    case 0x30: return U'\t';
    case 0x33: return 0x7f;
    case 0x35: return 0x1b;
    default: return std::nullopt;
    }
}

void append_utf8(std::string& out, char32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) {
        out += static_cast<char>(0xc0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xe0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
        out += static_cast<char>(0x80 | (c & 0x3f));
    } else {
        out += static_cast<char>(0xf0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3f));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
        out += static_cast<char>(0x80 | (c & 0x3f));
    }
}

bool is_modifier_key(std::uint16_t key) noexcept { return key >= 0x36 && key <= 0x3f; }

bool is_dead_keysym(xkb_keysym_t sym) noexcept {
    return (sym >= 0xfe50u && sym <= 0xfe6fu) || (sym >= 0xfe80u && sym <= 0xfe9fu);
}

std::string dead_key_preview(xkb_keysym_t sym) {
    switch (sym) {
    case 0xfe50u: return "`";
    case 0xfe51u: return "\xc2\xb4";
    case 0xfe52u: return "^";
    case 0xfe53u: return "~";
    case 0xfe54u: return "\xc2\xaf";
    case 0xfe55u: return "\xcb\x98";
    case 0xfe56u: return "\xcb\x99";
    case 0xfe57u: return "\xc2\xa8";
    case 0xfe58u: return "\xcb\x9a";
    case 0xfe59u: return "\xcb\x9d";
    case 0xfe5au: return "\xcb\x87";
    case 0xfe5bu: return "\xc2\xb8";
    case 0xfe5cu: return "\xcb\x9b";
    case 0xfe5du: return "\xcd\xba";
    case 0xff20u: return "\xc2\xb7";
    default: return {};
    }
}

std::uint64_t utf16_units(std::string_view utf8) noexcept {
    std::uint64_t units = 0;
    for (std::size_t i = 0; i < utf8.size();) {
        const auto lead = static_cast<unsigned char>(utf8[i]);
        if (lead < 0x80) { ++units; i += 1; }
        else if (lead < 0xe0) { ++units; i += 2; }
        else if (lead < 0xf0) { ++units; i += 3; }
        else { units += 2; i += 4; }
    }
    return units;
}

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string percent_decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hex_digit(input[i + 1]);
            const int lo = hex_digit(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

std::vector<std::string> parse_uri_list(std::string_view raw) {
    std::vector<std::string> paths;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t end = raw.find('\n', pos);
        std::string_view line = raw.substr(pos, end == std::string_view::npos ? raw.size() - pos : end - pos);
        pos = end == std::string_view::npos ? raw.size() : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.empty() || line.front() == '#') continue;
        constexpr std::string_view scheme = "file://";
        if (line.size() <= scheme.size() || !iequals_ascii(line.substr(0, scheme.size()), scheme)) continue;
        const std::string_view rest = line.substr(scheme.size());
        const std::size_t slash = rest.find('/');
        if (slash == std::string_view::npos) continue;
        const std::string_view authority = rest.substr(0, slash);
        if (!authority.empty() && !iequals_ascii(authority, "localhost")) continue;
        std::string decoded = percent_decode(rest.substr(slash));
        if (!decoded.empty()) paths.push_back(std::move(decoded));
    }
    return paths;
}

int create_shm_fd(std::size_t size) noexcept {
    int fd = ::memfd_create("alchemy-wl-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// ---- Thread-safe native handle registry for gpu.cpp and window_client_size ----
struct RegisteredSurface {
    wl_display* display{};
    wl_surface* surface{};
    std::uint32_t pixel_width{1};
    std::uint32_t pixel_height{1};
};

class WaylandWindowServer;

std::mutex g_registry_mutex;
WaylandWindowServer* g_active_server = nullptr;
std::thread::id g_window_thread{};
std::map<std::uintptr_t, RegisteredSurface> g_surfaces;

// ---- Output / SHM / Data offer / Cursor / Window records ----
struct OutputRecord {
    WaylandWindowServer* server{};
    std::uint32_t global_name{};
    wl_output* proxy{};
    ScreenId id{};
    std::int32_t x{}, y{};
    std::int32_t phys_w{}, phys_h{};
    std::int32_t pixel_w{}, pixel_h{};
    std::int32_t refresh_mhz{};
    std::int32_t scale{1};
    std::int32_t transform{};
    std::string make, model, name, description;
    bool have_mode{};
    bool done{};
};

struct ShmSlot {
    int fd{-1};
    void* data{};
    std::size_t size{};
    std::uint32_t width{}, height{}, stride{};
    std::uint32_t format{};
    wl_shm_pool* pool{};
    wl_buffer* buffer{};
    bool busy{};
};

struct CustomCursor {
    std::unique_ptr<ShmSlot> slot;
    std::int32_t hotspot_x{}, hotspot_y{};
    std::uint32_t width{}, height{};
};

struct DataOfferRecord {
    WaylandWindowServer* server{};
    wl_data_offer* proxy{};
    std::vector<std::string> mime_types;
    std::uint32_t source_actions{kWlDndActionCopy};
    std::uint32_t selected_action{kWlDndActionCopy};
};

struct PendingBitmap {
    std::uint32_t width{}, height{};
    std::vector<std::uint8_t> bgra;
    std::optional<Rect> rect;
};

struct WindowRecord {
    WaylandWindowServer* server{};
    WindowId id{};
    wl_surface* surface{};
    xdg_surface* xdg_surf{};
    xdg_toplevel* xdg_tl{};
    zxdg_toplevel_decoration_v1* decoration{};
    wp_fractional_scale_v1* fractional_scale_obj{};
    wp_viewport* viewport{};

    std::shared_ptr<WindowEventSink> sink;
    std::uint64_t owner{};
    std::uint64_t style{};
    WindowLevel level{};
    std::string title;
    Rect content;   // AppKit points
    int pixel_width{1}, pixel_height{1};
    double scale{1.0};
    double fractional_scale{0.0};
    std::int32_t preferred_buffer_scale{0};
    std::set<wl_output*> entered_outputs;

    bool visible{};
    bool opaque{true};
    bool configured{};
    bool maximized{};
    bool fullscreen{};
    bool resizing{};
    bool accepts_mouse_moved{};
    bool accepts_file_drops{};
    bool text_input_enabled{true};
    bool marked_text{};
    std::string compose_marked;
    bool mouse_inside{};
    WindowId parent{};
    Size minimum{}, maximum{};

    // Staged xdg_toplevel.configure state, committed on xdg_surface.configure.
    std::int32_t pending_w{}, pending_h{};
    bool pending_maximized{};
    bool pending_fullscreen{};
    bool pending_resizing{};
    bool pending_activated{};
    bool have_pending_toplevel_configure{};

    std::vector<std::unique_ptr<ShmSlot>> shm_slots;
    ShmSlot* last_slot{};
    std::optional<PendingBitmap> pending_bitmap;
    std::vector<Subsurface*> subsurfaces;
};

class WaylandWindowServer final : public ui::WindowSystem {
public:
    explicit WaylandWindowServer(bool register_active = true) : register_active_(register_active) {}

    ~WaylandWindowServer() override {
        shutdown();
        close_connection();
    }

    bool interactive() const noexcept override { return const_cast<WaylandWindowServer*>(this)->open(); }

    void shutdown() noexcept override {
        if (!display_ || !api_) return;
        destroy_pointer_constraints();
        destroy_relative_pointer();
        relative_mode_ = false;
        confine_window_ = 0;
        confine_rect_.reset();

        clear_dnd_offer();
        clear_selection_offer();
        destroy_clipboard_source();
        pending_offers_.clear();

        // Destroy all windows cleanly before tearing down globals.
        std::vector<WindowId> ids;
        ids.reserve(windows_.size());
        for (const auto& [id, _] : windows_) ids.push_back(id);
        for (const WindowId id : ids) destroy_window_internal(id, false);
        windows_.clear();
        by_surface_.clear();
        invalidations_.clear();
        key_window_ = 0;
        keyboard_focus_surface_ = nullptr;
        pointer_focus_surface_ = nullptr;
        compose_window_ = 0;

        api_->display_flush(display_);
    }

    // ---- Run loop & EGL subsurface hooks ----
    wl_display* raw_display() const noexcept { return display_; }

    Subsurface* create_subsurface_impl(std::uintptr_t parent_native_window,
                                       std::int32_t px_x, std::int32_t px_y,
                                       std::int32_t px_w, std::int32_t px_h) noexcept {
        if (!display_ || !api_ || !compositor_ || !subcompositor_) return nullptr;
        auto* parent_surf = reinterpret_cast<wl_surface*>(parent_native_window);
        const auto it = by_surface_.find(parent_surf);
        if (it == by_surface_.end() || !it->second) return nullptr;
        auto& parent = *it->second;

        auto* child = reinterpret_cast<wl_surface*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(compositor_), 0 /* create_surface */,
            api_->wl_surface_interface, compositor_version_, 0, nullptr));
        if (!child) return nullptr;

        // Empty input region so pointer/hover/DnD hit-test through to the parent window.
        if (auto* empty_region = reinterpret_cast<wl_region*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(compositor_), 1 /* create_region */,
                api_->wl_region_interface, compositor_version_, 0, nullptr))) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(child), 5 /* set_input_region */,
                                      nullptr, compositor_version_, 0, empty_region);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(empty_region), 0 /* destroy */,
                                      nullptr, 1, kWlMarshalFlagDestroy);
        }

        auto* wl_sub = reinterpret_cast<wl_subsurface*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(subcompositor_), 1 /* get_subsurface */,
            api_->wl_subsurface_interface, 1, 0, nullptr, child, parent.surface));
        if (!wl_sub) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(child), 0 /* destroy */,
                                      nullptr, compositor_version_, kWlMarshalFlagDestroy);
            return nullptr;
        }
        // Desync so eglSwapBuffers on the child commits independently without waiting on parent commits.
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(wl_sub), 5 /* set_desync */, nullptr, 1, 0);

        wp_viewport* vp = nullptr;
        if (viewporter_) {
            vp = reinterpret_cast<wp_viewport*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(viewporter_), 1 /* get_viewport */,
                &api_->ext.wp_viewport, 1, 0, nullptr, child));
        }

        auto* out = new (std::nothrow) Subsurface{};
        if (!out) {
            if (vp) api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(vp), 0, nullptr, 1, kWlMarshalFlagDestroy);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(wl_sub), 0, nullptr, 1, kWlMarshalFlagDestroy);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(child), 0, nullptr, compositor_version_, kWlMarshalFlagDestroy);
            return nullptr;
        }
        out->child_surface = child;
        out->subsurface = wl_sub;
        out->viewport = vp;
        out->parent_surface = parent.surface;
        out->alive = true;
        parent.subsurfaces.push_back(out);
        configure_subsurface_geometry(parent, *out, px_x, px_y, px_w, px_h);
        api_->display_flush(display_);
        return out;
    }

    void resize_subsurface_impl(Subsurface* sub,
                                std::int32_t px_x, std::int32_t px_y,
                                std::int32_t px_w, std::int32_t px_h) noexcept {
        if (!sub || !sub->alive || !display_ || !api_) return;
        const auto it = by_surface_.find(sub->parent_surface);
        if (it == by_surface_.end() || !it->second) return;
        const std::int32_t w = std::max<std::int32_t>(1, px_w);
        const std::int32_t h = std::max<std::int32_t>(1, px_h);
        if (sub->px_x == px_x && sub->px_y == px_y && sub->px_w == w && sub->px_h == h &&
            sub->scale == it->second->scale) {
            return;
        }
        configure_subsurface_geometry(*it->second, *sub, px_x, px_y, w, h);
        api_->display_flush(display_);
    }

    void destroy_subsurface_impl(Subsurface* sub) noexcept {
        if (!sub) return;
        if (sub->alive && display_ && api_) {
            if (const auto it = by_surface_.find(sub->parent_surface); it != by_surface_.end() && it->second) {
                auto& subs = it->second->subsurfaces;
                subs.erase(std::remove(subs.begin(), subs.end(), sub), subs.end());
            }
            teardown_subsurface_proxies(*sub);
            api_->display_flush(display_);
        }
        delete sub;
    }

    int display_fd() const noexcept {
        return (display_ && api_) ? api_->display_get_fd(display_) : -1;
    }

    bool events_queued() noexcept {
        if (!display_ || !api_) return false;
        if (!invalidations_.empty()) return true;
        if (api_->display_prepare_read(display_) != 0) return true;
        api_->display_cancel_read(display_);
        return false;
    }

    bool prepare_read() noexcept {
        if (!display_ || !api_) return false;
        if (!invalidations_.empty()) return false;
        if (api_->display_prepare_read(display_) != 0) return false;
        if (api_->display_flush(display_) < 0 && errno != EAGAIN) {
            api_->display_cancel_read(display_);
            return false;
        }
        return true;
    }

    void read_events() noexcept {
        if (display_ && api_) api_->display_read_events(display_);
    }

    void cancel_read() noexcept {
        if (display_ && api_) api_->display_cancel_read(display_);
    }

    std::vector<ui::Monitor> current_monitors() const {
        std::vector<ui::Monitor> result;
        if (ordered_outputs_.empty()) return result;
        const auto* primary = ordered_outputs_.front();
        const std::int32_t origin_x = primary->x;
        const std::int32_t origin_y = primary->y;
        for (std::size_t i = 0; i < ordered_outputs_.size(); ++i) {
            const auto* out = ordered_outputs_[i];
            ui::Monitor m;
            m.left = out->x - origin_x;
            m.top = out->y - origin_y;
            const auto [ew, eh] = effective_output_pixels(*out);
            m.width = static_cast<std::uint32_t>(std::max(0, ew));
            m.height = static_cast<std::uint32_t>(std::max(0, eh));
            m.primary = (i == 0);
            result.push_back(m);
        }
        return result;
    }

    // ---- WindowServer: windows ----
    WindowId create_window(const WindowDesc& description, std::shared_ptr<WindowEventSink> sink) override {
        require_open("create_window");
        auto rec = std::make_unique<WindowRecord>();
        rec->server = this;
        rec->id = next_window_++;
        rec->sink = std::move(sink);
        rec->owner = description.owner;
        rec->style = description.style_mask;
        rec->level = description.level;
        rec->title = description.title;
        rec->content = description.content_rect;
        rec->content.size.width = std::max(1.0, rec->content.size.width);
        rec->content.size.height = std::max(1.0, rec->content.size.height);
        rec->accepts_mouse_moved = description.accepts_mouse_moved;
        rec->opaque = description.opaque;
        rec->parent = description.parent;
        rec->scale = primary_scale();

        rec->surface = reinterpret_cast<wl_surface*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(compositor_), 0 /* create_surface */, api_->wl_surface_interface,
            compositor_version_, 0, nullptr));
        if (!rec->surface) throw std::runtime_error("Alchemy window server: create_window: wl_compositor.create_surface failed");

        static const wl_surface_listener kSurfaceListener = {
            &WaylandWindowServer::on_surface_enter,
            &WaylandWindowServer::on_surface_leave,
            &WaylandWindowServer::on_surface_preferred_buffer_scale,
            &WaylandWindowServer::on_surface_preferred_buffer_transform,
        };
        add_listener(*api_, rec->surface, kSurfaceListener, rec.get());

        if (fractional_scale_manager_) {
            rec->fractional_scale_obj = reinterpret_cast<wp_fractional_scale_v1*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(fractional_scale_manager_), 1 /* get_fractional_scale */,
                &api_->ext.wp_fractional_scale_v1, 1, 0, nullptr, rec->surface));
            if (rec->fractional_scale_obj) {
                static const wp_fractional_scale_v1_listener kFracListener = {
                    &WaylandWindowServer::on_fractional_preferred_scale,
                };
                add_listener(*api_, rec->fractional_scale_obj, kFracListener, rec.get());
            }
        }

        recompute_window_pixels(*rec);
        const WindowId id = rec->id;
        wl_surface* surface = rec->surface;
        WindowRecord* raw = rec.get();
        windows_[id] = std::move(rec);
        by_surface_[surface] = raw;
        register_surface(*raw);

        if (description.visible) map_window(*raw);
        api_->display_flush(display_);
        return id;
    }

    void destroy_window(WindowId window) override {
        static_cast<void>(find(window, "destroy_window"));
        destroy_window_internal(window, true);
    }

    void show(WindowId window, ShowCommand command) override {
        auto& record = find(window, "show");
        switch (command) {
        case ShowCommand::order_out:
            unmap_window(record);
            break;
        case ShowCommand::order_back:
        case ShowCommand::order_front:
        case ShowCommand::make_key_and_order_front:
            map_window(record);
            break;
        }
        api_->display_flush(display_);
    }

    void set_parent(WindowId window, WindowId parent) override {
        auto& record = find(window, "set_parent");
        record.parent = parent;
        apply_parent(record);
        api_->display_flush(display_);
    }

    void set_title(WindowId window, std::string_view title) override {
        auto& record = find(window, "set_title");
        record.title = std::string(title);
        if (record.xdg_tl) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 2 /* set_title */, nullptr,
                                      xdg_wm_base_version_, 0, record.title.c_str());
            api_->display_flush(display_);
        }
    }

    void set_style(WindowId window, std::uint64_t style_mask) override {
        auto& record = find(window, "set_style");
        record.style = style_mask;
        apply_decoration(record);
        api_->display_flush(display_);
    }

    void set_level(WindowId window, WindowLevel level) override {
        find(window, "set_level").level = level;
    }

    void set_content_rect(WindowId window, Rect content_rect) override {
        auto& record = find(window, "set_content_rect");
        content_rect.size.width = std::max(1.0, content_rect.size.width);
        content_rect.size.height = std::max(1.0, content_rect.size.height);
        record.content = content_rect;
        recompute_window_pixels(record);
        update_registered_surface(record);
        if (record.xdg_surf && record.configured) {
            const auto lw = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.width)));
            const auto lh = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.height)));
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_surf), 3 /* set_window_geometry */,
                                      nullptr, xdg_wm_base_version_, 0, 0, 0, lw, lh);
            api_->display_flush(display_);
        }
    }

    Rect content_rect(WindowId window) const override { return find(window, "content_rect").content; }
    Rect frame_rect(WindowId window) const override {
        const auto& record = find(window, "frame_rect");
        return frame_for_content(record.content, record.style);
    }
    Rect frame_for_content(Rect content, std::uint64_t) const override { return content; }
    Rect content_for_frame(Rect frame, std::uint64_t) const override { return frame; }

    void set_content_limits(WindowId window, Size minimum, Size maximum) override {
        auto& record = find(window, "set_content_limits");
        record.minimum = minimum;
        record.maximum = maximum;
        apply_limits(record);
        api_->display_flush(display_);
    }

    void miniaturize(WindowId window, bool miniaturized) override {
        auto& record = find(window, "miniaturize");
        if (miniaturized && record.xdg_tl) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 13 /* set_minimized */, nullptr,
                                      xdg_wm_base_version_, 0);
            api_->display_flush(display_);
        }
    }

    void zoom(WindowId window) override {
        auto& record = find(window, "zoom");
        if (!record.xdg_tl) return;
        const std::uint32_t opcode = record.maximized ? 10u /* unset_maximized */ : 9u /* set_maximized */;
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), opcode, nullptr, xdg_wm_base_version_, 0);
        api_->display_flush(display_);
    }

    std::optional<bool> is_zoomed(WindowId window) const override {
        return find(window, "is_zoomed").maximized;
    }

    void set_full_screen(WindowId window, bool full_screen) override {
        set_full_screen_on_screen(window, std::nullopt, full_screen);
    }

    void set_full_screen_on_screen(WindowId window, std::optional<ScreenId> screen, bool full_screen) override {
        auto& record = find(window, "set_full_screen");
        if (!record.xdg_tl) return;
        if (full_screen) {
            wl_output* target_output = nullptr;
            if (screen) {
                for (const auto* out : ordered_outputs_) {
                    if (out->id == *screen) { target_output = out->proxy; break; }
                }
            }
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 11 /* set_fullscreen */, nullptr,
                                      xdg_wm_base_version_, 0, target_output);
        } else {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 12 /* unset_fullscreen */, nullptr,
                                      xdg_wm_base_version_, 0);
        }
        api_->display_flush(display_);
    }

    void begin_window_drag(WindowId window) override {
        auto& record = find(window, "begin_window_drag");
        if (record.xdg_tl && seat_ && last_button_serial_ != 0) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 5 /* move */, nullptr,
                                      xdg_wm_base_version_, 0, seat_, last_button_serial_);
            api_->display_flush(display_);
        }
    }

    void set_accepts_mouse_moved(WindowId window, bool accepts) override {
        find(window, "set_accepts_mouse_moved").accepts_mouse_moved = accepts;
    }

    void set_accepts_file_drops(WindowId window, bool accepts) override {
        find(window, "set_accepts_file_drops").accepts_file_drops = accepts;
    }

    void invalidate(WindowId window, std::optional<Rect> content_rect) override {
        auto& record = find(window, "invalidate");
        Rect dirty = content_rect.value_or(Rect{{0, 0}, record.content.size});
        invalidations_.push_back({window, dirty});
    }

    WindowId key_window() const override { return key_window_; }
    bool is_visible(WindowId window) const override { return find(window, "is_visible").visible; }
    bool window_exists(WindowId window) const override { return windows_.count(window) != 0; }
    double backing_scale(WindowId window) const override { return find(window, "backing_scale").scale; }

    ScreenId window_screen(WindowId window) const override {
        const auto& record = find(window, "window_screen");
        for (wl_output* out_proxy : record.entered_outputs) {
            for (const auto* out : ordered_outputs_)
                if (out->proxy == out_proxy) return out->id;
        }
        return screens_.empty() ? 1 : screens_.front().id;
    }

    Size content_pixel_size(WindowId window) const override {
        const auto& record = find(window, "content_pixel_size");
        return {static_cast<double>(record.pixel_width), static_cast<double>(record.pixel_height)};
    }

    void* native_handle(WindowId window) const override {
        return reinterpret_cast<void*>(find(window, "native_handle").surface);
    }

    // ---- input state ----
    std::uint64_t modifier_flags() const override { return modifiers_; }
    std::uint64_t pressed_mouse_buttons() const override { return buttons_; }
    Point mouse_location() const override { return last_screen_mouse_; }
    double double_click_interval() const override { return 0.5; }
    double key_repeat_delay() const override { return key_repeat_delay_; }
    double key_repeat_interval() const override { return key_repeat_interval_; }

    // ---- cursors ----
    CursorId system_cursor(SystemCursor cursor) override { return static_cast<CursorId>(cursor) + 1; }

    CursorId create_cursor(const Image& image, Point hot_spot) override {
        require_open("create_cursor");
        if (!image.width || !image.height || image.rgba.size() < static_cast<std::size_t>(image.width) * image.height * 4)
            throw std::runtime_error("Alchemy window server: create_cursor: an empty or short image");
        if (!shm_) return system_cursor(SystemCursor::arrow);
        auto slot = allocate_shm_slot(image.width, image.height, kWlShmFormatArgb8888);
        if (!slot) return system_cursor(SystemCursor::arrow);
        auto* dst = static_cast<std::uint8_t*>(slot->data);
        for (std::uint32_t y = 0; y < image.height; ++y) {
            for (std::uint32_t x = 0; x < image.width; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * image.width + x) * 4;
                const unsigned alpha = image.rgba[idx + 3];
                dst[idx + 0] = static_cast<std::uint8_t>((image.rgba[idx + 2] * alpha + 127) / 255);
                dst[idx + 1] = static_cast<std::uint8_t>((image.rgba[idx + 1] * alpha + 127) / 255);
                dst[idx + 2] = static_cast<std::uint8_t>((image.rgba[idx + 0] * alpha + 127) / 255);
                dst[idx + 3] = static_cast<std::uint8_t>(alpha);
            }
        }
        const CursorId id = next_cursor_++;
        CustomCursor cc;
        cc.slot = std::move(slot);
        cc.width = image.width;
        cc.height = image.height;
        cc.hotspot_x = static_cast<std::int32_t>(std::clamp(std::lround(hot_spot.x), 0L, static_cast<long>(image.width - 1)));
        cc.hotspot_y = static_cast<std::int32_t>(std::clamp(std::lround(hot_spot.y), 0L, static_cast<long>(image.height - 1)));
        custom_cursors_[id] = std::move(cc);
        return id;
    }

    void destroy_cursor(CursorId id) override {
        const auto it = custom_cursors_.find(id);
        if (it == custom_cursors_.end()) return;
        if (current_cursor_id_ == id) {
            current_cursor_id_ = system_cursor(SystemCursor::arrow);
            apply_cursor();
        }
        destroy_shm_slot(*it->second.slot);
        custom_cursors_.erase(it);
    }

    void set_cursor(CursorId id) override {
        if (!open()) return;
        current_cursor_id_ = id;
        apply_cursor();
    }

    void set_cursor_visible(bool visible) override {
        if (!open()) return;
        const bool was_hidden = cursor_hide_count_ > 0;
        if (!visible) ++cursor_hide_count_;
        else if (cursor_hide_count_ > 0) --cursor_hide_count_;
        const bool now_hidden = cursor_hide_count_ > 0;
        if (was_hidden != now_hidden) apply_cursor();
    }

    void warp_cursor(Point screen_location) override {
        require_open("warp_cursor");
        last_screen_mouse_ = screen_location;
        // Wayland intentionally does not allow arbitrary global pointer warps
        // outside locked pointer hints; if locked, pass a position hint.
        if (locked_pointer_ && pointer_focus_surface_) {
            if (auto* record = record_of(pointer_focus_surface_)) {
                const double sx = screen_location.x - record->content.origin.x;
                const double sy = record->content.size.height - (screen_location.y - record->content.origin.y);
                const wl_fixed_t fx = static_cast<wl_fixed_t>(std::lround(sx * 256.0));
                const wl_fixed_t fy = static_cast<wl_fixed_t>(std::lround(sy * 256.0));
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(locked_pointer_), 1 /* set_cursor_position_hint */,
                                          nullptr, 1, 0, fx, fy);
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record->surface), 6 /* commit */, nullptr,
                                          compositor_version_, 0);
                api_->display_flush(display_);
            }
        }
    }

    void associate_mouse_and_cursor(bool associated) override {
        if (associated == !relative_mode_) return;
        require_open("associate_mouse_and_cursor");
        relative_mode_ = !associated;
        update_pointer_constraints();
        api_->display_flush(display_);
    }

    void confine_cursor(WindowId window, std::optional<Rect> content_rect) override {
        if (content_rect) {
            require_open("confine_cursor");
            static_cast<void>(find(window, "confine_cursor"));
            confine_window_ = window;
            confine_rect_ = content_rect;
        } else {
            confine_window_ = 0;
            confine_rect_.reset();
        }
        if (display_) {
            update_pointer_constraints();
            api_->display_flush(display_);
        }
    }

    // ---- clipboard ----
    std::optional<std::string> clipboard_text() const override {
        auto& self = const_cast<WaylandWindowServer&>(*this);
        if (!self.open()) return clipboard_text_;
        if (owns_clipboard_) return clipboard_text_;
        if (!selection_offer_) return std::nullopt;
        static constexpr const char* kTextMimes[] = {
            "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING",
        };
        for (const char* wanted : kTextMimes) {
            if (has_mime(*selection_offer_, wanted)) {
                if (auto bytes = self.receive_offer(selection_offer_->proxy, wanted))
                    return std::string(bytes->begin(), bytes->end());
            }
        }
        return std::nullopt;
    }

    void set_clipboard_text(std::string_view text) override {
        clipboard_text_ = std::string(text);
        clipboard_image_.reset();
        clipboard_png_.clear();
        publish_clipboard();
    }

    std::optional<Image> clipboard_image() const override {
        auto& self = const_cast<WaylandWindowServer&>(*this);
        if (!self.open() || owns_clipboard_) return clipboard_image_;
        if (!selection_offer_ || !has_mime(*selection_offer_, "image/png")) return std::nullopt;
        const auto bytes = self.receive_offer(selection_offer_->proxy, "image/png");
        if (!bytes) return std::nullopt;
        auto pixels = gpu::decode_image(*bytes);
        if (!pixels) return std::nullopt;
        return Image{pixels->width, pixels->height, std::move(pixels->rgba)};
    }

    void set_clipboard_image(const Image& image) override {
        clipboard_image_ = image;
        clipboard_text_.reset();
        clipboard_png_.clear();
        if (auto png = gpu::encode_image(gpu::Pixels{image.width, image.height, image.rgba}, gpu::ImageFormat::png))
            clipboard_png_ = std::move(*png);
        publish_clipboard();
    }

    std::int64_t clipboard_change_count() const override { return clipboard_changes_; }

    // ---- screens and keyboard ----
    std::vector<ScreenInfo> screens() const override {
        if (!const_cast<WaylandWindowServer*>(this)->open()) return {};
        return screens_;
    }

    KeyboardLayout keyboard_layout() const override {
        return {"com.apple.keylayout.US", "U.S.", "en"};
    }

    std::string translate_key(std::uint16_t key_code, std::uint64_t flags, DeadKeyState& state) const override {
        if (const auto special = special_character(key_code)) {
            state.value = 0;
            std::string text;
            append_utf8(text, *special);
            return text;
        }
        if (!const_cast<WaylandWindowServer*>(this)->open() || !keymap_) {
            state.value = 0;
            return {};
        }
        const auto evdev = evdev_for_mac_key(key_code);
        if (!evdev) {
            state.value = 0;
            return {};
        }
        const xkb_level_index_t level = (flags & modifier::shift) ? 1 : 0;
        const xkb_keysym_t* syms = nullptr;
        if (xkb_keymap_key_get_syms_by_level(keymap_, evdev + 8, 0, level, &syms) < 1) {
            state.value = 0;
            return {};
        }
        const xkb_keysym_t sym = syms[0];
        if (state.value != 0 && !state.no_dead_keys && compose_table_) {
            if (auto* temp = xkb_compose_state_new(compose_table_, XKB_COMPOSE_STATE_NO_FLAGS)) {
                xkb_compose_state_feed(temp, static_cast<xkb_keysym_t>(state.value));
                xkb_compose_state_feed(temp, sym);
                const auto status = xkb_compose_state_get_status(temp);
                std::string result;
                if (status == XKB_COMPOSE_COMPOSED) {
                    char buffer[64]{};
                    if (xkb_compose_state_get_utf8(temp, buffer, sizeof(buffer)) > 0) result = buffer;
                    state.value = 0;
                    xkb_compose_state_unref(temp);
                    return result;
                }
                if (status == XKB_COMPOSE_COMPOSING) {
                    state.value = static_cast<std::uint32_t>(sym);
                    xkb_compose_state_unref(temp);
                    return {};
                }
                xkb_compose_state_unref(temp);
            }
            state.value = 0;
        }
        if (is_dead_keysym(sym)) {
            if (state.no_dead_keys) {
                state.value = 0;
                return dead_key_preview(sym);
            }
            state.value = static_cast<std::uint32_t>(sym);
            return {};
        }
        state.value = 0;
        char text[16]{};
        if (xkb_keysym_to_utf8(sym, text, sizeof(text)) <= 1) return {};
        return text;
    }

    void set_text_input_enabled(WindowId window, bool enabled) override {
        auto& record = find(window, "set_text_input_enabled");
        if (record.text_input_enabled == enabled) return;
        if (!enabled && record.marked_text) discard_marked_text(window);
        record.text_input_enabled = enabled;
    }

    void discard_marked_text(WindowId window) override {
        auto& record = find(window, "discard_marked_text");
        if (compose_state_ && compose_window_ == window) {
            xkb_compose_state_reset(compose_state_);
            compose_window_ = 0;
        }
        record.marked_text = false;
        record.compose_marked.clear();
    }

    // ---- message pump ----
    bool dispatch_messages() override {
        if (!display_ || !api_) return false;
        bool any = false;
        pending_exception_ = nullptr;

        api_->display_flush(display_);

        // Non-blocking read of any events already waiting on the display socket.
        if (api_->display_prepare_read(display_) == 0) {
            pollfd pfd{api_->display_get_fd(display_), POLLIN, 0};
            if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                api_->display_read_events(display_);
            } else {
                api_->display_cancel_read(display_);
            }
        }
        const int dispatched = api_->display_dispatch_pending(display_);
        if (dispatched > 0) any = true;
        api_->display_flush(display_);

        // Deliver queued expose invalidations.
        auto requests = std::move(invalidations_);
        invalidations_.clear();
        for (const auto& [window, rect] : requests) {
            const auto it = windows_.find(window);
            if (it == windows_.end()) continue;
            Event event = notification(*it->second, Notification::expose);
            event.rect = rect;
            deliver(*it->second, event);
            any = true;
        }

        if (pending_exception_) {
            auto ex = pending_exception_;
            pending_exception_ = nullptr;
            std::rethrow_exception(ex);
        }
        return any;
    }

    void set_application_sink(std::shared_ptr<WindowEventSink> sink) override {
        application_sink_ = std::move(sink);
    }

    void present_bitmap(WindowId window, const BitmapView& pixels, std::optional<Rect> content_rect) override {
        auto& record = find(window, "present_bitmap");
        if (!pixels.bgra || pixels.width == 0 || pixels.height == 0 || !record.visible) return;
        if (pixels.stride < static_cast<std::size_t>(pixels.width) * 4 || pixels.stride % 4 != 0)
            throw std::runtime_error("Alchemy window server: present_bitmap: the row stride must be a multiple of 4 covering the width");
        if (!shm_)
            throw std::runtime_error("Alchemy window server: present_bitmap: compositor lacks wl_shm");

        // Ensure the initial xdg_surface.configure has been acknowledged before
        // attaching a buffer (attaching before configure is an xdg-shell error).
        if (record.xdg_surf && !record.configured) {
            api_->display_roundtrip(display_);
            if (pending_exception_) {
                auto ex = pending_exception_;
                pending_exception_ = nullptr;
                std::rethrow_exception(ex);
            }
        }
        if (record.xdg_surf && !record.configured) {
            // Compositor deferred configure; save pixels and commit on configure.
            PendingBitmap saved;
            saved.width = pixels.width;
            saved.height = pixels.height;
            saved.rect = content_rect;
            saved.bgra.resize(static_cast<std::size_t>(pixels.width) * pixels.height * 4);
            for (std::uint32_t y = 0; y < pixels.height; ++y)
                std::memcpy(saved.bgra.data() + static_cast<std::size_t>(y) * pixels.width * 4,
                            pixels.bgra + static_cast<std::size_t>(y) * pixels.stride,
                            static_cast<std::size_t>(pixels.width) * 4);
            record.pending_bitmap = std::move(saved);
            return;
        }
        record.pending_bitmap.reset();
        present_bitmap_now(record, pixels, content_rect);
    }

    void beep() override {}
    void request_attention(bool) override {}

private:
    bool open() {
        if (display_) return true;
        if (failed_) return false;
        api_ = wl_client_api();
        if (!api_) {
            failed_ = true;
            return false;
        }
        display_ = api_->display_connect(nullptr);
        if (!display_) {
            failed_ = true;
            return false;
        }
        registry_ = reinterpret_cast<wl_registry*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(display_), 1 /* get_registry */, api_->wl_registry_interface, 1, 0, nullptr));
        if (!registry_) {
            close_connection();
            failed_ = true;
            return false;
        }
        static const wl_registry_listener kRegistryListener = {
            &WaylandWindowServer::on_registry_global,
            &WaylandWindowServer::on_registry_global_remove,
        };
        add_listener(*api_, registry_, kRegistryListener, this);

        // First roundtrip discovers globals (wl_compositor, xdg_wm_base, wl_shm, wl_output, wl_seat, ...).
        if (api_->display_roundtrip(display_) < 0 || !compositor_ || !xdg_wm_base_) {
            close_connection();
            failed_ = true;
            return false;
        }
        // Second roundtrip receives initial wl_output geometry/mode/scale/done, wl_shm formats, wl_seat capabilities.
        if (api_->display_roundtrip(display_) < 0) {
            close_connection();
            failed_ = true;
            return false;
        }
        // Third roundtrip receives wl_keyboard keymap / repeat_info bound after seat capabilities.
        if (seat_ && (pointer_ || keyboard_)) api_->display_roundtrip(display_);

        rebuild_screens(false);
        init_xkb();
        cursor_api_ = wl_cursor_api();
        initialized_ = true;

        if (register_active_) {
            std::lock_guard lock(g_registry_mutex);
            g_active_server = this;
            g_window_thread = std::this_thread::get_id();
        }
        return true;
    }

    void require_open(const char* operation) {
        if (!open())
            throw std::runtime_error(std::string("Alchemy window server: ") + operation +
                                     ": no Wayland display ($WAYLAND_DISPLAY)");
    }

    void close_connection() noexcept {
        {
            std::lock_guard lock(g_registry_mutex);
            if (g_active_server == this) g_active_server = nullptr;
            if (display_) {
                for (auto it = g_surfaces.begin(); it != g_surfaces.end();) {
                    if (it->second.display == display_) it = g_surfaces.erase(it);
                    else ++it;
                }
            }
        }
        if (compose_state_) { xkb_compose_state_unref(compose_state_); compose_state_ = nullptr; }
        if (compose_table_) { xkb_compose_table_unref(compose_table_); compose_table_ = nullptr; }
        if (xkb_state_) { xkb_state_unref(xkb_state_); xkb_state_ = nullptr; }
        if (keymap_) { xkb_keymap_unref(keymap_); keymap_ = nullptr; }
        if (xkb_context_) { xkb_context_unref(xkb_context_); xkb_context_ = nullptr; }

        if (display_ && api_) {
            for (auto& [id, cc] : custom_cursors_) {
                if (cc.slot) destroy_shm_slot(*cc.slot);
            }
            custom_cursors_.clear();
            if (cursor_theme_ && cursor_api_) {
                cursor_api_->theme_destroy(cursor_theme_);
                cursor_theme_ = nullptr;
            }
            if (cursor_surface_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 0 /* destroy */, nullptr,
                                          compositor_version_, kWlMarshalFlagDestroy);
                cursor_surface_ = nullptr;
            }
            destroy_pointer_constraints();
            destroy_relative_pointer();
            clear_dnd_offer();
            clear_selection_offer();
            destroy_clipboard_source();
            for (auto& [proxy, offer] : pending_offers_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(proxy), 2 /* destroy */, nullptr,
                                          data_device_manager_version_, kWlMarshalFlagDestroy);
            }
            pending_offers_.clear();

            if (data_device_) {
                if (data_device_manager_version_ >= 2)
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(data_device_), 2 /* release */, nullptr,
                                              data_device_manager_version_, kWlMarshalFlagDestroy);
                else
                    api_->proxy_destroy(reinterpret_cast<wl_proxy*>(data_device_));
                data_device_ = nullptr;
            }
            if (pointer_) {
                if (seat_version_ >= 3)
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(pointer_), 1 /* release */, nullptr,
                                              seat_version_, kWlMarshalFlagDestroy);
                else
                    api_->proxy_destroy(reinterpret_cast<wl_proxy*>(pointer_));
                pointer_ = nullptr;
            }
            if (keyboard_) {
                if (seat_version_ >= 3)
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(keyboard_), 0 /* release */, nullptr,
                                              seat_version_, kWlMarshalFlagDestroy);
                else
                    api_->proxy_destroy(reinterpret_cast<wl_proxy*>(keyboard_));
                keyboard_ = nullptr;
            }
            if (seat_) {
                if (seat_version_ >= 5)
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(seat_), 3 /* release */, nullptr,
                                              seat_version_, kWlMarshalFlagDestroy);
                else
                    api_->proxy_destroy(reinterpret_cast<wl_proxy*>(seat_));
                seat_ = nullptr;
            }
            for (auto& [name, out] : outputs_) {
                if (out->proxy) {
                    const auto ver = api_->proxy_get_version(reinterpret_cast<wl_proxy*>(out->proxy));
                    if (ver >= 3)
                        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(out->proxy), 0 /* release */, nullptr,
                                                  ver, kWlMarshalFlagDestroy);
                    else
                        api_->proxy_destroy(reinterpret_cast<wl_proxy*>(out->proxy));
                }
            }
            outputs_.clear();
            ordered_outputs_.clear();
            screens_.clear();

            if (decoration_manager_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(decoration_manager_), 0 /* destroy */, nullptr, 1,
                                          kWlMarshalFlagDestroy);
                decoration_manager_ = nullptr;
            }
            if (fractional_scale_manager_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(fractional_scale_manager_), 0 /* destroy */,
                                          nullptr, 1, kWlMarshalFlagDestroy);
                fractional_scale_manager_ = nullptr;
            }
            if (viewporter_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(viewporter_), 0 /* destroy */, nullptr, 1,
                                          kWlMarshalFlagDestroy);
                viewporter_ = nullptr;
            }
            if (pointer_constraints_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(pointer_constraints_), 0 /* destroy */, nullptr,
                                          1, kWlMarshalFlagDestroy);
                pointer_constraints_ = nullptr;
            }
            if (relative_pointer_manager_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(relative_pointer_manager_), 0 /* destroy */,
                                          nullptr, 1, kWlMarshalFlagDestroy);
                relative_pointer_manager_ = nullptr;
            }
            if (xdg_wm_base_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(xdg_wm_base_), 0 /* destroy */, nullptr,
                                          xdg_wm_base_version_, kWlMarshalFlagDestroy);
                xdg_wm_base_ = nullptr;
            }
            if (data_device_manager_) {
                api_->proxy_destroy(reinterpret_cast<wl_proxy*>(data_device_manager_));
                data_device_manager_ = nullptr;
            }
            if (shm_) {
                if (shm_version_ >= 2)
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(shm_), 1 /* release */, nullptr, shm_version_,
                                              kWlMarshalFlagDestroy);
                else
                    api_->proxy_destroy(reinterpret_cast<wl_proxy*>(shm_));
                shm_ = nullptr;
            }
            if (subcompositor_) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(subcompositor_), 0 /* destroy */, nullptr, 1,
                                          kWlMarshalFlagDestroy);
                subcompositor_ = nullptr;
            }
            if (compositor_) {
                api_->proxy_destroy(reinterpret_cast<wl_proxy*>(compositor_));
                compositor_ = nullptr;
            }
            if (registry_) {
                api_->proxy_destroy(reinterpret_cast<wl_proxy*>(registry_));
                registry_ = nullptr;
            }
            api_->display_disconnect(display_);
            display_ = nullptr;
        }
    }

    void init_xkb() {
        if (!xkb_context_) xkb_context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!xkb_context_) return;
        if (!keymap_) {
            keymap_ = xkb_keymap_new_from_names(xkb_context_, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
            if (keymap_) xkb_state_ = xkb_state_new(keymap_);
        }
        if (!compose_table_) {
            const char* locale = std::getenv("LC_ALL");
            if (!locale || !*locale) locale = std::getenv("LC_CTYPE");
            if (!locale || !*locale) locale = std::getenv("LANG");
            const bool generic = !locale || !*locale || std::strcmp(locale, "C") == 0 || std::strcmp(locale, "POSIX") == 0;
            if (!generic) compose_table_ = xkb_compose_table_new_from_locale(xkb_context_, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
            if (!compose_table_) compose_table_ = xkb_compose_table_new_from_locale(xkb_context_, "en_US.UTF-8", XKB_COMPOSE_COMPILE_NO_FLAGS);
            if (!compose_table_) compose_table_ = xkb_compose_table_new_from_locale(xkb_context_, "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
            if (compose_table_) compose_state_ = xkb_compose_state_new(compose_table_, XKB_COMPOSE_STATE_NO_FLAGS);
        }
    }

    void teardown_subsurface_proxies(Subsurface& sub) noexcept {
        if (!api_) return;
        if (sub.viewport) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.viewport), 0 /* destroy */,
                                      nullptr, 1, kWlMarshalFlagDestroy);
            sub.viewport = nullptr;
        }
        if (sub.subsurface) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.subsurface), 0 /* destroy */,
                                      nullptr, 1, kWlMarshalFlagDestroy);
            sub.subsurface = nullptr;
        }
        if (sub.child_surface) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.child_surface), 0 /* destroy */,
                                      nullptr, compositor_version_, kWlMarshalFlagDestroy);
            sub.child_surface = nullptr;
        }
        sub.alive = false;
    }

    void detach_subsurfaces(WindowRecord& record) noexcept {
        for (auto* sub : record.subsurfaces) {
            if (sub && sub->alive) teardown_subsurface_proxies(*sub);
        }
        record.subsurfaces.clear();
    }

    void configure_subsurface_geometry(WindowRecord& parent, Subsurface& sub,
                                       std::int32_t px_x, std::int32_t px_y,
                                       std::int32_t px_w, std::int32_t px_h) noexcept {
        const double scale = parent.scale > 0.0 ? parent.scale : 1.0;
        sub.scale = scale;
        sub.px_x = px_x;
        sub.px_y = px_y;
        sub.px_w = std::max<std::int32_t>(1, px_w);
        sub.px_h = std::max<std::int32_t>(1, px_h);
        const std::int32_t logical_x = static_cast<std::int32_t>(std::lround(sub.px_x / scale));
        const std::int32_t logical_y = static_cast<std::int32_t>(std::lround(sub.px_y / scale));
        const std::int32_t logical_w = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(sub.px_w / scale)));
        const std::int32_t logical_h = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(sub.px_h / scale)));

        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.subsurface), 1 /* set_position */,
                                  nullptr, 1, 0, logical_x, logical_y);
        if (sub.viewport) {
            if (compositor_version_ >= 3) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.child_surface), 8 /* set_buffer_scale */,
                                          nullptr, compositor_version_, 0, 1);
            }
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.viewport), 2 /* set_destination */,
                                      nullptr, 1, 0, logical_w, logical_h);
        } else if (compositor_version_ >= 3) {
            const std::int32_t int_scale = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(scale)));
            const std::int32_t buf_scale =
                (sub.px_w % int_scale == 0 && sub.px_h % int_scale == 0) ? int_scale : 1;
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(sub.child_surface), 8 /* set_buffer_scale */,
                                      nullptr, compositor_version_, 0, buf_scale);
        }
        // Subsurface creation & set_position are double-buffered on the parent surface.
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(parent.surface), 6 /* commit */,
                                  nullptr, compositor_version_, 0);
    }

    // ---- Surface registry helpers ----
    void register_surface(const WindowRecord& record) {
        std::lock_guard lock(g_registry_mutex);
        g_surfaces[reinterpret_cast<std::uintptr_t>(record.surface)] = RegisteredSurface{
            display_, record.surface, static_cast<std::uint32_t>(std::max(1, record.pixel_width)),
            static_cast<std::uint32_t>(std::max(1, record.pixel_height)),
        };
    }

    void update_registered_surface(const WindowRecord& record) {
        std::lock_guard lock(g_registry_mutex);
        if (const auto it = g_surfaces.find(reinterpret_cast<std::uintptr_t>(record.surface)); it != g_surfaces.end()) {
            it->second.pixel_width = static_cast<std::uint32_t>(std::max(1, record.pixel_width));
            it->second.pixel_height = static_cast<std::uint32_t>(std::max(1, record.pixel_height));
        }
    }

    void unregister_surface(wl_surface* surface) noexcept {
        std::lock_guard lock(g_registry_mutex);
        g_surfaces.erase(reinterpret_cast<std::uintptr_t>(surface));
    }

    // ---- Window mapping / xdg-shell helpers ----
    void map_window(WindowRecord& record) {
        if (record.visible && record.xdg_surf) return;
        record.visible = true;
        if (!record.xdg_surf) {
            record.configured = false;
            record.have_pending_toplevel_configure = false;
            record.xdg_surf = reinterpret_cast<xdg_surface*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(xdg_wm_base_), 2 /* get_xdg_surface */, &api_->ext.xdg_surface,
                xdg_wm_base_version_, 0, nullptr, record.surface));
            if (!record.xdg_surf)
                throw std::runtime_error("Alchemy window server: show: xdg_wm_base.get_xdg_surface failed");
            static const xdg_surface_listener kXdgSurfaceListener = {
                &WaylandWindowServer::on_xdg_surface_configure,
            };
            add_listener(*api_, record.xdg_surf, kXdgSurfaceListener, &record);

            record.xdg_tl = reinterpret_cast<xdg_toplevel*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(record.xdg_surf), 1 /* get_toplevel */, &api_->ext.xdg_toplevel,
                xdg_wm_base_version_, 0, nullptr));
            if (!record.xdg_tl)
                throw std::runtime_error("Alchemy window server: show: xdg_surface.get_toplevel failed");
            static const xdg_toplevel_listener kXdgToplevelListener = {
                &WaylandWindowServer::on_xdg_toplevel_configure,
                &WaylandWindowServer::on_xdg_toplevel_close,
                &WaylandWindowServer::on_xdg_toplevel_configure_bounds,
                &WaylandWindowServer::on_xdg_toplevel_wm_capabilities,
            };
            add_listener(*api_, record.xdg_tl, kXdgToplevelListener, &record);

            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 3 /* set_app_id */, nullptr,
                                      xdg_wm_base_version_, 0, "alchemy");
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 2 /* set_title */, nullptr,
                                      xdg_wm_base_version_, 0, record.title.c_str());
            apply_parent(record);
            apply_limits(record);

            if (decoration_manager_) {
                record.decoration = reinterpret_cast<zxdg_toplevel_decoration_v1*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(decoration_manager_), 1 /* get_toplevel_decoration */,
                    &api_->ext.zxdg_toplevel_decoration_v1, 1, 0, nullptr, record.xdg_tl));
                if (record.decoration) {
                    static const zxdg_toplevel_decoration_v1_listener kDecoListener = {
                        &WaylandWindowServer::on_decoration_configure,
                    };
                    add_listener(*api_, record.decoration, kDecoListener, &record);
                    apply_decoration(record);
                }
            }
            // Initial empty commit requests the first xdg_surface.configure.
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 6 /* commit */, nullptr,
                                      compositor_version_, 0);
        }
    }

    void unmap_window(WindowRecord& record) {
        if (!record.visible && !record.xdg_surf) return;
        record.visible = false;
        record.configured = false;
        record.pending_bitmap.reset();
        if (record.decoration) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.decoration), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            record.decoration = nullptr;
        }
        if (record.xdg_tl) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 0 /* destroy */, nullptr,
                                      xdg_wm_base_version_, kWlMarshalFlagDestroy);
            record.xdg_tl = nullptr;
        }
        if (record.xdg_surf) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_surf), 0 /* destroy */, nullptr,
                                      xdg_wm_base_version_, kWlMarshalFlagDestroy);
            record.xdg_surf = nullptr;
        }
        if (record.surface) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 1 /* attach */, nullptr,
                                      compositor_version_, 0, nullptr, 0, 0);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 6 /* commit */, nullptr,
                                      compositor_version_, 0);
        }
        if (confine_window_ == record.id || relative_mode_) update_pointer_constraints();
    }

    void apply_parent(WindowRecord& record) {
        if (!record.xdg_tl) return;
        xdg_toplevel* parent_tl = nullptr;
        if (record.parent) {
            if (const auto it = windows_.find(record.parent); it != windows_.end()) parent_tl = it->second->xdg_tl;
        }
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 1 /* set_parent */, nullptr,
                                  xdg_wm_base_version_, 0, parent_tl);
    }

    void apply_limits(WindowRecord& record) {
        if (!record.xdg_tl) return;
        std::int32_t min_w = static_cast<std::int32_t>(std::max(0L, std::lround(record.minimum.width)));
        std::int32_t min_h = static_cast<std::int32_t>(std::max(0L, std::lround(record.minimum.height)));
        std::int32_t max_w = 0, max_h = 0;
        if (record.maximum.width > 0 && record.maximum.height > 0 && record.maximum.width < 1e6 && record.maximum.height < 1e6) {
            max_w = static_cast<std::int32_t>(std::lround(record.maximum.width));
            max_h = static_cast<std::int32_t>(std::lround(record.maximum.height));
        } else if (!(record.style & style::resizable) && record.style != style::borderless) {
            min_w = max_w = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.width)));
            min_h = max_h = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.height)));
        }
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 8 /* set_min_size */, nullptr,
                                  xdg_wm_base_version_, 0, min_w, min_h);
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 7 /* set_max_size */, nullptr,
                                  xdg_wm_base_version_, 0, max_w, max_h);
    }

    void apply_decoration(WindowRecord& record) {
        if (!record.decoration) return;
        const bool server_side = (record.style & style::titled) != 0;
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.decoration), 1 /* set_mode */, nullptr, 1, 0,
                                  server_side ? kZxdgDecorationModeServerSide : kZxdgDecorationModeClientSide);
    }

    void destroy_window_internal(WindowId window, bool flush) noexcept {
        const auto it = windows_.find(window);
        if (it == windows_.end()) return;
        auto& record = *it->second;
        if (dnd_.active && dnd_.window == window) clear_dnd_offer();
        if (confine_window_ == window) {
            confine_window_ = 0;
            confine_rect_.reset();
        }
        if (compose_window_ == window) {
            if (compose_state_) xkb_compose_state_reset(compose_state_);
            compose_window_ = 0;
        }
        if (pointer_focus_surface_ == record.surface) pointer_focus_surface_ = nullptr;
        if (keyboard_focus_surface_ == record.surface) keyboard_focus_surface_ = nullptr;
        if (key_window_ == window) key_window_ = 0;
        if (locked_pointer_surface_ == record.surface || confined_pointer_surface_ == record.surface)
            destroy_pointer_constraints();

        if (record.decoration) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.decoration), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            record.decoration = nullptr;
        }
        if (record.xdg_tl) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_tl), 0 /* destroy */, nullptr,
                                      xdg_wm_base_version_, kWlMarshalFlagDestroy);
            record.xdg_tl = nullptr;
        }
        if (record.xdg_surf) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.xdg_surf), 0 /* destroy */, nullptr,
                                      xdg_wm_base_version_, kWlMarshalFlagDestroy);
            record.xdg_surf = nullptr;
        }
        if (record.fractional_scale_obj) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.fractional_scale_obj), 0 /* destroy */,
                                      nullptr, 1, kWlMarshalFlagDestroy);
            record.fractional_scale_obj = nullptr;
        }
        if (record.viewport) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.viewport), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            record.viewport = nullptr;
        }
        for (auto& slot : record.shm_slots) destroy_shm_slot(*slot);
        record.shm_slots.clear();
        record.last_slot = nullptr;

        if (record.surface) {
            detach_subsurfaces(record);
            unregister_surface(record.surface);
            by_surface_.erase(record.surface);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 0 /* destroy */, nullptr,
                                      compositor_version_, kWlMarshalFlagDestroy);
            record.surface = nullptr;
        }
        windows_.erase(it);
        if (flush && display_) {
            update_pointer_constraints();
            api_->display_flush(display_);
        }
    }

    // ---- SHM buffers & software presentation ----
    std::unique_ptr<ShmSlot> allocate_shm_slot(std::uint32_t width, std::uint32_t height, std::uint32_t format) {
        const std::uint32_t stride = width * 4u;
        const std::size_t size = static_cast<std::size_t>(stride) * height;
        const int fd = create_shm_fd(size);
        if (fd < 0) return nullptr;
        void* data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            ::close(fd);
            return nullptr;
        }
        auto slot = std::make_unique<ShmSlot>();
        slot->fd = fd;
        slot->data = data;
        slot->size = size;
        slot->width = width;
        slot->height = height;
        slot->stride = stride;
        slot->format = format;
        slot->pool = reinterpret_cast<wl_shm_pool*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(shm_), 0 /* create_pool */, api_->wl_shm_pool_interface, shm_version_, 0,
            nullptr, fd, static_cast<std::int32_t>(size)));
        if (!slot->pool) {
            destroy_shm_slot(*slot);
            return nullptr;
        }
        slot->buffer = reinterpret_cast<wl_buffer*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(slot->pool), 0 /* create_buffer */, api_->wl_buffer_interface, shm_version_, 0,
            nullptr, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height),
            static_cast<std::int32_t>(stride), format));
        if (!slot->buffer) {
            destroy_shm_slot(*slot);
            return nullptr;
        }
        static const wl_buffer_listener kBufferListener = {
            &WaylandWindowServer::on_buffer_release,
        };
        add_listener(*api_, slot->buffer, kBufferListener, slot.get());
        return slot;
    }

    void destroy_shm_slot(ShmSlot& slot) noexcept {
        if (slot.buffer && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(slot.buffer), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            slot.buffer = nullptr;
        }
        if (slot.pool && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(slot.pool), 1 /* destroy */, nullptr, shm_version_,
                                      kWlMarshalFlagDestroy);
            slot.pool = nullptr;
        }
        if (slot.data && slot.data != MAP_FAILED) {
            ::munmap(slot.data, slot.size);
            slot.data = nullptr;
        }
        if (slot.fd >= 0) {
            ::close(slot.fd);
            slot.fd = -1;
        }
        slot.busy = false;
    }

    ShmSlot* acquire_shm_slot(WindowRecord& record, std::uint32_t width, std::uint32_t height, std::uint32_t format) {
        // First look for a free slot of matching size/format.
        for (auto& slot : record.shm_slots) {
            if (!slot->busy && slot->width == width && slot->height == height && slot->format == format)
                return slot.get();
        }
        // Reclaim any free slot of stale dimensions.
        for (auto it = record.shm_slots.begin(); it != record.shm_slots.end();) {
            if (!(*it)->busy && ((*it)->width != width || (*it)->height != height || (*it)->format != format)) {
                if (record.last_slot == it->get()) record.last_slot = nullptr;
                destroy_shm_slot(**it);
                it = record.shm_slots.erase(it);
            } else {
                ++it;
            }
        }
        // Allocate a new double/triple-buffer slot (up to 3 slots).
        if (record.shm_slots.size() < 3) {
            if (auto fresh = allocate_shm_slot(width, height, format)) {
                ShmSlot* raw = fresh.get();
                record.shm_slots.push_back(std::move(fresh));
                return raw;
            }
        }
        // If all slots are still busy, pump once to collect wl_buffer.release.
        api_->display_dispatch_pending(display_);
        for (auto& slot : record.shm_slots) {
            if (!slot->busy && slot->width == width && slot->height == height && slot->format == format)
                return slot.get();
        }
        // Last resort: reuse a matching slot (or create a replacement).
        for (auto& slot : record.shm_slots) {
            if (slot->width == width && slot->height == height && slot->format == format) return slot.get();
        }
        auto fresh = allocate_shm_slot(width, height, format);
        if (!fresh) return nullptr;
        ShmSlot* raw = fresh.get();
        record.shm_slots.push_back(std::move(fresh));
        return raw;
    }

    void present_bitmap_now(WindowRecord& record, const BitmapView& pixels, std::optional<Rect> content_rect) {
        const std::uint32_t target_w = static_cast<std::uint32_t>(std::max(1, record.pixel_width));
        const std::uint32_t target_h = static_cast<std::uint32_t>(std::max(1, record.pixel_height));
        const std::uint32_t fmt = record.opaque ? kWlShmFormatXrgb8888 : kWlShmFormatArgb8888;
        ShmSlot* slot = acquire_shm_slot(record, target_w, target_h, fmt);
        if (!slot) throw std::runtime_error("Alchemy window server: present_bitmap: failed to allocate wl_shm buffer");

        std::uint32_t x0 = 0, y0 = 0, x1 = target_w, y1 = target_h;
        if (content_rect) {
            const double scale = record.scale;
            const long left = static_cast<long>(std::floor(content_rect->origin.x * scale));
            const long right = static_cast<long>(std::ceil((content_rect->origin.x + content_rect->size.width) * scale));
            const long top = static_cast<long>(
                std::floor(static_cast<double>(target_h) - (content_rect->origin.y + content_rect->size.height) * scale));
            const long bottom = static_cast<long>(std::ceil(static_cast<double>(target_h) - content_rect->origin.y * scale));
            x0 = static_cast<std::uint32_t>(std::clamp<long>(left, 0, static_cast<long>(target_w)));
            x1 = static_cast<std::uint32_t>(std::clamp<long>(right, 0, static_cast<long>(target_w)));
            y0 = static_cast<std::uint32_t>(std::clamp<long>(top, 0, static_cast<long>(target_h)));
            y1 = static_cast<std::uint32_t>(std::clamp<long>(bottom, 0, static_cast<long>(target_h)));
            if (x1 <= x0 || y1 <= y0) return;
            // Preserve untouched pixels when switching double-buffered slots.
            if (record.last_slot && record.last_slot != slot && record.last_slot->width == target_w &&
                record.last_slot->height == target_h && (x0 > 0 || y0 > 0 || x1 < target_w || y1 < target_h)) {
                std::memcpy(slot->data, record.last_slot->data, slot->size);
            }
        }

        const std::uint32_t copy_w = x1 - x0;
        const std::uint32_t copy_h = y1 - y0;
        const bool same_size = (pixels.width == target_w && pixels.height == target_h);
        auto* dst_base = static_cast<std::uint8_t*>(slot->data);
        if (same_size) {
            const std::size_t row_bytes = static_cast<std::size_t>(copy_w) * 4u;
            for (std::uint32_t r = 0; r < copy_h; ++r) {
                const std::uint32_t y = y0 + r;
                std::memcpy(dst_base + static_cast<std::size_t>(y) * slot->stride + static_cast<std::size_t>(x0) * 4u,
                            pixels.bgra + static_cast<std::size_t>(y) * pixels.stride + static_cast<std::size_t>(x0) * 4u,
                            row_bytes);
            }
        } else {
            for (std::uint32_t r = 0; r < copy_h; ++r) {
                const std::uint32_t y = y0 + r;
                const std::uint32_t sy = static_cast<std::uint32_t>(
                    static_cast<std::uint64_t>(y) * pixels.height / std::max<std::uint32_t>(1, target_h));
                const std::uint8_t* src_row = pixels.bgra + static_cast<std::size_t>(std::min(sy, pixels.height - 1)) * pixels.stride;
                std::uint8_t* dst_row = dst_base + static_cast<std::size_t>(y) * slot->stride;
                for (std::uint32_t c = 0; c < copy_w; ++c) {
                    const std::uint32_t x = x0 + c;
                    const std::uint32_t sx = static_cast<std::uint32_t>(
                        static_cast<std::uint64_t>(x) * pixels.width / std::max<std::uint32_t>(1, target_w));
                    std::memcpy(dst_row + static_cast<std::size_t>(x) * 4u,
                                src_row + static_cast<std::size_t>(std::min(sx, pixels.width - 1)) * 4u, 4u);
                }
            }
        }

        // Apply HiDPI scale (fractional via wp_viewport, else integer wl_surface.set_buffer_scale).
        const bool is_fractional = std::abs(record.scale - std::round(record.scale)) > 1e-4;
        const std::int32_t logical_w = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.width)));
        const std::int32_t logical_h = std::max(1, static_cast<std::int32_t>(std::lround(record.content.size.height)));
        if (is_fractional && viewporter_) {
            if (!record.viewport) {
                record.viewport = reinterpret_cast<wp_viewport*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(viewporter_), 1 /* get_viewport */, &api_->ext.wp_viewport, 1, 0,
                    nullptr, record.surface));
            }
            if (compositor_version_ >= 3) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 8 /* set_buffer_scale */,
                                          nullptr, compositor_version_, 0, 1);
            }
            if (record.viewport) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.viewport), 2 /* set_destination */,
                                          nullptr, 1, 0, logical_w, logical_h);
            }
        } else {
            if (record.viewport) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.viewport), 2 /* set_destination */,
                                          nullptr, 1, 0, -1, -1);
            }
            if (compositor_version_ >= 3) {
                const std::int32_t int_scale = std::max(1, static_cast<std::int32_t>(std::lround(record.scale)));
                const std::int32_t applied = (target_w % static_cast<std::uint32_t>(int_scale) == 0 &&
                                              target_h % static_cast<std::uint32_t>(int_scale) == 0)
                                                 ? int_scale
                                                 : 1;
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 8 /* set_buffer_scale */,
                                          nullptr, compositor_version_, 0, applied);
            }
        }

        if (record.opaque) {
            if (auto* region = reinterpret_cast<wl_region*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(compositor_), 1 /* create_region */, api_->wl_region_interface,
                    compositor_version_, 0, nullptr))) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(region), 1 /* add */, nullptr, 1, 0, 0, 0,
                                          logical_w, logical_h);
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 4 /* set_opaque_region */,
                                          nullptr, compositor_version_, 0, region);
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(region), 0 /* destroy */, nullptr, 1,
                                          kWlMarshalFlagDestroy);
            }
        }

        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 1 /* attach */, nullptr,
                                  compositor_version_, 0, slot->buffer, 0, 0);
        if (compositor_version_ >= 4) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 9 /* damage_buffer */, nullptr,
                                      compositor_version_, 0, static_cast<std::int32_t>(x0),
                                      static_cast<std::int32_t>(y0), static_cast<std::int32_t>(copy_w),
                                      static_cast<std::int32_t>(copy_h));
        } else {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 2 /* damage */, nullptr,
                                      compositor_version_, 0, 0, 0, std::numeric_limits<std::int32_t>::max(),
                                      std::numeric_limits<std::int32_t>::max());
        }
        slot->busy = true;
        record.last_slot = slot;
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(record.surface), 6 /* commit */, nullptr,
                                  compositor_version_, 0);
        api_->display_flush(display_);
    }

    // ---- Screens & HiDPI ----
    static std::pair<std::int32_t, std::int32_t> effective_output_pixels(const OutputRecord& out) noexcept {
        // Odd transforms (90, 270, flipped_90, flipped_270) swap width and height.
        if (out.transform == 1 || out.transform == 3 || out.transform == 5 || out.transform == 7)
            return {out.pixel_h, out.pixel_w};
        return {out.pixel_w, out.pixel_h};
    }

    double primary_scale() const noexcept {
        return screens_.empty() ? 1.0 : std::max(1.0, screens_.front().backing_scale);
    }

    double compute_window_scale(const WindowRecord& record) const noexcept {
        if (record.fractional_scale >= 1.0) return record.fractional_scale;
        if (record.preferred_buffer_scale >= 1) return static_cast<double>(record.preferred_buffer_scale);
        std::int32_t max_output_scale = 0;
        for (wl_output* proxy : record.entered_outputs) {
            for (const auto& [_, out] : outputs_) {
                if (out->proxy == proxy) max_output_scale = std::max(max_output_scale, out->scale);
            }
        }
        if (max_output_scale >= 1) return static_cast<double>(max_output_scale);
        return primary_scale();
    }

    void recompute_window_pixels(WindowRecord& record) noexcept {
        const double s = std::max(1.0, record.scale);
        const bool is_fractional = std::abs(s - std::round(s)) > 1e-4;
        const int lw = std::max(1, static_cast<int>(std::lround(record.content.size.width)));
        const int lh = std::max(1, static_cast<int>(std::lround(record.content.size.height)));
        if (is_fractional && viewporter_) {
            record.pixel_width = std::max(1, static_cast<int>(std::lround(static_cast<double>(lw) * s)));
            record.pixel_height = std::max(1, static_cast<int>(std::lround(static_cast<double>(lh) * s)));
        } else {
            const int is = std::max(1, static_cast<int>(std::lround(s)));
            record.pixel_width = lw * is;
            record.pixel_height = lh * is;
        }
    }

    void refresh_window_scale(WindowRecord& record, bool notify) {
        const double new_scale = compute_window_scale(record);
        if (std::abs(new_scale - record.scale) < 1e-4) return;
        record.scale = new_scale;
        recompute_window_pixels(record);
        update_registered_surface(record);
        if (notify) {
            Event event = notification(record, Notification::backing_changed);
            event.backing_scale = record.scale;
            event.screen = window_screen(record.id);
            deliver(record, event);
        }
    }

    void rebuild_screens(bool notify) {
        ordered_outputs_.clear();
        for (auto& [_, out] : outputs_) {
            if (out->have_mode || out->pixel_w > 0) ordered_outputs_.push_back(out.get());
        }
        // Choose primary output: the one at (0, 0) if present, else the first.
        if (!ordered_outputs_.empty()) {
            auto primary_it = std::find_if(ordered_outputs_.begin(), ordered_outputs_.end(),
                                           [](const OutputRecord* o) { return o->x == 0 && o->y == 0; });
            if (primary_it == ordered_outputs_.end()) primary_it = ordered_outputs_.begin();
            std::rotate(ordered_outputs_.begin(), primary_it, primary_it + 1);
        }

        screens_.clear();
        if (!ordered_outputs_.empty()) {
            const auto* primary = ordered_outputs_.front();
            const double primary_s = static_cast<double>(std::max(1, primary->scale));
            const auto [pw, ph] = effective_output_pixels(*primary);
            const double primary_h_pt = static_cast<double>(ph) / primary_s;

            for (std::size_t i = 0; i < ordered_outputs_.size(); ++i) {
                const auto* out = ordered_outputs_[i];
                const double s = static_cast<double>(std::max(1, out->scale));
                const auto [ew, eh] = effective_output_pixels(*out);
                const double lw = static_cast<double>(ew) / s;
                const double lh = static_cast<double>(eh) / s;

                ScreenInfo info;
                info.id = out->id;
                info.backing_scale = s;
                info.pixel_width = static_cast<std::uint32_t>(std::max(0, ew));
                info.pixel_height = static_cast<std::uint32_t>(std::max(0, eh));
                info.millimeters_width = static_cast<double>(std::max(0, out->phys_w));
                info.millimeters_height = static_cast<double>(std::max(0, out->phys_h));
                info.refresh_rate = out->refresh_mhz > 0 ? static_cast<double>(out->refresh_mhz) / 1000.0 : 0.0;
                info.primary = (i == 0);
                if (!out->name.empty()) info.name = out->name;
                else if (!out->model.empty()) info.name = out->model;
                else info.name = "Wayland output";

                const double ox = (i == 0) ? 0.0 : static_cast<double>(out->x - primary->x) / primary_s;
                const double oy = (i == 0) ? 0.0 : primary_h_pt - (static_cast<double>(out->y - primary->y) / primary_s + lh);
                info.frame = {{ox, oy}, {lw, lh}};
                info.visible_frame = info.frame;
                screens_.push_back(std::move(info));
            }
        }

        if (notify) {
            deliver_application(Notification::screens_changed);
            for (auto& [_, rec] : windows_) refresh_window_scale(*rec, true);
        }
    }

    // ---- Cursors ----
    void ensure_cursor_theme() {
        if (!cursor_api_ || !shm_) return;
        const int want_scale = std::max(1, static_cast<int>(std::lround(primary_scale())));
        if (cursor_theme_ && cursor_theme_scale_ == want_scale) return;
        if (cursor_theme_) {
            cursor_api_->theme_destroy(cursor_theme_);
            cursor_theme_ = nullptr;
        }
        const char* theme_name = std::getenv("XCURSOR_THEME");
        int base_size = 24;
        if (const char* sz = std::getenv("XCURSOR_SIZE"); sz && *sz) {
            const int parsed = std::atoi(sz);
            if (parsed >= 8 && parsed <= 128) base_size = parsed;
        }
        cursor_theme_ = cursor_api_->theme_load(theme_name && *theme_name ? theme_name : nullptr,
                                                base_size * want_scale, shm_);
        cursor_theme_scale_ = want_scale;
    }

    void apply_cursor() {
        if (!pointer_ || pointer_enter_serial_ == 0) return;
        if (cursor_hide_count_ > 0) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(pointer_), 0 /* set_cursor */, nullptr,
                                      seat_version_, 0, pointer_enter_serial_, nullptr, 0, 0);
            api_->display_flush(display_);
            return;
        }
        if (!cursor_surface_) {
            cursor_surface_ = reinterpret_cast<wl_surface*>(api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(compositor_), 0 /* create_surface */, api_->wl_surface_interface,
                compositor_version_, 0, nullptr));
            if (!cursor_surface_) return;
        }

        // Custom SHM cursor?
        if (const auto it = custom_cursors_.find(current_cursor_id_); it != custom_cursors_.end() && it->second.slot) {
            const auto& cc = it->second;
            if (compositor_version_ >= 3) {
                api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 8 /* set_buffer_scale */,
                                          nullptr, compositor_version_, 0, 1);
            }
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 1 /* attach */, nullptr,
                                      compositor_version_, 0, cc.slot->buffer, 0, 0);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 2 /* damage */, nullptr,
                                      compositor_version_, 0, 0, 0, static_cast<std::int32_t>(cc.width),
                                      static_cast<std::int32_t>(cc.height));
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 6 /* commit */, nullptr,
                                      compositor_version_, 0);
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(pointer_), 0 /* set_cursor */, nullptr,
                                      seat_version_, 0, pointer_enter_serial_, cursor_surface_, cc.hotspot_x,
                                      cc.hotspot_y);
            api_->display_flush(display_);
            return;
        }

        // System cursor via libwayland-cursor.so.0.
        ensure_cursor_theme();
        if (!cursor_theme_ || !cursor_api_) return;
        static const std::map<SystemCursor, std::vector<const char*>> kNames = {
            {SystemCursor::arrow, {"default", "left_ptr"}},
            {SystemCursor::ibeam, {"text", "xterm"}},
            {SystemCursor::crosshair, {"crosshair", "cross"}},
            {SystemCursor::closed_hand, {"grabbing", "closedhand", "fleur"}},
            {SystemCursor::open_hand, {"grab", "openhand", "hand1"}},
            {SystemCursor::pointing_hand, {"pointer", "hand2"}},
            {SystemCursor::resize_left, {"w-resize", "left_side"}},
            {SystemCursor::resize_right, {"e-resize", "right_side"}},
            {SystemCursor::resize_left_right, {"ew-resize", "col-resize", "sb_h_double_arrow"}},
            {SystemCursor::resize_up, {"n-resize", "top_side"}},
            {SystemCursor::resize_down, {"s-resize", "bottom_side"}},
            {SystemCursor::resize_up_down, {"ns-resize", "row-resize", "sb_v_double_arrow"}},
            {SystemCursor::disappearing_item, {"pirate", "X_cursor"}},
            {SystemCursor::operation_not_allowed, {"not-allowed", "crossed_circle", "circle"}},
            {SystemCursor::drag_link, {"alias", "dnd-link", "link"}},
            {SystemCursor::drag_copy, {"copy", "dnd-copy", "plus"}},
            {SystemCursor::contextual_menu, {"context-menu", "left_ptr"}},
            {SystemCursor::ibeam_vertical, {"vertical-text", "xterm"}},
            {SystemCursor::wait, {"wait", "watch"}},
        };
        SystemCursor kind = SystemCursor::arrow;
        if (current_cursor_id_ >= 1 && current_cursor_id_ <= static_cast<CursorId>(SystemCursor::wait) + 1)
            kind = static_cast<SystemCursor>(current_cursor_id_ - 1);
        wl_cursor* cursor = nullptr;
        if (const auto it = kNames.find(kind); it != kNames.end()) {
            for (const char* name : it->second)
                if ((cursor = cursor_api_->theme_get_cursor(cursor_theme_, name)) != nullptr) break;
        }
        if (!cursor || cursor->image_count == 0 || !cursor->images[0]) return;
        wl_cursor_image* img = cursor->images[0];
        wl_buffer* buf = cursor_api_->image_get_buffer(img);
        if (!buf) return;
        const std::int32_t scale = std::max(1, cursor_theme_scale_);
        if (compositor_version_ >= 3) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 8 /* set_buffer_scale */, nullptr,
                                      compositor_version_, 0, scale);
        }
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 1 /* attach */, nullptr,
                                  compositor_version_, 0, buf, 0, 0);
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 2 /* damage */, nullptr,
                                  compositor_version_, 0, 0, 0, static_cast<std::int32_t>(img->width),
                                  static_cast<std::int32_t>(img->height));
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(cursor_surface_), 6 /* commit */, nullptr,
                                  compositor_version_, 0);
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(pointer_), 0 /* set_cursor */, nullptr, seat_version_, 0,
                                  pointer_enter_serial_, cursor_surface_,
                                  static_cast<std::int32_t>(img->hotspot_x) / scale,
                                  static_cast<std::int32_t>(img->hotspot_y) / scale);
        api_->display_flush(display_);
    }

    // ---- Pointer constraints & relative pointer ----
    void destroy_pointer_constraints() noexcept {
        if (locked_pointer_ && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(locked_pointer_), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            locked_pointer_ = nullptr;
            locked_pointer_surface_ = nullptr;
        }
        if (confined_pointer_ && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(confined_pointer_), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            confined_pointer_ = nullptr;
            confined_pointer_surface_ = nullptr;
        }
    }

    void destroy_relative_pointer() noexcept {
        if (relative_pointer_ && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(relative_pointer_), 0 /* destroy */, nullptr, 1,
                                      kWlMarshalFlagDestroy);
            relative_pointer_ = nullptr;
        }
    }

    WindowRecord* constraint_target_window() {
        if (relative_mode_) {
            if (const auto it = windows_.find(key_window_); it != windows_.end() && it->second->visible)
                return it->second.get();
            if (pointer_focus_surface_)
                if (auto* rec = record_of(pointer_focus_surface_); rec && rec->visible) return rec;
            if (const auto it = windows_.find(confine_window_); it != windows_.end() && it->second->visible)
                return it->second.get();
            for (auto& [_, rec] : windows_)
                if (rec->visible) return rec.get();
            return nullptr;
        }
        if (confine_window_ && confine_rect_) {
            if (const auto it = windows_.find(confine_window_); it != windows_.end() && it->second->visible)
                return it->second.get();
        }
        return nullptr;
    }

    void update_pointer_constraints() {
        destroy_pointer_constraints();
        if (!pointer_) {
            destroy_relative_pointer();
            return;
        }
        if (relative_mode_) {
            if (relative_pointer_manager_ && !relative_pointer_) {
                relative_pointer_ = reinterpret_cast<zwp_relative_pointer_v1*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(relative_pointer_manager_), 1 /* get_relative_pointer */,
                    &api_->ext.zwp_relative_pointer_v1, 1, 0, nullptr, pointer_));
                if (relative_pointer_) {
                    static const zwp_relative_pointer_v1_listener kRelListener = {
                        &WaylandWindowServer::on_relative_motion,
                    };
                    add_listener(*api_, relative_pointer_, kRelListener, this);
                }
            }
            if (pointer_constraints_) {
                if (auto* target = constraint_target_window()) {
                    locked_pointer_ = reinterpret_cast<zwp_locked_pointer_v1*>(api_->proxy_marshal_flags(
                        reinterpret_cast<wl_proxy*>(pointer_constraints_), 1 /* lock_pointer */,
                        &api_->ext.zwp_locked_pointer_v1, 1, 0, nullptr, target->surface, pointer_, nullptr,
                        kZwpPointerConstraintsLifetimePersistent));
                    if (locked_pointer_) {
                        locked_pointer_surface_ = target->surface;
                        static const zwp_locked_pointer_v1_listener kLockListener = {
                            &WaylandWindowServer::on_pointer_locked,
                            &WaylandWindowServer::on_pointer_unlocked,
                        };
                        add_listener(*api_, locked_pointer_, kLockListener, this);
                    }
                }
            }
            return;
        }
        destroy_relative_pointer();
        if (pointer_constraints_ && confine_window_ && confine_rect_) {
            if (auto* target = constraint_target_window()) {
                wl_region* region = reinterpret_cast<wl_region*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(compositor_), 1 /* create_region */, api_->wl_region_interface,
                    compositor_version_, 0, nullptr));
                if (region) {
                    const std::int32_t rx = static_cast<std::int32_t>(std::floor(confine_rect_->origin.x));
                    const std::int32_t ry = static_cast<std::int32_t>(
                        std::floor(target->content.size.height - (confine_rect_->origin.y + confine_rect_->size.height)));
                    const std::int32_t rw = std::max(1, static_cast<std::int32_t>(std::ceil(confine_rect_->size.width)));
                    const std::int32_t rh = std::max(1, static_cast<std::int32_t>(std::ceil(confine_rect_->size.height)));
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(region), 1 /* add */, nullptr, 1, 0, rx, ry,
                                              rw, rh);
                }
                confined_pointer_ = reinterpret_cast<zwp_confined_pointer_v1*>(api_->proxy_marshal_flags(
                    reinterpret_cast<wl_proxy*>(pointer_constraints_), 2 /* confine_pointer */,
                    &api_->ext.zwp_confined_pointer_v1, 1, 0, nullptr, target->surface, pointer_, region,
                    kZwpPointerConstraintsLifetimePersistent));
                if (region) {
                    api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(region), 0 /* destroy */, nullptr, 1,
                                              kWlMarshalFlagDestroy);
                }
                if (confined_pointer_) {
                    confined_pointer_surface_ = target->surface;
                    static const zwp_confined_pointer_v1_listener kConfineListener = {
                        &WaylandWindowServer::on_pointer_confined,
                        &WaylandWindowServer::on_pointer_unconfined,
                    };
                    add_listener(*api_, confined_pointer_, kConfineListener, this);
                }
            }
        }
    }

    // ---- Clipboard & DnD ----
    static bool has_mime(const DataOfferRecord& offer, std::string_view mime) {
        return std::find(offer.mime_types.begin(), offer.mime_types.end(), mime) != offer.mime_types.end();
    }

    void destroy_clipboard_source() noexcept {
        if (clipboard_source_ && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(clipboard_source_), 1 /* destroy */, nullptr,
                                      data_device_manager_version_, kWlMarshalFlagDestroy);
            clipboard_source_ = nullptr;
        }
        owns_clipboard_ = false;
    }

    void clear_selection_offer() noexcept {
        if (selection_offer_ && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(selection_offer_->proxy), 2 /* destroy */, nullptr,
                                      data_device_manager_version_, kWlMarshalFlagDestroy);
        }
        selection_offer_.reset();
    }

    void clear_dnd_offer() noexcept {
        if (dnd_.offer && api_) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(dnd_.offer->proxy), 2 /* destroy */, nullptr,
                                      data_device_manager_version_, kWlMarshalFlagDestroy);
        }
        dnd_ = {};
    }

    void publish_clipboard() {
        ++clipboard_changes_;
        if (!open() || !data_device_manager_ || !data_device_) {
            owns_clipboard_ = true;
            return;
        }
        destroy_clipboard_source();
        clipboard_source_ = reinterpret_cast<wl_data_source*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(data_device_manager_), 0 /* create_data_source */,
            api_->wl_data_source_interface, data_device_manager_version_, 0, nullptr));
        if (!clipboard_source_) {
            owns_clipboard_ = true;
            return;
        }
        static const wl_data_source_listener kSourceListener = {
            &WaylandWindowServer::on_data_source_target,
            &WaylandWindowServer::on_data_source_send,
            &WaylandWindowServer::on_data_source_cancelled,
            &WaylandWindowServer::on_data_source_dnd_drop_performed,
            &WaylandWindowServer::on_data_source_dnd_finished,
            &WaylandWindowServer::on_data_source_action,
        };
        add_listener(*api_, clipboard_source_, kSourceListener, this);

        const auto offer = [&](const char* mime) {
            api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(clipboard_source_), 0 /* offer */, nullptr,
                                      data_device_manager_version_, 0, mime);
        };
        if (clipboard_text_) {
            offer("text/plain;charset=utf-8");
            offer("UTF8_STRING");
            offer("text/plain");
            offer("STRING");
        }
        if (!clipboard_png_.empty()) offer("image/png");

        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(data_device_), 1 /* set_selection */, nullptr,
                                  data_device_manager_version_, 0, clipboard_source_, last_serial_);
        owns_clipboard_ = true;
        api_->display_flush(display_);
    }

    std::optional<std::vector<std::uint8_t>> receive_offer(wl_data_offer* offer, const char* mime) {
        if (!offer || !display_) return std::nullopt;
        int fds[2]{-1, -1};
        if (::pipe2(fds, O_CLOEXEC) != 0) return std::nullopt;
        api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(offer), 1 /* receive */, nullptr,
                                  data_device_manager_version_, 0, mime, fds[1]);
        ::close(fds[1]);
        api_->display_flush(display_);

        std::vector<std::uint8_t> out;
        std::uint8_t buf[4096];
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const int remaining = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            pollfd pfd{fds[0], POLLIN, 0};
            const int ready = ::poll(&pfd, 1, std::max(1, remaining));
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready == 0) break;
            if (pfd.revents & (POLLIN | POLLHUP)) {
                const ssize_t n = ::read(fds[0], buf, sizeof(buf));
                if (n > 0) {
                    out.insert(out.end(), buf, buf + n);
                } else if (n == 0) {
                    ::close(fds[0]);
                    return out;
                } else if (errno != EINTR) {
                    break;
                }
            }
            if (pfd.revents & POLLERR) break;
        }
        ::close(fds[0]);
        return out.empty() ? std::nullopt : std::optional<std::vector<std::uint8_t>>(std::move(out));
    }

    static std::uint64_t wl_actions_to_drag_ops(std::uint32_t actions) noexcept {
        std::uint64_t ops = drag_operation::none;
        if (actions & kWlDndActionCopy) ops |= drag_operation::copy;
        if (actions & kWlDndActionMove) ops |= drag_operation::move | drag_operation::generic;
        if (actions & kWlDndActionAsk) ops |= drag_operation::copy | drag_operation::move | drag_operation::generic;
        return ops;
    }

    static std::pair<std::uint32_t, std::uint32_t> drag_ops_to_wl_actions(std::uint64_t ops) noexcept {
        std::uint32_t mask = kWlDndActionNone;
        std::uint32_t preferred = kWlDndActionNone;
        if (ops & drag_operation::copy) {
            mask |= kWlDndActionCopy;
            preferred = kWlDndActionCopy;
        }
        if (ops & (drag_operation::move | drag_operation::generic)) {
            mask |= kWlDndActionMove;
            if (preferred == kWlDndActionNone) preferred = kWlDndActionMove;
        }
        return {mask, preferred};
    }

    // ---- Helpers ----
    WindowRecord& find(WindowId window, const char* operation) {
        const auto it = windows_.find(window);
        if (it == windows_.end())
            throw std::runtime_error(std::string("Alchemy window server: ") + operation + ": unknown window " +
                                     std::to_string(window));
        return *it->second;
    }

    const WindowRecord& find(WindowId window, const char* operation) const {
        return const_cast<WaylandWindowServer*>(this)->find(window, operation);
    }

    WindowRecord* record_of(wl_surface* surface) noexcept {
        const auto it = by_surface_.find(surface);
        return it == by_surface_.end() ? nullptr : it->second;
    }

    Event notification(const WindowRecord& record, Notification kind) const {
        Event event;
        event.kind = EventKind::notification;
        event.notification = kind;
        event.window = record.id;
        event.owner = record.owner;
        event.timestamp = gui::monotonic_seconds();
        return event;
    }

    void deliver(WindowRecord& record, const Event& event) noexcept {
        if (!record.sink) return;
        try {
            record.sink->handle_event(event);
        } catch (...) {
            if (!pending_exception_) pending_exception_ = std::current_exception();
        }
    }

    void deliver_application(Notification kind) noexcept {
        if (!application_sink_) return;
        Event event;
        event.kind = EventKind::notification;
        event.notification = kind;
        event.timestamp = gui::monotonic_seconds();
        try {
            application_sink_->handle_event(event);
        } catch (...) {
            if (!pending_exception_) pending_exception_ = std::current_exception();
        }
    }

    void fill_pointer(Event& event, const WindowRecord& record, double sx, double sy) const {
        event.window = record.id;
        event.owner = record.owner;
        event.timestamp = gui::monotonic_seconds();
        event.location = {sx, record.content.size.height - sy};
        event.screen_location = {record.content.origin.x + sx,
                                 record.content.origin.y + (record.content.size.height - sy)};
        event.modifier_flags = modifiers_;
        event.pressed_buttons = buttons_;
    }

    void update_modifiers() noexcept {
        if (!xkb_state_) return;
        std::uint64_t flags = 0;
        const auto active = [&](const char* name) {
            return xkb_state_mod_name_is_active(xkb_state_, name, XKB_STATE_MODS_EFFECTIVE) > 0;
        };
        if (active(XKB_MOD_NAME_SHIFT)) flags |= modifier::shift;
        if (active(XKB_MOD_NAME_CTRL)) flags |= modifier::control;
        if (active(XKB_MOD_NAME_ALT)) flags |= modifier::option;
        if (active(XKB_MOD_NAME_LOGO)) flags |= modifier::command;
        if (active(XKB_MOD_NAME_CAPS)) flags |= modifier::caps_lock;
        modifiers_ = flags;
    }

    std::string key_characters(xkb_keycode_t xkb_code, std::uint16_t key, bool ignoring_modifiers) const {
        std::string text;
        if (const auto special = special_character(key)) {
            append_utf8(text, *special);
            return text;
        }
        if (!xkb_state_ || !keymap_) return text;
        if (ignoring_modifiers) {
            const xkb_level_index_t level = (modifiers_ & modifier::shift) ? 1 : 0;
            const xkb_keysym_t* syms = nullptr;
            if (xkb_keymap_key_get_syms_by_level(keymap_, xkb_code, xkb_state_key_get_layout(xkb_state_, xkb_code),
                                                 level, &syms) > 0) {
                char buffer[16]{};
                if (xkb_keysym_to_utf8(syms[0], buffer, sizeof(buffer)) > 1) text = buffer;
            }
            return text;
        }
        char buffer[64]{};
        if (xkb_state_key_get_utf8(xkb_state_, xkb_code, buffer, sizeof(buffer)) > 0) text = buffer;
        return text;
    }

    void flush_pointer_scroll() {
        if (!scroll_.pending) return;
        const auto pending = scroll_;
        scroll_ = {};
        auto* record = record_of(pointer_focus_surface_);
        if (!record) return;
        Event event;
        event.type = event_type::scroll_wheel;
        fill_pointer(event, *record, last_pointer_x_, last_pointer_y_);
        // Wayland positive vertical axis = scroll down; AppKit positive delta_y = scroll up.
        if (pending.has_discrete_y) {
            event.delta_y = -static_cast<double>(pending.discrete_y);
        } else if (pending.has_value120_y) {
            event.delta_y = -static_cast<double>(pending.value120_y) / 120.0;
        } else if (pending.has_axis_y) {
            event.delta_y = pending.precise ? -pending.axis_y : -(pending.axis_y / 10.0);
        }
        if (pending.has_discrete_x) {
            event.delta_x = -static_cast<double>(pending.discrete_x);
        } else if (pending.has_value120_x) {
            event.delta_x = -static_cast<double>(pending.value120_x) / 120.0;
        } else if (pending.has_axis_x) {
            event.delta_x = pending.precise ? -pending.axis_x : -(pending.axis_x / 10.0);
        }
        event.precise_scrolling = pending.precise;
        deliver(*record, event);
    }

    // ---- Wayland C callbacks ----
    static void on_registry_global(void* data, wl_registry* registry, std::uint32_t name, const char* iface,
                                   std::uint32_t version) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        const auto bind_global = [&](const wl_interface* wl_iface, std::uint32_t max_ver, std::uint32_t& out_ver) -> void* {
            out_ver = std::min(version, max_ver);
            return self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(registry), 0 /* bind */, wl_iface,
                                                  out_ver, 0, name, wl_iface->name, out_ver, nullptr);
        };
        if (std::strcmp(iface, "wl_compositor") == 0 && !self.compositor_) {
            self.compositor_ = reinterpret_cast<wl_compositor*>(
                bind_global(self.api_->wl_compositor_interface, 6, self.compositor_version_));
        } else if (std::strcmp(iface, "wl_subcompositor") == 0 && !self.subcompositor_ &&
                   self.api_->wl_subcompositor_interface && self.api_->wl_subsurface_interface) {
            std::uint32_t v = 0;
            self.subcompositor_ = reinterpret_cast<wl_subcompositor*>(
                bind_global(self.api_->wl_subcompositor_interface, 1, v));
        } else if (std::strcmp(iface, "wl_shm") == 0 && !self.shm_) {
            self.shm_ = reinterpret_cast<wl_shm*>(bind_global(self.api_->wl_shm_interface, 2, self.shm_version_));
            if (self.shm_) {
                static const wl_shm_listener kShmListener = {&WaylandWindowServer::on_shm_format};
                add_listener(*self.api_, self.shm_, kShmListener, &self);
            }
        } else if (std::strcmp(iface, "xdg_wm_base") == 0 && !self.xdg_wm_base_) {
            self.xdg_wm_base_ = reinterpret_cast<xdg_wm_base*>(
                bind_global(&self.api_->ext.xdg_wm_base, 6, self.xdg_wm_base_version_));
            if (self.xdg_wm_base_) {
                static const xdg_wm_base_listener kWmBaseListener = {&WaylandWindowServer::on_xdg_wm_base_ping};
                add_listener(*self.api_, self.xdg_wm_base_, kWmBaseListener, &self);
            }
        } else if (std::strcmp(iface, "zxdg_decoration_manager_v1") == 0 && !self.decoration_manager_) {
            std::uint32_t v = 0;
            self.decoration_manager_ = reinterpret_cast<zxdg_decoration_manager_v1*>(
                bind_global(&self.api_->ext.zxdg_decoration_manager_v1, 1, v));
        } else if (std::strcmp(iface, "wp_fractional_scale_manager_v1") == 0 && !self.fractional_scale_manager_) {
            std::uint32_t v = 0;
            self.fractional_scale_manager_ = reinterpret_cast<wp_fractional_scale_manager_v1*>(
                bind_global(&self.api_->ext.wp_fractional_scale_manager_v1, 1, v));
        } else if (std::strcmp(iface, "wp_viewporter") == 0 && !self.viewporter_) {
            std::uint32_t v = 0;
            self.viewporter_ = reinterpret_cast<wp_viewporter*>(bind_global(&self.api_->ext.wp_viewporter, 1, v));
        } else if (std::strcmp(iface, "zwp_pointer_constraints_v1") == 0 && !self.pointer_constraints_) {
            std::uint32_t v = 0;
            self.pointer_constraints_ = reinterpret_cast<zwp_pointer_constraints_v1*>(
                bind_global(&self.api_->ext.zwp_pointer_constraints_v1, 1, v));
        } else if (std::strcmp(iface, "zwp_relative_pointer_manager_v1") == 0 && !self.relative_pointer_manager_) {
            std::uint32_t v = 0;
            self.relative_pointer_manager_ = reinterpret_cast<zwp_relative_pointer_manager_v1*>(
                bind_global(&self.api_->ext.zwp_relative_pointer_manager_v1, 1, v));
        } else if (std::strcmp(iface, "wl_data_device_manager") == 0 && !self.data_device_manager_) {
            self.data_device_manager_ = reinterpret_cast<wl_data_device_manager*>(
                bind_global(self.api_->wl_data_device_manager_interface, 3, self.data_device_manager_version_));
            self.maybe_create_data_device();
        } else if (std::strcmp(iface, "wl_seat") == 0 && !self.seat_) {
            self.seat_ = reinterpret_cast<wl_seat*>(bind_global(self.api_->wl_seat_interface, 7, self.seat_version_));
            if (self.seat_) {
                static const wl_seat_listener kSeatListener = {
                    &WaylandWindowServer::on_seat_capabilities,
                    &WaylandWindowServer::on_seat_name,
                };
                add_listener(*self.api_, self.seat_, kSeatListener, &self);
                self.maybe_create_data_device();
            }
        } else if (std::strcmp(iface, "wl_output") == 0) {
            std::uint32_t v = 0;
            auto* out_proxy = reinterpret_cast<wl_output*>(bind_global(self.api_->wl_output_interface, 4, v));
            if (out_proxy) {
                auto rec = std::make_unique<OutputRecord>();
                rec->server = &self;
                rec->global_name = name;
                rec->proxy = out_proxy;
                rec->id = self.next_screen_id_++;
                static const wl_output_listener kOutputListener = {
                    &WaylandWindowServer::on_output_geometry,
                    &WaylandWindowServer::on_output_mode,
                    &WaylandWindowServer::on_output_done,
                    &WaylandWindowServer::on_output_scale,
                    &WaylandWindowServer::on_output_name,
                    &WaylandWindowServer::on_output_description,
                };
                add_listener(*self.api_, out_proxy, kOutputListener, rec.get());
                self.outputs_[name] = std::move(rec);
            }
        }
    }

    static void on_registry_global_remove(void* data, wl_registry*, std::uint32_t name) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (const auto it = self.outputs_.find(name); it != self.outputs_.end()) {
            wl_output* proxy = it->second->proxy;
            for (auto& [_, win] : self.windows_) win->entered_outputs.erase(proxy);
            if (proxy) {
                const auto ver = self.api_->proxy_get_version(reinterpret_cast<wl_proxy*>(proxy));
                if (ver >= 3)
                    self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(proxy), 0 /* release */, nullptr, ver,
                                                   kWlMarshalFlagDestroy);
                else
                    self.api_->proxy_destroy(reinterpret_cast<wl_proxy*>(proxy));
            }
            self.outputs_.erase(it);
            self.rebuild_screens(self.initialized_);
        }
    }

    void maybe_create_data_device() {
        if (!data_device_manager_ || !seat_ || data_device_) return;
        data_device_ = reinterpret_cast<wl_data_device*>(api_->proxy_marshal_flags(
            reinterpret_cast<wl_proxy*>(data_device_manager_), 1 /* get_data_device */, api_->wl_data_device_interface,
            data_device_manager_version_, 0, nullptr, seat_));
        if (data_device_) {
            static const wl_data_device_listener kDataDeviceListener = {
                &WaylandWindowServer::on_data_device_offer,
                &WaylandWindowServer::on_data_device_enter,
                &WaylandWindowServer::on_data_device_leave,
                &WaylandWindowServer::on_data_device_motion,
                &WaylandWindowServer::on_data_device_drop,
                &WaylandWindowServer::on_data_device_selection,
            };
            add_listener(*api_, data_device_, kDataDeviceListener, this);
        }
    }

    static void on_shm_format(void* data, wl_shm*, std::uint32_t format) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.shm_formats_.insert(format);
    }

    static void on_buffer_release(void* data, wl_buffer*) {
        static_cast<ShmSlot*>(data)->busy = false;
    }

    static void on_xdg_wm_base_ping(void* data, xdg_wm_base* base, std::uint32_t serial) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(base), 3 /* pong */, nullptr,
                                       self.xdg_wm_base_version_, 0, serial);
        self.api_->display_flush(self.display_);
    }

    static void on_xdg_surface_configure(void* data, xdg_surface* xsurf, std::uint32_t serial) {
        auto& record = *static_cast<WindowRecord*>(data);
        auto& self = *record.server;
        self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(xsurf), 4 /* ack_configure */, nullptr,
                                       self.xdg_wm_base_version_, 0, serial);
        record.configured = true;

        if (record.have_pending_toplevel_configure) {
            record.have_pending_toplevel_configure = false;
            const bool was_fs = record.fullscreen;
            const bool was_resizing = record.resizing;
            record.maximized = record.pending_maximized;
            record.fullscreen = record.pending_fullscreen;
            record.resizing = record.pending_resizing;

            if (record.pending_w > 0 && record.pending_h > 0) {
                const double new_w = static_cast<double>(record.pending_w);
                const double new_h = static_cast<double>(record.pending_h);
                const bool changed = (new_w != record.content.size.width || new_h != record.content.size.height);
                record.content.size = {new_w, new_h};
                self.recompute_window_pixels(record);
                self.update_registered_surface(record);
                if (changed) {
                    Event ev = self.notification(record, Notification::resized);
                    ev.rect = record.content;
                    self.deliver(record, ev);
                }
            }
            if (record.fullscreen != was_fs) {
                self.deliver(record, self.notification(record, record.fullscreen ? Notification::entered_full_screen
                                                                                 : Notification::exited_full_screen));
            }
            if (record.resizing != was_resizing) {
                self.deliver(record, self.notification(record, record.resizing ? Notification::live_resize_started
                                                                               : Notification::live_resize_ended));
            }
        }

        if (record.pending_bitmap) {
            auto saved = std::move(*record.pending_bitmap);
            record.pending_bitmap.reset();
            BitmapView view{saved.width, saved.height, static_cast<std::size_t>(saved.width) * 4u, saved.bgra.data()};
            try {
                self.present_bitmap_now(record, view, saved.rect);
            } catch (...) {
                if (!self.pending_exception_) self.pending_exception_ = std::current_exception();
            }
        }
        self.api_->display_flush(self.display_);
    }

    static void on_xdg_toplevel_configure(void* data, xdg_toplevel*, std::int32_t width, std::int32_t height,
                                          wl_array* states) {
        auto& record = *static_cast<WindowRecord*>(data);
        record.pending_w = width;
        record.pending_h = height;
        record.pending_maximized = false;
        record.pending_fullscreen = false;
        record.pending_resizing = false;
        record.pending_activated = false;
        if (states && states->data) {
            const auto* begin = static_cast<const std::uint32_t*>(states->data);
            const std::size_t count = states->size / sizeof(std::uint32_t);
            for (std::size_t i = 0; i < count; ++i) {
                if (begin[i] == kXdgToplevelStateMaximized) record.pending_maximized = true;
                else if (begin[i] == kXdgToplevelStateFullscreen) record.pending_fullscreen = true;
                else if (begin[i] == kXdgToplevelStateResizing) record.pending_resizing = true;
                else if (begin[i] == kXdgToplevelStateActivated) record.pending_activated = true;
            }
        }
        record.have_pending_toplevel_configure = true;
    }

    static void on_xdg_toplevel_close(void* data, xdg_toplevel*) {
        auto& record = *static_cast<WindowRecord*>(data);
        record.server->deliver(record, record.server->notification(record, Notification::close_requested));
    }

    static void on_xdg_toplevel_configure_bounds(void*, xdg_toplevel*, std::int32_t, std::int32_t) {}
    static void on_xdg_toplevel_wm_capabilities(void*, xdg_toplevel*, wl_array*) {}
    static void on_decoration_configure(void*, zxdg_toplevel_decoration_v1*, std::uint32_t) {}

    static void on_surface_enter(void* data, wl_surface*, wl_output* output) {
        auto& record = *static_cast<WindowRecord*>(data);
        record.entered_outputs.insert(output);
        record.server->refresh_window_scale(record, record.server->initialized_);
    }

    static void on_surface_leave(void* data, wl_surface*, wl_output* output) {
        auto& record = *static_cast<WindowRecord*>(data);
        record.entered_outputs.erase(output);
        record.server->refresh_window_scale(record, record.server->initialized_);
    }

    static void on_surface_preferred_buffer_scale(void* data, wl_surface*, std::int32_t factor) {
        auto& record = *static_cast<WindowRecord*>(data);
        if (factor >= 1) {
            record.preferred_buffer_scale = factor;
            record.server->refresh_window_scale(record, record.server->initialized_);
        }
    }

    static void on_surface_preferred_buffer_transform(void*, wl_surface*, std::uint32_t) {}

    static void on_fractional_preferred_scale(void* data, wp_fractional_scale_v1*, std::uint32_t scale120) {
        auto& record = *static_cast<WindowRecord*>(data);
        if (scale120 >= 120u) {
            record.fractional_scale = static_cast<double>(scale120) / 120.0;
            record.server->refresh_window_scale(record, record.server->initialized_);
        }
    }

    // ---- wl_output callbacks ----
    static void on_output_geometry(void* data, wl_output*, std::int32_t x, std::int32_t y, std::int32_t phys_w,
                                   std::int32_t phys_h, std::int32_t, const char* make, const char* model,
                                   std::int32_t transform) {
        auto& out = *static_cast<OutputRecord*>(data);
        out.x = x;
        out.y = y;
        out.phys_w = phys_w;
        out.phys_h = phys_h;
        out.make = make ? make : "";
        out.model = model ? model : "";
        out.transform = transform;
    }

    static void on_output_mode(void* data, wl_output*, std::uint32_t flags, std::int32_t width, std::int32_t height,
                               std::int32_t refresh) {
        auto& out = *static_cast<OutputRecord*>(data);
        if ((flags & kWlOutputModeCurrent) || !out.have_mode) {
            out.pixel_w = width;
            out.pixel_h = height;
            out.refresh_mhz = refresh;
            out.have_mode = true;
        }
    }

    static void on_output_done(void* data, wl_output*) {
        auto& out = *static_cast<OutputRecord*>(data);
        out.done = true;
        out.server->rebuild_screens(out.server->initialized_);
    }

    static void on_output_scale(void* data, wl_output*, std::int32_t factor) {
        auto& out = *static_cast<OutputRecord*>(data);
        out.scale = std::max<std::int32_t>(1, factor);
    }

    static void on_output_name(void* data, wl_output*, const char* name) {
        static_cast<OutputRecord*>(data)->name = name ? name : "";
    }

    static void on_output_description(void* data, wl_output*, const char* desc) {
        static_cast<OutputRecord*>(data)->description = desc ? desc : "";
    }

    // ---- wl_seat / wl_pointer / wl_keyboard callbacks ----
    static void on_seat_capabilities(void* data, wl_seat* seat, std::uint32_t caps) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        const bool has_pointer = (caps & kWlSeatCapabilityPointer) != 0;
        const bool has_keyboard = (caps & kWlSeatCapabilityKeyboard) != 0;

        if (has_pointer && !self.pointer_) {
            self.pointer_ = reinterpret_cast<wl_pointer*>(self.api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(seat), 0 /* get_pointer */, self.api_->wl_pointer_interface,
                self.seat_version_, 0, nullptr));
            if (self.pointer_) {
                static const wl_pointer_listener kPointerListener = {
                    &WaylandWindowServer::on_pointer_enter,
                    &WaylandWindowServer::on_pointer_leave,
                    &WaylandWindowServer::on_pointer_motion,
                    &WaylandWindowServer::on_pointer_button,
                    &WaylandWindowServer::on_pointer_axis,
                    &WaylandWindowServer::on_pointer_frame,
                    &WaylandWindowServer::on_pointer_axis_source,
                    &WaylandWindowServer::on_pointer_axis_stop,
                    &WaylandWindowServer::on_pointer_axis_discrete,
                    &WaylandWindowServer::on_pointer_axis_value120,
                    &WaylandWindowServer::on_pointer_axis_relative_direction,
                };
                add_listener(*self.api_, self.pointer_, kPointerListener, &self);
            }
        } else if (!has_pointer && self.pointer_) {
            self.destroy_pointer_constraints();
            self.destroy_relative_pointer();
            if (self.seat_version_ >= 3)
                self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.pointer_), 1 /* release */, nullptr,
                                               self.seat_version_, kWlMarshalFlagDestroy);
            else
                self.api_->proxy_destroy(reinterpret_cast<wl_proxy*>(self.pointer_));
            self.pointer_ = nullptr;
            self.pointer_focus_surface_ = nullptr;
        }

        if (has_keyboard && !self.keyboard_) {
            self.keyboard_ = reinterpret_cast<wl_keyboard*>(self.api_->proxy_marshal_flags(
                reinterpret_cast<wl_proxy*>(seat), 1 /* get_keyboard */, self.api_->wl_keyboard_interface,
                self.seat_version_, 0, nullptr));
            if (self.keyboard_) {
                static const wl_keyboard_listener kKeyboardListener = {
                    &WaylandWindowServer::on_keyboard_keymap,
                    &WaylandWindowServer::on_keyboard_enter,
                    &WaylandWindowServer::on_keyboard_leave,
                    &WaylandWindowServer::on_keyboard_key,
                    &WaylandWindowServer::on_keyboard_modifiers,
                    &WaylandWindowServer::on_keyboard_repeat_info,
                };
                add_listener(*self.api_, self.keyboard_, kKeyboardListener, &self);
            }
        } else if (!has_keyboard && self.keyboard_) {
            if (self.seat_version_ >= 3)
                self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.keyboard_), 0 /* release */, nullptr,
                                               self.seat_version_, kWlMarshalFlagDestroy);
            else
                self.api_->proxy_destroy(reinterpret_cast<wl_proxy*>(self.keyboard_));
            self.keyboard_ = nullptr;
            self.keyboard_focus_surface_ = nullptr;
        }
    }

    static void on_seat_name(void*, wl_seat*, const char*) {}

    static void on_pointer_enter(void* data, wl_pointer*, std::uint32_t serial, wl_surface* surface, wl_fixed_t fx,
                                 wl_fixed_t fy) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        self.pointer_enter_serial_ = serial;
        self.pointer_focus_surface_ = surface;
        const double sx = wl_fixed_to_double(fx);
        const double sy = wl_fixed_to_double(fy);
        self.last_pointer_x_ = sx;
        self.last_pointer_y_ = sy;
        self.have_last_pointer_ = true;
        self.apply_cursor();

        if (auto* record = self.record_of(surface)) {
            record->mouse_inside = true;
            Event ev;
            ev.type = event_type::mouse_entered;
            self.fill_pointer(ev, *record, sx, sy);
            self.last_screen_mouse_ = ev.screen_location;
            self.deliver(*record, ev);
        }
    }

    static void on_pointer_leave(void* data, wl_pointer*, std::uint32_t serial, wl_surface* surface) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        if (self.pointer_focus_surface_ == surface) {
            self.pointer_focus_surface_ = nullptr;
            self.have_last_pointer_ = false;
        }
        if (auto* record = self.record_of(surface)) {
            if (record->mouse_inside) {
                record->mouse_inside = false;
                Event ev;
                ev.type = event_type::mouse_exited;
                self.fill_pointer(ev, *record, self.last_pointer_x_, self.last_pointer_y_);
                self.deliver(*record, ev);
            }
        }
    }

    static void on_pointer_motion(void* data, wl_pointer*, std::uint32_t, wl_fixed_t fx, wl_fixed_t fy) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        auto* record = self.record_of(self.pointer_focus_surface_);
        if (!record) return;
        const double sx = wl_fixed_to_double(fx);
        const double sy = wl_fixed_to_double(fy);
        if (self.relative_mode_ && self.relative_pointer_) {
            self.last_pointer_x_ = sx;
            self.last_pointer_y_ = sy;
            self.have_last_pointer_ = true;
            return;
        }
        Event ev;
        if (self.buttons_ & 1ULL) { ev.type = event_type::left_mouse_dragged; ev.button_number = 0; }
        else if (self.buttons_ & 2ULL) { ev.type = event_type::right_mouse_dragged; ev.button_number = 1; }
        else if (self.buttons_) { ev.type = event_type::other_mouse_dragged; ev.button_number = 2; }
        else ev.type = event_type::mouse_moved;

        const double dx = self.have_last_pointer_ ? (sx - self.last_pointer_x_) : 0.0;
        const double dy = self.have_last_pointer_ ? (sy - self.last_pointer_y_) : 0.0;
        self.last_pointer_x_ = sx;
        self.last_pointer_y_ = sy;
        self.have_last_pointer_ = true;
        if (ev.type == event_type::mouse_moved && !record->accepts_mouse_moved) return;

        self.fill_pointer(ev, *record, sx, sy);
        self.last_screen_mouse_ = ev.screen_location;
        ev.delta_x = dx;
        ev.delta_y = dy;
        ev.pressure = (self.buttons_ & 1ULL) ? 1.0f : 0.0f;
        self.deliver(*record, ev);
    }

    static void on_pointer_button(void* data, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t button,
                                  std::uint32_t state) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        if (state == kWlPointerButtonStatePressed) self.last_button_serial_ = serial;
        auto* record = self.record_of(self.pointer_focus_surface_);
        if (!record) return;

        std::int64_t number = 0;
        switch (button) {
        case kBtnLeft: number = 0; break;
        case kBtnRight: number = 1; break;
        case kBtnMiddle: number = 2; break;
        case kBtnSide: number = 3; break;
        case kBtnExtra: number = 4; break;
        case kBtnForward: number = 5; break;
        case kBtnBack: number = 6; break;
        case kBtnTask: number = 7; break;
        default: number = button >= kBtnLeft ? static_cast<std::int64_t>(button - kBtnLeft) : 0; break;
        }
        const bool down = (state == kWlPointerButtonStatePressed);
        if (number >= 0 && number < 64) {
            if (down) self.buttons_ |= (1ULL << number);
            else self.buttons_ &= ~(1ULL << number);
        }
        Event ev;
        if (number == 0) ev.type = down ? event_type::left_mouse_down : event_type::left_mouse_up;
        else if (number == 1) ev.type = down ? event_type::right_mouse_down : event_type::right_mouse_up;
        else ev.type = down ? event_type::other_mouse_down : event_type::other_mouse_up;

        self.fill_pointer(ev, *record, self.last_pointer_x_, self.last_pointer_y_);
        self.last_screen_mouse_ = ev.screen_location;
        ev.button_number = number;
        if (down) {
            const double now = ev.timestamp;
            const bool again = number == self.last_click_button_ &&
                               (now - self.last_click_time_) <= self.double_click_interval() &&
                               std::abs(self.last_pointer_x_ - self.last_click_x_) <= 4.0 &&
                               std::abs(self.last_pointer_y_ - self.last_click_y_) <= 4.0;
            self.click_count_ = again ? self.click_count_ + 1 : 1;
            self.last_click_button_ = number;
            self.last_click_time_ = now;
            self.last_click_x_ = self.last_pointer_x_;
            self.last_click_y_ = self.last_pointer_y_;
        }
        ev.click_count = self.click_count_;
        ev.pressure = down ? 1.0f : 0.0f;
        self.deliver(*record, ev);
    }

    static void on_pointer_axis(void* data, wl_pointer*, std::uint32_t, std::uint32_t axis, wl_fixed_t value) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.scroll_.pending = true;
        if (axis == kWlPointerAxisVertical) {
            self.scroll_.has_axis_y = true;
            self.scroll_.axis_y += wl_fixed_to_double(value);
        } else if (axis == kWlPointerAxisHorizontal) {
            self.scroll_.has_axis_x = true;
            self.scroll_.axis_x += wl_fixed_to_double(value);
        }
        if (self.seat_version_ < 5) self.flush_pointer_scroll();
    }

    static void on_pointer_frame(void* data, wl_pointer*) {
        static_cast<WaylandWindowServer*>(data)->flush_pointer_scroll();
    }

    static void on_pointer_axis_source(void* data, wl_pointer*, std::uint32_t source) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.scroll_.precise = (source == kWlPointerAxisSourceFinger || source == kWlPointerAxisSourceContinuous);
    }

    static void on_pointer_axis_stop(void*, wl_pointer*, std::uint32_t, std::uint32_t) {}

    static void on_pointer_axis_discrete(void* data, wl_pointer*, std::uint32_t axis, std::int32_t discrete) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.scroll_.pending = true;
        if (axis == kWlPointerAxisVertical) {
            self.scroll_.has_discrete_y = true;
            self.scroll_.discrete_y += discrete;
        } else if (axis == kWlPointerAxisHorizontal) {
            self.scroll_.has_discrete_x = true;
            self.scroll_.discrete_x += discrete;
        }
    }

    static void on_pointer_axis_value120(void* data, wl_pointer*, std::uint32_t axis, std::int32_t value120) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.scroll_.pending = true;
        if (axis == kWlPointerAxisVertical) {
            self.scroll_.has_value120_y = true;
            self.scroll_.value120_y += value120;
        } else if (axis == kWlPointerAxisHorizontal) {
            self.scroll_.has_value120_x = true;
            self.scroll_.value120_x += value120;
        }
    }

    static void on_pointer_axis_relative_direction(void*, wl_pointer*, std::uint32_t, std::uint32_t) {}

    static void on_pointer_confined(void*, zwp_confined_pointer_v1*) {}
    static void on_pointer_unconfined(void*, zwp_confined_pointer_v1*) {}
    static void on_pointer_locked(void*, zwp_locked_pointer_v1*) {}
    static void on_pointer_unlocked(void*, zwp_locked_pointer_v1*) {}

    static void on_relative_motion(void* data, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, wl_fixed_t,
                                   wl_fixed_t, wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (!self.relative_mode_) return;
        auto* target = self.constraint_target_window();
        if (!target) return;
        const double dx = wl_fixed_to_double(dx_unaccel);
        const double dy = wl_fixed_to_double(dy_unaccel);
        if (dx == 0.0 && dy == 0.0) return;
        Event ev;
        if (self.buttons_ & 1ULL) { ev.type = event_type::left_mouse_dragged; ev.button_number = 0; }
        else if (self.buttons_ & 2ULL) { ev.type = event_type::right_mouse_dragged; ev.button_number = 1; }
        else if (self.buttons_) { ev.type = event_type::other_mouse_dragged; ev.button_number = 2; }
        else ev.type = event_type::mouse_moved;
        if (ev.type == event_type::mouse_moved && !target->accepts_mouse_moved) return;
        self.fill_pointer(ev, *target, self.last_pointer_x_, self.last_pointer_y_);
        ev.delta_x = dx;
        ev.delta_y = dy;
        ev.pressure = (self.buttons_ & 1ULL) ? 1.0f : 0.0f;
        self.deliver(*target, ev);
    }

    static void on_keyboard_keymap(void* data, wl_keyboard*, std::uint32_t format, std::int32_t fd, std::uint32_t size) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (format != kWlKeyboardKeymapFormatXkbV1 || size == 0 || fd < 0) {
            if (fd >= 0) ::close(fd);
            return;
        }
        void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED) return;

        if (!self.xkb_context_) self.xkb_context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (self.xkb_context_) {
            const auto* str = static_cast<const char*>(mapped);
            const std::size_t len = ::strnlen(str, size);
            if (auto* map = xkb_keymap_new_from_buffer(self.xkb_context_, str, len, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS)) {
                const bool had_keymap = (self.keymap_ != nullptr);
                if (self.xkb_state_) xkb_state_unref(self.xkb_state_);
                if (self.keymap_) xkb_keymap_unref(self.keymap_);
                self.keymap_ = map;
                self.xkb_state_ = xkb_state_new(self.keymap_);
                if (self.compose_state_) xkb_compose_state_reset(self.compose_state_);
                if (had_keymap && self.initialized_) self.deliver_application(Notification::keyboard_layout_changed);
            }
        }
        ::munmap(mapped, size);
    }

    static void on_keyboard_enter(void* data, wl_keyboard*, std::uint32_t serial, wl_surface* surface, wl_array* keys) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        self.keyboard_focus_surface_ = surface;
        self.held_keys_.clear();
        if (keys && keys->data) {
            const auto* k = static_cast<const std::uint32_t*>(keys->data);
            const std::size_t count = keys->size / sizeof(std::uint32_t);
            for (std::size_t i = 0; i < count; ++i) self.held_keys_.insert(k[i]);
        }
        if (auto* record = self.record_of(surface)) {
            if (self.key_window_ != record->id) {
                const bool was_inactive = (self.key_window_ == 0);
                self.key_window_ = record->id;
                if (self.relative_mode_ || self.confine_window_ == record->id) self.update_pointer_constraints();
                if (was_inactive) self.deliver_application(Notification::application_activated);
                self.deliver(*record, self.notification(*record, Notification::became_key));
            }
        }
    }

    static void on_keyboard_leave(void* data, wl_keyboard*, std::uint32_t serial, wl_surface* surface) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        if (self.keyboard_focus_surface_ == surface) self.keyboard_focus_surface_ = nullptr;
        self.held_keys_.clear();
        if (auto* record = self.record_of(surface)) {
            if (record->marked_text) {
                if (self.compose_state_ && self.compose_window_ == record->id) {
                    xkb_compose_state_reset(self.compose_state_);
                    self.compose_window_ = 0;
                }
                record->marked_text = false;
                record->compose_marked.clear();
                Event unmark;
                unmark.kind = EventKind::text;
                unmark.window = record->id;
                unmark.owner = record->owner;
                unmark.timestamp = gui::monotonic_seconds();
                unmark.marked = true;
                self.deliver(*record, unmark);
            }
            if (self.key_window_ == record->id) {
                self.key_window_ = 0;
                self.deliver(*record, self.notification(*record, Notification::resigned_key));
                self.deliver_application(Notification::application_deactivated);
            }
        }
    }

    static void on_keyboard_key(void* data, wl_keyboard*, std::uint32_t serial, std::uint32_t, std::uint32_t evdev,
                                std::uint32_t state) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        auto* record = self.record_of(self.keyboard_focus_surface_);
        const auto code = mac_key_code(evdev);
        const xkb_keycode_t xkb_code = evdev + 8u;
        const bool down = (state == kWlKeyboardKeyStatePressed || state == kWlKeyboardKeyStateRepeated);
        const bool repeat = (state == kWlKeyboardKeyStateRepeated) || (down && self.held_keys_.count(evdev) != 0);
        const xkb_keysym_t sym = self.xkb_state_ ? xkb_state_key_get_one_sym(self.xkb_state_, xkb_code) : XKB_KEY_NoSymbol;
        if (!record || code == kNoKey) {
            if (down) self.held_keys_.insert(evdev);
            else self.held_keys_.erase(evdev);
            return;
        }

        // XKB compose / dead keys -> EventKind::text
        if (down && !is_modifier_key(code) && record->text_input_enabled && self.compose_state_ &&
            sym != XKB_KEY_NoSymbol && !(self.modifiers_ & (modifier::command | modifier::control))) {
            if (self.compose_window_ != record->id) {
                if (self.compose_window_ != 0) xkb_compose_state_reset(self.compose_state_);
                self.compose_window_ = record->id;
            }
            const auto prev_status = xkb_compose_state_get_status(self.compose_state_);
            if (xkb_compose_state_feed(self.compose_state_, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
                const auto status = xkb_compose_state_get_status(self.compose_state_);
                if (status == XKB_COMPOSE_COMPOSING) {
                    std::string preview = dead_key_preview(sym);
                    if (preview.empty())
                        preview = record->compose_marked.empty() ? std::string("\xc2\xb7") : record->compose_marked;
                    record->marked_text = true;
                    record->compose_marked = preview;
                    self.held_keys_.insert(evdev);
                    Event text_event;
                    text_event.kind = EventKind::text;
                    text_event.window = record->id;
                    text_event.owner = record->owner;
                    text_event.timestamp = gui::monotonic_seconds();
                    text_event.modifier_flags = self.modifiers_;
                    text_event.text = preview;
                    text_event.marked = true;
                    text_event.selection_location = 0;
                    text_event.selection_length = utf16_units(preview);
                    self.deliver(*record, text_event);
                    return;
                }
                if (status == XKB_COMPOSE_COMPOSED) {
                    char buffer[64]{};
                    std::string composed;
                    if (xkb_compose_state_get_utf8(self.compose_state_, buffer, sizeof(buffer)) > 0) {
                        composed = buffer;
                    } else {
                        const xkb_keysym_t out_sym = xkb_compose_state_get_one_sym(self.compose_state_);
                        if (out_sym != XKB_KEY_NoSymbol && xkb_keysym_to_utf8(out_sym, buffer, sizeof(buffer)) > 1)
                            composed = buffer;
                    }
                    xkb_compose_state_reset(self.compose_state_);
                    record->marked_text = false;
                    record->compose_marked.clear();
                    self.held_keys_.insert(evdev);
                    if (!composed.empty()) {
                        Event text_event;
                        text_event.kind = EventKind::text;
                        text_event.window = record->id;
                        text_event.owner = record->owner;
                        text_event.timestamp = gui::monotonic_seconds();
                        text_event.modifier_flags = self.modifiers_;
                        text_event.text = std::move(composed);
                        text_event.marked = false;
                        self.deliver(*record, text_event);
                    }
                    return;
                }
                if (status == XKB_COMPOSE_CANCELLED) {
                    xkb_compose_state_reset(self.compose_state_);
                    self.held_keys_.insert(evdev);
                    if (record->marked_text || prev_status == XKB_COMPOSE_COMPOSING) {
                        record->marked_text = false;
                        record->compose_marked.clear();
                        Event text_event;
                        text_event.kind = EventKind::text;
                        text_event.window = record->id;
                        text_event.owner = record->owner;
                        text_event.timestamp = gui::monotonic_seconds();
                        text_event.modifier_flags = self.modifiers_;
                        text_event.marked = true;
                        self.deliver(*record, text_event);
                    }
                    return;
                }
            }
        }

        Event ev;
        ev.window = record->id;
        ev.owner = record->owner;
        ev.timestamp = gui::monotonic_seconds();
        ev.modifier_flags = self.modifiers_;
        ev.key_code = code;
        if (is_modifier_key(code)) {
            ev.type = event_type::flags_changed;
        } else {
            ev.type = down ? event_type::key_down : event_type::key_up;
            ev.is_repeat = repeat;
            ev.characters = self.key_characters(xkb_code, code, false);
            ev.characters_ignoring_modifiers = self.key_characters(xkb_code, code, true);
        }
        if (down) self.held_keys_.insert(evdev);
        else self.held_keys_.erase(evdev);
        self.deliver(*record, ev);
    }

    static void on_keyboard_modifiers(void* data, wl_keyboard*, std::uint32_t serial, std::uint32_t depressed,
                                      std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.last_serial_ = serial;
        if (self.xkb_state_) xkb_state_update_mask(self.xkb_state_, depressed, latched, locked, 0, 0, group);
        self.update_modifiers();
    }

    static void on_keyboard_repeat_info(void* data, wl_keyboard*, std::int32_t rate, std::int32_t delay) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (delay > 0) self.key_repeat_delay_ = static_cast<double>(delay) / 1000.0;
        if (rate > 0) self.key_repeat_interval_ = 1.0 / static_cast<double>(rate);
    }

    // ---- wl_data_device / wl_data_offer / wl_data_source callbacks ----
    static void on_data_offer_mime(void* data, wl_data_offer*, const char* mime_type) {
        if (mime_type) static_cast<DataOfferRecord*>(data)->mime_types.emplace_back(mime_type);
    }

    static void on_data_offer_source_actions(void* data, wl_data_offer*, std::uint32_t actions) {
        static_cast<DataOfferRecord*>(data)->source_actions = actions;
    }

    static void on_data_offer_action(void* data, wl_data_offer*, std::uint32_t action) {
        static_cast<DataOfferRecord*>(data)->selected_action = action;
    }

    static void on_data_device_offer(void* data, wl_data_device*, wl_data_offer* offer) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (!offer) return;
        auto rec = std::make_unique<DataOfferRecord>();
        rec->server = &self;
        rec->proxy = offer;
        static const wl_data_offer_listener kOfferListener = {
            &WaylandWindowServer::on_data_offer_mime,
            &WaylandWindowServer::on_data_offer_source_actions,
            &WaylandWindowServer::on_data_offer_action,
        };
        add_listener(*self.api_, offer, kOfferListener, rec.get());
        self.pending_offers_[offer] = std::move(rec);
    }

    static void on_data_device_enter(void* data, wl_data_device*, std::uint32_t serial, wl_surface* surface,
                                     wl_fixed_t fx, wl_fixed_t fy, wl_data_offer* offer) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.clear_dnd_offer();
        self.dnd_.serial = serial;
        if (offer) {
            if (const auto it = self.pending_offers_.find(offer); it != self.pending_offers_.end()) {
                self.dnd_.offer = std::move(it->second);
                self.pending_offers_.erase(it);
            }
        }
        auto* record = self.record_of(surface);
        if (!record || !self.dnd_.offer) {
            if (self.dnd_.offer) {
                self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.dnd_.offer->proxy), 0 /* accept */,
                                               nullptr, self.data_device_manager_version_, 0, serial, nullptr);
            }
            return;
        }
        self.dnd_.active = true;
        self.dnd_.window = record->id;
        self.dnd_.surface = surface;
        self.dnd_.x = wl_fixed_to_double(fx);
        self.dnd_.y = wl_fixed_to_double(fy);

        if (has_mime(*self.dnd_.offer, "text/uri-list")) {
            self.dnd_.chosen_mime = "text/uri-list";
            self.dnd_.is_uri_list = true;
        } else {
            for (const char* m : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"}) {
                if (has_mime(*self.dnd_.offer, m)) {
                    self.dnd_.chosen_mime = m;
                    self.dnd_.is_uri_list = false;
                    break;
                }
            }
        }

        if (!record->accepts_file_drops || self.dnd_.chosen_mime.empty()) {
            self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.dnd_.offer->proxy), 0 /* accept */,
                                           nullptr, self.data_device_manager_version_, 0, serial, nullptr);
            self.api_->display_flush(self.display_);
            return;
        }

        const std::uint64_t source_ops = wl_actions_to_drag_ops(self.dnd_.offer->source_actions);
        Event ev = self.notification(*record, Notification::drag_entered);
        ev.location = {self.dnd_.x, record->content.size.height - self.dnd_.y};
        ev.screen_location = {record->content.origin.x + self.dnd_.x,
                              record->content.origin.y + (record->content.size.height - self.dnd_.y)};
        ev.modifier_flags = self.modifiers_;
        ev.drag_operations = source_ops;
        self.dnd_.entered_delivered = true;
        self.deliver(*record, ev);

        std::uint64_t accepted_ops = drag_operation::none;
        if (record->sink) {
            try {
                accepted_ops = record->sink->drag_operation(record->id);
            } catch (...) {
                if (!self.pending_exception_) self.pending_exception_ = std::current_exception();
            }
        }
        const auto [wl_mask, wl_pref] = drag_ops_to_wl_actions(source_ops & accepted_ops);
        self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.dnd_.offer->proxy), 0 /* accept */, nullptr,
                                       self.data_device_manager_version_, 0, serial,
                                       wl_mask != kWlDndActionNone ? self.dnd_.chosen_mime.c_str() : nullptr);
        if (self.data_device_manager_version_ >= 3) {
            self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.dnd_.offer->proxy), 4 /* set_actions */,
                                           nullptr, self.data_device_manager_version_, 0, wl_mask, wl_pref);
        }
        self.api_->display_flush(self.display_);
    }

    static void on_data_device_leave(void* data, wl_data_device*) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (self.dnd_.active && self.dnd_.entered_delivered) {
            if (auto* record = self.record_of(self.dnd_.surface)) {
                Event ev = self.notification(*record, Notification::drag_exited);
                ev.location = {self.dnd_.x, record->content.size.height - self.dnd_.y};
                self.deliver(*record, ev);
            }
        }
        self.clear_dnd_offer();
    }

    static void on_data_device_motion(void* data, wl_data_device*, std::uint32_t, wl_fixed_t fx, wl_fixed_t fy) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (!self.dnd_.active || !self.dnd_.offer) return;
        auto* record = self.record_of(self.dnd_.surface);
        if (!record || !record->accepts_file_drops || self.dnd_.chosen_mime.empty()) return;
        self.dnd_.x = wl_fixed_to_double(fx);
        self.dnd_.y = wl_fixed_to_double(fy);
        const std::uint64_t source_ops = wl_actions_to_drag_ops(self.dnd_.offer->source_actions);
        Event ev = self.notification(*record, Notification::drag_updated);
        ev.location = {self.dnd_.x, record->content.size.height - self.dnd_.y};
        ev.screen_location = {record->content.origin.x + self.dnd_.x,
                              record->content.origin.y + (record->content.size.height - self.dnd_.y)};
        ev.modifier_flags = self.modifiers_;
        ev.drag_operations = source_ops;
        self.deliver(*record, ev);
    }

    static void on_data_device_drop(void* data, wl_data_device*) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (!self.dnd_.active || !self.dnd_.offer) return;
        auto* record = self.record_of(self.dnd_.surface);
        if (record && record->accepts_file_drops && !self.dnd_.chosen_mime.empty()) {
            if (const auto bytes = self.receive_offer(self.dnd_.offer->proxy, self.dnd_.chosen_mime.c_str())) {
                const std::string_view raw(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                Event ev = self.notification(*record, Notification::files_dropped);
                ev.location = {self.dnd_.x, record->content.size.height - self.dnd_.y};
                ev.screen_location = {record->content.origin.x + self.dnd_.x,
                                      record->content.origin.y + (record->content.size.height - self.dnd_.y)};
                ev.modifier_flags = self.modifiers_;
                ev.drag_operations = wl_actions_to_drag_ops(self.dnd_.offer->source_actions);
                if (self.dnd_.is_uri_list) ev.paths = parse_uri_list(raw);
                else ev.text.assign(raw);
                if (!ev.paths.empty() || !ev.text.empty()) self.deliver(*record, ev);
            }
            if (self.data_device_manager_version_ >= 3) {
                self.api_->proxy_marshal_flags(reinterpret_cast<wl_proxy*>(self.dnd_.offer->proxy), 3 /* finish */,
                                               nullptr, self.data_device_manager_version_, 0);
                self.api_->display_flush(self.display_);
            }
        }
        self.clear_dnd_offer();
    }

    static void on_data_device_selection(void* data, wl_data_device*, wl_data_offer* offer) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        self.clear_selection_offer();
        if (offer) {
            if (const auto it = self.pending_offers_.find(offer); it != self.pending_offers_.end()) {
                self.selection_offer_ = std::move(it->second);
                self.pending_offers_.erase(it);
            }
        }
        if (!self.owns_clipboard_) ++self.clipboard_changes_;
    }

    static void on_data_source_target(void*, wl_data_source*, const char*) {}

    static void on_data_source_send(void* data, wl_data_source*, const char* mime_type, std::int32_t fd) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (fd < 0) return;
        const std::uint8_t* ptr = nullptr;
        std::size_t len = 0;
        if (mime_type && std::strcmp(mime_type, "image/png") == 0 && !self.clipboard_png_.empty()) {
            ptr = self.clipboard_png_.data();
            len = self.clipboard_png_.size();
        } else if (self.clipboard_text_) {
            ptr = reinterpret_cast<const std::uint8_t*>(self.clipboard_text_->data());
            len = self.clipboard_text_->size();
        }
        while (len > 0) {
            const ssize_t written = ::write(fd, ptr, len);
            if (written > 0) {
                ptr += written;
                len -= static_cast<std::size_t>(written);
            } else if (written < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ::close(fd);
    }

    static void on_data_source_cancelled(void* data, wl_data_source* source) {
        auto& self = *static_cast<WaylandWindowServer*>(data);
        if (self.clipboard_source_ == source) {
            self.destroy_clipboard_source();
            ++self.clipboard_changes_;
        }
    }

    static void on_data_source_dnd_drop_performed(void*, wl_data_source*) {}
    static void on_data_source_dnd_finished(void*, wl_data_source*) {}
    static void on_data_source_action(void*, wl_data_source*, std::uint32_t) {}

    // ---- State ----
    const WlClientApi* api_{};
    const WlCursorApi* cursor_api_{};
    wl_display* display_{};
    wl_registry* registry_{};
    wl_compositor* compositor_{};
    wl_subcompositor* subcompositor_{};
    wl_shm* shm_{};
    xdg_wm_base* xdg_wm_base_{};
    zxdg_decoration_manager_v1* decoration_manager_{};
    wp_fractional_scale_manager_v1* fractional_scale_manager_{};
    wp_viewporter* viewporter_{};
    zwp_pointer_constraints_v1* pointer_constraints_{};
    zwp_relative_pointer_manager_v1* relative_pointer_manager_{};
    wl_data_device_manager* data_device_manager_{};
    wl_data_device* data_device_{};
    wl_seat* seat_{};
    wl_pointer* pointer_{};
    wl_keyboard* keyboard_{};

    std::uint32_t compositor_version_{1};
    std::uint32_t shm_version_{1};
    std::uint32_t xdg_wm_base_version_{1};
    std::uint32_t data_device_manager_version_{1};
    std::uint32_t seat_version_{1};
    std::set<std::uint32_t> shm_formats_;
    bool register_active_{true};
    bool failed_{};
    bool initialized_{};

    // Outputs & screens.
    std::map<std::uint32_t, std::unique_ptr<OutputRecord>> outputs_;
    std::vector<OutputRecord*> ordered_outputs_;
    std::vector<ScreenInfo> screens_;
    ScreenId next_screen_id_{1};

    // Windows.
    std::map<WindowId, std::unique_ptr<WindowRecord>> windows_;
    std::map<wl_surface*, WindowRecord*> by_surface_;
    std::vector<std::pair<WindowId, Rect>> invalidations_;
    std::shared_ptr<WindowEventSink> application_sink_;
    WindowId next_window_{1};
    WindowId key_window_{};
    wl_surface* keyboard_focus_surface_{};
    wl_surface* pointer_focus_surface_{};
    std::exception_ptr pending_exception_;

    // Input state.
    std::uint32_t last_serial_{};
    std::uint32_t last_button_serial_{};
    std::uint32_t pointer_enter_serial_{};
    std::uint64_t modifiers_{}, buttons_{};
    std::set<std::uint32_t> held_keys_;
    double last_pointer_x_{}, last_pointer_y_{};
    bool have_last_pointer_{};
    Point last_screen_mouse_{};
    std::int64_t click_count_{}, last_click_button_{-1};
    double last_click_time_{};
    double last_click_x_{}, last_click_y_{};
    double key_repeat_delay_{0.5};
    double key_repeat_interval_{1.0 / 30.0};

    struct PendingScroll {
        bool pending{};
        bool precise{};
        bool has_axis_x{}, has_axis_y{};
        bool has_discrete_x{}, has_discrete_y{};
        bool has_value120_x{}, has_value120_y{};
        double axis_x{}, axis_y{};
        std::int32_t discrete_x{}, discrete_y{};
        std::int32_t value120_x{}, value120_y{};
    } scroll_;

    // Cursors & pointer constraints.
    wl_surface* cursor_surface_{};
    wl_cursor_theme* cursor_theme_{};
    int cursor_theme_scale_{1};
    std::map<CursorId, CustomCursor> custom_cursors_;
    CursorId next_cursor_{1000};
    CursorId current_cursor_id_{1};   // SystemCursor::arrow
    int cursor_hide_count_{0};

    WindowId confine_window_{};
    std::optional<Rect> confine_rect_;
    bool relative_mode_{};
    zwp_confined_pointer_v1* confined_pointer_{};
    wl_surface* confined_pointer_surface_{};
    zwp_locked_pointer_v1* locked_pointer_{};
    wl_surface* locked_pointer_surface_{};
    zwp_relative_pointer_v1* relative_pointer_{};

    // Clipboard & DnD.
    std::map<wl_data_offer*, std::unique_ptr<DataOfferRecord>> pending_offers_;
    std::unique_ptr<DataOfferRecord> selection_offer_;
    wl_data_source* clipboard_source_{};
    bool owns_clipboard_{};
    std::optional<std::string> clipboard_text_;
    std::optional<Image> clipboard_image_;
    std::vector<std::uint8_t> clipboard_png_;
    std::int64_t clipboard_changes_{};

    struct DndState {
        bool active{};
        bool entered_delivered{};
        bool is_uri_list{};
        WindowId window{};
        wl_surface* surface{};
        std::uint32_t serial{};
        double x{}, y{};
        std::string chosen_mime;
        std::unique_ptr<DataOfferRecord> offer;
    } dnd_;

    // XKB.
    xkb_context* xkb_context_{};
    xkb_keymap* keymap_{};
    xkb_state* xkb_state_{};
    xkb_compose_table* compose_table_{};
    xkb_compose_state* compose_state_{};
    WindowId compose_window_{};
};

} // namespace

// ---- Bridge API declared in wayland.hpp ----

bool active() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return g_active_server != nullptr;
}

bool force_wayland() noexcept {
    const char* backend = std::getenv("ALCHEMY_LINUX_BACKEND");
    return backend && iequals_ascii(backend, "wayland");
}

bool prefer_wayland() noexcept {
    if (const char* backend = std::getenv("ALCHEMY_LINUX_BACKEND"); backend && *backend) {
        if (iequals_ascii(backend, "x11")) return false;
        if (iequals_ascii(backend, "wayland")) return true;
    }
    const char* display = std::getenv("WAYLAND_DISPLAY");
    return display && *display;
}

std::unique_ptr<ui::WindowSystem> create_window_server() {
    return std::make_unique<WaylandWindowServer>();
}

int display_fd() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return g_active_server ? g_active_server->display_fd() : -1;
}

bool events_queued() noexcept {
    WaylandWindowServer* server = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        server = g_active_server;
    }
    return server ? server->events_queued() : false;
}

bool prepare_read() noexcept {
    WaylandWindowServer* server = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        server = g_active_server;
    }
    return server ? server->prepare_read() : false;
}

void read_events() noexcept {
    WaylandWindowServer* server = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        server = g_active_server;
    }
    if (server) server->read_events();
}

void cancel_read() noexcept {
    WaylandWindowServer* server = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        server = g_active_server;
    }
    if (server) server->cancel_read();
}

std::optional<SurfaceHandle> surface_of(std::uintptr_t native_window) noexcept {
    if (!native_window) return std::nullopt;
    std::lock_guard lock(g_registry_mutex);
    const auto it = g_surfaces.find(native_window);
    if (it == g_surfaces.end()) return std::nullopt;
    return SurfaceHandle{it->second.display, it->second.surface};
}

std::optional<Result<ui::PixelSize>> window_client_size(std::uintptr_t native_window) {
    std::lock_guard lock(g_registry_mutex);
    if (const auto it = g_surfaces.find(native_window); it != g_surfaces.end())
        return Result<ui::PixelSize>(ui::PixelSize{it->second.pixel_width, it->second.pixel_height});
    if (g_active_server != nullptr) return Result<ui::PixelSize>(Error::not_found);
    return std::nullopt;
}

Result<std::vector<ui::Monitor>> monitors() {
    WaylandWindowServer* active_srv = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        active_srv = g_active_server;
    }
    if (active_srv) return active_srv->current_monitors();

    // Short-lived Wayland probe when no window server is open yet.
    WaylandWindowServer probe(false);
    if (!probe.interactive()) return Error::unsupported;
    return probe.current_monitors();
}

wl_display* display() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return g_active_server ? g_active_server->raw_display() : nullptr;
}

bool is_window_thread() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return g_active_server != nullptr && g_window_thread == std::this_thread::get_id();
}

Subsurface* create_subsurface(std::uintptr_t parent_native_window,
                              std::int32_t px_x, std::int32_t px_y,
                              std::int32_t px_w, std::int32_t px_h) noexcept {
    WaylandWindowServer* srv = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        if (!g_active_server || g_window_thread != std::this_thread::get_id()) return nullptr;
        srv = g_active_server;
    }
    return srv->create_subsurface_impl(parent_native_window, px_x, px_y, px_w, px_h);
}

void resize_subsurface(Subsurface* sub,
                       std::int32_t px_x, std::int32_t px_y,
                       std::int32_t px_w, std::int32_t px_h) noexcept {
    WaylandWindowServer* srv = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        if (!g_active_server || g_window_thread != std::this_thread::get_id()) return;
        srv = g_active_server;
    }
    srv->resize_subsurface_impl(sub, px_x, px_y, px_w, px_h);
}

bool subsurface_alive(const Subsurface* sub) noexcept {
    return sub != nullptr && sub->alive && sub->child_surface != nullptr;
}

wl_surface* subsurface_wl_surface(const Subsurface* sub) noexcept {
    return (sub && sub->alive) ? sub->child_surface : nullptr;
}

void destroy_subsurface(Subsurface* sub) noexcept {
    if (!sub) return;
    WaylandWindowServer* srv = nullptr;
    {
        std::lock_guard lock(g_registry_mutex);
        srv = g_active_server;
    }
    if (srv) srv->destroy_subsurface_impl(sub);
    else delete sub;
}

} // namespace alchemy::host::linux_gui::wayland
