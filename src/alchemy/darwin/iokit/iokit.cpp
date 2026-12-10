#include "alchemy/darwin/iokit/devices.hpp"

#include "alchemy/host/input.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/host/time.hpp"

#include "alchemy/darwin_threads.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// IOKit device and power gaps, ForceFeedback and DiskArbitration.
//
// - HID: the IOKit registry (src/alchemy/darwin/kit/export_fill/iokit_registry.cpp) has no
//   HID devices. IOHIDManager objects are real (matching, callbacks, run-loop
//   scheduling are recorded) and never report a device; IOHIDDevice,
//   IOHIDElement and IOHIDValue objects cannot exist.
// - Notifications: IONotificationPort objects are real; matching
//   notifications return the current matches (the registry never changes,
//   so later arrivals and terminations never happen).
// - Power: power assertions are real host power requests
//   (host::system::PowerRequest): display and system sleep are held off
//   while an assertion lives. Power-source information comes from
//   host::system::power_status (one internal battery when the host has one).
//   IOPSNotificationCreateRunLoopSource is real: the host's AC/DC and
//   battery-percentage notifications (host::system::watch_power_source)
//   signal every such source and wake the
//   run loops it is scheduled on, whose perform calls the callback. Windows
//   also reports each setting once at registration, so the first source can
//   see one change right after it is created.
// - System power (IORegisterForSystemPower): real over the host's
//   suspend/resume broadcasts (PowerRegisterSuspendResumeNotification).
//   Clients get kIOMessageSystemWillSleep on suspend (Windows does not wait
//   for IOAllowPowerChange) and kIOMessageSystemWillPowerOn then
//   kIOMessageSystemHasPoweredOn on resume, on the notification port's
//   run-loop source (the main run loop is woken) or dispatch queue. A guest
//   dispatch worker picks the host events up (polled every 50 ms). The root
//   port and IONotificationPortGetMachPort are real Mach receive rights. IOPMAssertionCreateWithDescription creates the same
//   assertions; IOPMCopyAssertionsByProcess lists this process's assertions
//   (other processes' are not visible). IOObjectIsEqualTo compares handles.
// - ForceFeedback: no force-feedback device exists (FFERR_NOINTERFACE).
// - DiskArbitration: the sessions, disks and requests are the DiskArbitration
//   provider's (darwin/diskarbitration/sessions.cpp); this set adds two constants.
namespace alchemy::gui::fill {
namespace {

constexpr std::int32_t io_return_success = 0;
constexpr std::int32_t io_return_bad_argument = static_cast<std::int32_t>(0xe00002c2U), io_return_no_device = static_cast<std::int32_t>(0xe00002c0U),
    io_return_unsupported = static_cast<std::int32_t>(0xe00002c7U), io_return_not_found = static_cast<std::int32_t>(0xe00002f0U);
constexpr std::int32_t fferr_no_interface = static_cast<std::int32_t>(0x80004002U), fferr_invalid_param = static_cast<std::int32_t>(0x80070057U);

void impossible(std::uint64_t object, std::string_view what) {
    if (object) throw std::runtime_error("Alchemy: " + std::string(what) + " received an object that cannot exist under Alchemy");
}

struct HidValue final : ObjectPayload {
    std::mutex mutex;
    Address element{};           // retained IOHIDElementRef
    std::int64_t integer_value{};
    std::uint64_t timestamp_ns{};
    Address bytes_addr{};
    std::size_t bytes_len{};
    bool owns_bytes{};
};

struct HidElement final : ObjectPayload {
    std::mutex mutex;
    std::uint32_t cookie{};
    Address device{};            // unretained IOHIDDeviceRef
    Address parent{};            // unretained parent IOHIDElementRef
    std::vector<Address> children; // retained child IOHIDElementRefs
    std::uint32_t type{};        // kIOHIDElementType*
    std::uint32_t collection_type{};
    std::uint32_t usage_page{};
    std::uint32_t usage{};
    std::int64_t logical_min{};
    std::int64_t logical_max{};
    std::int64_t physical_min{};
    std::int64_t physical_max{};
    std::uint32_t report_size{};
    std::uint32_t report_count{1};
    std::uint32_t report_id{};
    bool has_null_state{};
    std::string name;
    std::map<std::string, Address> properties; // retained
    Address cached_value{};      // retained IOHIDValueRef
};

struct HidDevice final : ObjectPayload {
    std::mutex mutex;
    std::uint32_t gamepad_id{};
    host::input::GamepadInfo info;
    host::input::GamepadState last_state;
    bool open{}, cancelled{}, alive{true};
    Address root_element{};
    std::vector<Address> all_elements;     // retained
    std::array<Address, 22> leaf_elements{}; // unretained view into all_elements: 6 axes + hat + 15 buttons
    std::map<std::string, Address> properties; // retained CF objects
    std::pair<Address, Address> input_value_cb{};
    std::pair<Address, Address> removal_cb{};
    std::pair<Address, Address> input_report_cb{};
    Address queue{}, cancel_handler{};
    std::map<Address, Address> sources;    // CFRunLoopRef -> retained CFRunLoopSourceRef
    std::deque<std::function<void()>> pending;
};

struct HidManager final : ObjectPayload {
    std::mutex mutex;
    Address matching{};              // retained
    std::array<std::pair<Address, Address>, 3> callbacks{};   // matching, removal, input value
    bool open{}, cancelled{};
    std::map<std::string, Address> properties;   // IOHIDManagerSetProperty (retained)
    Address queue{}, cancel_handler{};            // retained queue, copied block
    std::map<Address, Address> sources;           // CFRunLoopRef -> retained CFRunLoopSourceRef
    std::set<std::uint32_t> matched_ids;
    std::deque<std::function<void()>> pending;
};
struct NotificationPort final : ObjectPayload {
    Address source{}, queue{};
    std::uint32_t mach_port{};
    std::deque<std::pair<std::uint32_t, std::uint64_t>> pending;   // (message, argument) for system-power clients
};

// kIOMessageSystem* (IOMessage.h: iokit_common_msg(n) = 0xe0000000 | n).
constexpr std::uint32_t message_will_sleep = 0xe0000280, message_will_power_on = 0xe0000320, message_has_powered_on = 0xe0000300;

// Host suspend/resume broadcasts (any thread), consumed by the guest watcher.
struct HostPowerEvents {
    std::mutex mutex;
    std::deque<std::uint32_t> messages;
    std::atomic<std::uint64_t> generation{0};
    bool sleeping{};
    void push_suspend() {
        std::lock_guard lock(mutex);
        sleeping = true;
        messages.push_back(message_will_sleep);
        ++generation;
    }
    void push_resume() {
        std::lock_guard lock(mutex);
        if (!sleeping) return;   // PBT_APMRESUMEAUTOMATIC and PBT_APMRESUMESUSPEND both arrive
        sleeping = false;
        messages.push_back(message_will_power_on);
        messages.push_back(message_has_powered_on);
        ++generation;
    }
};
HostPowerEvents& host_power_events() { static HostPowerEvents events; return events; }

// Registers once per process (host::system::watch_sleep).
bool register_host_power() {
    static const bool registered = static_cast<bool>(alchemy::host::system::watch_sleep([](bool sleeping) {
        if (sleeping) host_power_events().push_suspend();
        else host_power_events().push_resume();
    }));
    return registered;
}

// Host power-source changes (AC/DC, battery percentage): a generation the
// guest watcher compares.
std::atomic<std::uint64_t>& host_power_source_generation() { static std::atomic<std::uint64_t> generation{0}; return generation; }

// Registers once per process (host::system::watch_power_source: AC/DC and
// battery percentage).
bool register_host_power_sources() {
    static const bool registered =
        static_cast<bool>(alchemy::host::system::watch_power_source([] { ++host_power_source_generation(); }));
    return registered;
}

class IoKit final : public Provider {
public:
    IoKit(InstallContext& context, std::shared_ptr<GamepadHub> hub)
        : Provider(context), hub_(std::move(hub)) {}
    std::shared_ptr<GamepadHub> hub_;
    Address manager_class{}, device_class{}, element_class{}, value_class{}, port_class{};
    std::mutex hid_mutex;
    std::map<std::uint32_t, Address> hid_devices; // gamepad_id -> retained IOHIDDeviceRef
    std::set<Address> hid_managers;               // active unretained IOHIDManagerRef addresses
    std::mutex mutex;
    std::map<std::uint32_t, alchemy::host::system::PowerRequest> assertions;
    struct AssertionInfo { std::string type, name; std::uint32_t level{}, references{1}; };
    std::map<std::uint32_t, AssertionInfo> assertion_info;
    std::uint32_t next_assertion{1};
    // IORegisterForSystemPower clients: notifier handle -> client.
    struct PowerClient { Address port{}; Address callback{}, refcon{}; std::uint32_t root{}; };
    std::map<std::uint32_t, PowerClient> power_clients;
    std::set<std::uint32_t> power_roots;   // open root ports (until IOServiceClose)
    std::uint32_t next_notifier{0x50000001};
    std::uint64_t next_notification{1};
    bool power_watcher{};
    std::uint64_t power_seen{};
    // IOPSNotificationCreateRunLoopSource sources: info (an id) -> client.
    struct PowerSourceClient { Address callback{}, context{}, source{}; std::vector<Address> loops; };
    std::map<Address, PowerSourceClient> power_source_clients;
    Address next_power_source{1};
    bool power_source_watcher{};

    // A new Mach receive right (c4's in-process Mach IPC).
    std::uint32_t receive_right() {
        const auto task = memory().read32(symbol(libsystem, "_mach_task_self_"));
        const auto slot = process.allocate_guest(4);
        memory().write32(slot, 0);
        const auto kr = call(libsystem, "_mach_port_allocate", {task, 1 /* MACH_PORT_RIGHT_RECEIVE */, slot});
        const auto name = memory().read32(slot);
        process.release_guest(slot);
        return kr == 0 ? name : 0;
    }
    void drop_receive_right(std::uint32_t name) {
        if (!name) return;
        const auto task = memory().read32(symbol(libsystem, "_mach_task_self_"));
        static_cast<void>(call(libsystem, "_mach_port_mod_refs", {task, name, 1, static_cast<Address>(static_cast<std::int64_t>(-1))}));
    }
    // Runs the pending system-power messages of `port` (a guest thread: its
    // run-loop source or dispatch queue).
    void deliver_power(Address port) {
        const auto value = objc.find_host_state<NotificationPort>(port);
        if (!value) return;
        for (;;) {
            std::pair<std::uint32_t, std::uint64_t> message;
            std::vector<PowerClient> clients;
            {
                std::lock_guard lock(mutex);
                if (value->pending.empty()) return;
                message = value->pending.front();
                value->pending.pop_front();
                for (const auto& [notifier, client] : power_clients) if (client.port == port) clients.push_back(client);
            }
            // IOServiceInterestCallback(refcon, service (the root port), messageType, messageArgument)
            for (const auto& client : clients) {
                const std::array<Address, 4> arguments{client.refcon, client.root, message.first, message.second};
                static_cast<void>(bridge->call_address(client.callback, arguments));
            }
        }
    }
    // Queues `message` on every power port and wakes its delivery.
    void post_power(std::uint32_t message) {
        std::vector<Address> ports;
        {
            std::lock_guard lock(mutex);
            for (const auto& [notifier, client] : power_clients) if (std::find(ports.begin(), ports.end(), client.port) == ports.end()) ports.push_back(client.port);
        }
        for (const auto port : ports) {
            const auto value = objc.find_host_state<NotificationPort>(port);
            if (!value) continue;
            Address queue{}, source{};
            {
                std::lock_guard lock(mutex);
                value->pending.emplace_back(message, message == message_will_sleep ? next_notification++ : 0);
                queue = value->queue;
                source = value->source;
            }
            if (queue) {
                static_cast<void>(retain(port));
                bridge->dispatch_async(queue, [this, port] { deliver_power(port); release(port); });
            } else if (source) {
                static_cast<void>(call(core_foundation, "_CFRunLoopSourceSignal", {source}));
                static_cast<void>(call(core_foundation, "_CFRunLoopWakeUp", {call(core_foundation, "_CFRunLoopGetMain", {})}));
            }
        }
    }
    // The watcher (a guest dispatch worker) that turns host broadcasts into messages.
    void watch_power() {
        auto& events = host_power_events();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (guest_worker_must_stop(process)) throw GuestThreadStop{};
            if (events.generation.load() == power_seen) continue;
            std::deque<std::uint32_t> messages;
            {
                std::lock_guard lock(events.mutex);
                messages.swap(events.messages);
                power_seen = events.generation.load();
            }
            for (const auto message : messages) post_power(message);
        }
    }
    // The watcher (a guest dispatch worker) that signals the power-source
    // run-loop sources when the host generation changes.
    void watch_power_sources() {
        auto seen = host_power_source_generation().load();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (guest_worker_must_stop(process)) throw GuestThreadStop{};
            const auto now = host_power_source_generation().load();
            if (now == seen) continue;
            seen = now;
            std::vector<std::pair<Address, std::vector<Address>>> targets;
            {
                std::lock_guard lock(mutex);
                for (const auto& [id, client] : power_source_clients)
                    if (client.source && !client.loops.empty()) targets.emplace_back(client.source, client.loops);
            }
            for (const auto& [source, loops] : targets) {
                static_cast<void>(call(core_foundation, "_CFRunLoopSourceSignal", {source}));
                for (const auto loop : loops) static_cast<void>(call(core_foundation, "_CFRunLoopWakeUp", {loop}));
            }
        }
    }

    // The host request for an assertion of `type` (IOPMAssertionCreateWithName's types) at `level`;
    // empty for a type it cannot hold. Level 0 (kIOPMAssertionLevelOff) holds nothing.
    // UserIsActive (IOPMAssertionDeclareUserActivity) keeps the display on, or only the system for a remote user.
    std::optional<alchemy::host::system::PowerRequest> power_request(const std::string& type, std::uint32_t level, const std::string& name,
                                                                     bool remote = false) {
        bool display = false, system = false;
        if (type == "PreventUserIdleDisplaySleep" || type == "NoDisplaySleepAssertion") display = system = true;
        else if (type == "PreventUserIdleSystemSleep" || type == "NoIdleSleepAssertion" || type == "PreventSystemSleep") system = true;
        else if (type == "UserIsActive") { system = true; display = !remote; }
        else return std::nullopt;
        auto request = alchemy::host::system::PowerRequest::create(name, system && level != 0, display && level != 0);
        if (!request) return std::nullopt;
        return std::move(*request);
    }
    // An assertion of `type`; 0 or an IOReturn (x0 image).
    Address create_assertion(const std::string& type, std::uint32_t level, const std::string& name, Address out, GuestMemory& m,
                             bool remote = false) {
        auto request = power_request(type, level, name, remote);
        if (!request) return status(io_return_unsupported);
        std::lock_guard lock(mutex);
        const auto id = next_assertion++;
        assertions[id] = std::move(*request);
        assertion_info[id] = {type, name, level, 1};
        m.write32(out, id);
        return 0;   // kIOReturnSuccess
    }

    Address native_class(const char* name) {
        auto value = objc.find_class(name);
        if (!value) value = objc.register_native_class(name, objc.find_class("NSObject"), 8);
        return value;
    }
    std::shared_ptr<HidManager> manager(Address object) {
        const auto value = object ? objc.find_host_state<HidManager>(object) : nullptr;
        if (!value) throw std::runtime_error("Alchemy: the object is not an IOHIDManager");
        return value;
    }
    std::shared_ptr<HidDevice> hid_device(Address object, std::string_view what) {
        const auto value = object ? objc.find_host_state<HidDevice>(object) : nullptr;
        if (!value) impossible(object, what);
        return value;
    }
    std::shared_ptr<HidElement> hid_element(Address object, std::string_view what) {
        const auto value = object ? objc.find_host_state<HidElement>(object) : nullptr;
        if (!value) impossible(object, what);
        return value;
    }
    std::shared_ptr<HidValue> hid_value(Address object, std::string_view what) {
        const auto value = object ? objc.find_host_state<HidValue>(object) : nullptr;
        if (!value) impossible(object, what);
        return value;
    }
    Address make_hid_value(Address elem_addr, std::int64_t val, std::uint64_t ts_ns,
                           const std::uint8_t* bytes = nullptr, std::size_t len = 0, bool copy_bytes = true) {
        const auto obj = objc.allocate(value_class);
        const auto hv = objc.host_state<HidValue>(obj);
        hv->element = elem_addr ? retain(elem_addr) : 0;
        hv->integer_value = val;
        hv->timestamp_ns = ts_ns ? ts_ns : host::time::monotonic_ns();
        if (bytes && len > 0) {
            if (copy_bytes) {
                hv->bytes_addr = process.allocate_guest(len);
                memory().write_bytes(hv->bytes_addr, std::span<const std::uint8_t>(bytes, len));
                hv->owns_bytes = true;
            } else {
                hv->bytes_addr = reinterpret_cast<Address>(bytes);
                hv->owns_bytes = false;
            }
            hv->bytes_len = len;
        } else {
            // Backing little-endian integer bytes for IOHIDValueGetBytePtr.
            hv->bytes_len = 4;
            hv->bytes_addr = process.allocate_guest(4);
            memory().write32(hv->bytes_addr, static_cast<std::uint32_t>(val));
            hv->owns_bytes = true;
        }
        return obj;
    }
    static std::int64_t axis_to_s16(float value, bool invert) {
        const double v = invert ? -static_cast<double>(value) : static_cast<double>(value);
        if (v >= 0.0) return static_cast<std::int64_t>(std::llround(std::clamp(v, 0.0, 1.0) * 32767.0));
        return static_cast<std::int64_t>(std::llround(std::clamp(v, -1.0, 0.0) * 32768.0));
    }
    static std::int64_t trigger_to_u8(float value) {
        return static_cast<std::int64_t>(std::llround(std::clamp(static_cast<double>(value), 0.0, 1.0) * 255.0));
    }
    static std::int64_t dpad_to_hat(std::uint32_t buttons) {
        const bool u = (buttons & host::input::button_dpad_up) != 0;
        const bool d = (buttons & host::input::button_dpad_down) != 0;
        const bool l = (buttons & host::input::button_dpad_left) != 0;
        const bool r = (buttons & host::input::button_dpad_right) != 0;
        if (u && r) return 1;
        if (r && d) return 3;
        if (d && l) return 5;
        if (l && u) return 7;
        if (u) return 0;
        if (r) return 2;
        if (d) return 4;
        if (l) return 6;
        return 8; // null / centered
    }
    static std::array<std::int64_t, 22> state_to_hid_values(const host::input::GamepadState& st) {
        const auto btn = [&](std::uint32_t bit) -> std::int64_t { return (st.buttons & bit) ? 1 : 0; };
        return {
            axis_to_s16(st.left_x, false),
            axis_to_s16(st.left_y, true),    // USB HID Y+ is DOWN
            trigger_to_u8(st.left_trigger),
            axis_to_s16(st.right_x, false),
            axis_to_s16(st.right_y, true),   // USB HID Ry+ is DOWN
            trigger_to_u8(st.right_trigger),
            dpad_to_hat(st.buttons),
            btn(host::input::button_a),
            btn(host::input::button_b),
            btn(host::input::button_x),
            btn(host::input::button_y),
            btn(host::input::button_left_shoulder),
            btn(host::input::button_right_shoulder),
            btn(host::input::button_left_thumb),
            btn(host::input::button_right_thumb),
            btn(host::input::button_start),
            btn(host::input::button_back),
            btn(host::input::button_guide),
            btn(host::input::button_dpad_up),
            btn(host::input::button_dpad_down),
            btn(host::input::button_dpad_left),
            btn(host::input::button_dpad_right),
        };
    }
    Address build_hid_device(const host::input::GamepadSnapshot& snap) {
        const auto dev_addr = objc.allocate(device_class);
        const auto dev = objc.host_state<HidDevice>(dev_addr);
        dev->gamepad_id = snap.info.id;
        dev->info = snap.info;
        dev->last_state = snap.state;

        // Expose standard Xbox 360 USB HID identity (0x045E:0x028E) matching our
        // synthesized Xbox 360 element layout so SDL2/Chromium maps match cleanly.
        constexpr std::int64_t kHidVendor = 0x045E;
        constexpr std::int64_t kHidProduct = 0x028E;
        dev->properties["VendorID"] = cf.integer(kHidVendor);
        dev->properties["ProductID"] = cf.integer(kHidProduct);
        dev->properties["VersionNumber"] = cf.integer(snap.info.version ? snap.info.version : 0x0114);
        dev->properties["LocationID"] = cf.integer(snap.info.location_id);
        dev->properties["PrimaryUsagePage"] = cf.integer(1); // kHIDPage_GenericDesktop
        dev->properties["PrimaryUsage"] = cf.integer(5);     // kHIDUsage_GD_GamePad
        {
            const auto k_up = cf.string("DeviceUsagePage");
            const auto k_u = cf.string("DeviceUsage");
            const auto v_up = cf.integer(1);
            const auto v_u = cf.integer(5);
            const auto pair = cf.dictionary(std::vector<std::pair<Address, Address>>{{k_up, v_up}, {k_u, v_u}});
            dev->properties["DeviceUsagePairs"] = cf.array(std::vector<Address>{pair});
            release(pair); release(v_u); release(v_up); release(k_u); release(k_up);
        }
        dev->properties["Product"] = cf.string(snap.info.name.empty() ? "Game Controller" : snap.info.name);
        dev->properties["Manufacturer"] = cf.string(snap.info.manufacturer.empty() ? "Microsoft" : snap.info.manufacturer);
        dev->properties["SerialNumber"] = cf.string(snap.info.serial);
        dev->properties["Transport"] = cf.string(snap.info.transport == host::input::Transport::bluetooth ? "Bluetooth" : "USB");
        dev->properties["MaxInputReportSize"] = cf.integer(64);
        dev->properties["ReportInterval"] = cf.integer(8000);

        // Root collection element.
        const auto root = objc.allocate(element_class);
        const auto re = objc.host_state<HidElement>(root);
        re->cookie = 1;
        re->device = dev_addr;
        re->type = 513; // kIOHIDElementTypeCollection
        re->collection_type = 1; // kIOHIDElementCollectionTypeApplication
        re->usage_page = 1;
        re->usage = 5;
        re->name = "GamePad";
        dev->root_element = root;
        dev->all_elements.push_back(root);

        std::uint32_t next_cookie = 2;
        auto add_leaf = [&](std::size_t slot, std::uint32_t type, std::uint32_t page, std::uint32_t usage,
                            std::int64_t lmin, std::int64_t lmax, std::uint32_t bits, bool null_state,
                            std::string_view label, std::int64_t init_val) {
            const auto elem = objc.allocate(element_class);
            const auto he = objc.host_state<HidElement>(elem);
            he->cookie = next_cookie++;
            he->device = dev_addr;
            he->parent = root;
            he->type = type;
            he->usage_page = page;
            he->usage = usage;
            he->logical_min = lmin;
            he->logical_max = lmax;
            he->physical_min = lmin;
            he->physical_max = lmax;
            he->report_size = bits;
            he->report_count = 1;
            he->has_null_state = null_state;
            he->name = std::string(label);
            he->cached_value = make_hid_value(elem, init_val, snap.state.timestamp_ns);
            re->children.push_back(retain(elem));
            dev->all_elements.push_back(elem);
            dev->leaf_elements[slot] = elem;
        };

        const auto init_vals = state_to_hid_values(snap.state);
        add_leaf(0, 1, 1, 0x30, -32768, 32767, 16, false, "X", init_vals[0]);
        add_leaf(1, 1, 1, 0x31, -32768, 32767, 16, false, "Y", init_vals[1]);
        add_leaf(2, 1, 1, 0x32, 0, 255, 8, false, "Z", init_vals[2]);
        add_leaf(3, 1, 1, 0x33, -32768, 32767, 16, false, "Rx", init_vals[3]);
        add_leaf(4, 1, 1, 0x34, -32768, 32767, 16, false, "Ry", init_vals[4]);
        add_leaf(5, 1, 1, 0x35, 0, 255, 8, false, "Rz", init_vals[5]);
        add_leaf(6, 1, 1, 0x39, 0, 7, 4, true, "HatSwitch", init_vals[6]);
        for (std::size_t b = 0; b < 15; ++b) {
            add_leaf(7 + b, 2, 9, static_cast<std::uint32_t>(b + 1), 0, 1, 1, false,
                     "Button " + std::to_string(b + 1), init_vals[7 + b]);
        }
        return dev_addr;
    }
    bool cf_value_matches(Address expected, Address actual) {
        if (!expected || !actual) return false;
        if (const auto n1 = cf.number_value(expected)) {
            const auto n2 = cf.number_value(actual);
            return n2 && std::llround(*n1) == std::llround(*n2);
        }
        if (cf.kind(expected) == ObjectKind::string && cf.kind(actual) == ObjectKind::string) {
            return cf.utf8(expected) == cf.utf8(actual);
        }
        return cf.equal(expected, actual);
    }
    bool matches_dict(Address dict, HidDevice& dev) {
        if (!dict) return true;
        const auto entries = cf.dictionary_entries(dict);
        for (const auto& [k, v] : entries) {
            const std::string key = cf.utf8(k);
            if (key == "DeviceUsagePage" || key == "PrimaryUsagePage") {
                const auto num = cf.number_value(v);
                if (!num || std::llround(*num) != 1) return false;
            } else if (key == "DeviceUsage" || key == "PrimaryUsage") {
                const auto num = cf.number_value(v);
                if (!num || std::llround(*num) != 5) return false;
            } else if (key == "DeviceUsagePairs") {
                bool pair_ok = false;
                for (const auto item : cf.array_values(v)) {
                    if (matches_dict(item, dev)) { pair_ok = true; break; }
                }
                if (!pair_ok) return false;
            } else {
                const auto found = dev.properties.find(key);
                if (found == dev.properties.end() || !cf_value_matches(v, found->second)) return false;
            }
        }
        return true;
    }
    bool matches_manager(Address matching, HidDevice& dev) {
        if (!matching) return true;
        const auto k = cf.kind(matching);
        if (k == ObjectKind::array) {
            const auto items = cf.array_values(matching);
            if (items.empty()) return false;
            for (const auto item : items) {
                if (matches_dict(item, dev)) return true;
            }
            return false;
        }
        if (k == ObjectKind::dictionary) return matches_dict(matching, dev);
        return true;
    }
    Address make_runloop_source(Address info_addr, std::string_view perform_symbol) {
        const auto perform = process.resolve("alchemy.internal", perform_symbol);
        const auto ctx = process.allocate_guest(80, 16);
        memory().fill_bytes(ctx, 0, 80);
        memory().write64(ctx + 8, info_addr);
        memory().write64(ctx + 72, perform->address);
        const auto src = call(core_foundation, "_CFRunLoopSourceCreate", {0, 0, ctx});
        process.release_guest(ctx);
        return src;
    }
    void enqueue_manager_task(Address mgr_addr, const std::shared_ptr<HidManager>& mgr, std::function<void()> task) {
        Address queue{};
        std::vector<std::pair<Address, Address>> targets;
        {
            std::lock_guard lock(mgr->mutex);
            if (mgr->cancelled) return;
            queue = mgr->queue;
            if (!queue) {
                mgr->pending.push_back(std::move(task));
                for (const auto& [loop, src] : mgr->sources) targets.emplace_back(loop, src);
            }
        }
        if (queue) {
            static_cast<void>(retain(mgr_addr));
            bridge->dispatch_async(queue, [this, mgr_addr, task = std::move(task)] {
                task();
                release(mgr_addr);
            });
        } else {
            for (const auto& [loop, src] : targets) {
                static_cast<void>(call(core_foundation, "_CFRunLoopSourceSignal", {src}));
                static_cast<void>(call(core_foundation, "_CFRunLoopWakeUp", {loop}));
            }
        }
    }
    void enqueue_device_task(Address dev_addr, const std::shared_ptr<HidDevice>& dev, std::function<void()> task) {
        Address queue{};
        std::vector<std::pair<Address, Address>> targets;
        {
            std::lock_guard lock(dev->mutex);
            if (dev->cancelled) return;
            queue = dev->queue;
            if (!queue) {
                dev->pending.push_back(std::move(task));
                for (const auto& [loop, src] : dev->sources) targets.emplace_back(loop, src);
            }
        }
        if (queue) {
            static_cast<void>(retain(dev_addr));
            bridge->dispatch_async(queue, [this, dev_addr, task = std::move(task)] {
                task();
                release(dev_addr);
            });
        } else {
            for (const auto& [loop, src] : targets) {
                static_cast<void>(call(core_foundation, "_CFRunLoopSourceSignal", {src}));
                static_cast<void>(call(core_foundation, "_CFRunLoopWakeUp", {loop}));
            }
        }
    }
    void deliver_manager_pending(Address mgr_addr) {
        const auto mgr = objc.find_host_state<HidManager>(mgr_addr);
        if (!mgr) return;
        for (;;) {
            std::function<void()> task;
            {
                std::lock_guard lock(mgr->mutex);
                if (mgr->pending.empty()) return;
                task = std::move(mgr->pending.front());
                mgr->pending.pop_front();
            }
            if (task) task();
        }
    }
    void deliver_device_pending(Address dev_addr) {
        const auto dev = objc.find_host_state<HidDevice>(dev_addr);
        if (!dev) return;
        for (;;) {
            std::function<void()> task;
            {
                std::lock_guard lock(dev->mutex);
                if (dev->pending.empty()) return;
                task = std::move(dev->pending.front());
                dev->pending.pop_front();
            }
            if (task) task();
        }
    }
    void sync_manager_matches(Address mgr_addr, const std::shared_ptr<HidManager>& mgr) {
        std::vector<std::pair<std::uint32_t, Address>> live;
        {
            std::lock_guard lock(hid_mutex);
            for (const auto& [id, dev_addr] : hid_devices) live.emplace_back(id, retain(dev_addr));
        }
        Address matching{};
        std::pair<Address, Address> match_cb{};
        bool active = false;
        {
            std::lock_guard lock(mgr->mutex);
            active = mgr->open && !mgr->cancelled && (mgr->queue != 0 || !mgr->sources.empty());
            matching = mgr->matching;
            match_cb = mgr->callbacks[0];
        }
        for (const auto& [id, dev_addr] : live) {
            if (active && match_cb.first) {
                const auto dev = objc.find_host_state<HidDevice>(dev_addr);
                if (dev && matches_manager(matching, *dev)) {
                    bool newly_matched = false;
                    {
                        std::lock_guard lock(mgr->mutex);
                        newly_matched = mgr->matched_ids.insert(id).second;
                    }
                    if (newly_matched) {
                        const auto retained_dev = retain(dev_addr);
                        enqueue_manager_task(mgr_addr, mgr, [this, match_cb, mgr_addr, retained_dev] {
                            // IOHIDDeviceCallback(void *context, IOReturn result, void *sender, IOHIDDeviceRef device)
                            const std::array<Address, 4> args{match_cb.second, 0, mgr_addr, retained_dev};
                            static_cast<void>(bridge->call_address(match_cb.first, args));
                            release(retained_dev);
                        });
                    }
                }
            }
            release(dev_addr);
        }
    }
    void on_hid_snapshots(const std::vector<host::input::GamepadSnapshot>& snapshots) {
        std::vector<Address> managers_copy;
        std::vector<std::pair<std::uint32_t, Address>> removed_devs;
        struct ValueChange { std::uint32_t id{}; Address dev_addr{}; Address val_addr{}; };
        std::vector<ValueChange> changed_values;

        {
            std::lock_guard lock(hid_mutex);
            std::set<std::uint32_t> seen;
            for (const auto& snap : snapshots) {
                seen.insert(snap.info.id);
                const auto found = hid_devices.find(snap.info.id);
                if (found == hid_devices.end()) {
                    const auto dev_addr = build_hid_device(snap);
                    hid_devices.emplace(snap.info.id, dev_addr);
                } else {
                    const auto dev_addr = found->second;
                    const auto dev = objc.find_host_state<HidDevice>(dev_addr);
                    if (!dev) continue;
                    const auto old_vals = state_to_hid_values(dev->last_state);
                    const auto new_vals = state_to_hid_values(snap.state);
                    dev->last_state = snap.state;
                    for (std::size_t i = 0; i < new_vals.size(); ++i) {
                        if (new_vals[i] == old_vals[i]) continue;
                        const auto elem_addr = dev->leaf_elements[i];
                        const auto he = objc.find_host_state<HidElement>(elem_addr);
                        if (!he) continue;
                        const auto fresh_val = make_hid_value(elem_addr, new_vals[i], snap.state.timestamp_ns);
                        Address prev_val{};
                        {
                            std::lock_guard elock(he->mutex);
                            prev_val = std::exchange(he->cached_value, fresh_val);
                        }
                        release(prev_val);
                        changed_values.push_back({snap.info.id, retain(dev_addr), retain(fresh_val)});
                    }
                }
            }
            for (auto it = hid_devices.begin(); it != hid_devices.end(); ) {
                if (!seen.contains(it->first)) {
                    removed_devs.emplace_back(it->first, it->second); // transfers ownership
                    it = hid_devices.erase(it);
                } else {
                    ++it;
                }
            }
            for (const auto m_addr : hid_managers) managers_copy.push_back(m_addr);
        }

        // Notify device-level input value callbacks & manager-level input value callbacks.
        for (const auto& ch : changed_values) {
            if (const auto dev = objc.find_host_state<HidDevice>(ch.dev_addr)) {
                std::pair<Address, Address> dev_cb{};
                {
                    std::lock_guard lock(dev->mutex);
                    if (dev->open && !dev->cancelled && (dev->queue != 0 || !dev->sources.empty())) {
                        dev_cb = dev->input_value_cb;
                    }
                }
                if (dev_cb.first) {
                    const auto retained_val = retain(ch.val_addr);
                    enqueue_device_task(ch.dev_addr, dev, [this, dev_cb, dev_addr = ch.dev_addr, retained_val] {
                        // IOHIDValueCallback(void *context, IOReturn result, void *sender, IOHIDValueRef value)
                        const std::array<Address, 4> args{dev_cb.second, 0, dev_addr, retained_val};
                        static_cast<void>(bridge->call_address(dev_cb.first, args));
                        release(retained_val);
                    });
                }
            }
            for (const auto mgr_addr : managers_copy) {
                const auto mgr = objc.find_host_state<HidManager>(mgr_addr);
                if (!mgr) continue;
                std::pair<Address, Address> val_cb{};
                bool matched = false;
                {
                    std::lock_guard lock(mgr->mutex);
                    matched = mgr->open && !mgr->cancelled && mgr->matched_ids.contains(ch.id) &&
                              (mgr->queue != 0 || !mgr->sources.empty());
                    val_cb = mgr->callbacks[2];
                }
                if (matched && val_cb.first) {
                    const auto retained_val = retain(ch.val_addr);
                    enqueue_manager_task(mgr_addr, mgr, [this, val_cb, dev_addr = ch.dev_addr, retained_val] {
                        const std::array<Address, 4> args{val_cb.second, 0, dev_addr, retained_val};
                        static_cast<void>(bridge->call_address(val_cb.first, args));
                        release(retained_val);
                    });
                }
            }
            release(ch.val_addr);
            release(ch.dev_addr);
        }

        // Notify newly connected devices to open & scheduled managers.
        for (const auto mgr_addr : managers_copy) {
            if (const auto mgr = objc.find_host_state<HidManager>(mgr_addr)) {
                sync_manager_matches(mgr_addr, mgr);
            }
        }

        // Notify removals for disconnected devices.
        for (const auto& [dead_id, dev_addr] : removed_devs) {
            if (const auto dev = objc.find_host_state<HidDevice>(dev_addr)) {
                std::pair<Address, Address> dev_rem{};
                {
                    std::lock_guard lock(dev->mutex);
                    dev->alive = false;
                    if (dev->queue != 0 || !dev->sources.empty()) dev_rem = dev->removal_cb;
                }
                if (dev_rem.first) {
                    const auto retained_dev = retain(dev_addr);
                    enqueue_device_task(dev_addr, dev, [this, dev_rem, retained_dev] {
                        // IOHIDCallback(void *context, IOReturn result, void *sender)
                        const std::array<Address, 3> args{dev_rem.second, 0, retained_dev};
                        static_cast<void>(bridge->call_address(dev_rem.first, args));
                        release(retained_dev);
                    });
                }
            }
            for (const auto mgr_addr : managers_copy) {
                const auto mgr = objc.find_host_state<HidManager>(mgr_addr);
                if (!mgr) continue;
                std::pair<Address, Address> rem_cb{};
                bool was_matched = false;
                {
                    std::lock_guard lock(mgr->mutex);
                    was_matched = mgr->matched_ids.erase(dead_id) > 0 && mgr->open && !mgr->cancelled &&
                                  (mgr->queue != 0 || !mgr->sources.empty());
                    rem_cb = mgr->callbacks[1];
                }
                if (was_matched && rem_cb.first) {
                    const auto retained_dev = retain(dev_addr);
                    enqueue_manager_task(mgr_addr, mgr, [this, rem_cb, mgr_addr, retained_dev] {
                        const std::array<Address, 4> args{rem_cb.second, 0, mgr_addr, retained_dev};
                        static_cast<void>(bridge->call_address(rem_cb.first, args));
                        release(retained_dev);
                    });
                }
            }
            release(dev_addr);
        }
    }
    // An iterator that yields nothing (a matching dictionary no entry satisfies).
    std::int32_t empty_iterator(Address out) {
        const auto name = cstring("AlchemyNoSuchClass");
        const auto matching = call(iokit, "_IOServiceMatching", {name});
        return static_cast<std::int32_t>(call(iokit, "_IOServiceGetMatchingServices", {0, matching, out}));
    }
    void install_hid();
    void install_notifications();
    void install_power();
    void install_force_feedback();
    void install_disk_arbitration();
};

void IoKit::install_hid() {
    manager_class = native_class("__AlchemyIOHIDManager");
    device_class = native_class("__AlchemyIOHIDDevice");
    element_class = native_class("__AlchemyIOHIDElement");
    value_class = native_class("__AlchemyIOHIDValue");
    register_type(manager_class, TypeId::hid_manager);
    register_type(device_class, TypeId::hid_device);
    register_type(element_class, TypeId::hid_element);
    register_type(value_class, TypeId::hid_value);

    static_cast<void>(process.install_function("__alchemy_hid_manager_perform", [this](CpuState& s, GuestMemory&) {
        deliver_manager_pending(s.x[0]);
    }, "alchemy.internal"));
    static_cast<void>(process.install_function("__alchemy_hid_device_perform", [this](CpuState& s, GuestMemory&) {
        deliver_device_pending(s.x[0]);
    }, "alchemy.internal"));
    static_cast<void>(process.install_function("__alchemy_gamepad_poll", [this](CpuState&, GuestMemory&) {
        static_cast<void>(hub_->poll_now());
    }, "alchemy.internal"));

    if (!has(iokit, "_IOHIDManagerCreate")) {
        static_cast<void>(objc.add_native_method(manager_class, "dealloc", [self = shared_from_this(), this](CpuState& s, GuestMemory&) {
            {
                std::lock_guard lock(hid_mutex);
                hid_managers.erase(s.x[0]);
            }
            if (const auto value = objc.find_host_state<HidManager>(s.x[0])) {
                release(std::exchange(value->matching, 0));
                for (const auto& [key, object] : value->properties) { static_cast<void>(key); release(object); }
                value->properties.clear();
                for (const auto& [loop, src] : value->sources) { static_cast<void>(loop); release(src); }
                value->sources.clear();
                if (const auto queue = std::exchange(value->queue, 0)) static_cast<void>(call(libsystem, "_dispatch_release", {queue}));
                if (const auto handler = std::exchange(value->cancel_handler, 0)) bridge->block_release(handler);
            }
            static_cast<void>(objc.send_super(s.x[0], manager_class, objc.selector("dealloc")));
        }, false, "v@:"));
        static_cast<void>(objc.add_native_method(device_class, "dealloc", [self = shared_from_this(), this](CpuState& s, GuestMemory&) {
            if (const auto dev = objc.find_host_state<HidDevice>(s.x[0])) {
                for (const auto& [k, v] : dev->properties) { static_cast<void>(k); release(v); }
                dev->properties.clear();
                for (const auto& [loop, src] : dev->sources) { static_cast<void>(loop); release(src); }
                dev->sources.clear();
                for (const auto elem : dev->all_elements) release(elem);
                dev->all_elements.clear();
                if (const auto queue = std::exchange(dev->queue, 0)) static_cast<void>(call(libsystem, "_dispatch_release", {queue}));
                if (const auto handler = std::exchange(dev->cancel_handler, 0)) bridge->block_release(handler);
            }
            static_cast<void>(objc.send_super(s.x[0], device_class, objc.selector("dealloc")));
        }, false, "v@:"));
        static_cast<void>(objc.add_native_method(element_class, "dealloc", [self = shared_from_this(), this](CpuState& s, GuestMemory&) {
            if (const auto elem = objc.find_host_state<HidElement>(s.x[0])) {
                for (const auto child : elem->children) release(child);
                elem->children.clear();
                for (const auto& [k, v] : elem->properties) { static_cast<void>(k); release(v); }
                elem->properties.clear();
                release(std::exchange(elem->cached_value, 0));
            }
            static_cast<void>(objc.send_super(s.x[0], element_class, objc.selector("dealloc")));
        }, false, "v@:"));
        static_cast<void>(objc.add_native_method(value_class, "dealloc", [self = shared_from_this(), this](CpuState& s, GuestMemory&) {
            if (const auto hv = objc.find_host_state<HidValue>(s.x[0])) {
                release(std::exchange(hv->element, 0));
                if (hv->owns_bytes && hv->bytes_addr) {
                    process.release_guest(std::exchange(hv->bytes_addr, 0));
                }
            }
            static_cast<void>(objc.send_super(s.x[0], value_class, objc.selector("dealloc")));
        }, false, "v@:"));
    }

    constant(iokit, "_IOHIDManagerGetTypeID", static_cast<Address>(TypeId::hid_manager));
    constant(iokit, "_IOHIDDeviceGetTypeID", static_cast<Address>(TypeId::hid_device));
    constant(iokit, "_IOHIDElementGetTypeID", static_cast<Address>(TypeId::hid_element));
    constant(iokit, "_IOHIDValueGetTypeID", static_cast<Address>(TypeId::hid_value));

    raw(iokit, "_IOHIDManagerCreate", [this](CpuState& s, GuestMemory&) {
        const auto object = objc.allocate(manager_class);
        static_cast<void>(objc.host_state<HidManager>(object));
        {
            std::lock_guard lock(hid_mutex);
            hid_managers.insert(object);
        }
        s.x[0] = object;
    });
    raw(iokit, "_IOHIDManagerOpen", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        {
            std::lock_guard lock(value->mutex);
            value->open = true;
        }
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        sync_manager_matches(s.x[0], value);
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDManagerClose", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        std::lock_guard lock(value->mutex);
        value->open = false;
        value->matched_ids.clear();
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDManagerSetDeviceMatchingMultiple", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        const auto matching = retain(s.x[1]);
        Address previous{};
        { std::lock_guard lock(value->mutex); previous = std::exchange(value->matching, matching); }
        release(previous);
        sync_manager_matches(s.x[0], value);
    });
    raw(iokit, "_IOHIDManagerSetDeviceMatching", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        Address matching{};
        if (s.x[1]) matching = cf.array(std::vector<Address>{s.x[1]});
        Address previous{};
        { std::lock_guard lock(value->mutex); previous = std::exchange(value->matching, matching); }
        release(previous);
        sync_manager_matches(s.x[0], value);
    });
    const std::array<const char*, 3> callbacks{"_IOHIDManagerRegisterDeviceMatchingCallback", "_IOHIDManagerRegisterDeviceRemovalCallback",
                                               "_IOHIDManagerRegisterInputValueCallback"};
    for (std::size_t index = 0; index < callbacks.size(); ++index) {
        raw(iokit, callbacks[index], [this, index](CpuState& s, GuestMemory&) {
            const auto value = manager(s.x[0]);
            {
                std::lock_guard lock(value->mutex);
                value->callbacks[index] = {s.x[1], s.x[2]};
            }
            if (index == 0) sync_manager_matches(s.x[0], value);
        });
    }
    raw(iokit, "_IOHIDManagerScheduleWithRunLoop", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        const Address loop = s.x[1];
        const Address mode = s.x[2];
        if (!loop || !mode) return;
        Address src{};
        {
            std::lock_guard lock(value->mutex);
            auto& slot = value->sources[loop];
            if (!slot) slot = make_runloop_source(s.x[0], "__alchemy_hid_manager_perform");
            src = slot;
        }
        static_cast<void>(call(core_foundation, "_CFRunLoopAddSource", {loop, src, mode}));
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        sync_manager_matches(s.x[0], value);
    });
    raw(iokit, "_IOHIDManagerUnscheduleFromRunLoop", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        const Address loop = s.x[1];
        const Address mode = s.x[2];
        if (!loop || !mode) return;
        Address src{};
        {
            std::lock_guard lock(value->mutex);
            const auto it = value->sources.find(loop);
            if (it != value->sources.end()) src = it->second;
        }
        if (src) static_cast<void>(call(core_foundation, "_CFRunLoopRemoveSource", {loop, src, mode}));
    });
    raw(iokit, "_IOHIDManagerCopyDevices", [this](CpuState& s, GuestMemory&) {
        const auto mgr = manager(s.x[0]);
        static_cast<void>(hub_->poll_now());
        Address matching{};
        { std::lock_guard lock(mgr->mutex); matching = mgr->matching; }
        std::vector<Address> matched;
        {
            std::lock_guard lock(hid_mutex);
            for (const auto& [_, dev_addr] : hid_devices) {
                const auto dev = objc.find_host_state<HidDevice>(dev_addr);
                if (dev && matches_manager(matching, *dev)) matched.push_back(dev_addr);
            }
        }
        if (matched.empty()) { s.x[0] = 0; return; }
        const auto buf = process.allocate_guest(matched.size() * 8);
        for (std::size_t i = 0; i < matched.size(); ++i) memory().write64(buf + i * 8, matched[i]);
        const auto callbacks_addr = symbol(core_foundation, "_kCFTypeSetCallBacks");
        const auto set_ref = call(core_foundation, "_CFSetCreate", {0, buf, matched.size(), callbacks_addr});
        process.release_guest(buf);
        s.x[0] = set_ref;
    });
    for (const auto* name : {"_IOHIDManagerSetInputValueMatching", "_IOHIDManagerSetInputValueMatchingMultiple",
                             "_IOHIDManagerRegisterInputReportCallback", "_IOHIDManagerRegisterInputReportWithTimeStampCallback"})
        raw(iokit, name, [this](CpuState& s, GuestMemory&) { static_cast<void>(manager(s.x[0])); });
    raw(iokit, "_IOHIDManagerGetProperty", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        const auto key = s.x[1] ? cf.utf8(s.x[1]) : std::string();
        std::lock_guard lock(value->mutex);
        const auto found = value->properties.find(key);
        s.x[0] = found == value->properties.end() ? 0 : found->second;
    });
    raw(iokit, "_IOHIDManagerSetProperty", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        if (!s.x[1]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[1]);
        const auto kept = s.x[2] ? retain(s.x[2]) : 0;
        Address previous{};
        {
            std::lock_guard lock(value->mutex);
            auto& slot = value->properties[key];
            previous = std::exchange(slot, kept);
            if (!kept) value->properties.erase(key);
        }
        release(previous);
        s.x[0] = 1;
    });
    raw(iokit, "_IOHIDManagerSetDispatchQueue", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        if (s.x[1]) static_cast<void>(call(libsystem, "_dispatch_retain", {s.x[1]}));
        Address previous{};
        { std::lock_guard lock(value->mutex); previous = std::exchange(value->queue, s.x[1]); }
        if (previous) static_cast<void>(call(libsystem, "_dispatch_release", {previous}));
    });
    raw(iokit, "_IOHIDManagerSetCancelHandler", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        const auto handler = s.x[1] ? bridge->block_copy(s.x[1]) : 0;
        Address previous{};
        { std::lock_guard lock(value->mutex); previous = std::exchange(value->cancel_handler, handler); }
        if (previous) bridge->block_release(previous);
    });
    raw(iokit, "_IOHIDManagerActivate", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        {
            std::lock_guard lock(value->mutex);
            if (!value->queue) throw std::runtime_error("Alchemy: IOHIDManagerActivate before IOHIDManagerSetDispatchQueue");
            value->open = true;
        }
        hub_->ensure_watcher();
        static_cast<void>(hub_->poll_now());
        sync_manager_matches(s.x[0], value);
    });
    raw(iokit, "_IOHIDManagerCancel", [this](CpuState& s, GuestMemory&) {
        const auto value = manager(s.x[0]);
        Address queue{}, handler{};
        {
            std::lock_guard lock(value->mutex);
            if (value->cancelled) return;
            value->cancelled = true;
            value->open = false;
            value->matched_ids.clear();
            queue = value->queue;
            handler = std::exchange(value->cancel_handler, 0);
        }
        if (!handler) return;
        if (!queue) { bridge->block_release(handler); return; }
        bridge->dispatch_async(queue, [this, handler] { static_cast<void>(bridge->invoke_block(handler, {})); bridge->block_release(handler); });
    });

    // ---- IOHIDDevice ----
    raw(iokit, "_IOHIDDeviceCreate", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    raw(iokit, "_IOHIDDeviceOpen", [this](CpuState& s, GuestMemory&) {
        const auto dev = s.x[0] ? objc.find_host_state<HidDevice>(s.x[0]) : nullptr;
        if (!dev) { s.x[0] = status(io_return_bad_argument); return; }
        std::lock_guard lock(dev->mutex);
        dev->open = true;
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDDeviceClose", [this](CpuState& s, GuestMemory&) {
        const auto dev = s.x[0] ? objc.find_host_state<HidDevice>(s.x[0]) : nullptr;
        if (!dev) { s.x[0] = status(io_return_bad_argument); return; }
        std::lock_guard lock(dev->mutex);
        dev->open = false;
        s.x[0] = io_return_success;
    });
    for (const auto* name : {"_IOHIDDeviceGetReport", "_IOHIDDeviceSetReport"}) {
        raw(iokit, name, [this](CpuState& s, GuestMemory&) {
            const auto dev = s.x[0] ? objc.find_host_state<HidDevice>(s.x[0]) : nullptr;
            s.x[0] = status(dev ? io_return_unsupported : io_return_bad_argument);
        });
    }
    raw(iokit, "_IOHIDDeviceGetProperty", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceGetProperty");
        if (!dev || !s.x[1]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[1]);
        std::lock_guard lock(dev->mutex);
        const auto it = dev->properties.find(key);
        s.x[0] = it == dev->properties.end() ? 0 : it->second;
    });
    raw(iokit, "_IOHIDDeviceSetProperty", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceSetProperty");
        if (!dev || !s.x[1]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[1]);
        const auto kept = s.x[2] ? retain(s.x[2]) : 0;
        Address prev{};
        {
            std::lock_guard lock(dev->mutex);
            auto& slot = dev->properties[key];
            prev = std::exchange(slot, kept);
            if (!kept) dev->properties.erase(key);
        }
        release(prev);
        s.x[0] = 1;
    });
    raw(iokit, "_IOHIDDeviceConformsTo", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceConformsTo");
        if (!dev) { s.x[0] = 0; return; }
        const auto page = static_cast<std::uint32_t>(s.x[1]);
        const auto usage = static_cast<std::uint32_t>(s.x[2]);
        s.x[0] = ((page == 0 || page == 1) && (usage == 0 || usage == 5)) ? 1 : 0;
    });
    raw(iokit, "_IOHIDDeviceGetService", [this](CpuState& s, GuestMemory&) {
        static_cast<void>(hid_device(s.x[0], "IOHIDDeviceGetService"));
        s.x[0] = 0;
    });
    raw(iokit, "_IOHIDDeviceCopyMatchingElements", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceCopyMatchingElements");
        if (!dev) { s.x[0] = 0; return; }
        const Address filter = s.x[1];
        std::vector<Address> matched;
        std::lock_guard lock(dev->mutex);
        for (const auto elem_addr : dev->all_elements) {
            const auto he = objc.find_host_state<HidElement>(elem_addr);
            if (!he) continue;
            bool ok = true;
            if (filter) {
                for (const auto& [k, v] : cf.dictionary_entries(filter)) {
                    const auto key = cf.utf8(k);
                    const auto num = cf.number_value(v);
                    if (!num) continue;
                    const auto want = static_cast<std::int64_t>(std::llround(*num));
                    if (key == "ElementUsagePage" && static_cast<std::int64_t>(he->usage_page) != want) ok = false;
                    else if (key == "ElementUsage" && static_cast<std::int64_t>(he->usage) != want) ok = false;
                    else if (key == "ElementType" && static_cast<std::int64_t>(he->type) != want) ok = false;
                    else if (key == "ElementCookie" && static_cast<std::int64_t>(he->cookie) != want) ok = false;
                    if (!ok) break;
                }
            }
            if (ok) matched.push_back(elem_addr);
        }
        s.x[0] = matched.empty() ? 0 : cf.array(matched);
    });
    raw(iokit, "_IOHIDDeviceGetValue", [this](CpuState& s, GuestMemory& m) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceGetValue");
        const auto he = hid_element(s.x[1], "IOHIDDeviceGetValue");
        if (!dev || !he || !s.x[2]) { s.x[0] = status(io_return_bad_argument); return; }
        static_cast<void>(hub_->poll_now());
        std::lock_guard lock(he->mutex);
        m.write64(s.x[2], he->cached_value);
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDDeviceSetValue", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceSetValue");
        s.x[0] = status(dev ? io_return_unsupported : io_return_bad_argument);
    });
    raw(iokit, "_IOHIDDeviceCopyValueMultiple", [this](CpuState& s, GuestMemory& m) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceCopyValueMultiple");
        if (!dev || !s.x[1] || !s.x[2]) { s.x[0] = status(io_return_bad_argument); return; }
        static_cast<void>(hub_->poll_now());
        std::vector<std::pair<Address, Address>> pairs;
        for (const auto elem_addr : cf.array_values(s.x[1])) {
            if (const auto he = objc.find_host_state<HidElement>(elem_addr)) {
                std::lock_guard lock(he->mutex);
                if (he->cached_value) pairs.emplace_back(elem_addr, he->cached_value);
            }
        }
        m.write64(s.x[2], cf.dictionary(pairs));
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDDeviceSetValueMultiple", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceSetValueMultiple");
        s.x[0] = status(dev ? io_return_unsupported : io_return_bad_argument);
    });
    raw(iokit, "_IOHIDDeviceGetValueWithCallback", [this](CpuState& s, GuestMemory& m) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceGetValueWithCallback");
        const auto he = hid_element(s.x[1], "IOHIDDeviceGetValueWithCallback");
        if (!dev || !he || !s.x[2]) { s.x[0] = status(io_return_bad_argument); return; }
        static_cast<void>(hub_->poll_now());
        Address val{};
        { std::lock_guard lock(he->mutex); val = he->cached_value; }
        m.write64(s.x[2], val);
        if (s.x[3]) {
            const std::array<Address, 4> args{s.x[4], 0, s.x[0], val};
            static_cast<void>(bridge->call_address(s.x[3], args));
        }
        s.x[0] = io_return_success;
    });
    raw(iokit, "_IOHIDDeviceRegisterInputValueCallback", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceRegisterInputValueCallback");
        if (!dev) return;
        std::lock_guard lock(dev->mutex);
        dev->input_value_cb = {s.x[1], s.x[2]};
    });
    raw(iokit, "_IOHIDDeviceRegisterRemovalCallback", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceRegisterRemovalCallback");
        if (!dev) return;
        std::lock_guard lock(dev->mutex);
        dev->removal_cb = {s.x[1], s.x[2]};
    });
    for (const auto* name : {"_IOHIDDeviceRegisterInputReportCallback", "_IOHIDDeviceRegisterInputReportWithTimeStampCallback"}) {
        const std::string what(name + 1);
        raw(iokit, name, [this, what](CpuState& s, GuestMemory&) {
            const auto dev = hid_device(s.x[0], what);
            if (!dev) return;
            std::lock_guard lock(dev->mutex);
            dev->input_report_cb = {s.x[3], s.x[4]};
        });
    }
    raw(iokit, "_IOHIDDeviceScheduleWithRunLoop", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceScheduleWithRunLoop");
        if (!dev || !s.x[1] || !s.x[2]) return;
        Address src{};
        {
            std::lock_guard lock(dev->mutex);
            auto& slot = dev->sources[s.x[1]];
            if (!slot) slot = make_runloop_source(s.x[0], "__alchemy_hid_device_perform");
            src = slot;
        }
        static_cast<void>(call(core_foundation, "_CFRunLoopAddSource", {s.x[1], src, s.x[2]}));
        hub_->ensure_watcher();
    });
    raw(iokit, "_IOHIDDeviceUnscheduleFromRunLoop", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceUnscheduleFromRunLoop");
        if (!dev || !s.x[1] || !s.x[2]) return;
        Address src{};
        {
            std::lock_guard lock(dev->mutex);
            const auto it = dev->sources.find(s.x[1]);
            if (it != dev->sources.end()) src = it->second;
        }
        if (src) static_cast<void>(call(core_foundation, "_CFRunLoopRemoveSource", {s.x[1], src, s.x[2]}));
    });
    for (const auto* name : {"_IOHIDDeviceSetInputValueMatching", "_IOHIDDeviceSetInputValueMatchingMultiple"}) {
        const std::string what(name + 1);
        raw(iokit, name, [this, what](CpuState& s, GuestMemory&) { static_cast<void>(hid_device(s.x[0], what)); });
    }
    raw(iokit, "_IOHIDDeviceSetDispatchQueue", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceSetDispatchQueue");
        if (!dev) return;
        if (s.x[1]) static_cast<void>(call(libsystem, "_dispatch_retain", {s.x[1]}));
        Address prev{};
        { std::lock_guard lock(dev->mutex); prev = std::exchange(dev->queue, s.x[1]); }
        if (prev) static_cast<void>(call(libsystem, "_dispatch_release", {prev}));
    });
    raw(iokit, "_IOHIDDeviceSetCancelHandler", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceSetCancelHandler");
        if (!dev) return;
        const auto copied = s.x[1] ? bridge->block_copy(s.x[1]) : 0;
        Address prev{};
        { std::lock_guard lock(dev->mutex); prev = std::exchange(dev->cancel_handler, copied); }
        if (prev) bridge->block_release(prev);
    });
    raw(iokit, "_IOHIDDeviceActivate", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceActivate");
        if (!dev) return;
        { std::lock_guard lock(dev->mutex); dev->open = true; }
        hub_->ensure_watcher();
    });
    raw(iokit, "_IOHIDDeviceCancel", [this](CpuState& s, GuestMemory&) {
        const auto dev = hid_device(s.x[0], "IOHIDDeviceCancel");
        if (!dev) return;
        Address q{}, h{};
        {
            std::lock_guard lock(dev->mutex);
            if (dev->cancelled) return;
            dev->cancelled = true;
            dev->open = false;
            q = dev->queue;
            h = std::exchange(dev->cancel_handler, 0);
        }
        if (!h) return;
        if (!q) { bridge->block_release(h); return; }
        bridge->dispatch_async(q, [this, h] { static_cast<void>(bridge->invoke_block(h, {})); bridge->block_release(h); });
    });

    // ---- IOHIDElement ----
    raw(iokit, "_IOHIDElementGetDevice", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetDevice");
        s.x[0] = he ? he->device : 0;
    });
    raw(iokit, "_IOHIDElementGetParent", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetParent");
        s.x[0] = he ? he->parent : 0;
    });
    raw(iokit, "_IOHIDElementGetChildren", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetChildren");
        if (!he || he->children.empty()) { s.x[0] = 0; return; }
        s.x[0] = bridge->autorelease(cf.array(he->children));
    });
    raw(iokit, "_IOHIDElementGetCookie", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetCookie");
        s.x[0] = he ? he->cookie : 0;
    });
    raw(iokit, "_IOHIDElementGetType", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetType");
        s.x[0] = he ? he->type : 0;
    });
    raw(iokit, "_IOHIDElementGetCollectionType", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetCollectionType");
        s.x[0] = he ? he->collection_type : 0;
    });
    raw(iokit, "_IOHIDElementGetUsagePage", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetUsagePage");
        s.x[0] = he ? he->usage_page : 0;
    });
    raw(iokit, "_IOHIDElementGetUsage", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetUsage");
        s.x[0] = he ? he->usage : 0;
    });
    raw(iokit, "_IOHIDElementGetLogicalMin", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetLogicalMin");
        s.x[0] = he ? static_cast<Address>(he->logical_min) : 0;
    });
    raw(iokit, "_IOHIDElementGetLogicalMax", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetLogicalMax");
        s.x[0] = he ? static_cast<Address>(he->logical_max) : 0;
    });
    raw(iokit, "_IOHIDElementGetPhysicalMin", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetPhysicalMin");
        s.x[0] = he ? static_cast<Address>(he->physical_min) : 0;
    });
    raw(iokit, "_IOHIDElementGetPhysicalMax", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetPhysicalMax");
        s.x[0] = he ? static_cast<Address>(he->physical_max) : 0;
    });
    raw(iokit, "_IOHIDElementGetReportID", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetReportID");
        s.x[0] = he ? he->report_id : 0;
    });
    raw(iokit, "_IOHIDElementGetReportSize", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetReportSize");
        s.x[0] = he ? he->report_size : 0;
    });
    raw(iokit, "_IOHIDElementGetReportCount", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetReportCount");
        s.x[0] = he ? he->report_count : 0;
    });
    raw(iokit, "_IOHIDElementGetName", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetName");
        s.x[0] = (he && !he->name.empty()) ? bridge->autorelease(cf.string(he->name)) : 0;
    });
    raw(iokit, "_IOHIDElementHasNullState", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementHasNullState");
        s.x[0] = (he && he->has_null_state) ? 1 : 0;
    });
    for (const auto* name : {"_IOHIDElementGetUnit", "_IOHIDElementGetUnitExponent", "_IOHIDElementIsArray",
                             "_IOHIDElementIsRelative", "_IOHIDElementIsVirtual", "_IOHIDElementIsWrapping",
                             "_IOHIDElementIsNonLinear", "_IOHIDElementHasPreferredState"}) {
        const std::string what(name + 1);
        raw(iokit, name, [this, what](CpuState& s, GuestMemory&) {
            static_cast<void>(hid_element(s.x[0], what));
            s.x[0] = 0;
        });
    }
    raw(iokit, "_IOHIDElementGetProperty", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementGetProperty");
        if (!he || !s.x[1]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[1]);
        std::lock_guard lock(he->mutex);
        const auto it = he->properties.find(key);
        s.x[0] = it == he->properties.end() ? 0 : it->second;
    });
    raw(iokit, "_IOHIDElementSetProperty", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[0], "IOHIDElementSetProperty");
        if (!he || !s.x[1]) { s.x[0] = 0; return; }
        const auto key = cf.utf8(s.x[1]);
        const auto kept = s.x[2] ? retain(s.x[2]) : 0;
        Address prev{};
        {
            std::lock_guard lock(he->mutex);
            auto& slot = he->properties[key];
            prev = std::exchange(slot, kept);
            if (!kept) he->properties.erase(key);
        }
        release(prev);
        s.x[0] = 1;
    });

    // ---- IOHIDValue ----
    raw(iokit, "_IOHIDValueCreateWithIntegerValue", [this](CpuState& s, GuestMemory&) {
        const auto he = hid_element(s.x[1], "IOHIDValueCreateWithIntegerValue");
        if (!he) { s.x[0] = 0; return; }
        s.x[0] = make_hid_value(s.x[1], static_cast<std::int64_t>(s.x[3]), s.x[2]);
    });
    raw(iokit, "_IOHIDValueCreateWithBytes", [this](CpuState& s, GuestMemory& m) {
        const auto he = hid_element(s.x[1], "IOHIDValueCreateWithBytes");
        if (!he || !s.x[3] || !s.x[4]) { s.x[0] = 0; return; }
        const std::size_t len = static_cast<std::size_t>(s.x[4]);
        std::vector<std::uint8_t> buf(len);
        m.read_bytes(s.x[3], buf);
        std::int64_t val = 0;
        for (std::size_t i = 0; i < std::min<std::size_t>(len, 8); ++i) val |= static_cast<std::int64_t>(buf[i]) << (i * 8);
        s.x[0] = make_hid_value(s.x[1], val, s.x[2], buf.data(), len, true);
    });
    raw(iokit, "_IOHIDValueCreateWithBytesNoCopy", [this](CpuState& s, GuestMemory& m) {
        const auto he = hid_element(s.x[1], "IOHIDValueCreateWithBytesNoCopy");
        if (!he || !s.x[3] || !s.x[4]) { s.x[0] = 0; return; }
        const std::size_t len = static_cast<std::size_t>(s.x[4]);
        std::int64_t val = 0;
        for (std::size_t i = 0; i < std::min<std::size_t>(len, 8); ++i) val |= static_cast<std::int64_t>(m.read8(s.x[3] + i)) << (i * 8);
        const auto obj = objc.allocate(value_class);
        const auto hv = objc.host_state<HidValue>(obj);
        hv->element = retain(s.x[1]);
        hv->integer_value = val;
        hv->timestamp_ns = s.x[2] ? s.x[2] : host::time::monotonic_ns();
        hv->bytes_addr = s.x[3];
        hv->bytes_len = len;
        hv->owns_bytes = false;
        s.x[0] = obj;
    });
    raw(iokit, "_IOHIDValueGetElement", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetElement");
        s.x[0] = hv ? hv->element : 0;
    });
    raw(iokit, "_IOHIDValueGetIntegerValue", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetIntegerValue");
        s.x[0] = hv ? static_cast<Address>(hv->integer_value) : 0;
    });
    raw(iokit, "_IOHIDValueGetLength", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetLength");
        s.x[0] = hv ? hv->bytes_len : 0;
    });
    raw(iokit, "_IOHIDValueGetBytePtr", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetBytePtr");
        s.x[0] = hv ? hv->bytes_addr : 0;
    });
    raw(iokit, "_IOHIDValueGetTimeStamp", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetTimeStamp");
        s.x[0] = hv ? hv->timestamp_ns : 0;
    });
    raw(iokit, "_IOHIDValueGetScaledValue", [this](CpuState& s, GuestMemory&) {
        const auto hv = hid_value(s.x[0], "IOHIDValueGetScaledValue");
        if (!hv) { return_real(s, 0.0); return; }
        double scaled = static_cast<double>(hv->integer_value);
        if (const auto he = hv->element ? objc.find_host_state<HidElement>(hv->element) : nullptr) {
            const auto scale_type = static_cast<std::uint32_t>(s.x[1]);
            if (scale_type == 1 /* kIOHIDValueScaleTypeCalibrated */ && he->logical_max > he->logical_min) {
                const double span = static_cast<double>(he->logical_max - he->logical_min);
                const double t = (static_cast<double>(hv->integer_value) - static_cast<double>(he->logical_min)) / span;
                scaled = (he->logical_min < 0) ? (t * 2.0 - 1.0) : t;
            }
        }
        return_real(s, scaled);
    });

    // IOCreatePlugInInterfaceForService(service, pluginType, interfaceType, IOCFPlugInInterface ***, SInt32 *score)
    raw(iokit, "_IOCreatePlugInInterfaceForService", [](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write64(s.x[3], 0);
        if (s.x[4]) m.write32(s.x[4], 0);
        s.x[0] = status(s.x[0] ? io_return_unsupported : io_return_no_device);
    });
    raw(iokit, "_IODestroyPlugInInterface", [](CpuState& s, GuestMemory&) {
        impossible(s.x[0], "IODestroyPlugInInterface");
        s.x[0] = status(io_return_bad_argument);
    });
    raw(iokit, "_IOServiceRequestProbe", [](CpuState& s, GuestMemory&) {
        constexpr std::int32_t send_invalid_dest = 0x10000003;
        s.x[0] = status(s.x[0] ? io_return_unsupported : send_invalid_dest);
    });

    // Subscribe to shared GamepadHub updates.
    auto self = std::static_pointer_cast<IoKit>(shared_from_this());
    hub_->add_listener([self = std::move(self)](const std::vector<host::input::GamepadSnapshot>& snapshots) {
        self->on_hid_snapshots(snapshots);
    });
}

void IoKit::install_notifications() {
    port_class = native_class("__AlchemyIONotificationPort");
    register_type(port_class, TypeId::notification_port);
    // The run-loop source of a notification port (info = the port): it fires
    // only for system-power messages (the IOKit registry never changes).
    static_cast<void>(process.install_function("__alchemy_io_notification_perform", [this](CpuState& s, GuestMemory&) {
        deliver_power(s.x[0]);
    }, "alchemy.internal"));
    // Test hook: a host suspend (1) or resume (2) broadcast.
    static_cast<void>(process.install_function("__alchemy_io_power_inject", [](CpuState& s, GuestMemory&) {
        if (s.x[0] == 1) host_power_events().push_suspend();
        else host_power_events().push_resume();
    }, "alchemy.internal"));
    raw(iokit, "_IONotificationPortCreate", [this](CpuState& s, GuestMemory&) {
        const auto object = objc.allocate(port_class);
        static_cast<void>(objc.host_state<NotificationPort>(object));
        s.x[0] = object;
    });
    raw(iokit, "_IONotificationPortDestroy", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0]) return;
        if (const auto value = objc.find_host_state<NotificationPort>(s.x[0])) {
            release(std::exchange(value->source, 0));
            if (const auto queue = std::exchange(value->queue, 0)) static_cast<void>(call(libsystem, "_dispatch_release", {queue}));
            drop_receive_right(std::exchange(value->mach_port, 0));
        }
        release(s.x[0]);
    });
    raw(iokit, "_IONotificationPortGetRunLoopSource", [this](CpuState& s, GuestMemory& m) {
        const auto value = s.x[0] ? objc.find_host_state<NotificationPort>(s.x[0]) : nullptr;
        if (!value) throw std::runtime_error("Alchemy: IONotificationPortGetRunLoopSource needs an IONotificationPort");
        std::lock_guard lock(mutex);
        if (!value->source) {
            const auto perform = process.resolve("alchemy.internal", "__alchemy_io_notification_perform");
            const auto context = process.allocate_guest(80, 16);
            m.fill_bytes(context, 0, 80);
            m.write64(context + 8, s.x[0]);              // info: the port
            m.write64(context + 72, perform->address);   // CFRunLoopSourceContext version 0: perform is the last field
            value->source = call(core_foundation, "_CFRunLoopSourceCreate", {0, 0, context});
            process.release_guest(context);
        }
        s.x[0] = value->source;
    });
    // mach_port_t IONotificationPortGetMachPort(port): a real receive right.
    raw(iokit, "_IONotificationPortGetMachPort", [this](CpuState& s, GuestMemory&) {
        const auto value = s.x[0] ? objc.find_host_state<NotificationPort>(s.x[0]) : nullptr;
        if (!value) { s.x[0] = 0; return; }
        std::lock_guard lock(mutex);
        if (!value->mach_port) value->mach_port = receive_right();
        s.x[0] = value->mach_port;
    });
    raw(iokit, "_IONotificationPortSetDispatchQueue", [this](CpuState& s, GuestMemory&) {
        const auto value = s.x[0] ? objc.find_host_state<NotificationPort>(s.x[0]) : nullptr;
        if (!value) throw std::runtime_error("Alchemy: IONotificationPortSetDispatchQueue needs an IONotificationPort");
        if (s.x[1]) static_cast<void>(call(libsystem, "_dispatch_retain", {s.x[1]}));
        Address previous{};
        { std::lock_guard lock(mutex); previous = std::exchange(value->queue, s.x[1]); }
        if (previous) static_cast<void>(call(libsystem, "_dispatch_release", {previous}));
    });
    // void IODispatchCalloutFromMessage(void* unused, mach_msg_header_t* msg, void* reference): IOKitLib
    // runs the callback an IOKit notification message names. Alchemy delivers its notifications
    // through the port's run-loop source or dispatch queue and never queues one on the port's Mach
    // receive right, so a message received there is not an IOKit notification, and IOKitLib leaves
    // such messages alone too.
    raw(iokit, "_IODispatchCalloutFromMessage", [](CpuState& s, GuestMemory&) {
        if (!s.x[1]) throw std::runtime_error("Alchemy: IODispatchCalloutFromMessage of a NULL message");
    });
    // IOServiceAddMatchingNotification(port, type, matching (consumed), callback, refCon, io_iterator_t *):
    // first-match/publish/matched notifications start with the current matches;
    // termination notifications start empty (nothing is ever removed).
    raw(iokit, "_IOServiceAddMatchingNotification", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[5]) { release(s.x[2]); s.x[0] = status(io_return_bad_argument); return; }
        const auto type = read_cstring(m, s.x[1], 128);
        if (type == "IOServiceTerminate") {
            release(s.x[2]);
            s.x[0] = status(empty_iterator(s.x[5]));
            return;
        }
        s.x[0] = call(iokit, "_IOServiceGetMatchingServices", {0, s.x[2], s.x[5]});
    });
    // IOServiceAddInterestNotification(port, service, interestType, callback, refCon, io_object_t *):
    // the registry is static, so no interest notification is ever delivered.
    raw(iokit, "_IOServiceAddInterestNotification", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[5] || !s.x[1]) { s.x[0] = status(io_return_bad_argument); return; }
        const auto name = cstring("IOService");
        if (!(call(iokit, "_IOObjectConformsTo", {s.x[1], name}) & 0xff)) { m.write32(s.x[5], 0); s.x[0] = status(io_return_bad_argument); return; }
        s.x[0] = status(empty_iterator(s.x[5]));
    });
}

void IoKit::install_power() {
    // io_connect_t IORegisterForSystemPower(void *refcon, IONotificationPortRef *thePortRef,
    //     IOServiceInterestCallback callback, io_object_t *notifier): a new
    // notification port, a root port (a Mach receive right) and a notifier.
    raw(iokit, "_IORegisterForSystemPower", [this](CpuState& s, GuestMemory& m) {
        if (s.x[1]) m.write64(s.x[1], 0);
        if (s.x[3]) m.write32(s.x[3], 0);
        if (!s.x[1] || !s.x[2] || !s.x[3]) { s.x[0] = 0; return; }   // MACH_PORT_NULL
        const auto port = call(iokit, "_IONotificationPortCreate", {0});
        const auto root = receive_right();
        if (!port || !root) { release(port); s.x[0] = 0; return; }
        static_cast<void>(register_host_power());   // without it, only the test hook delivers messages
        std::uint32_t notifier{};
        bool start = false;
        {
            std::lock_guard lock(mutex);
            notifier = next_notifier++;
            power_clients[notifier] = {port, s.x[2], s.x[0], root};
            power_roots.insert(root);
            if (!power_watcher) power_watcher = start = true;
        }
        if (start) {
            power_seen = host_power_events().generation.load();
            const auto worker = call(libsystem, "_dispatch_get_global_queue", {0, 0});
            bridge->dispatch_async(worker, [self = std::static_pointer_cast<IoKit>(shared_from_this())] { self->watch_power(); });
        }
        m.write64(s.x[1], port);
        m.write32(s.x[3], notifier);
        s.x[0] = root;
    });
    // IOReturn IODeregisterForSystemPower(io_object_t *notifier)
    raw(iokit, "_IODeregisterForSystemPower", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0]) { s.x[0] = status(io_return_bad_argument); return; }
        std::lock_guard lock(mutex);
        const auto found = power_clients.find(m.read32(s.x[0]));
        if (found == power_clients.end()) { s.x[0] = status(io_return_bad_argument); return; }
        power_clients.erase(found);
        m.write32(s.x[0], 0);
        s.x[0] = io_return_success;
    });
    // IOAllowPowerChange(root, notificationID): Windows does not wait for an answer.
    raw(iokit, "_IOAllowPowerChange", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);
        s.x[0] = power_roots.contains(static_cast<std::uint32_t>(s.x[0])) ? io_return_success : status(io_return_bad_argument);
    });
    failure(iokit, "_IOCancelPowerChange", io_return_unsupported);   // a host suspend cannot be vetoed
    // IOServiceClose of a root port drops its receive right. The registry
    // (iokit_registry.cpp) never hands out a connection, so any other
    // argument is invalid.
    bridge->function(iokit, "_IOServiceClose", [this](CpuState& s, GuestMemory&) {
        bool root = false;
        {
            std::lock_guard lock(mutex);
            root = power_roots.erase(static_cast<std::uint32_t>(s.x[0])) != 0;
        }
        if (root) { drop_receive_right(static_cast<std::uint32_t>(s.x[0])); s.x[0] = io_return_success; return; }
        s.x[0] = status(io_return_bad_argument);
    });
    failure(iokit, "_IOPMCopyCPUPowerStatus", io_return_not_found, {0});
    // IOPMAssertionCreateWithName(type, level, name, IOPMAssertionID *)
    raw(iokit, "_IOPMAssertionCreateWithName", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[3]) { s.x[0] = status(io_return_bad_argument); return; }
        s.x[0] = create_assertion(cf.utf8(s.x[0]), static_cast<std::uint32_t>(s.x[1]), s.x[2] ? cf.utf8(s.x[2]) : std::string("Alchemy"), s.x[3], m);
    });
    // IOPMAssertionCreateWithDescription(type, name, details, humanReadableReason,
    //     localizationBundlePath, timeout (d0), timeoutAction, IOPMAssertionID * (x6)): an
    // assertion at kIOPMAssertionLevelOn; a timeout needs a release timer and
    // fails explicitly.
    raw(iokit, "_IOPMAssertionCreateWithDescription", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[1] || !s.x[6]) { s.x[0] = status(io_return_bad_argument); return; }
        if (std::bit_cast<double>(s.v[0][0]) > 0)
            throw std::runtime_error("unsupported: IOPMAssertionCreateWithDescription with a timeout");
        s.x[0] = create_assertion(cf.utf8(s.x[0]), 255, cf.utf8(s.x[1]), s.x[6], m);
    });
    // IOPMAssertionDeclareUserActivity(name, IOPMUserActiveType, IOPMAssertionID *): a UserIsActive assertion that
    // keeps the display and the system awake (kIOPMUserActiveLocal, 0) or the system only (kIOPMUserActiveRemote,
    // 1) until it is released. It does not turn an already dark display back on, and it is not released on its
    // own when the display-sleep time passes; the caller releases it, as the API asks.
    raw(iokit, "_IOPMAssertionDeclareUserActivity", [this](CpuState& s, GuestMemory& m) {
        const auto type = static_cast<std::uint32_t>(s.x[1]);
        if (!s.x[0] || !s.x[2] || type > 1) { s.x[0] = status(io_return_bad_argument); return; }
        s.x[0] = create_assertion("UserIsActive", 255, cf.utf8(s.x[0]), s.x[2], m, type == 1);
    });
    // IOReturn IOPMCopyAssertionsByProcess(CFDictionaryRef *): {pid: [assertion]}.
    raw(iokit, "_IOPMCopyAssertionsByProcess", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0]) { s.x[0] = status(io_return_bad_argument); return; }
        std::vector<AssertionInfo> list;
        { std::lock_guard lock(mutex); for (const auto& [id, info] : assertion_info) { static_cast<void>(id); list.push_back(info); } }
        std::vector<Address> owned, entries;
        for (const auto& info : list) {
            const std::array<std::pair<const char*, Address>, 3> fields{{
                {"AssertType", cf.string(info.type)}, {"AssertName", cf.string(info.name)}, {"AssertLevel", cf.integer(info.level, 4)}}};
            std::vector<std::pair<Address, Address>> pairs;
            for (const auto& [key, value] : fields) {
                owned.push_back(cf.string(key));
                owned.push_back(value);
                pairs.emplace_back(owned[owned.size() - 2], value);
            }
            entries.push_back(cf.dictionary(pairs));
            owned.push_back(entries.back());
        }
        Address result;
        if (entries.empty()) result = cf.dictionary({});
        else {
            const auto pid = cf.integer(static_cast<std::int64_t>(call(libsystem, "_getpid", {})), 4);
            const auto assertions_array = cf.array(entries);
            const std::array<std::pair<Address, Address>, 1> top{{{pid, assertions_array}}};
            result = cf.dictionary(top);
            owned.push_back(pid);
            owned.push_back(assertions_array);
        }
        for (const auto value : owned) process.objects().release(value);
        m.write64(s.x[0], result);
        s.x[0] = io_return_success;
    });
    // boolean_t IOObjectIsEqualTo(io_object_t, io_object_t): handles name objects.
    raw(iokit, "_IOObjectIsEqualTo", [](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint32_t>(s.x[0]) == static_cast<std::uint32_t>(s.x[1]);
    });
    raw(iokit, "_IOPMAssertionRelease", [this](CpuState& s, GuestMemory&) {
        alchemy::host::system::PowerRequest request;
        {
            std::lock_guard lock(mutex);
            const auto found = assertions.find(static_cast<std::uint32_t>(s.x[0]));
            if (found == assertions.end()) { s.x[0] = status(io_return_bad_argument); return; }
            if (const auto info = assertion_info.find(found->first); info != assertion_info.end() && --info->second.references > 0) {
                s.x[0] = io_return_success;   // IOPMAssertionRetain's references remain
                return;
            }
            request = std::move(found->second);
            assertions.erase(found);
            assertion_info.erase(static_cast<std::uint32_t>(s.x[0]));
        }
        request.release();
        s.x[0] = io_return_success;
    });
    // Power sources: the blob is a CFArray of source description dictionaries;
    // each description is its own power-source reference.
    raw(iokit, "_IOPSCopyPowerSourcesInfo", [this](CpuState& s, GuestMemory&) {
        std::vector<Address> sources;
        if (const auto power = alchemy::host::system::power_status(); power && power->battery) {
            std::vector<std::pair<Address, Address>> entries;
            std::vector<Address> owned;
            const auto add = [&](const char* key, Address value) {
                const auto name = cf.string(key);
                owned.push_back(name);
                owned.push_back(value);
                entries.emplace_back(name, value);
            };
            add("Name", cf.string("InternalBattery-0"));
            add("Type", cf.string("InternalBattery"));
            add("Transport Type", cf.string("Internal"));
            add("Power Source State", cf.string(power->external_power ? "AC Power" : "Battery Power"));
            add("Current Capacity", cf.integer(power->percent.value_or(0)));
            add("Max Capacity", cf.integer(100));
            add("Is Present", retain(cf.boolean(true)));
            add("Is Charging", retain(cf.boolean(power->charging)));
            add("Time to Empty", cf.integer(power->seconds_to_empty ? static_cast<std::int64_t>(*power->seconds_to_empty / 60) : -1));
            add("Time to Full Charge", cf.integer(-1));
            sources.push_back(cf.dictionary(entries));
            for (const auto object : owned) release(object);
        }
        s.x[0] = cf.array(sources);
        for (const auto source : sources) release(source);
    });
    raw(iokit, "_IOPSCopyPowerSourcesList", [this](CpuState& s, GuestMemory&) { s.x[0] = s.x[0] ? cf.copy(s.x[0]) : 0; });
    raw(iokit, "_IOPSGetPowerSourceDescription", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
        const auto values = cf.array_values(s.x[0]);
        s.x[0] = std::find(values.begin(), values.end(), s.x[1]) != values.end() ? s.x[1] : 0;
    });
    // CFRunLoopSourceRef IOPSNotificationCreateRunLoopSource(IOPowerSourceCallbackType, void *context):
    // a version 0 source (info = a client id) whose perform calls callback(context).
    const auto schedule = process.install_function("__alchemy_iops_schedule", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);   // schedule(info, CFRunLoopRef, mode)
        if (const auto found = power_source_clients.find(s.x[0]); found != power_source_clients.end())
            if (std::find(found->second.loops.begin(), found->second.loops.end(), s.x[1]) == found->second.loops.end()) found->second.loops.push_back(s.x[1]);
    }, "alchemy.internal");
    const auto cancel = process.install_function("__alchemy_iops_cancel", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);
        if (const auto found = power_source_clients.find(s.x[0]); found != power_source_clients.end()) {
            const auto at = std::find(found->second.loops.begin(), found->second.loops.end(), s.x[1]);
            if (at != found->second.loops.end()) found->second.loops.erase(at);
        }
    }, "alchemy.internal");
    const auto perform = process.install_function("__alchemy_iops_perform", [this](CpuState& s, GuestMemory&) {
        Address callback{}, context{};
        {
            std::lock_guard lock(mutex);
            const auto found = power_source_clients.find(s.x[0]);
            if (found == power_source_clients.end()) return;
            callback = found->second.callback; context = found->second.context;
        }
        if (callback) static_cast<void>(bridge->call_address(callback, std::array<Address, 1>{context}));
    }, "alchemy.internal");
    const auto forget = process.install_function("__alchemy_iops_release", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);   // the source's release(info): it is gone
        power_source_clients.erase(s.x[0]);
    }, "alchemy.internal");
    // Test hook: a host power-source change.
    static_cast<void>(process.install_function("__alchemy_iops_inject", [](CpuState&, GuestMemory&) { ++host_power_source_generation(); },
                                               "alchemy.internal"));
    raw(iokit, "_IOPSNotificationCreateRunLoopSource", [this, schedule, cancel, perform, forget](CpuState& s, GuestMemory& m) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        Address id{};
        {
            std::lock_guard lock(mutex);
            id = next_power_source++;
            power_source_clients[id] = {s.x[0], s.x[1], 0, {}};
        }
        // CFRunLoopSourceContext: version, info, retain, release, copyDescription, equal, hash, schedule, cancel, perform.
        const auto context = process.allocate_guest(80, 16);
        m.fill_bytes(context, 0, 80);
        m.write64(context + 8, id);
        m.write64(context + 24, forget);
        m.write64(context + 56, schedule);
        m.write64(context + 64, cancel);
        m.write64(context + 72, perform);
        const auto source = call(core_foundation, "_CFRunLoopSourceCreate", {0, 0, context});
        process.release_guest(context);
        if (!source) {
            std::lock_guard lock(mutex);
            power_source_clients.erase(id);
            s.x[0] = 0;
            return;
        }
        bool start{};
        {
            std::lock_guard lock(mutex);
            if (const auto found = power_source_clients.find(id); found != power_source_clients.end()) found->second.source = source;
            start = !std::exchange(power_source_watcher, true);
        }
        static_cast<void>(register_host_power_sources());   // without it, only the test hook changes anything
        if (start) {
            const auto worker = call(libsystem, "_dispatch_get_global_queue", {0, 0});
            bridge->dispatch_async(worker, [this] { watch_power_sources(); });
        }
        s.x[0] = source;
    });
    // IOReturn IOPMAssertionCreateWithProperties(CFDictionaryRef, IOPMAssertionID *): AssertType,
    // AssertLevel (default on) and AssertName; a timeout fails explicitly, as for the Description form.
    raw(iokit, "_IOPMAssertionCreateWithProperties", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[1]) { s.x[0] = status(io_return_bad_argument); return; }
        const auto field = [&](const char* key) {
            const auto name = cf.string(key);
            const auto found = bridge->lookup(s.x[0], name);
            release(name);
            return found;
        };
        const auto type = field("AssertType");
        if (!type) { s.x[0] = status(io_return_bad_argument); return; }
        if (const auto timeout = field("TimeoutSeconds"); timeout && bridge->real(timeout).value_or(0) > 0)
            throw std::runtime_error("unsupported: IOPMAssertionCreateWithProperties with a timeout");
        const auto level = field("AssertLevel");
        const auto name = field("AssertName");
        s.x[0] = create_assertion(cf.utf8(type), level ? static_cast<std::uint32_t>(bridge->integer(level).value_or(255)) : 255,
                                  name ? cf.utf8(name) : std::string("Alchemy"), s.x[1], m);
    });
    // IOReturn IOPMAssertionRetain / IOPMAssertionRelease (above): a count per assertion.
    raw(iokit, "_IOPMAssertionRetain", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);
        const auto found = assertion_info.find(static_cast<std::uint32_t>(s.x[0]));
        if (found == assertion_info.end()) { s.x[0] = status(io_return_bad_argument); return; }
        ++found->second.references;
        s.x[0] = io_return_success;
    });
    // IOReturn IOPMAssertionSetProperty(id, CFStringRef key, CFTypeRef value): AssertLevel takes or
    // drops the host request, AssertName renames; other keys are not supported.
    raw(iokit, "_IOPMAssertionSetProperty", [this](CpuState& s, GuestMemory&) {
        const auto id = static_cast<std::uint32_t>(s.x[0]);
        if (!s.x[1] || !s.x[2]) { s.x[0] = status(io_return_bad_argument); return; }
        const auto key = cf.utf8(s.x[1]);
        AssertionInfo info;
        {
            std::lock_guard lock(mutex);
            const auto found = assertion_info.find(id);
            if (found == assertion_info.end()) { s.x[0] = status(io_return_bad_argument); return; }
            info = found->second;
        }
        if (key == "AssertName") info.name = cf.utf8(s.x[2]);
        else if (key == "AssertLevel") info.level = static_cast<std::uint32_t>(bridge->integer(s.x[2]).value_or(0));
        else { s.x[0] = status(io_return_unsupported); return; }
        auto request = power_request(info.type, info.level, info.name);
        if (!request) { s.x[0] = status(io_return_unsupported); return; }
        alchemy::host::system::PowerRequest previous;
        {
            std::lock_guard lock(mutex);
            if (!assertion_info.contains(id)) { s.x[0] = status(io_return_bad_argument); return; }
            previous = std::exchange(assertions[id], std::move(*request));
            assertion_info[id] = info;
        }
        previous.release();
        s.x[0] = io_return_success;
    });
    // CFDictionaryRef IOPMAssertionCopyProperties(id): AssertType, AssertName, AssertLevel, AssertPID.
    raw(iokit, "_IOPMAssertionCopyProperties", [this](CpuState& s, GuestMemory&) {
        AssertionInfo info;
        {
            std::lock_guard lock(mutex);
            const auto found = assertion_info.find(static_cast<std::uint32_t>(s.x[0]));
            if (found == assertion_info.end()) { s.x[0] = 0; return; }
            info = found->second;
        }
        const std::array<std::pair<const char*, Address>, 4> fields{{
            {"AssertType", cf.string(info.type)}, {"AssertName", cf.string(info.name)}, {"AssertLevel", cf.integer(info.level, 4)},
            {"AssertPID", cf.integer(static_cast<std::int64_t>(call(libsystem, "_getpid", {})), 4)}}};
        std::vector<std::pair<Address, Address>> pairs;
        std::vector<Address> owned;
        for (const auto& [key, value] : fields) {
            owned.push_back(cf.string(key));
            owned.push_back(value);
            pairs.emplace_back(owned[owned.size() - 2], value);
        }
        s.x[0] = cf.dictionary(pairs);
        for (const auto object : owned) release(object);
    });
    // IOReturn IOPMCopyAssertionsStatus(CFDictionaryRef *): each assertion type -> 1 when one of this
    // process's assertions of that type is on (other processes' are not visible), else 0.
    raw(iokit, "_IOPMCopyAssertionsStatus", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0]) { s.x[0] = status(io_return_bad_argument); return; }
        std::map<std::string, std::int64_t> levels{{"PreventUserIdleSystemSleep", 0}, {"PreventUserIdleDisplaySleep", 0},
                                                   {"PreventSystemSleep", 0}, {"NoIdleSleepAssertion", 0}, {"NoDisplaySleepAssertion", 0}};
        {
            std::lock_guard lock(mutex);
            for (const auto& [id, info] : assertion_info) { static_cast<void>(id); if (info.level) levels[info.type] = 1; }
        }
        std::vector<std::pair<Address, Address>> pairs;
        std::vector<Address> owned;
        for (const auto& [type, level] : levels) {
            owned.push_back(cf.string(type));
            owned.push_back(cf.integer(level, 4));
            pairs.emplace_back(owned[owned.size() - 2], owned.back());
        }
        m.write64(s.x[0], cf.dictionary(pairs));
        for (const auto object : owned) release(object);
        s.x[0] = io_return_success;
    });
    // CFTimeInterval IOPSGetTimeRemainingEstimate(void): kIOPSTimeRemainingUnlimited (-2) on external
    // power or without a battery, the host's estimate on battery, else kIOPSTimeRemainingUnknown (-1).
    raw(iokit, "_IOPSGetTimeRemainingEstimate", [](CpuState& s, GuestMemory&) {
        double remaining = -2.0;
        if (const auto power = alchemy::host::system::power_status(); power && power->battery && !power->external_power)
            remaining = power->seconds_to_empty ? static_cast<double>(*power->seconds_to_empty) : -1.0;
        return_real(s, remaining);
    });
    // CFStringRef IOPSGetProvidingPowerSourceType(snapshot): "AC Power" or "Battery Power" (not retained).
    raw(iokit, "_IOPSGetProvidingPowerSourceType", [this](CpuState& s, GuestMemory&) {
        const auto power = alchemy::host::system::power_status();
        const bool battery = power && power->battery && !power->external_power;
        s.x[0] = cf.constant_string(battery ? "Battery Power" : "AC Power");
    });
}

void IoKit::install_force_feedback() {
    failure(force_feedback, "_FFIsForceFeedback", fferr_no_interface);
    failure(force_feedback, "_FFCreateDevice", fferr_no_interface, {1});
    failure(force_feedback, "_FFDeviceCreateEffect", fferr_invalid_param, {3});
    // No device or effect reference can exist (FFCreateDevice fails), so every call taking one has an invalid parameter.
    for (const auto* name : {"_FFDeviceGetForceFeedbackCapabilities", "_FFDeviceReleaseEffect", "_FFEffectSetParameters", "_FFEffectStart",
                             "_FFEffectStop", "_FFReleaseDevice", "_FFDeviceGetForceFeedbackProperty", "_FFDeviceSetForceFeedbackProperty",
                             "_FFDeviceSendForceFeedbackCommand"})
        failure(force_feedback, name, fferr_invalid_param);
    failure(force_feedback, "_FFEffectGetEffectStatus", fferr_invalid_param, {1});   // FFEffectGetEffectStatus(effect, FFEffectStatusFlag *)
}

void IoKit::install_disk_arbitration() {
    // The sessions, callbacks and disk copies are the
    // DiskArbitration provider's (darwin/diskarbitration/sessions.cpp,
    // installed before this fill-only set); these are the names it leaves.
    // kDADiskDescriptionMatchVolumeMountable = {DAVolumeMountable: true}; kDADiskDescriptionWatchVolumePath = [DAVolumePath].
    if (!has(disk_arbitration, "_kDADiskDescriptionMatchVolumeMountable")) {
        const auto key = cf.constant_string("DAVolumeMountable");
        const auto dictionary = cf.dictionary(std::vector<std::pair<Address, Address>>{{key, cf.boolean(true)}});
        if (const auto record = process.objects().find(dictionary)) record->immortal = true;
        value(disk_arbitration, "_kDADiskDescriptionMatchVolumeMountable", dictionary);
    }
    if (!has(disk_arbitration, "_kDADiskDescriptionWatchVolumePath")) {
        const auto array = cf.array(std::vector<Address>{cf.constant_string("DAVolumePath")});
        if (const auto record = process.objects().find(array)) record->immortal = true;
        value(disk_arbitration, "_kDADiskDescriptionWatchVolumePath", array);
    }
}

} // namespace

void install_iokit_devices(InstallContext& context, const std::shared_ptr<GamepadHub>& hub) {
    const auto provider = std::make_shared<IoKit>(context, hub);
    provider->install_hid();
    provider->install_notifications();
    provider->install_power();
    provider->install_force_feedback();
    provider->install_disk_arbitration();
}

} // namespace alchemy::gui::fill
