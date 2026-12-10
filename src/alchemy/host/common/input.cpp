// Host-neutral policy and virtual test seam for area "input" (include/alchemy/host/input.hpp).
// Zero OS headers: compiled into alchemy_core for every backend (win32, linux, null).

#include "alchemy/host/input.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

namespace alchemy::host::input {
namespace {

struct VirtualState {
    std::mutex mutex;
    bool enabled{};
    std::uint32_t next_id{1};
    std::map<std::uint32_t, GamepadSnapshot> devices;
    std::map<std::uint32_t, RumbleCommand> last_rumble;
    RumbleObserver observer;
};

VirtualState& virtual_state() {
    static VirtualState instance;
    return instance;
}

float clamp_unit(float value) noexcept {
    if (!std::isfinite(value)) return 0.0f;
    return std::clamp(value, 0.0f, 1.0f);
}

float clamp_axis(float value) noexcept {
    if (!std::isfinite(value)) return 0.0f;
    return std::clamp(value, -1.0f, 1.0f);
}

GamepadState sanitize_state(GamepadState state) noexcept {
    state.left_x = clamp_axis(state.left_x);
    state.left_y = clamp_axis(state.left_y);
    state.right_x = clamp_axis(state.right_x);
    state.right_y = clamp_axis(state.right_y);
    state.left_trigger = clamp_unit(state.left_trigger);
    state.right_trigger = clamp_unit(state.right_trigger);
    if (state.battery_level >= 0.0f) state.battery_level = clamp_unit(state.battery_level);
    return state;
}

bool gamepads_disabled_by_env() {
    const auto value = host::process::environment("ALCHEMY_GAMEPADS");
    return value && (*value == "none" || *value == "0" || *value == "off" || *value == "false");
}

} // namespace

Result<std::vector<GamepadSnapshot>> poll_gamepads() {
    {
        auto& vs = virtual_state();
        std::lock_guard lock(vs.mutex);
        if (vs.enabled) {
            std::vector<GamepadSnapshot> out;
            out.reserve(vs.devices.size());
            for (const auto& [_, snapshot] : vs.devices) out.push_back(snapshot);
            return out;
        }
    }
    if (host::backend() != "null" && gamepads_disabled_by_env()) {
        return std::vector<GamepadSnapshot>{};
    }
    return detail::backend_poll_gamepads();
}

Status set_rumble(std::uint32_t id, float low_frequency, float high_frequency, std::uint32_t duration_ms) {
    const float low = clamp_unit(low_frequency);
    const float high = clamp_unit(high_frequency);
    RumbleObserver observer;
    RumbleCommand cmd{id, low, high, duration_ms};
    bool handled_virtual = false;
    {
        auto& vs = virtual_state();
        std::lock_guard lock(vs.mutex);
        if (vs.enabled) {
            handled_virtual = true;
            const auto found = vs.devices.find(id);
            if (found == vs.devices.end()) return Error::not_found;
            if (!found->second.info.has_rumble) return Error::unsupported;
            vs.last_rumble[id] = cmd;
            observer = vs.observer;
        }
    }
    if (handled_virtual) {
        if (observer) observer(cmd);
        return {};
    }
    if (host::backend() != "null" && gamepads_disabled_by_env()) {
        return Error::not_found;
    }
    return detail::backend_set_rumble(id, low, high, duration_ms);
}

void set_virtual_mode_for_testing(bool enabled) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    vs.enabled = enabled;
    vs.devices.clear();
    vs.last_rumble.clear();
    if (!enabled) vs.observer = nullptr;
}

std::uint32_t add_virtual_gamepad(GamepadInfo info, GamepadState initial) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    const std::uint32_t id = vs.next_id++;
    if (vs.next_id == 0) vs.next_id = 1;
    info.id = id;
    if (info.vendor_id == 0) info.vendor_id = 0x045E;
    if (info.product_id == 0) info.product_id = 0x028E;
    if (info.location_id == 0) info.location_id = 0x5000U + id;
    if (info.name.empty()) info.name = "Virtual Controller";
    if (info.manufacturer.empty()) info.manufacturer = "Alchemy";
    if (info.transport == Transport::unknown) info.transport = Transport::virtual_bus;
    auto state = sanitize_state(initial);
    if (state.packet_number == 0) state.packet_number = 1;
    if (state.timestamp_ns == 0) state.timestamp_ns = host::time::monotonic_ns();
    vs.devices.emplace(id, GamepadSnapshot{std::move(info), state});
    return id;
}

bool update_virtual_gamepad(std::uint32_t id, const GamepadState& incoming) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    const auto found = vs.devices.find(id);
    if (found == vs.devices.end()) return false;
    auto state = sanitize_state(incoming);
    if (state.packet_number == 0) state.packet_number = found->second.state.packet_number + 1;
    if (state.timestamp_ns == 0) state.timestamp_ns = host::time::monotonic_ns();
    found->second.state = state;
    return true;
}

bool remove_virtual_gamepad(std::uint32_t id) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    vs.last_rumble.erase(id);
    return vs.devices.erase(id) > 0;
}

void set_virtual_rumble_observer(RumbleObserver observer) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    vs.observer = std::move(observer);
}

std::optional<RumbleCommand> last_virtual_rumble(std::uint32_t id) {
    auto& vs = virtual_state();
    std::lock_guard lock(vs.mutex);
    const auto found = vs.last_rumble.find(id);
    if (found == vs.last_rumble.end()) return std::nullopt;
    return found->second;
}

} // namespace alchemy::host::input
