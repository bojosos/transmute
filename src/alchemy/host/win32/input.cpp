// Win32 host backend, area "input" (include/alchemy/host/input.hpp).
// Polls XInput controllers (xinput1_4/9_1_0/1_3.dll) and non-XInput HID gamepads
// (RawInput enumeration + hid.dll overlapped ReadFile, skipping IG_ XInput paths)
// via runtime LoadLibraryExW with zero extra link dependencies.

#include "alchemy/host/input.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/host/win32/win32.hpp"

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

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

struct HidApi {
    using FnGetRawInputDeviceList = UINT(WINAPI*)(PRAWINPUTDEVICELIST, PUINT, UINT);
    using FnGetRawInputDeviceInfoW = UINT(WINAPI*)(HANDLE, UINT, LPVOID, PUINT);
    using FnHidD_GetString = BOOLEAN(__stdcall*)(HANDLE, PVOID, ULONG);
    using FnHidP_GetCaps = NTSTATUS(__stdcall*)(PHIDP_PREPARSED_DATA, PHIDP_CAPS);
    using FnHidP_GetButtonCaps = NTSTATUS(__stdcall*)(HIDP_REPORT_TYPE, PHIDP_BUTTON_CAPS, PUSHORT, PHIDP_PREPARSED_DATA);
    using FnHidP_GetValueCaps = NTSTATUS(__stdcall*)(HIDP_REPORT_TYPE, PHIDP_VALUE_CAPS, PUSHORT, PHIDP_PREPARSED_DATA);
    using FnHidP_GetUsages = NTSTATUS(__stdcall*)(HIDP_REPORT_TYPE, USAGE, USHORT, PUSAGE, PULONG, PHIDP_PREPARSED_DATA, PCHAR, ULONG);
    using FnHidP_GetUsageValue = NTSTATUS(__stdcall*)(HIDP_REPORT_TYPE, USAGE, USHORT, USAGE, PULONG, PHIDP_PREPARSED_DATA, PCHAR, ULONG);
    FnGetRawInputDeviceList get_device_list{};
    FnGetRawInputDeviceInfoW get_device_info{};
    FnHidD_GetString get_product{};
    FnHidD_GetString get_manufacturer{};
    FnHidD_GetString get_serial{};
    FnHidP_GetCaps get_caps{};
    FnHidP_GetButtonCaps get_button_caps{};
    FnHidP_GetValueCaps get_value_caps{};
    FnHidP_GetUsages get_usages{};
    FnHidP_GetUsageValue get_usage_value{};
    bool loaded{};
};

const HidApi& hid_api() {
    static const HidApi api = [] {
        HidApi r{};
        HMODULE user32 = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE hid = LoadLibraryExW(L"hid.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!user32 || !hid) {
            if (user32) FreeLibrary(user32);
            if (hid) FreeLibrary(hid);
            return r;
        }
        r.get_device_list = reinterpret_cast<HidApi::FnGetRawInputDeviceList>(GetProcAddress(user32, "GetRawInputDeviceList"));
        r.get_device_info = reinterpret_cast<HidApi::FnGetRawInputDeviceInfoW>(GetProcAddress(user32, "GetRawInputDeviceInfoW"));
        r.get_product = reinterpret_cast<HidApi::FnHidD_GetString>(GetProcAddress(hid, "HidD_GetProductString"));
        r.get_manufacturer = reinterpret_cast<HidApi::FnHidD_GetString>(GetProcAddress(hid, "HidD_GetManufacturerString"));
        r.get_serial = reinterpret_cast<HidApi::FnHidD_GetString>(GetProcAddress(hid, "HidD_GetSerialNumberString"));
        r.get_caps = reinterpret_cast<HidApi::FnHidP_GetCaps>(GetProcAddress(hid, "HidP_GetCaps"));
        r.get_button_caps = reinterpret_cast<HidApi::FnHidP_GetButtonCaps>(GetProcAddress(hid, "HidP_GetButtonCaps"));
        r.get_value_caps = reinterpret_cast<HidApi::FnHidP_GetValueCaps>(GetProcAddress(hid, "HidP_GetValueCaps"));
        r.get_usages = reinterpret_cast<HidApi::FnHidP_GetUsages>(GetProcAddress(hid, "HidP_GetUsages"));
        r.get_usage_value = reinterpret_cast<HidApi::FnHidP_GetUsageValue>(GetProcAddress(hid, "HidP_GetUsageValue"));
        r.loaded = r.get_device_list && r.get_device_info && r.get_caps && r.get_button_caps &&
                   r.get_value_caps && r.get_usages && r.get_usage_value;
        if (!r.loaded) {
            FreeLibrary(user32);
            FreeLibrary(hid);
        }
        return r;
    }();
    return api;
}

bool contains_icase(std::wstring_view haystack, std::wstring_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (std::towupper(haystack[i + j]) != std::towupper(needle[j])) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::string query_hid_string(HidApi::FnHidD_GetString fn, HANDLE file) {
    if (!fn || file == INVALID_HANDLE_VALUE) return {};
    wchar_t buf[128]{};
    if (!fn(file, buf, sizeof(buf))) return {};
    buf[127] = L'\0';
    return wide_to_utf8(buf);
}

bool is_sony_pad(std::uint16_t vid, std::uint16_t pid) noexcept {
    return vid == 0x054CU && (pid == 0x05C4U || pid == 0x09CCU || pid == 0x0BA0U || pid == 0x0CE6U || pid == 0x0DF2U);
}

bool is_switch_pro(std::uint16_t vid, std::uint16_t pid) noexcept {
    return vid == 0x057EU && pid == 0x2009U;
}

float normalize_hid_axis(ULONG raw, const HIDP_VALUE_CAPS& cap) noexcept {
    double lo = static_cast<double>(cap.LogicalMin);
    double hi = static_cast<double>(cap.LogicalMax);
    double val = static_cast<double>(raw);
    if (hi <= lo) {
        lo = 0.0;
        const unsigned bits = std::clamp<unsigned>(cap.BitSize ? cap.BitSize : 8U, 1U, 31U);
        hi = static_cast<double>((1ULL << bits) - 1ULL);
    } else if (cap.LogicalMin < 0 && cap.BitSize > 0 && cap.BitSize < 32) {
        const ULONG sign_bit = 1UL << (cap.BitSize - 1);
        if (raw & sign_bit) {
            const std::int32_t signed_val = static_cast<std::int32_t>(raw | (~0UL << cap.BitSize));
            val = static_cast<double>(signed_val);
        }
    }
    const double span = hi - lo;
    if (span <= 0.0) return 0.0f;
    return std::clamp(static_cast<float>((val - lo) / span * 2.0 - 1.0), -1.0f, 1.0f);
}

float normalize_hid_trigger(ULONG raw, const HIDP_VALUE_CAPS& cap) noexcept {
    return std::clamp((normalize_hid_axis(raw, cap) + 1.0f) * 0.5f, 0.0f, 1.0f);
}

struct HidDevice {
    HANDLE file{INVALID_HANDLE_VALUE};
    HANDLE event{};
    OVERLAPPED ov{};
    bool read_pending{};
    bool dead{};
    bool has_z_rz{};
    std::vector<BYTE> preparsed;
    std::vector<BYTE> report;
    HIDP_CAPS caps{};
    std::vector<HIDP_BUTTON_CAPS> button_caps;
    std::vector<HIDP_VALUE_CAPS> value_caps;
    GamepadInfo info;
    GamepadState state;

    HidDevice() = default;
    HidDevice(const HidDevice&) = delete;
    HidDevice& operator=(const HidDevice&) = delete;
    ~HidDevice() { close(); }

    void close() {
        if (file != INVALID_HANDLE_VALUE) {
            if (read_pending) {
                CancelIo(file);
                DWORD ignored{};
                GetOverlappedResult(file, &ov, &ignored, TRUE);
                read_pending = false;
            }
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
        if (event) {
            CloseHandle(event);
            event = nullptr;
        }
    }

    void parse_report(const HidApi& api, std::uint64_t now_ns) {
        if (report.empty() || preparsed.empty()) return;
        auto* ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(preparsed.data());
        auto* buf = reinterpret_cast<PCHAR>(report.data());
        const ULONG len = static_cast<ULONG>(report.size());
        const BYTE rid = report[0];
        const bool sony = is_sony_pad(info.vendor_id, info.product_id);
        const bool swpro = is_switch_pro(info.vendor_id, info.product_id);

        std::uint32_t buttons = 0;
        bool digital_lt = false, digital_rt = false;
        std::vector<USAGE> usages;
        for (const auto& bc : button_caps) {
            if (bc.ReportID != 0 && bc.ReportID != rid) continue;
            if (bc.UsagePage != 0x09) continue; // Button page
            ULONG count = bc.IsRange ? static_cast<ULONG>(bc.Range.UsageMax - bc.Range.UsageMin + 1) : 1UL;
            if (!count || count > 128) continue;
            usages.resize(count);
            if (api.get_usages(HidP_Input, 0x09, bc.LinkCollection, usages.data(), &count, ppd, buf, len) != HIDP_STATUS_SUCCESS)
                continue;
            for (ULONG i = 0; i < count; ++i) {
                const USAGE u = usages[i];
                if (sony) {
                    switch (u) {
                    case 1: buttons |= button_x; break;
                    case 2: buttons |= button_a; break;
                    case 3: buttons |= button_b; break;
                    case 4: buttons |= button_y; break;
                    case 5: buttons |= button_left_shoulder; break;
                    case 6: buttons |= button_right_shoulder; break;
                    case 7: digital_lt = true; break;
                    case 8: digital_rt = true; break;
                    case 9: buttons |= button_back; break;
                    case 10: buttons |= button_start; break;
                    case 11: buttons |= button_left_thumb; break;
                    case 12: buttons |= button_right_thumb; break;
                    case 13: buttons |= button_guide; break;
                    case 14: buttons |= button_share; break;
                    default: break;
                    }
                } else if (swpro) {
                    switch (u) {
                    case 1: buttons |= button_b; break;
                    case 2: buttons |= button_a; break;
                    case 3: buttons |= button_y; break;
                    case 4: buttons |= button_x; break;
                    case 5: buttons |= button_left_shoulder; break;
                    case 6: buttons |= button_right_shoulder; break;
                    case 7: digital_lt = true; break;
                    case 8: digital_rt = true; break;
                    case 9: buttons |= button_back; break;
                    case 10: buttons |= button_start; break;
                    case 11: buttons |= button_left_thumb; break;
                    case 12: buttons |= button_right_thumb; break;
                    case 13: buttons |= button_guide; break;
                    case 14: buttons |= button_share; break;
                    default: break;
                    }
                } else {
                    switch (u) {
                    case 1: buttons |= button_a; break;
                    case 2: buttons |= button_b; break;
                    case 3: buttons |= button_x; break;
                    case 4: buttons |= button_y; break;
                    case 5: buttons |= button_left_shoulder; break;
                    case 6: buttons |= button_right_shoulder; break;
                    case 7: buttons |= button_back; break;
                    case 8: buttons |= button_start; break;
                    case 9: buttons |= button_guide; break;
                    case 10: buttons |= button_left_thumb; break;
                    case 11: buttons |= button_right_thumb; break;
                    case 12: buttons |= button_share; break;
                    default: break;
                    }
                }
            }
        }

        float lx = state.left_x, ly = state.left_y, rx = state.right_x, ry = state.right_y;
        float lt = digital_lt ? 1.0f : 0.0f, rt = digital_rt ? 1.0f : 0.0f;
        bool has_analog_lt = false, has_analog_rt = false;
        for (const auto& vc : value_caps) {
            if (vc.IsRange || (vc.ReportID != 0 && vc.ReportID != rid)) continue;
            ULONG raw{};
            if (api.get_usage_value(HidP_Input, vc.UsagePage, vc.LinkCollection, vc.NotRange.Usage, &raw, ppd, buf, len) != HIDP_STATUS_SUCCESS)
                continue;
            const USAGE u = vc.NotRange.Usage;
            if (vc.UsagePage == 0x01) {
                if (u == 0x30) lx = normalize_hid_axis(raw, vc);
                else if (u == 0x31) ly = -normalize_hid_axis(raw, vc); // HID +down -> canonical +up
                else if (u == 0x32) {
                    if (sony || swpro || has_z_rz) rx = normalize_hid_axis(raw, vc);
                    else { lt = normalize_hid_trigger(raw, vc); has_analog_lt = true; }
                } else if (u == 0x35) {
                    ry = -normalize_hid_axis(raw, vc);
                } else if (u == 0x33) {
                    if (sony || swpro || has_z_rz) { lt = normalize_hid_trigger(raw, vc); has_analog_lt = true; }
                    else rx = normalize_hid_axis(raw, vc);
                } else if (u == 0x34) {
                    if (sony || swpro || has_z_rz) { rt = normalize_hid_trigger(raw, vc); has_analog_rt = true; }
                    else ry = -normalize_hid_axis(raw, vc);
                } else if (u == 0x39) {
                    const std::int32_t hat = static_cast<std::int32_t>(raw) - vc.LogicalMin;
                    if (hat == 0 || hat == 1 || hat == 7) buttons |= button_dpad_up;
                    if (hat == 1 || hat == 2 || hat == 3) buttons |= button_dpad_right;
                    if (hat == 3 || hat == 4 || hat == 5) buttons |= button_dpad_down;
                    if (hat == 5 || hat == 6 || hat == 7) buttons |= button_dpad_left;
                }
            } else if (vc.UsagePage == 0x02) {
                if (u == 0xC5 && !has_analog_lt) lt = normalize_hid_trigger(raw, vc); // Brake
                else if (u == 0xC4 && !has_analog_rt) rt = normalize_hid_trigger(raw, vc); // Accelerator
            }
        }
        if (digital_lt && !has_analog_lt) lt = 1.0f;
        if (digital_rt && !has_analog_rt) rt = 1.0f;

        if (buttons != state.buttons || lx != state.left_x || ly != state.left_y ||
            rx != state.right_x || ry != state.right_y || lt != state.left_trigger || rt != state.right_trigger) {
            state.buttons = buttons;
            state.left_x = lx;
            state.left_y = ly;
            state.right_x = rx;
            state.right_y = ry;
            state.left_trigger = lt;
            state.right_trigger = rt;
            state.timestamp_ns = now_ns;
            ++state.packet_number;
        }
    }

    void poll(const HidApi& api, std::uint64_t now_ns) {
        if (dead || file == INVALID_HANDLE_VALUE || report.empty()) return;
        for (int iter = 0; iter < 64; ++iter) {
            if (read_pending) {
                if (!HasOverlappedIoCompleted(&ov)) return;
                DWORD got{};
                const BOOL ok = GetOverlappedResult(file, &ov, &got, FALSE);
                read_pending = false;
                if (!ok) { dead = true; return; }
                if (got > 0) parse_report(api, now_ns);
            }
            ov = {};
            ov.hEvent = event;
            ResetEvent(event);
            DWORD got{};
            if (ReadFile(file, report.data(), static_cast<DWORD>(report.size()), &got, &ov)) {
                if (got > 0) parse_report(api, now_ns);
                continue;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                read_pending = true;
                return;
            }
            dead = true;
            return;
        }
    }
};

struct Win32InputState {
    std::mutex mutex;
    std::uint32_t next_id{1};
    std::uint64_t last_hid_scan_ns{};
    std::array<SlotState, kMaxXInputUsers> slots{};
    std::map<std::wstring, std::unique_ptr<HidDevice>> hid_devices;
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
    const auto& hapi = hid_api();
    if (!api.loaded && !hapi.loaded) return std::vector<GamepadSnapshot>{};

    const std::uint64_t now_ns = host::time::monotonic_ns();
    auto& mgr = input_state();
    std::lock_guard lock(mgr.mutex);

    std::vector<GamepadSnapshot> out;
    out.reserve(kMaxXInputUsers + mgr.hid_devices.size());

    if (api.loaded) for (DWORD user = 0; user < kMaxXInputUsers; ++user) {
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

    if (hapi.loaded) {
        if (mgr.last_hid_scan_ns == 0 || now_ns - mgr.last_hid_scan_ns >= kDisconnectedProbeIntervalNs) {
            mgr.last_hid_scan_ns = now_ns;
            std::set<std::wstring> present;
            UINT count = 0;
            if (hapi.get_device_list(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == 0 && count > 0) {
                std::vector<RAWINPUTDEVICELIST> list(count);
                if (hapi.get_device_list(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) != static_cast<UINT>(-1)) {
                    list.resize(count);
                    std::uint32_t loc_idx = 0;
                    for (const auto& entry : list) {
                        if (entry.dwType != RIM_TYPEHID) continue;
                        RID_DEVICE_INFO info{};
                        info.cbSize = sizeof(info);
                        UINT info_size = sizeof(info);
                        if (hapi.get_device_info(entry.hDevice, RIDI_DEVICEINFO, &info, &info_size) == static_cast<UINT>(-1)) continue;
                        if (info.hid.usUsagePage != 0x01 || (info.hid.usUsage != 0x04 && info.hid.usUsage != 0x05)) continue;
                        UINT name_chars = 0;
                        if (hapi.get_device_info(entry.hDevice, RIDI_DEVICENAME, nullptr, &name_chars) == static_cast<UINT>(-1) || name_chars < 2)
                            continue;
                        std::wstring path(name_chars, L'\0');
                        if (hapi.get_device_info(entry.hDevice, RIDI_DEVICENAME, path.data(), &name_chars) == static_cast<UINT>(-1)) continue;
                        while (!path.empty() && path.back() == L'\0') path.pop_back();
                        if (path.empty() || contains_icase(path, L"IG_")) continue; // XInput device already polled above
                        present.insert(path);
                        if (auto it = mgr.hid_devices.find(path); it != mgr.hid_devices.end() && !it->second->dead) {
                            ++loc_idx;
                            continue;
                        }
                        UINT ppd_size = 0;
                        if (hapi.get_device_info(entry.hDevice, RIDI_PREPARSEDDATA, nullptr, &ppd_size) == static_cast<UINT>(-1) || !ppd_size)
                            continue;
                        auto dev = std::make_unique<HidDevice>();
                        dev->preparsed.resize(ppd_size);
                        if (hapi.get_device_info(entry.hDevice, RIDI_PREPARSEDDATA, dev->preparsed.data(), &ppd_size) == static_cast<UINT>(-1))
                            continue;
                        auto* ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(dev->preparsed.data());
                        if (hapi.get_caps(ppd, &dev->caps) != HIDP_STATUS_SUCCESS || dev->caps.InputReportByteLength == 0) continue;
                        USHORT nb = dev->caps.NumberInputButtonCaps;
                        if (nb) {
                            dev->button_caps.resize(nb);
                            if (hapi.get_button_caps(HidP_Input, dev->button_caps.data(), &nb, ppd) == HIDP_STATUS_SUCCESS)
                                dev->button_caps.resize(nb);
                            else dev->button_caps.clear();
                        }
                        USHORT nv = dev->caps.NumberInputValueCaps;
                        if (nv) {
                            dev->value_caps.resize(nv);
                            if (hapi.get_value_caps(HidP_Input, dev->value_caps.data(), &nv, ppd) == HIDP_STATUS_SUCCESS)
                                dev->value_caps.resize(nv);
                            else dev->value_caps.clear();
                        }
                        bool has_z = false, has_rz = false;
                        for (const auto& vc : dev->value_caps) {
                            if (!vc.IsRange && vc.UsagePage == 0x01) {
                                if (vc.NotRange.Usage == 0x32) has_z = true;
                                if (vc.NotRange.Usage == 0x35) has_rz = true;
                            }
                        }
                        dev->has_z_rz = has_z && has_rz;
                        dev->file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                        if (dev->file == INVALID_HANDLE_VALUE) continue;
                        dev->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                        if (!dev->event) continue;
                        dev->report.resize(dev->caps.InputReportByteLength);
                        const std::uint32_t id = mgr.next_id++;
                        if (mgr.next_id == 0) mgr.next_id = 1;
                        dev->info.id = id;
                        dev->info.vendor_id = static_cast<std::uint16_t>(info.hid.dwVendorId);
                        dev->info.product_id = static_cast<std::uint16_t>(info.hid.dwProductId);
                        dev->info.version = static_cast<std::uint16_t>(info.hid.dwVersionNumber);
                        dev->info.location_id = 0x2000U + loc_idx++;
                        dev->info.name = query_hid_string(hapi.get_product, dev->file);
                        if (dev->info.name.empty()) dev->info.name = "HID Game Controller";
                        dev->info.manufacturer = query_hid_string(hapi.get_manufacturer, dev->file);
                        dev->info.serial = query_hid_string(hapi.get_serial, dev->file);
                        dev->info.transport = (contains_icase(path, L"BTHENUM") ||
                                               contains_icase(path, L"00001124-0000-1000-8000-00805F9B34FB"))
                            ? Transport::bluetooth : Transport::usb;
                        dev->state.timestamp_ns = now_ns;
                        dev->state.packet_number = 1;
                        mgr.hid_devices[path] = std::move(dev);
                    }
                }
            }
            for (auto it = mgr.hid_devices.begin(); it != mgr.hid_devices.end(); ) {
                if (it->second->dead || !present.contains(it->first)) it = mgr.hid_devices.erase(it);
                else ++it;
            }
        }
        for (auto it = mgr.hid_devices.begin(); it != mgr.hid_devices.end(); ) {
            it->second->poll(hapi, now_ns);
            if (it->second->dead) {
                it = mgr.hid_devices.erase(it);
                continue;
            }
            out.push_back(GamepadSnapshot{it->second->info, it->second->state});
            ++it;
        }
    }

    return out;
}

Status backend_set_rumble(std::uint32_t id, float low_frequency, float high_frequency, std::uint32_t) {
    const auto& api = xinput_api();
    DWORD target_user = kMaxXInputUsers;
    bool is_hid = false;
    {
        auto& mgr = input_state();
        std::lock_guard lock(mgr.mutex);
        for (DWORD user = 0; user < kMaxXInputUsers; ++user) {
            if (mgr.slots[user].connected && mgr.slots[user].id == id) {
                target_user = user;
                break;
            }
        }
        if (target_user >= kMaxXInputUsers) {
            for (const auto& [_, dev] : mgr.hid_devices) {
                if (!dev->dead && dev->info.id == id) { is_hid = true; break; }
            }
        }
    }
    if (is_hid) return Error::unsupported;
    if (!api.loaded || !api.set_state) return Error::unsupported;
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
