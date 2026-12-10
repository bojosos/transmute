// Win32 host backend, area "input" (include/alchemy/host/input.hpp).
// Polls XInput controllers via runtime LoadLibraryW (xinput1_4.dll -> xinput9_1_0.dll
// -> xinput1_3.dll) with zero extra link dependencies.

#include "alchemy/host/input.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/host/win32/win32.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>

namespace alchemy::host::input::detail {
namespace {

constexpr DWORD kMaxXInputUsers = 4;
constexpr std::uint64_t kDisconnectedProbeIntervalNs = 500'000'000ULL;

// Local XInput ABI structs (identical to <Xinput.h>, avoiding extra SDK link deps).
struct XInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct XInputState {
    DWORD dwPacketNumber;
    XInputGamepad Gamepad;
};

struct XInputVibration {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

struct XInputCapabilities {
    BYTE Type;
    BYTE SubType;
    WORD Flags;
    XInputGamepad Gamepad;
    XInputVibration Vibration;
};

struct XInputBatteryInfo {
    BYTE BatteryType;
    BYTE BatteryLevel;
};

using FnGetState = DWORD(WINAPI*)(DWORD, XInputState*);
using FnSetState = DWORD(WINAPI*)(DWORD, XInputVibration*);
using FnGetCapabilities = DWORD(WINAPI*)(DWORD, DWORD, XInputCapabilities*);
using FnGetBatteryInformation = DWORD(WINAPI*)(DWORD, BYTE, XInputBatteryInfo*);

struct XInputApi {
    HMODULE module{};
    FnGetState get_state{};
    FnSetState set_state{};
    FnGetCapabilities get_capabilities{};
    FnGetBatteryInformation get_battery{};
    bool loaded{};
};

const XInputApi& xinput_api() {
    static const XInputApi api = [] {
        XInputApi result{};
        constexpr std::array<const wchar_t*, 3> names{L"xinput1_4.dll", L"xinput9_1_0.dll", L"xinput1_3.dll"};
        for (const wchar_t* dll : names) {
            if (HMODULE mod = LoadLibraryW(dll)) {
                result.module = mod;
                // Ordinal 100 is XInputGetStateEx (same ABI, exposes the Xbox Guide button 0x0400).
                result.get_state = reinterpret_cast<FnGetState>(GetProcAddress(mod, MAKEINTRESOURCEA(100)));
                if (!result.get_state) {
                    result.get_state = reinterpret_cast<FnGetState>(GetProcAddress(mod, "XInputGetState"));
                }
                result.set_state = reinterpret_cast<FnSetState>(GetProcAddress(mod, "XInputSetState"));
                result.get_capabilities = reinterpret_cast<FnGetCapabilities>(GetProcAddress(mod, "XInputGetCapabilities"));
                result.get_battery = reinterpret_cast<FnGetBatteryInformation>(GetProcAddress(mod, "XInputGetBatteryInformation"));
                result.loaded = result.get_state != nullptr;
                if (result.loaded) break;
                FreeLibrary(mod);
                result.module = nullptr;
            }
        }
        return result;
    }();
    return api;
}

float normalize_thumb(SHORT value) noexcept {
    if (value >= 0) return static_cast<float>(value) / 32767.0f;
    return std::max(-1.0f, static_cast<float>(value) / 32768.0f);
}

std::uint32_t translate_buttons(WORD raw) noexcept {
    std::uint32_t out = button_none;
    if (raw & 0x0001) out |= button_dpad_up;
    if (raw & 0x0002) out |= button_dpad_down;
    if (raw & 0x0004) out |= button_dpad_left;
    if (raw & 0x0008) out |= button_dpad_right;
    if (raw & 0x0010) out |= button_start;
    if (raw & 0x0020) out |= button_back;
    if (raw & 0x0040) out |= button_left_thumb;
    if (raw & 0x0080) out |= button_right_thumb;
    if (raw & 0x0100) out |= button_left_shoulder;
    if (raw & 0x0200) out |= button_right_shoulder;
    if (raw & 0x0400) out |= button_guide;
    if (raw & 0x1000) out |= button_a;
    if (raw & 0x2000) out |= button_b;
    if (raw & 0x4000) out |= button_x;
    if (raw & 0x8000) out |= button_y;
    return out;
}

struct SlotState {
    bool connected{};
    std::uint32_t id{};
    std::uint64_t last_probe_ns{};
    GamepadInfo info;
    GamepadState state;
};

struct Win32InputState {
    std::mutex mutex;
    std::uint32_t next_id{1};
    std::array<SlotState, kMaxXInputUsers> slots{};
};

Win32InputState& input_state() {
    static Win32InputState instance;
    return instance;
}

void query_battery(const XInputApi& api, DWORD user, GamepadInfo& info, GamepadState& state) {
    if (!api.get_battery) return;
    XInputBatteryInfo bat{};
    // BATTERY_DEVTYPE_GAMEPAD == 0
    if (api.get_battery(user, 0, &bat) != ERROR_SUCCESS) return;
    // BATTERY_TYPE_DISCONNECTED=0, WIRED=1, ALKALINE=2, NIMH=3, UNKNOWN=0xFF
    if (bat.BatteryType == 1) {
        info.has_battery = true;
        state.battery_state = BatteryState::wired;
        state.battery_level = 1.0f;
    } else if (bat.BatteryType == 2 || bat.BatteryType == 3) {
        info.has_battery = true;
        state.battery_state = BatteryState::discharging;
        switch (bat.BatteryLevel) {
        case 0: state.battery_level = 0.05f; break; // EMPTY
        case 1: state.battery_level = 0.25f; break; // LOW
        case 2: state.battery_level = 0.65f; break; // MEDIUM
        case 3: state.battery_level = 1.0f; break;  // FULL
        default: state.battery_level = -1.0f; break;
        }
    }
}

} // namespace

Result<std::vector<GamepadSnapshot>> backend_poll_gamepads() {
    const auto& api = xinput_api();
    if (!api.loaded) return std::vector<GamepadSnapshot>{};

    const std::uint64_t now_ns = host::time::monotonic_ns();
    auto& mgr = input_state();
    std::lock_guard lock(mgr.mutex);

    std::vector<GamepadSnapshot> out;
    out.reserve(kMaxXInputUsers);

    for (DWORD user = 0; user < kMaxXInputUsers; ++user) {
        auto& slot = mgr.slots[user];
        if (!slot.connected && slot.last_probe_ns != 0 &&
            now_ns - slot.last_probe_ns < kDisconnectedProbeIntervalNs) {
            continue;
        }
        slot.last_probe_ns = now_ns;

        XInputState raw{};
        const DWORD rc = api.get_state(user, &raw);
        if (rc != ERROR_SUCCESS) {
            slot.connected = false;
            slot.id = 0;
            continue;
        }

        const bool newly_connected = !slot.connected;
        if (newly_connected) {
            slot.connected = true;
            slot.id = mgr.next_id++;
            if (mgr.next_id == 0) mgr.next_id = 1;
            slot.info = GamepadInfo{};
            slot.info.id = slot.id;
            slot.info.vendor_id = 0x045E;
            slot.info.product_id = 0x028E;
            slot.info.version = 0x0114;
            slot.info.location_id = 0x1000U + static_cast<std::uint32_t>(user);
            slot.info.name = "Xbox Controller";
            slot.info.manufacturer = "Microsoft";
            slot.info.transport = Transport::usb;
            slot.info.has_rumble = api.set_state != nullptr;
            if (api.get_capabilities) {
                XInputCapabilities caps{};
                // XINPUT_FLAG_GAMEPAD == 1, XINPUT_CAPS_WIRELESS == 0x0002
                if (api.get_capabilities(user, 1, &caps) == ERROR_SUCCESS) {
                    if (caps.Flags & 0x0002) {
                        slot.info.name = "Xbox Wireless Controller";
                        slot.info.transport = Transport::bluetooth;
                    }
                    slot.info.has_rumble = api.set_state != nullptr;
                }
            }
            slot.state = GamepadState{};
            query_battery(api, user, slot.info, slot.state);
        }

        const std::uint32_t buttons = translate_buttons(raw.Gamepad.wButtons);
        const float lx = normalize_thumb(raw.Gamepad.sThumbLX);
        const float ly = normalize_thumb(raw.Gamepad.sThumbLY);
        const float rx = normalize_thumb(raw.Gamepad.sThumbRX);
        const float ry = normalize_thumb(raw.Gamepad.sThumbRY);
        const float lt = static_cast<float>(raw.Gamepad.bLeftTrigger) / 255.0f;
        const float rt = static_cast<float>(raw.Gamepad.bRightTrigger) / 255.0f;

        if (newly_connected || raw.dwPacketNumber != slot.state.packet_number ||
            buttons != slot.state.buttons || lx != slot.state.left_x || ly != slot.state.left_y ||
            rx != slot.state.right_x || ry != slot.state.right_y ||
            lt != slot.state.left_trigger || rt != slot.state.right_trigger) {
            slot.state.buttons = buttons;
            slot.state.left_x = lx;
            slot.state.left_y = ly;
            slot.state.right_x = rx;
            slot.state.right_y = ry;
            slot.state.left_trigger = lt;
            slot.state.right_trigger = rt;
            slot.state.timestamp_ns = now_ns;
            slot.state.packet_number = raw.dwPacketNumber ? raw.dwPacketNumber : (slot.state.packet_number + 1);
            query_battery(api, user, slot.info, slot.state);
        }

        out.push_back(GamepadSnapshot{slot.info, slot.state});
    }

    return out;
}

Status backend_set_rumble(std::uint32_t id, float low_frequency, float high_frequency, std::uint32_t) {
    const auto& api = xinput_api();
    if (!api.loaded || !api.set_state) return Error::unsupported;

    DWORD target_user = kMaxXInputUsers;
    {
        auto& mgr = input_state();
        std::lock_guard lock(mgr.mutex);
        for (DWORD user = 0; user < kMaxXInputUsers; ++user) {
            if (mgr.slots[user].connected && mgr.slots[user].id == id) {
                target_user = user;
                break;
            }
        }
    }
    if (target_user >= kMaxXInputUsers) return Error::not_found;

    XInputVibration vib{};
    vib.wLeftMotorSpeed = static_cast<WORD>(low_frequency * 65535.0f + 0.5f);
    vib.wRightMotorSpeed = static_cast<WORD>(high_frequency * 65535.0f + 0.5f);
    const DWORD rc = api.set_state(target_user, &vib);
    if (rc == ERROR_DEVICE_NOT_CONNECTED) return Error::not_found;
    if (rc != ERROR_SUCCESS) return win32::error(rc);
    return {};
}

} // namespace alchemy::host::input::detail
