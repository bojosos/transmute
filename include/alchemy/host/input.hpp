#pragma once

// Host area "input". The rules are in include/alchemy/host/host.hpp.
// Gamepad / controller enumeration, state polling, and dual-motor rumble
// (Win32 XInput + RawInput/HID via runtime LoadLibraryExW, Linux evdev + FF_RUMBLE, null).

#include "alchemy/host/host.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace alchemy::host::input {

// Standard gamepad button bitmask (XInput / evdev / W3C / GCExtendedGamepad).
enum Button : std::uint32_t {
    button_none           = 0,
    button_a              = 1U << 0,   // South (Xbox A / PS Cross)
    button_b              = 1U << 1,   // East  (Xbox B / PS Circle)
    button_x              = 1U << 2,   // West  (Xbox X / PS Square)
    button_y              = 1U << 3,   // North (Xbox Y / PS Triangle)
    button_left_shoulder  = 1U << 4,   // LB / L1
    button_right_shoulder = 1U << 5,   // RB / R1
    button_back           = 1U << 6,   // Back / View / Options
    button_start          = 1U << 7,   // Start / Menu
    button_guide          = 1U << 8,   // Guide / Home
    button_left_thumb     = 1U << 9,   // L3
    button_right_thumb    = 1U << 10,  // R3
    button_dpad_up        = 1U << 11,
    button_dpad_down      = 1U << 12,
    button_dpad_left      = 1U << 13,
    button_dpad_right     = 1U << 14,
    button_share          = 1U << 15,  // Share / Capture (optional)
};

enum class BatteryState : std::uint8_t { unknown, discharging, charging, full, wired };
enum class Transport : std::uint8_t { unknown, usb, bluetooth, virtual_bus };

struct GamepadInfo {
    std::uint32_t id{};              // non-zero, monotonically assigned on each connect (never reused on replug)
    std::uint16_t vendor_id{};       // e.g. 0x045E for XInput
    std::uint16_t product_id{};      // e.g. 0x028E for XInput
    std::uint16_t version{};
    std::uint32_t location_id{};     // stable slot/bus location for kIOHIDLocationIDKey
    std::string name;
    std::string manufacturer;
    std::string serial;
    Transport transport{Transport::usb};
    bool has_rumble{};
    bool has_battery{};
};

// Canonical sign convention:
//   left_x / right_x in [-1.0, +1.0] (+1.0 = right)
//   left_y / right_y in [-1.0, +1.0] (+1.0 = UP, matching XInput & GCController;
//                                     evdev & USB HID invert Y at their boundary)
//   left_trigger / right_trigger in [0.0, 1.0]
struct GamepadState {
    std::uint32_t buttons{};
    float left_x{}, left_y{};
    float right_x{}, right_y{};
    float left_trigger{}, right_trigger{};
    std::uint64_t timestamp_ns{};    // host::time::monotonic_ns()
    std::uint32_t packet_number{};   // increments on any state change
    BatteryState battery_state{BatteryState::unknown};
    float battery_level{-1.0f};      // [0.0, 1.0], or -1.0f when unknown
};

struct GamepadSnapshot {
    GamepadInfo info;
    GamepadState state;
};

// Enumerates and polls all currently connected gamepads.
// Error::unsupported on the null backend (unless virtual test mode is active).
// Returns an empty list when ALCHEMY_GAMEPADS=none on real backends.
[[nodiscard]] Result<std::vector<GamepadSnapshot>> poll_gamepads();

// Sets dual-motor rumble in [0.0, 1.0] (clamped).
// low_frequency = heavy/left motor; high_frequency = light/right motor.
// duration_ms = 0 means continuous until updated/cleared; >0 hints auto-stop.
// Error::not_found if disconnected; Error::unsupported if backend or device lacks rumble.
[[nodiscard]] Status set_rumble(std::uint32_t id, float low_frequency, float high_frequency,
                                std::uint32_t duration_ms = 0);

// ---- Deterministic virtual gamepad seam for unit tests (common/input.cpp) ----
struct RumbleCommand {
    std::uint32_t id{};
    float low_frequency{};
    float high_frequency{};
    std::uint32_t duration_ms{};
};
using RumbleObserver = std::function<void(const RumbleCommand&)>;

void set_virtual_mode_for_testing(bool enabled);
[[nodiscard]] std::uint32_t add_virtual_gamepad(GamepadInfo info, GamepadState initial = {});
bool update_virtual_gamepad(std::uint32_t id, const GamepadState& state);
bool remove_virtual_gamepad(std::uint32_t id);
void set_virtual_rumble_observer(RumbleObserver observer);
[[nodiscard]] std::optional<RumbleCommand> last_virtual_rumble(std::uint32_t id);

struct ScopedVirtualInput {
    ScopedVirtualInput() { set_virtual_mode_for_testing(true); }
    ~ScopedVirtualInput() { set_virtual_mode_for_testing(false); }
    ScopedVirtualInput(const ScopedVirtualInput&) = delete;
    ScopedVirtualInput& operator=(const ScopedVirtualInput&) = delete;
};

namespace detail {
[[nodiscard]] Result<std::vector<GamepadSnapshot>> backend_poll_gamepads();
[[nodiscard]] Status backend_set_rumble(std::uint32_t id, float low_frequency, float high_frequency,
                                        std::uint32_t duration_ms);
} // namespace detail

} // namespace alchemy::host::input
