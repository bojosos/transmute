#include "alchemy/darwin/iokit/devices.hpp"

#include "alchemy/darwin/corehaptics/install.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/host/input.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// GameController.framework: consolidated constants, input element hierarchy,
// GCExtendedGamepad / GCXboxGamepad / GCDualShockGamepad / GCDualSenseGamepad /
// GCMicroGamepad, GCDeviceBattery, GCDeviceHaptics (wired to CoreHaptics),
// and live GCController enumeration/notifications backed by host::input.
namespace alchemy::gui::fill {
namespace {

using transmute::CpuState;
using transmute::GuestMemory;

struct ElementState final : ObjectPayload {
    std::mutex mutex;
    Address collection{};   // unretained parent (dpad or profile)
    std::vector<std::string> aliases;
    std::string localized_name;
    std::string unmapped_localized_name;
    std::string sf_symbols_name;
    std::string unmapped_sf_symbols_name;
    bool analog{};
    bool bound_to_system_gesture{};
    std::int64_t preferred_system_gesture_state{};
    // Button / axis / dpad live values.
    float value{};
    float x_value{};
    float y_value{};
    bool touched{};
    // Copied Objective-C handler blocks.
    Address value_changed_handler{};
    Address pressed_changed_handler{};
    Address touched_changed_handler{};
    // DirectionPad children (retained).
    Address x_axis{};
    Address y_axis{};
    Address up{};
    Address down{};
    Address left{};
    Address right{};
    // GCDualSenseAdaptiveTrigger fields (shares ElementState because ObjC objects hold one payload).
    std::int64_t trigger_mode{0};
    std::int64_t trigger_status{-1};
    float trigger_arm_position{0.0f};
    // GCControllerTouchpad fields.
    Address touchpad_button{};
    Address touchpad_surface{};
    std::int64_t touch_state{0};
    bool reports_absolute_touch{};
};

struct ProfileState final : ObjectPayload {
    std::mutex mutex;
    Address controller{}; // unretained back-reference
    double last_event_timestamp{};
    Address value_changed_handler{}; // copied block
    // Named element objects (retained by profile).
    Address dpad{};
    Address left_thumbstick{};
    Address right_thumbstick{};
    Address button_a{};
    Address button_b{};
    Address button_x{};
    Address button_y{};
    Address left_shoulder{};
    Address right_shoulder{};
    Address left_trigger{};
    Address right_trigger{};
    Address left_thumbstick_button{};
    Address right_thumbstick_button{};
    Address button_menu{};
    Address button_options{};
    Address button_home{};
    Address button_share{};
    Address touchpad_button{};
    Address touchpad_primary{};
    Address touchpad_secondary{};
    bool reports_absolute_dpad{};
    bool allows_rotation{};
    std::map<std::string, Address> by_name; // GCInput* name -> element (unretained view into above)
    std::vector<Address> owned_elements;
};

struct LightState final : ObjectPayload {
    std::mutex mutex;
    Address color{}; // retained GCColor*
};

struct MotionState final : ObjectPayload {
    std::mutex mutex;
    Address controller{}; // unretained
    double gx{0.0}, gy{-1.0}, gz{0.0};
    double ax{0.0}, ay{0.0}, az{0.0};
    double rx{0.0}, ry{0.0}, rz{0.0};
    double qx{0.0}, qy{0.0}, qz{0.0}, qw{1.0};
    bool sensors_active{};
};

struct BatteryPayload final : ObjectPayload {
    std::mutex mutex;
    float level{-1.0f};
    std::int64_t state{0}; // GCDeviceBatteryStateUnknown=0, Discharging=1, Charging=2, Full=3
};

struct HapticsPayload final : ObjectPayload {
    std::uint32_t gamepad_id{};
};

struct ControllerState final : ObjectPayload {
    std::mutex mutex;
    std::uint32_t gamepad_id{};
    std::string vendor_name;
    std::string product_category;
    bool attached_to_device{};
    bool snapshot{};
    std::int64_t player_index{-1}; // GCControllerPlayerIndexUnset = -1
    std::uint16_t vendor_id{};
    std::uint16_t product_id{};
    Address handler_queue{};       // retained dispatch_queue_t (default main queue)
    Address extended_gamepad{};    // retained GCExtendedGamepad* subclass
    Address micro_gamepad{};       // retained GCMicroGamepad*
    Address battery{};             // retained GCDeviceBattery* (optional)
    Address haptics{};             // retained GCDeviceHaptics* (optional)
    Address light{};               // retained GCDeviceLight* (optional, DS4/DualSense)
    Address motion{};              // retained GCMotion* (optional, DS4/DualSense)
    host::input::GamepadState last_state{};
};

class GameControllerProvider final : public values::Provider {
public:
    GameControllerProvider(InstallContext& context, std::shared_ptr<GamepadHub> hub)
        : values::Provider(context), hub_(std::move(hub)) {}

    Address color_cls{};
    Address element_cls{};
    Address button_cls{};
    Address axis_cls{};
    Address dpad_cls{};
    Address touchpad_cls{};
    Address adaptive_trigger_cls{};
    Address profile_cls{};
    Address extended_cls{};
    Address xbox_cls{};
    Address dualshock_cls{};
    Address dualsense_cls{};
    Address micro_cls{};
    Address battery_cls{};
    Address haptics_cls{};
    Address light_cls{};
    Address motion_cls{};
    Address keyboard_cls{};
    Address keyboard_input_cls{};
    Address mouse_cls{};
    Address mouse_input_cls{};
    Address controller_cls{};

    std::mutex mgr_mutex_;
    bool monitor_background_events_{};
    std::map<std::uint32_t, Address> controllers_; // gamepad_id -> retained GCController*
    std::vector<std::uint32_t> controller_order_;
    std::uint32_t current_id_{};

    void install();

private:
    std::shared_ptr<GamepadHub> hub_;

    void invoke_block_regs(Address block, const CallRegs& regs) {
        if (!block) return;
        const auto fn = memory().read64(block + 16);
        if (!fn) return;
        static_cast<void>(EngineAdapter(process.calling_engine()).call_regs(fn, regs));
    }

    Address make_nsset(const std::vector<Address>& items) {
        const auto arr = cf.array(items);
        const auto cls_set = objc.find_class("NSSet");
        Address set_obj = 0;
        if (cls_set) {
            CallRegs regs{};
            regs.x[2] = arr;
            set_obj = objc.send(cls_set, "setWithArray:", regs).x0;
        }
        release(arr);
        return set_obj;
    }

    Address make_nsdict(const std::vector<std::pair<std::string, Address>>& items) {
        std::vector<std::pair<Address, Address>> pairs;
        pairs.reserve(items.size());
        for (const auto& [k, v] : items) {
            if (!v) continue;
            pairs.emplace_back(cf.string(k), v);
        }
        const auto dict = cf.dictionary(pairs);
        for (const auto& [k, _] : pairs) release(k);
        return bridge->autorelease(dict);
    }

    Address make_button(const std::string& name, bool analog, Address collection = 0) {
        const auto obj = objc.allocate(button_cls);
        const auto st = objc.host_state<ElementState>(obj);
        st->analog = analog;
        st->collection = collection;
        st->localized_name = name;
        st->unmapped_localized_name = name;
        st->aliases.push_back(name);
        return obj;
    }

    Address make_axis(const std::string& name, Address collection = 0) {
        const auto obj = objc.allocate(axis_cls);
        const auto st = objc.host_state<ElementState>(obj);
        st->analog = true;
        st->collection = collection;
        st->localized_name = name;
        st->unmapped_localized_name = name;
        st->aliases.push_back(name);
        return obj;
    }

    Address make_dpad(const std::string& name, bool analog) {
        const auto obj = objc.allocate(dpad_cls);
        const auto st = objc.host_state<ElementState>(obj);
        st->analog = analog;
        st->localized_name = name;
        st->unmapped_localized_name = name;
        st->aliases.push_back(name);
        st->x_axis = make_axis(name + " X Axis", obj);
        st->y_axis = make_axis(name + " Y Axis", obj);
        st->up = make_button(name + " Up", analog, obj);
        st->down = make_button(name + " Down", analog, obj);
        st->left = make_button(name + " Left", analog, obj);
        st->right = make_button(name + " Right", analog, obj);
        return obj;
    }

    static bool is_dualshock(std::uint16_t vid, std::uint16_t pid) noexcept {
        return vid == 0x054CU && (pid == 0x05C4U || pid == 0x09CCU || pid == 0x0BA0U);
    }
    static bool is_dualsense(std::uint16_t vid, std::uint16_t pid) noexcept {
        return vid == 0x054CU && (pid == 0x0CE6U || pid == 0x0DF2U);
    }
    static std::string category_for(std::uint16_t vid, std::uint16_t pid) {
        if (vid == 0x045EU) return "Xbox One";
        if (is_dualsense(vid, pid)) return "DualSense";
        if (is_dualshock(vid, pid)) return "DualShock 4";
        if (vid == 0x057EU && pid == 0x2009U) return "Switch Pro Controller";
        return "Game Controller";
    }

    Address make_adaptive_trigger(const std::string& name) {
        const auto obj = objc.allocate(adaptive_trigger_cls);
        const auto st = objc.host_state<ElementState>(obj);
        st->analog = true;
        st->localized_name = name;
        st->unmapped_localized_name = name;
        st->aliases.push_back(name);
        return obj;
    }

    Address make_profile(Address controller_obj, std::uint16_t vid = 0x045EU, std::uint16_t pid = 0x028EU) {
        const bool ds5 = is_dualsense(vid, pid);
        const bool ds4 = is_dualshock(vid, pid);
        const Address target_cls = ds5 ? dualsense_cls
                                 : ds4 ? dualshock_cls
                                 : (vid == 0x045EU) ? xbox_cls
                                 : extended_cls;
        const auto prof = objc.allocate(target_cls);
        const auto ps = objc.host_state<ProfileState>(prof);
        ps->controller = controller_obj;
        auto reg = [&](Address& slot, Address obj, std::initializer_list<const char*> names) {
            slot = obj;
            ps->owned_elements.push_back(obj);
            for (const char* n : names) ps->by_name[n] = obj;
        };
        reg(ps->dpad, make_dpad("DirectionPad", false), {"DirectionPad", "DirectionalDpad"});
        reg(ps->left_thumbstick, make_dpad("LeftThumbstick", true), {"LeftThumbstick"});
        reg(ps->right_thumbstick, make_dpad("RightThumbstick", true), {"RightThumbstick"});
        reg(ps->button_a, make_button("ButtonA", false), {"ButtonA"});
        reg(ps->button_b, make_button("ButtonB", false), {"ButtonB"});
        reg(ps->button_x, make_button("ButtonX", false), {"ButtonX"});
        reg(ps->button_y, make_button("ButtonY", false), {"ButtonY"});
        reg(ps->left_shoulder, make_button("LeftShoulder", false), {"LeftShoulder", "LeftBumper"});
        reg(ps->right_shoulder, make_button("RightShoulder", false), {"RightShoulder", "RightBumper"});
        reg(ps->left_trigger, ds5 ? make_adaptive_trigger("LeftTrigger") : make_button("LeftTrigger", true), {"LeftTrigger"});
        reg(ps->right_trigger, ds5 ? make_adaptive_trigger("RightTrigger") : make_button("RightTrigger", true), {"RightTrigger"});
        reg(ps->left_thumbstick_button, make_button("LeftThumbstickButton", false), {"LeftThumbstickButton"});
        reg(ps->right_thumbstick_button, make_button("RightThumbstickButton", false), {"RightThumbstickButton"});
        reg(ps->button_menu, make_button("ButtonMenu", false), {"ButtonMenu"});
        reg(ps->button_options, make_button("ButtonOptions", false), {"ButtonOptions"});
        reg(ps->button_home, make_button("ButtonHome", false), {"ButtonHome"});
        reg(ps->button_share, make_button("ButtonShare", false), {"ButtonShare"});
        if (ds4 || ds5) {
            reg(ps->touchpad_button, make_button("DualShockTouchpadButton", false), {"DualShockTouchpadButton"});
            reg(ps->touchpad_primary, make_dpad("DualShockTouchpadOne", true), {"DualShockTouchpadOne"});
            reg(ps->touchpad_secondary, make_dpad("DualShockTouchpadTwo", true), {"DualShockTouchpadTwo"});
        }
        return prof;
    }

    Address make_micro_profile(Address controller_obj, Address extended_obj) {
        const auto micro = objc.allocate(micro_cls);
        const auto ms = objc.host_state<ProfileState>(micro);
        ms->controller = controller_obj;
        if (const auto es = objc.find_host_state<ProfileState>(extended_obj)) {
            auto share = [&](Address& dst, Address src, const char* name) {
                if (!src) return;
                dst = retain(src);
                ms->owned_elements.push_back(dst);
                ms->by_name[name] = dst;
            };
            share(ms->dpad, es->dpad, "MicroGamepadDpad");
            share(ms->button_a, es->button_a, "MicroGamepadButtonA");
            share(ms->button_x, es->button_x, "MicroGamepadButtonX");
            share(ms->button_menu, es->button_menu, "MicroGamepadButtonMenu");
        }
        return micro;
    }

    Address create_controller(const host::input::GamepadSnapshot& snap) {
        const auto ctrl = objc.allocate(controller_cls);
        const auto cs = objc.host_state<ControllerState>(ctrl);
        cs->gamepad_id = snap.info.id;
        cs->vendor_id = snap.info.vendor_id;
        cs->product_id = snap.info.product_id;
        cs->vendor_name = snap.info.name.empty() ? "Game Controller" : snap.info.name;
        cs->product_category = category_for(snap.info.vendor_id, snap.info.product_id);
        cs->attached_to_device = false;
        cs->snapshot = false;
        cs->player_index = -1;
        cs->handler_queue = bridge->main_queue();
        if (cs->handler_queue) static_cast<void>(call(libsystem, "_dispatch_retain", {cs->handler_queue}));
        cs->extended_gamepad = make_profile(ctrl, snap.info.vendor_id, snap.info.product_id);
        cs->micro_gamepad = make_micro_profile(ctrl, cs->extended_gamepad);
        if (is_dualshock(snap.info.vendor_id, snap.info.product_id) ||
            is_dualsense(snap.info.vendor_id, snap.info.product_id)) {
            cs->light = objc.allocate(light_cls);
            const auto ls = objc.host_state<LightState>(cs->light);
            ls->color = objc.allocate(color_cls);
            cs->motion = objc.allocate(motion_cls);
            objc.host_state<MotionState>(cs->motion)->controller = ctrl;
        }
        if (snap.info.has_battery) {
            cs->battery = objc.allocate(battery_cls);
            const auto bs = objc.host_state<BatteryPayload>(cs->battery);
            bs->level = snap.state.battery_level;
            bs->state = map_battery_state(snap.state.battery_state);
        }
        if (snap.info.has_rumble) {
            cs->haptics = objc.allocate(haptics_cls);
            objc.host_state<HapticsPayload>(cs->haptics)->gamepad_id = snap.info.id;
        }
        apply_state_to_profile(cs->extended_gamepad, snap.state, nullptr);
        cs->last_state = snap.state;
        return ctrl;
    }

    static std::int64_t map_battery_state(host::input::BatteryState st) {
        switch (st) {
        case host::input::BatteryState::discharging: return 1;
        case host::input::BatteryState::charging: return 2;
        case host::input::BatteryState::full:
        case host::input::BatteryState::wired: return 3;
        default: return 0;
        }
    }

    struct PendingCallbacks {
        Address queue{};
        Address profile{};
        std::vector<std::function<void()>> tasks;
    };

    void update_button_element(Address btn, float new_val, PendingCallbacks* pending) {
        if (!btn) return;
        const auto st = objc.find_host_state<ElementState>(btn);
        if (!st) return;
        new_val = std::clamp(new_val, 0.0f, 1.0f);
        const bool new_pressed = new_val > 0.0f;
        Address val_cb{}, press_cb{};
        bool val_changed = false, press_changed = false;
        {
            std::lock_guard lock(st->mutex);
            const bool old_pressed = st->value > 0.0f;
            val_changed = std::fabs(st->value - new_val) > 1e-4f;
            press_changed = old_pressed != new_pressed;
            if (!val_changed && !press_changed) return;
            st->value = new_val;
            st->touched = new_pressed;
            val_cb = st->value_changed_handler;
            press_cb = st->pressed_changed_handler;
        }
        if (!pending) return;
        if (val_cb) {
            const auto cb = bridge->block_copy(val_cb);
            static_cast<void>(retain(btn));
            pending->tasks.push_back([this, cb, btn, new_val, new_pressed] {
                CallRegs regs{};
                regs.x[0] = cb;
                regs.x[1] = btn;
                regs.x[2] = new_pressed ? 1 : 0;
                regs.set_s(0, new_val);
                invoke_block_regs(cb, regs);
                bridge->block_release(cb);
                release(btn);
            });
        }
        if (press_changed && press_cb) {
            const auto cb = bridge->block_copy(press_cb);
            static_cast<void>(retain(btn));
            pending->tasks.push_back([this, cb, btn, new_val, new_pressed] {
                CallRegs regs{};
                regs.x[0] = cb;
                regs.x[1] = btn;
                regs.x[2] = new_pressed ? 1 : 0;
                regs.set_s(0, new_val);
                invoke_block_regs(cb, regs);
                bridge->block_release(cb);
                release(btn);
            });
        }
        if (pending->profile) {
            const auto ps = objc.find_host_state<ProfileState>(pending->profile);
            Address prof_cb{};
            if (ps) {
                std::lock_guard lock(ps->mutex);
                prof_cb = ps->value_changed_handler;
            }
            if (prof_cb) {
                const auto cb = bridge->block_copy(prof_cb);
                const auto prof = pending->profile;
                static_cast<void>(retain(prof));
                static_cast<void>(retain(btn));
                pending->tasks.push_back([this, cb, prof, btn] {
                    static_cast<void>(bridge->invoke_block(cb, {prof, btn}));
                    bridge->block_release(cb);
                    release(btn);
                    release(prof);
                });
            }
        }
    }

    void update_axis_element(Address axis, float new_val, PendingCallbacks* pending) {
        if (!axis) return;
        const auto st = objc.find_host_state<ElementState>(axis);
        if (!st) return;
        new_val = std::clamp(new_val, -1.0f, 1.0f);
        Address val_cb{};
        {
            std::lock_guard lock(st->mutex);
            if (std::fabs(st->value - new_val) <= 1e-4f) return;
            st->value = new_val;
            val_cb = st->value_changed_handler;
        }
        if (!pending || !val_cb) return;
        const auto cb = bridge->block_copy(val_cb);
        static_cast<void>(retain(axis));
        pending->tasks.push_back([this, cb, axis, new_val] {
            CallRegs regs{};
            regs.x[0] = cb;
            regs.x[1] = axis;
            regs.set_s(0, new_val);
            invoke_block_regs(cb, regs);
            bridge->block_release(cb);
            release(axis);
        });
    }

    void update_dpad_element(Address dpad, float nx, float ny, PendingCallbacks* pending) {
        if (!dpad) return;
        const auto st = objc.find_host_state<ElementState>(dpad);
        if (!st) return;
        nx = std::clamp(nx, -1.0f, 1.0f);
        ny = std::clamp(ny, -1.0f, 1.0f);
        Address x_axis{}, y_axis{}, up{}, down{}, left{}, right{}, val_cb{};
        bool changed = false;
        {
            std::lock_guard lock(st->mutex);
            changed = std::fabs(st->x_value - nx) > 1e-4f || std::fabs(st->y_value - ny) > 1e-4f;
            if (!changed) return;
            st->x_value = nx;
            st->y_value = ny;
            x_axis = st->x_axis;
            y_axis = st->y_axis;
            up = st->up;
            down = st->down;
            left = st->left;
            right = st->right;
            val_cb = st->value_changed_handler;
        }
        update_axis_element(x_axis, nx, pending);
        update_axis_element(y_axis, ny, pending);
        // Update child directional buttons (without firing profile callback redundantly).
        PendingCallbacks child_only{};
        PendingCallbacks* child_ptr = pending ? &child_only : nullptr;
        update_button_element(up, ny > 0.0f ? ny : 0.0f, child_ptr);
        update_button_element(down, ny < 0.0f ? -ny : 0.0f, child_ptr);
        update_button_element(right, nx > 0.0f ? nx : 0.0f, child_ptr);
        update_button_element(left, nx < 0.0f ? -nx : 0.0f, child_ptr);
        if (!pending) return;
        for (auto& t : child_only.tasks) pending->tasks.push_back(std::move(t));
        if (val_cb) {
            const auto cb = bridge->block_copy(val_cb);
            static_cast<void>(retain(dpad));
            pending->tasks.push_back([this, cb, dpad, nx, ny] {
                CallRegs regs{};
                regs.x[0] = cb;
                regs.x[1] = dpad;
                regs.set_s(0, nx);
                regs.set_s(1, ny);
                invoke_block_regs(cb, regs);
                bridge->block_release(cb);
                release(dpad);
            });
        }
        if (pending->profile) {
            const auto ps = objc.find_host_state<ProfileState>(pending->profile);
            Address prof_cb{};
            if (ps) {
                std::lock_guard lock(ps->mutex);
                prof_cb = ps->value_changed_handler;
            }
            if (prof_cb) {
                const auto cb = bridge->block_copy(prof_cb);
                const auto prof = pending->profile;
                static_cast<void>(retain(prof));
                static_cast<void>(retain(dpad));
                pending->tasks.push_back([this, cb, prof, dpad] {
                    static_cast<void>(bridge->invoke_block(cb, {prof, dpad}));
                    bridge->block_release(cb);
                    release(dpad);
                    release(prof);
                });
            }
        }
    }

    void apply_state_to_profile(Address profile, const host::input::GamepadState& st, PendingCallbacks* pending) {
        if (!profile) return;
        const auto ps = objc.find_host_state<ProfileState>(profile);
        if (!ps) return;
        {
            std::lock_guard lock(ps->mutex);
            ps->last_event_timestamp = static_cast<double>(st.timestamp_ns) * 1e-9;
        }
        const auto bit = [&](std::uint32_t mask) { return (st.buttons & mask) ? 1.0f : 0.0f; };
        const float dx = ((st.buttons & host::input::button_dpad_right) ? 1.0f : 0.0f) -
                         ((st.buttons & host::input::button_dpad_left) ? 1.0f : 0.0f);
        const float dy = ((st.buttons & host::input::button_dpad_up) ? 1.0f : 0.0f) -
                         ((st.buttons & host::input::button_dpad_down) ? 1.0f : 0.0f);

        update_dpad_element(ps->dpad, dx, dy, pending);
        update_dpad_element(ps->left_thumbstick, st.left_x, st.left_y, pending);
        update_dpad_element(ps->right_thumbstick, st.right_x, st.right_y, pending);
        update_button_element(ps->button_a, bit(host::input::button_a), pending);
        update_button_element(ps->button_b, bit(host::input::button_b), pending);
        update_button_element(ps->button_x, bit(host::input::button_x), pending);
        update_button_element(ps->button_y, bit(host::input::button_y), pending);
        update_button_element(ps->left_shoulder, bit(host::input::button_left_shoulder), pending);
        update_button_element(ps->right_shoulder, bit(host::input::button_right_shoulder), pending);
        update_button_element(ps->left_trigger, st.left_trigger, pending);
        update_button_element(ps->right_trigger, st.right_trigger, pending);
        update_button_element(ps->left_thumbstick_button, bit(host::input::button_left_thumb), pending);
        update_button_element(ps->right_thumbstick_button, bit(host::input::button_right_thumb), pending);
        update_button_element(ps->button_menu, bit(host::input::button_start), pending);
        update_button_element(ps->button_options, bit(host::input::button_back), pending);
        update_button_element(ps->button_home, bit(host::input::button_guide), pending);
        update_button_element(ps->button_share, bit(host::input::button_share), pending);
    }

    void post_notification_on_main(const char* name_str, Address object) {
        const auto main_q = bridge->main_queue();
        if (!main_q) return;
        if (object) static_cast<void>(retain(object));
        std::string name(name_str);
        bridge->dispatch_async(main_q, [this, name = std::move(name), object] {
            const auto nc_cls = objc.find_class("NSNotificationCenter");
            if (nc_cls) {
                const auto center = objc.send(nc_cls, "defaultCenter").x0;
                if (center) {
                    const auto n = cf.string(name);
                    CallRegs regs{};
                    regs.x[2] = n;
                    regs.x[3] = object;
                    static_cast<void>(objc.send(center, "postNotificationName:object:", regs));
                    release(n);
                }
            }
            if (object) release(object);
        });
    }

    void on_snapshots(const std::vector<host::input::GamepadSnapshot>& snapshots) {
        std::vector<Address> added;
        std::vector<Address> removed;
        Address became_current = 0;
        Address stopped_current = 0;
        std::vector<PendingCallbacks> callback_batches;

        {
            std::lock_guard lock(mgr_mutex_);
            std::set<std::uint32_t> seen;
            for (const auto& snap : snapshots) {
                seen.insert(snap.info.id);
                const auto found = controllers_.find(snap.info.id);
                if (found == controllers_.end()) {
                    const auto ctrl = create_controller(snap);
                    controllers_.emplace(snap.info.id, ctrl);
                    controller_order_.push_back(snap.info.id);
                    added.push_back(retain(ctrl));
                    if (current_id_ == 0) {
                        current_id_ = snap.info.id;
                        became_current = retain(ctrl);
                    }
                } else {
                    const auto ctrl = found->second;
                    const auto cs = objc.find_host_state<ControllerState>(ctrl);
                    if (!cs) continue;
                    bool changed = false;
                    Address queue{}, profile{}, bat{};
                    {
                        std::lock_guard clock(cs->mutex);
                        changed = (snap.state.packet_number != cs->last_state.packet_number) ||
                                  (snap.state.buttons != cs->last_state.buttons) ||
                                  (snap.state.left_x != cs->last_state.left_x) ||
                                  (snap.state.left_y != cs->last_state.left_y) ||
                                  (snap.state.right_x != cs->last_state.right_x) ||
                                  (snap.state.right_y != cs->last_state.right_y) ||
                                  (snap.state.left_trigger != cs->last_state.left_trigger) ||
                                  (snap.state.right_trigger != cs->last_state.right_trigger);
                        if (changed) cs->last_state = snap.state;
                        queue = cs->handler_queue ? cs->handler_queue : bridge->main_queue();
                        profile = cs->extended_gamepad;
                        bat = cs->battery;
                    }
                    if (bat) {
                        if (const auto bs = objc.find_host_state<BatteryPayload>(bat)) {
                            std::lock_guard block(bs->mutex);
                            bs->level = snap.state.battery_level;
                            bs->state = map_battery_state(snap.state.battery_state);
                        }
                    }
                    if (changed && profile) {
                        PendingCallbacks batch{};
                        batch.queue = queue;
                        batch.profile = profile;
                        apply_state_to_profile(profile, snap.state, &batch);
                        if (!batch.tasks.empty() && batch.queue) callback_batches.push_back(std::move(batch));
                        if (current_id_ != snap.info.id) {
                            if (const auto prev = controllers_.find(current_id_); prev != controllers_.end()) {
                                stopped_current = retain(prev->second);
                            }
                            current_id_ = snap.info.id;
                            became_current = retain(ctrl);
                        }
                    }
                }
            }
            for (auto it = controller_order_.begin(); it != controller_order_.end(); ) {
                if (!seen.contains(*it)) {
                    const std::uint32_t dead_id = *it;
                    it = controller_order_.erase(it);
                    if (const auto c_it = controllers_.find(dead_id); c_it != controllers_.end()) {
                        const Address dead_ctrl = c_it->second;
                        controllers_.erase(c_it);
                        removed.push_back(dead_ctrl); // transfers ownership from controllers_
                        if (current_id_ == dead_id) {
                            stopped_current = retain(dead_ctrl);
                            current_id_ = controller_order_.empty() ? 0 : controller_order_.front();
                            if (current_id_ != 0) became_current = retain(controllers_[current_id_]);
                        }
                    }
                } else {
                    ++it;
                }
            }
        }

        for (const auto ctrl : added) {
            post_notification_on_main("GCControllerDidConnectNotification", ctrl);
            release(ctrl);
        }
        if (stopped_current) {
            post_notification_on_main("GCControllerDidStopBeingCurrentNotification", stopped_current);
            release(stopped_current);
        }
        if (became_current) {
            post_notification_on_main("GCControllerDidBecomeCurrentNotification", became_current);
            release(became_current);
        }
        for (auto& batch : callback_batches) {
            auto tasks = std::make_shared<std::vector<std::function<void()>>>(std::move(batch.tasks));
            bridge->dispatch_async(batch.queue, [tasks = std::move(tasks)] {
                for (auto& fn : *tasks) fn();
            });
        }
        for (const auto ctrl : removed) {
            post_notification_on_main("GCControllerDidDisconnectNotification", ctrl);
            release(ctrl);
        }
    }
};

void GameControllerProvider::install() {
    ProcessContext::add_provider_library(std::string(game_controller));

    // ---- Notifications & constants ----
    string(game_controller, "_GCControllerDidConnectNotification", "GCControllerDidConnectNotification");
    string(game_controller, "_GCControllerDidDisconnectNotification", "GCControllerDidDisconnectNotification");
    string(game_controller, "_GCControllerDidBecomeCurrentNotification", "GCControllerDidBecomeCurrentNotification");
    string(game_controller, "_GCControllerDidStopBeingCurrentNotification", "GCControllerDidStopBeingCurrentNotification");
    string(game_controller, "_GCKeyboardDidConnectNotification", "GCKeyboardDidConnectNotification");
    string(game_controller, "_GCKeyboardDidDisconnectNotification", "GCKeyboardDidDisconnectNotification");
    string(game_controller, "_GCMouseDidConnectNotification", "GCMouseDidConnectNotification");
    string(game_controller, "_GCMouseDidDisconnectNotification", "GCMouseDidDisconnectNotification");
    for (const auto* name : {"Default", "All", "Handles", "LeftHandle", "RightHandle", "Triggers", "LeftTrigger", "RightTrigger"})
        string(game_controller, std::string("_GCHapticsLocality") + name, name);
    float_constant(game_controller, "_GCHapticDurationInfinite", std::numeric_limits<float>::infinity());
    for (const auto* name : {"ButtonA", "ButtonB", "ButtonX", "ButtonY", "ButtonHome", "ButtonMenu", "ButtonOptions", "ButtonShare",
                             "DirectionPad", "LeftThumbstick", "RightThumbstick", "LeftThumbstickButton", "RightThumbstickButton",
                             "LeftShoulder", "RightShoulder", "LeftTrigger", "RightTrigger", "LeftBumper", "RightBumper", "LeftPaddle",
                             "RightPaddle", "LeftSideButton", "RightSideButton", "XboxPaddleOne", "XboxPaddleTwo", "XboxPaddleThree",
                             "XboxPaddleFour", "DualShockTouchpadOne", "DualShockTouchpadTwo", "DualShockTouchpadButton", "Thumbstick",
                             "ThumbstickButton", "Trigger", "GripButton", "StylusTip", "StylusPrimaryButton", "StylusSecondaryButton",
                             "DirectionalDpad", "DirectionalCardinalDpad", "DirectionalCenterButton", "DirectionalTouchSurfaceButton",
                             "MicroGamepadDpad", "MicroGamepadButtonA", "MicroGamepadButtonX", "MicroGamepadButtonMenu"})
        string(game_controller, std::string("_GCInput") + name, name);

    // ---- GCColor ----
    color_cls = cls(game_controller, "GCColor", "NSObject");
    real_properties(color_cls, {"red", "green", "blue"}, true);
    method(color_cls, "initWithRed:green:blue:", [this](CpuState& s, GuestMemory&) {
        const auto state = properties(s.x[0]);
        std::lock_guard lock(state->mutex);
        state->reals["red"] = real32(s, 0);
        state->reals["green"] = real32(s, 1);
        state->reals["blue"] = real32(s, 2);
    }, false, "@@:fff");
    method(color_cls, "copyWithZone:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.send(s.x[0], "retain").x0;
    }, false, "@@:^{_NSZone=}");

    // ---- GCControllerElement ----
    element_cls = cls(game_controller, "GCControllerElement", "NSObject");
    method(element_cls, "isAnalog", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = st->analog ? 1 : 0;
    }, false, "B@:");
    method(element_cls, "setIsAnalog:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        st->analog = s.x[2] != 0;
    }, false, "v@:B");
    method(element_cls, "isBoundToSystemGesture", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = st->bound_to_system_gesture ? 1 : 0;
    }, false, "B@:");
    method(element_cls, "setIsBoundToSystemGesture:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        st->bound_to_system_gesture = s.x[2] != 0;
    }, false, "v@:B");
    method(element_cls, "preferredSystemGestureState", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = static_cast<Address>(st->preferred_system_gesture_state);
    }, false, "q@:");
    method(element_cls, "setPreferredSystemGestureState:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        st->preferred_system_gesture_state = static_cast<std::int64_t>(s.x[2]);
    }, false, "v@:q");
    method(element_cls, "collection", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = st->collection;
    });
    method(element_cls, "aliases", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::vector<std::string> names;
        { std::lock_guard lock(st->mutex); names = st->aliases; }
        std::vector<Address> cf_names;
        cf_names.reserve(names.size());
        for (const auto& n : names) cf_names.push_back(cf.string(n));
        s.x[0] = make_nsset(cf_names);
        for (const auto a : cf_names) release(a);
    });
    auto str_prop = [&](std::string_view getter, std::string_view setter, std::string ElementState::*field) {
        method(element_cls, getter, [this, field](CpuState& s, GuestMemory&) {
            const auto st = objc.host_state<ElementState>(s.x[0]);
            std::string val;
            { std::lock_guard lock(st->mutex); val = st.get()->*field; }
            s.x[0] = val.empty() ? 0 : bridge->autorelease(cf.string(val));
        });
        method(element_cls, setter, [this, field](CpuState& s, GuestMemory&) {
            const auto st = objc.host_state<ElementState>(s.x[0]);
            std::string val = s.x[2] ? cf.utf8(s.x[2]) : std::string{};
            std::lock_guard lock(st->mutex);
            st.get()->*field = std::move(val);
        }, false, "v@:@");
    };
    str_prop("localizedName", "setLocalizedName:", &ElementState::localized_name);
    str_prop("unmappedLocalizedName", "setUnmappedLocalizedName:", &ElementState::unmapped_localized_name);
    str_prop("sfSymbolsName", "setSfSymbolsName:", &ElementState::sf_symbols_name);
    str_prop("unmappedSfSymbolsName", "setUnmappedSfSymbolsName:", &ElementState::unmapped_sf_symbols_name);
    method(element_cls, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto st = objc.find_host_state<ElementState>(s.x[0])) {
            Address h1{}, h2{}, h3{}, c1{}, c2{}, c3{}, c4{}, c5{}, c6{};
            {
                std::lock_guard lock(st->mutex);
                h1 = std::exchange(st->value_changed_handler, 0);
                h2 = std::exchange(st->pressed_changed_handler, 0);
                h3 = std::exchange(st->touched_changed_handler, 0);
                c1 = std::exchange(st->x_axis, 0);
                c2 = std::exchange(st->y_axis, 0);
                c3 = std::exchange(st->up, 0);
                c4 = std::exchange(st->down, 0);
                c5 = std::exchange(st->left, 0);
                c6 = std::exchange(st->right, 0);
            }
            if (h1) bridge->block_release(h1);
            if (h2) bridge->block_release(h2);
            if (h3) bridge->block_release(h3);
            for (const auto child : {c1, c2, c3, c4, c5, c6}) release(child);
        }
        static_cast<void>(objc.send_super(s.x[0], element_cls, objc.selector("dealloc")));
    }, false, "v@:");

    auto block_prop = [&](Address target, std::string_view getter, std::string_view setter, Address ElementState::*field) {
        method(target, getter, [this, field](CpuState& s, GuestMemory&) {
            const auto st = objc.host_state<ElementState>(s.x[0]);
            std::lock_guard lock(st->mutex);
            s.x[0] = st.get()->*field;
        }, false, "@?@:");
        method(target, setter, [this, field](CpuState& s, GuestMemory&) {
            const auto st = objc.host_state<ElementState>(s.x[0]);
            const auto copied = s.x[2] ? bridge->block_copy(s.x[2]) : 0;
            Address prev{};
            { std::lock_guard lock(st->mutex); prev = std::exchange(st.get()->*field, copied); }
            if (prev) bridge->block_release(prev);
        }, false, "v@:@?");
    };

    // ---- GCControllerButtonInput ----
    button_cls = cls(game_controller, "GCControllerButtonInput", "GCControllerElement");
    method(button_cls, "value", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        return_real32(s, st->value);
    }, false, "f@:");
    method(button_cls, "setValue:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        const float v = std::clamp(real32(s, 0), 0.0f, 1.0f);
        std::lock_guard lock(st->mutex);
        st->value = v;
        if (v > 0.0f) st->touched = true;
    }, false, "v@:f");
    method(button_cls, "isPressed", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = st->value > 0.0f ? 1 : 0;
    }, false, "B@:");
    method(button_cls, "isTouched", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        s.x[0] = (st->touched || st->value > 0.0f) ? 1 : 0;
    }, false, "B@:");
    method(button_cls, "setIsTouched:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        st->touched = s.x[2] != 0;
    }, false, "v@:B");
    block_prop(button_cls, "valueChangedHandler", "setValueChangedHandler:", &ElementState::value_changed_handler);
    block_prop(button_cls, "pressedChangedHandler", "setPressedChangedHandler:", &ElementState::pressed_changed_handler);
    block_prop(button_cls, "touchedChangedHandler", "setTouchedChangedHandler:", &ElementState::touched_changed_handler);

    // ---- GCControllerAxisInput ----
    axis_cls = cls(game_controller, "GCControllerAxisInput", "GCControllerElement");
    method(axis_cls, "value", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        std::lock_guard lock(st->mutex);
        return_real32(s, st->value);
    }, false, "f@:");
    method(axis_cls, "setValue:", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.host_state<ElementState>(s.x[0]);
        const float v = std::clamp(real32(s, 0), -1.0f, 1.0f);
        std::lock_guard lock(st->mutex);
        st->value = v;
    }, false, "v@:f");
    block_prop(axis_cls, "valueChangedHandler", "setValueChangedHandler:", &ElementState::value_changed_handler);

    // ---- GCControllerDirectionPad ----
    dpad_cls = cls(game_controller, "GCControllerDirectionPad", "GCControllerElement");
    auto dpad_child = [&](std::string_view sel, Address ElementState::*field) {
        method(dpad_cls, sel, [this, field](CpuState& s, GuestMemory&) {
            const auto st = objc.host_state<ElementState>(s.x[0]);
            std::lock_guard lock(st->mutex);
            s.x[0] = st.get()->*field;
        });
    };
    dpad_child("xAxis", &ElementState::x_axis);
    dpad_child("yAxis", &ElementState::y_axis);
    dpad_child("up", &ElementState::up);
    dpad_child("down", &ElementState::down);
    dpad_child("left", &ElementState::left);
    dpad_child("right", &ElementState::right);
    block_prop(dpad_cls, "valueChangedHandler", "setValueChangedHandler:", &ElementState::value_changed_handler);
    method(dpad_cls, "setValueForXAxis:yAxis:", [this](CpuState& s, GuestMemory&) {
        update_dpad_element(s.x[0], real32(s, 0), real32(s, 1), nullptr);
    }, false, "v@:ff");

    // ---- GCPhysicalInputProfile ----
    profile_cls = cls(game_controller, "GCPhysicalInputProfile", "NSObject");
    method(profile_cls, "device", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->controller : 0;
    });
    method(profile_cls, "lastEventTimestamp", [this](CpuState& s, GuestMemory&) {
        double ts = 0.0;
        if (const auto ps = objc.find_host_state<ProfileState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            ts = ps->last_event_timestamp;
        }
        return_real(s, ts);
    }, false, "d@:");
    method(profile_cls, "objectForKeyedSubscript:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[2]);
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        if (!ps) { s.x[0] = 0; return; }
        std::lock_guard lock(ps->mutex);
        const auto it = ps->by_name.find(key);
        s.x[0] = it != ps->by_name.end() ? it->second : 0;
    }, false, "@@:@");
    method(profile_cls, "elements", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<std::pair<std::string, Address>> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto& [k, v] : ps->by_name) items.emplace_back(k, v);
        }
        s.x[0] = make_nsdict(items);
    });
    method(profile_cls, "buttons", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<std::pair<std::string, Address>> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto& [k, v] : ps->by_name) {
                if (objc.object_class(v) == button_cls) items.emplace_back(k, v);
            }
        }
        s.x[0] = make_nsdict(items);
    });
    method(profile_cls, "axes", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<std::pair<std::string, Address>> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto& [k, v] : ps->by_name) {
                if (objc.object_class(v) == axis_cls) items.emplace_back(k, v);
            }
        }
        s.x[0] = make_nsdict(items);
    });
    method(profile_cls, "dpads", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<std::pair<std::string, Address>> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto& [k, v] : ps->by_name) {
                if (objc.object_class(v) == dpad_cls) items.emplace_back(k, v);
            }
        }
        s.x[0] = make_nsdict(items);
    });
    method(profile_cls, "allElements", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<Address> items;
        if (ps) { std::lock_guard lock(ps->mutex); items = ps->owned_elements; }
        s.x[0] = make_nsset(items);
    });
    method(profile_cls, "allButtons", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<Address> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto e : ps->owned_elements) if (objc.object_class(e) == button_cls) items.push_back(e);
        }
        s.x[0] = make_nsset(items);
    });
    method(profile_cls, "allAxes", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<Address> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto e : ps->owned_elements) if (objc.object_class(e) == axis_cls) items.push_back(e);
        }
        s.x[0] = make_nsset(items);
    });
    method(profile_cls, "allDpads", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        std::vector<Address> items;
        if (ps) {
            std::lock_guard lock(ps->mutex);
            for (const auto e : ps->owned_elements) if (objc.object_class(e) == dpad_cls) items.push_back(e);
        }
        s.x[0] = make_nsset(items);
    });
    method(profile_cls, "capture", [this](CpuState& s, GuestMemory&) {
        const auto copy = make_profile(0);
        if (const auto src = objc.find_host_state<ProfileState>(s.x[0])) {
            if (const auto ctrl = src->controller ? objc.find_host_state<ControllerState>(src->controller) : nullptr) {
                host::input::GamepadState snap{};
                { std::lock_guard lock(ctrl->mutex); snap = ctrl->last_state; }
                apply_state_to_profile(copy, snap, nullptr);
            }
        }
        s.x[0] = bridge->autorelease(copy);
    });
    method(profile_cls, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<ProfileState>(s.x[0])) {
            Address h{};
            std::vector<Address> elems;
            {
                std::lock_guard lock(ps->mutex);
                h = std::exchange(ps->value_changed_handler, 0);
                elems = std::move(ps->owned_elements);
                ps->by_name.clear();
            }
            if (h) bridge->block_release(h);
            for (const auto e : elems) release(e);
        }
        static_cast<void>(objc.send_super(s.x[0], profile_cls, objc.selector("dealloc")));
    }, false, "v@:");

    // ---- GCExtendedGamepad & subclasses ----
    extended_cls = cls(game_controller, "GCExtendedGamepad", "GCPhysicalInputProfile");
    method(extended_cls, "controller", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->controller : 0;
    });
    auto prof_elem = [&](std::string_view sel, Address ProfileState::*field) {
        method(extended_cls, sel, [this, field](CpuState& s, GuestMemory&) {
            const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
            s.x[0] = ps ? ps.get()->*field : 0;
        });
    };
    prof_elem("dpad", &ProfileState::dpad);
    prof_elem("leftThumbstick", &ProfileState::left_thumbstick);
    prof_elem("rightThumbstick", &ProfileState::right_thumbstick);
    prof_elem("buttonA", &ProfileState::button_a);
    prof_elem("buttonB", &ProfileState::button_b);
    prof_elem("buttonX", &ProfileState::button_x);
    prof_elem("buttonY", &ProfileState::button_y);
    prof_elem("leftShoulder", &ProfileState::left_shoulder);
    prof_elem("rightShoulder", &ProfileState::right_shoulder);
    prof_elem("leftTrigger", &ProfileState::left_trigger);
    prof_elem("rightTrigger", &ProfileState::right_trigger);
    prof_elem("leftThumbstickButton", &ProfileState::left_thumbstick_button);
    prof_elem("rightThumbstickButton", &ProfileState::right_thumbstick_button);
    prof_elem("buttonMenu", &ProfileState::button_menu);
    prof_elem("buttonOptions", &ProfileState::button_options);
    prof_elem("buttonHome", &ProfileState::button_home);
    method(extended_cls, "valueChangedHandler", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        if (!ps) { s.x[0] = 0; return; }
        std::lock_guard lock(ps->mutex);
        s.x[0] = ps->value_changed_handler;
    }, false, "@?@:");
    method(extended_cls, "setValueChangedHandler:", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        if (!ps) return;
        const auto copied = s.x[2] ? bridge->block_copy(s.x[2]) : 0;
        Address prev{};
        { std::lock_guard lock(ps->mutex); prev = std::exchange(ps->value_changed_handler, copied); }
        if (prev) bridge->block_release(prev);
    }, false, "v@:@?");
    method(extended_cls, "saveSnapshot", [this](CpuState& s, GuestMemory&) {
        s.x[0] = objc.send(s.x[0], "capture").x0;
    });
    method(extended_cls, "setStateFromExtendedGamepad:", [this](CpuState& s, GuestMemory&) {
        const auto dst = objc.find_host_state<ProfileState>(s.x[0]);
        const auto src = s.x[2] ? objc.find_host_state<ProfileState>(s.x[2]) : nullptr;
        if (!dst || !src) return;
        const auto copy_btn = [&](Address d, Address o) {
            if (!d || !o) return;
            const auto os = objc.find_host_state<ElementState>(o);
            if (!os) return;
            float v{};
            { std::lock_guard lock(os->mutex); v = os->value; }
            update_button_element(d, v, nullptr);
        };
        const auto copy_pad = [&](Address d, Address o) {
            if (!d || !o) return;
            const auto os = objc.find_host_state<ElementState>(o);
            if (!os) return;
            float x{}, y{};
            { std::lock_guard lock(os->mutex); x = os->x_value; y = os->y_value; }
            update_dpad_element(d, x, y, nullptr);
        };
        copy_pad(dst->dpad, src->dpad);
        copy_pad(dst->left_thumbstick, src->left_thumbstick);
        copy_pad(dst->right_thumbstick, src->right_thumbstick);
        copy_btn(dst->button_a, src->button_a);
        copy_btn(dst->button_b, src->button_b);
        copy_btn(dst->button_x, src->button_x);
        copy_btn(dst->button_y, src->button_y);
        copy_btn(dst->left_shoulder, src->left_shoulder);
        copy_btn(dst->right_shoulder, src->right_shoulder);
        copy_btn(dst->left_trigger, src->left_trigger);
        copy_btn(dst->right_trigger, src->right_trigger);
        copy_btn(dst->left_thumbstick_button, src->left_thumbstick_button);
        copy_btn(dst->right_thumbstick_button, src->right_thumbstick_button);
        copy_btn(dst->button_menu, src->button_menu);
        copy_btn(dst->button_options, src->button_options);
        copy_btn(dst->button_home, src->button_home);
        copy_btn(dst->button_share, src->button_share);
        copy_btn(dst->touchpad_button, src->touchpad_button);
        copy_pad(dst->touchpad_primary, src->touchpad_primary);
        copy_pad(dst->touchpad_secondary, src->touchpad_secondary);
    }, false, "v@:@");

    // ---- GCControllerTouchpad & GCDualSenseAdaptiveTrigger ----
    touchpad_cls = cls(game_controller, "GCControllerTouchpad", "GCControllerElement");
    method(touchpad_cls, "button", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        s.x[0] = st ? st->touchpad_button : 0;
    });
    method(touchpad_cls, "touchSurface", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        s.x[0] = st ? st->touchpad_surface : 0;
    });
    method(touchpad_cls, "touchState", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        s.x[0] = st ? static_cast<Address>(st->touch_state) : 0;
    }, false, "q@:");
    method(touchpad_cls, "reportsAbsoluteTouchSurfaceValues", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        s.x[0] = (st && st->reports_absolute_touch) ? 1 : 0;
    }, false, "B@:");
    method(touchpad_cls, "setReportsAbsoluteTouchSurfaceValues:", [this](CpuState& s, GuestMemory&) {
        if (const auto st = objc.host_state<ElementState>(s.x[0])) st->reports_absolute_touch = s.x[2] != 0;
    }, false, "v@:B");

    adaptive_trigger_cls = cls(game_controller, "GCDualSenseAdaptiveTrigger", "GCControllerButtonInput");
    method(adaptive_trigger_cls, "mode", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        std::int64_t m = 0;
        if (st) { std::lock_guard lock(st->mutex); m = st->trigger_mode; }
        s.x[0] = static_cast<Address>(m);
    }, false, "q@:");
    method(adaptive_trigger_cls, "status", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        std::int64_t v = -1;
        if (st) { std::lock_guard lock(st->mutex); v = st->trigger_status; }
        s.x[0] = static_cast<Address>(v);
    }, false, "q@:");
    method(adaptive_trigger_cls, "armPosition", [this](CpuState& s, GuestMemory&) {
        const auto st = objc.find_host_state<ElementState>(s.x[0]);
        float pos = 0.0f;
        if (st) { std::lock_guard lock(st->mutex); pos = st->trigger_arm_position; }
        return_real32(s, pos);
    }, false, "f@:");
    const auto set_trig_mode = [this](Address obj, std::int64_t mode, std::int64_t status) {
        if (const auto st = objc.host_state<ElementState>(obj)) {
            std::lock_guard lock(st->mutex);
            st->trigger_mode = mode;
            st->trigger_status = status;
        }
    };
    method(adaptive_trigger_cls, "setModeOff", [set_trig_mode](CpuState& s, GuestMemory&) { set_trig_mode(s.x[0], 0, -1); }, false, "v@:");
    method(adaptive_trigger_cls, "setModeFeedbackWithStartPosition:resistiveStrength:", [set_trig_mode](CpuState& s, GuestMemory&) { set_trig_mode(s.x[0], 1, 0); }, false, "v@:ff");
    method(adaptive_trigger_cls, "setModeWeaponWithStartPosition:endPosition:resistiveStrength:", [set_trig_mode](CpuState& s, GuestMemory&) { set_trig_mode(s.x[0], 2, 2); }, false, "v@:fff");
    method(adaptive_trigger_cls, "setModeVibrationWithStartPosition:amplitude:frequency:", [set_trig_mode](CpuState& s, GuestMemory&) { set_trig_mode(s.x[0], 3, 5); }, false, "v@:fff");
    method(adaptive_trigger_cls, "setModeSlopeFeedbackWithStartPosition:endPosition:startStrength:endStrength:", [set_trig_mode](CpuState& s, GuestMemory&) { set_trig_mode(s.x[0], 4, 7); }, false, "v@:ffff");

    xbox_cls = cls(game_controller, "GCXboxGamepad", "GCExtendedGamepad");
    method(xbox_cls, "buttonShare", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->button_share : 0;
    });
    for (const char* paddle : {"paddleButton1", "paddleButton2", "paddleButton3", "paddleButton4"}) {
        method(xbox_cls, paddle, [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    }
    dualshock_cls = cls(game_controller, "GCDualShockGamepad", "GCExtendedGamepad");
    dualsense_cls = cls(game_controller, "GCDualSenseGamepad", "GCExtendedGamepad");
    for (const auto pcls : {dualshock_cls, dualsense_cls}) {
        method(pcls, "touchpadButton", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
            s.x[0] = ps ? ps->touchpad_button : 0;
        });
        method(pcls, "touchpadPrimary", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
            s.x[0] = ps ? ps->touchpad_primary : 0;
        });
        method(pcls, "touchpadSecondary", [this](CpuState& s, GuestMemory&) {
            const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
            s.x[0] = ps ? ps->touchpad_secondary : 0;
        });
    }
    micro_cls = cls(game_controller, "GCMicroGamepad", "GCPhysicalInputProfile");
    method(micro_cls, "controller", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->controller : 0;
    });
    method(micro_cls, "dpad", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->dpad : 0;
    });
    method(micro_cls, "buttonA", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->button_a : 0;
    });
    method(micro_cls, "buttonX", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->button_x : 0;
    });
    method(micro_cls, "buttonMenu", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = ps ? ps->button_menu : 0;
    });
    method(micro_cls, "reportsAbsoluteDpadValues", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = (ps && ps->reports_absolute_dpad) ? 1 : 0;
    }, false, "B@:");
    method(micro_cls, "setReportsAbsoluteDpadValues:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.host_state<ProfileState>(s.x[0])) ps->reports_absolute_dpad = s.x[2] != 0;
    }, false, "v@:B");
    method(micro_cls, "allowsRotation", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<ProfileState>(s.x[0]);
        s.x[0] = (ps && ps->allows_rotation) ? 1 : 0;
    }, false, "B@:");
    method(micro_cls, "setAllowsRotation:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.host_state<ProfileState>(s.x[0])) ps->allows_rotation = s.x[2] != 0;
    }, false, "v@:B");

    // ---- GCDeviceLight & GCMotion ----
    light_cls = cls(game_controller, "GCDeviceLight", "NSObject");
    method(light_cls, "color", [this](CpuState& s, GuestMemory&) {
        const auto ls = objc.find_host_state<LightState>(s.x[0]);
        if (!ls) { s.x[0] = 0; return; }
        std::lock_guard lock(ls->mutex);
        s.x[0] = ls->color;
    });
    method(light_cls, "setColor:", [this](CpuState& s, GuestMemory&) {
        const auto ls = objc.host_state<LightState>(s.x[0]);
        const Address next = s.x[2] ? retain(s.x[2]) : 0;
        Address prev{};
        { std::lock_guard lock(ls->mutex); prev = std::exchange(ls->color, next); }
        release(prev);
    }, false, "v@:@");
    method(light_cls, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ls = objc.find_host_state<LightState>(s.x[0])) {
            Address prev{};
            { std::lock_guard lock(ls->mutex); prev = std::exchange(ls->color, 0); }
            release(prev);
        }
        static_cast<void>(objc.send_super(s.x[0], light_cls, objc.selector("dealloc")));
    }, false, "v@:");

    motion_cls = cls(game_controller, "GCMotion", "NSObject");
    const auto return_d3 = [](CpuState& s, double x, double y, double z) {
        const double vals[3]{x, y, z};
        for (int i = 0; i < 3; ++i) { s.v[i][0] = std::bit_cast<std::uint64_t>(vals[i]); s.v[i][1] = 0; }
    };
    method(motion_cls, "controller", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        s.x[0] = ms ? ms->controller : 0;
    });
    method(motion_cls, "gravity", [this, return_d3](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        return_d3(s, ms ? ms->gx : 0.0, ms ? ms->gy : -1.0, ms ? ms->gz : 0.0);
    }, false, "{GCAcceleration=ddd}@:");
    method(motion_cls, "userAcceleration", [this, return_d3](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        return_d3(s, ms ? ms->ax : 0.0, ms ? ms->ay : 0.0, ms ? ms->az : 0.0);
    }, false, "{GCAcceleration=ddd}@:");
    method(motion_cls, "rotationRate", [this, return_d3](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        return_d3(s, ms ? ms->rx : 0.0, ms ? ms->ry : 0.0, ms ? ms->rz : 0.0);
    }, false, "{GCRotationRate=ddd}@:");
    method(motion_cls, "attitude", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        const double vals[4]{ms ? ms->qx : 0.0, ms ? ms->qy : 0.0, ms ? ms->qz : 0.0, ms ? ms->qw : 1.0};
        for (int i = 0; i < 4; ++i) { s.v[i][0] = std::bit_cast<std::uint64_t>(vals[i]); s.v[i][1] = 0; }
    }, false, "{GCQuaternion=dddd}@:");
    method(motion_cls, "hasGravityAndUserAcceleration", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");
    method(motion_cls, "hasAttitudeAndRotationRate", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");
    method(motion_cls, "sensorsActive", [this](CpuState& s, GuestMemory&) {
        const auto ms = objc.find_host_state<MotionState>(s.x[0]);
        s.x[0] = (ms && ms->sensors_active) ? 1 : 0;
    }, false, "B@:");
    method(motion_cls, "setSensorsActive:", [this](CpuState& s, GuestMemory&) {
        if (const auto ms = objc.host_state<MotionState>(s.x[0])) ms->sensors_active = s.x[2] != 0;
    }, false, "v@:B");

    // ---- GCKeyboard & GCMouse (honest empty enumeration until live host hook) ----
    keyboard_input_cls = cls(game_controller, "GCKeyboardInput", "GCPhysicalInputProfile");
    method(keyboard_input_cls, "isAnyKeyPressed", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");
    keyboard_cls = cls(game_controller, "GCKeyboard", "NSObject");
    method(keyboard_cls, "coalescedKeyboard", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true);
    method(keyboard_cls, "keyboardInput", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });

    mouse_input_cls = cls(game_controller, "GCMouseInput", "GCPhysicalInputProfile");
    for (const auto* sel : {"leftButton", "rightButton", "middleButton"})
        method(mouse_input_cls, sel, [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    mouse_cls = cls(game_controller, "GCMouse", "NSObject");
    method(mouse_cls, "current", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true);
    method(mouse_cls, "mice", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(cf.array({}));
    }, true);
    method(mouse_cls, "mouseInput", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });

    // ---- GCDeviceBattery ----
    battery_cls = cls(game_controller, "GCDeviceBattery", "NSObject");
    method(battery_cls, "batteryLevel", [this](CpuState& s, GuestMemory&) {
        float lv = -1.0f;
        if (const auto bs = objc.find_host_state<BatteryPayload>(s.x[0])) {
            std::lock_guard lock(bs->mutex);
            lv = bs->level;
        }
        return_real32(s, lv);
    }, false, "f@:");
    method(battery_cls, "batteryState", [this](CpuState& s, GuestMemory&) {
        std::int64_t st = 0;
        if (const auto bs = objc.find_host_state<BatteryPayload>(s.x[0])) {
            std::lock_guard lock(bs->mutex);
            st = bs->state;
        }
        s.x[0] = static_cast<Address>(st);
    }, false, "q@:");

    // ---- GCDeviceHaptics ----
    haptics_cls = cls(game_controller, "GCDeviceHaptics", "NSObject");
    method(haptics_cls, "supportedLocalities", [this](CpuState& s, GuestMemory&) {
        std::vector<Address> locs;
        for (const char* name : {"Default", "All", "Handles", "LeftHandle", "RightHandle"}) {
            locs.push_back(cf.string(name));
        }
        s.x[0] = make_nsset(locs);
        for (const auto a : locs) release(a);
    });
    method(haptics_cls, "createEngineWithLocality:", [this](CpuState& s, GuestMemory&) {
        const auto hp = objc.find_host_state<HapticsPayload>(s.x[0]);
        if (!hp || hp->gamepad_id == 0) { s.x[0] = 0; return; }
        const std::string loc_name = s.x[2] ? cf.utf8(s.x[2]) : std::string("Default");
        corehaptics::Locality loc = corehaptics::Locality::default_all;
        if (loc_name == "LeftHandle" || loc_name == "LeftTrigger") loc = corehaptics::Locality::left_handle;
        else if (loc_name == "RightHandle" || loc_name == "RightTrigger") loc = corehaptics::Locality::right_handle;
        else if (loc_name == "Handles") loc = corehaptics::Locality::handles;
        s.x[0] = corehaptics::create_controller_haptic_engine(process, objc, cf, hp->gamepad_id, loc);
    }, false, "@@:@");

    // ---- GCController ----
    controller_cls = cls(game_controller, "GCController", "NSObject");
    method(controller_cls, "controllers", [this](CpuState& s, GuestMemory&) {
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        std::vector<Address> list;
        {
            std::lock_guard lock(mgr_mutex_);
            list.reserve(controller_order_.size());
            for (const auto id : controller_order_) {
                if (const auto it = controllers_.find(id); it != controllers_.end()) list.push_back(it->second);
            }
        }
        s.x[0] = bridge->autorelease(cf.array(list));
    }, true);
    method(controller_cls, "current", [this](CpuState& s, GuestMemory&) {
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        std::lock_guard lock(mgr_mutex_);
        const auto it = controllers_.find(current_id_);
        s.x[0] = it != controllers_.end() ? it->second : 0;
    }, true);
    method(controller_cls, "supportsHIDDevice:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = hub_->is_hid_device(s.x[2]) ? 1 : 0;
    }, true, "B@:@");
    method(controller_cls, "startWirelessControllerDiscoveryWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {}));
    }, true, "v@:@?");
    method(controller_cls, "stopWirelessControllerDiscovery", [](CpuState&, GuestMemory&) {}, true, "v@:");
    method(controller_cls, "shouldMonitorBackgroundEvents", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mgr_mutex_);
        s.x[0] = monitor_background_events_ ? 1 : 0;
    }, true, "B@:");
    method(controller_cls, "setShouldMonitorBackgroundEvents:", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mgr_mutex_);
        monitor_background_events_ = s.x[2] != 0;
    }, true, "v@:B");

    method(controller_cls, "vendorName", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        if (!cs) { s.x[0] = 0; return; }
        std::lock_guard lock(cs->mutex);
        s.x[0] = bridge->autorelease(cf.string(cs->vendor_name));
    });
    method(controller_cls, "productCategory", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        if (!cs) { s.x[0] = 0; return; }
        std::lock_guard lock(cs->mutex);
        s.x[0] = bridge->autorelease(cf.string(cs->product_category));
    });
    method(controller_cls, "isAttachedToDevice", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = (cs && cs->attached_to_device) ? 1 : 0;
    }, false, "B@:");
    method(controller_cls, "isSnapshot", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = (cs && cs->snapshot) ? 1 : 0;
    }, false, "B@:");
    method(controller_cls, "playerIndex", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        std::int64_t idx = -1;
        if (cs) { std::lock_guard lock(cs->mutex); idx = cs->player_index; }
        s.x[0] = static_cast<Address>(idx);
    }, false, "q@:");
    method(controller_cls, "setPlayerIndex:", [this](CpuState& s, GuestMemory&) {
        if (const auto cs = objc.find_host_state<ControllerState>(s.x[0])) {
            std::lock_guard lock(cs->mutex);
            cs->player_index = static_cast<std::int64_t>(s.x[2]);
        }
    }, false, "v@:q");
    method(controller_cls, "handlerQueue", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        if (!cs) { s.x[0] = 0; return; }
        std::lock_guard lock(cs->mutex);
        s.x[0] = cs->handler_queue;
    });
    method(controller_cls, "setHandlerQueue:", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        if (!cs) return;
        const Address next_q = s.x[2] ? s.x[2] : bridge->main_queue();
        if (next_q) static_cast<void>(call(libsystem, "_dispatch_retain", {next_q}));
        Address prev{};
        { std::lock_guard lock(cs->mutex); prev = std::exchange(cs->handler_queue, next_q); }
        if (prev) static_cast<void>(call(libsystem, "_dispatch_release", {prev}));
    }, false, "v@:@");
    method(controller_cls, "extendedGamepad", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->extended_gamepad : 0;
    });
    method(controller_cls, "physicalInputProfile", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->extended_gamepad : 0;
    });
    method(controller_cls, "microGamepad", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->micro_gamepad : 0;
    });
    method(controller_cls, "gamepad", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    method(controller_cls, "motion", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->motion : 0;
    });
    method(controller_cls, "light", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->light : 0;
    });
    method(controller_cls, "battery", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->battery : 0;
    });
    method(controller_cls, "haptics", [this](CpuState& s, GuestMemory&) {
        const auto cs = objc.find_host_state<ControllerState>(s.x[0]);
        s.x[0] = cs ? cs->haptics : 0;
    });
    method(controller_cls, "capture", [this](CpuState& s, GuestMemory&) {
        const auto src = objc.find_host_state<ControllerState>(s.x[0]);
        if (!src) { s.x[0] = 0; return; }
        const auto snap_ctrl = objc.allocate(controller_cls);
        const auto dst = objc.host_state<ControllerState>(snap_ctrl);
        host::input::GamepadState st{};
        {
            std::lock_guard lock(src->mutex);
            dst->gamepad_id = 0;
            dst->vendor_id = src->vendor_id;
            dst->product_id = src->product_id;
            dst->vendor_name = src->vendor_name;
            dst->product_category = src->product_category;
            dst->snapshot = true;
            dst->player_index = src->player_index;
            st = src->last_state;
        }
        dst->extended_gamepad = make_profile(snap_ctrl, dst->vendor_id, dst->product_id);
        dst->micro_gamepad = make_micro_profile(snap_ctrl, dst->extended_gamepad);
        apply_state_to_profile(dst->extended_gamepad, st, nullptr);
        dst->last_state = st;
        s.x[0] = bridge->autorelease(snap_ctrl);
    });
    method(controller_cls, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto cs = objc.find_host_state<ControllerState>(s.x[0])) {
            Address q{}, prof{}, micro{}, bat{}, hap{}, light{}, motion{};
            {
                std::lock_guard lock(cs->mutex);
                q = std::exchange(cs->handler_queue, 0);
                prof = std::exchange(cs->extended_gamepad, 0);
                micro = std::exchange(cs->micro_gamepad, 0);
                bat = std::exchange(cs->battery, 0);
                hap = std::exchange(cs->haptics, 0);
                light = std::exchange(cs->light, 0);
                motion = std::exchange(cs->motion, 0);
            }
            if (q) static_cast<void>(call(libsystem, "_dispatch_release", {q}));
            release(prof);
            release(micro);
            release(bat);
            release(hap);
            release(light);
            release(motion);
        }
        static_cast<void>(objc.send_super(s.x[0], controller_cls, objc.selector("dealloc")));
    }, false, "v@:");

    // Register with shared GamepadHub.
    auto self = std::static_pointer_cast<GameControllerProvider>(shared_from_this());
    hub_->add_listener([self = std::move(self)](const std::vector<host::input::GamepadSnapshot>& snapshots) {
        self->on_snapshots(snapshots);
    });
}

} // namespace

void install_game_controller(InstallContext& context, const std::shared_ptr<GamepadHub>& hub) {
    std::make_shared<GameControllerProvider>(context, hub)->install();
}

} // namespace alchemy::gui::fill
