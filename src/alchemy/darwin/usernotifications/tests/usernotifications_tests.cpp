// UserNotifications (src/alchemy/darwin/usernotifications/): real authorization,
// settings, immediate and timer-scheduled delivery through host::ui, delegate
// willPresentNotification:withCompletionHandler:, pending/delivered removal,
// badge count, content copy isolation, and legacy NSUserNotificationCenter.
#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/gui/tests/framework_case.hpp"
#include "alchemy/host/ui.hpp"

#include <atomic>
#include <string>

namespace {
using namespace fill_test;
using transmute::CpuState;
using transmute::GuestMemory;

#define LIBRARY "/System/Library/Frameworks/UserNotifications.framework/Versions/A/UserNotifications"
constexpr std::string_view cf_lib = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";

const Case usernotifications_case("usernotifications", [](Fixture& f) {
    require(alchemy::ProcessContext::is_provider_library(LIBRARY), "UserNotifications identity");
    const auto bridge = alchemy::gui::security::bridge();
    const auto center = f.send(f.cls("UNUserNotificationCenter"), "currentNotificationCenter");
    require(center && center == f.send(f.cls("UNUserNotificationCenter"), "currentNotificationCenter"), "notification center singleton");

    // Value objects & content copy isolation.
    const auto content = f.send(f.send(f.cls("UNMutableNotificationContent"), "alloc"), "init");
    static_cast<void>(f.send(content, "setTitle:", {f.cf.string("Hello")}));
    static_cast<void>(f.send(content, "setSubtitle:", {f.cf.string("Sub")}));
    static_cast<void>(f.send(content, "setBody:", {f.cf.string("World")}));
    require(f.cf.utf8(f.send(content, "title")) == "Hello", "content title");

    const auto action = f.send(f.cls("UNNotificationAction"), "actionWithIdentifier:title:options:", {f.cf.string("id"), f.cf.string("T"), 4});
    require(f.cf.utf8(f.send(action, "identifier")) == "id" && f.send(action, "options") == 4, "action");
    require(f.string_constant(LIBRARY, "_UNNotificationDefaultActionIdentifier") == "com.apple.UNNotificationDefaultActionIdentifier", "default action");

    // Triggers.
    alchemy::CallRegs interval{};
    interval.set_d(0, 120.0);
    interval.x[2] = 1;
    const auto trigger = f.objc.send(f.cls("UNTimeIntervalNotificationTrigger"), "triggerWithTimeInterval:repeats:", interval).x0;
    require(trigger && f.send(trigger, "repeats") == 1 && f.send(trigger, "nextTriggerDate") != 0, "UNTimeIntervalNotificationTrigger");
    bool refused{};
    alchemy::CallRegs short_repeat{};
    short_repeat.set_d(0, 5.0);
    short_repeat.x[2] = 1;
    try { static_cast<void>(f.objc.send(f.cls("UNTimeIntervalNotificationTrigger"), "triggerWithTimeInterval:repeats:", short_repeat)); }
    catch (const std::exception&) { refused = true; }
    require(refused, "a repeating trigger needs at least 60 seconds");

    const auto calendar = f.send(f.cls("UNCalendarNotificationTrigger"), "triggerWithDateMatchingComponents:repeats:", {f.cf.string("components"), 0});
    require(calendar && f.send(calendar, "repeats") == 0 && f.send(calendar, "dateComponents") != 0, "UNCalendarNotificationTrigger");
    const auto components = f.send(f.send(f.cls("NSDateComponents"), "alloc"), "init");
    static_cast<void>(f.send(components, "setHour:", {9}));
    const auto daily = f.send(f.cls("UNCalendarNotificationTrigger"), "triggerWithDateMatchingComponents:repeats:", {components, 1});
    require(f.send(daily, "nextTriggerDate") != 0, "a calendar trigger's next date");
    const auto icon = f.send(f.cls("UNNotificationActionIcon"), "iconWithSystemImageName:", {f.cf.string("bell")});
    require(f.cf.utf8(f.send(icon, "systemImageName")) == "bell", "UNNotificationActionIcon");
    require(f.send(center, "supportsContentExtensions") == 0, "no content extensions");

    // Helper to spin the run loop until an async completion fires.
    const auto mode = f.engine.read64(f.symbol(cf_lib, "_kCFRunLoopDefaultMode"));
    const auto spin = [&](const std::atomic<bool>& done, int max_rounds = 60) {
        for (int round = 0; round < max_rounds && !done.load(); ++round) {
            alchemy::CallRegs run{};
            run.x[0] = mode;
            run.set_d(0, 0.015);
            run.x[1] = 1;
            static_cast<void>(f.regs(cf_lib, "_CFRunLoopRunInMode", run));
        }
        return done.load();
    };

    if (!alchemy::host::ui::notifications_supported().value_or(false)) return;

    // 1. Authorization & settings.
    std::atomic<bool> auth_done{false};
    bool granted{};
    Address auth_error{};
    const auto auth_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        granted = (s.x[1] & 0xff) != 0;
        auth_error = s.x[2];
        auth_done = true;
    });
    static_cast<void>(f.send(center, "requestAuthorizationWithOptions:completionHandler:", {7, auth_block}));
    require(spin(auth_done) && granted && auth_error == 0, "requestAuthorizationWithOptions grants authorization");
    bridge->forget_block(auth_block);

    std::atomic<bool> settings_done{false};
    std::int64_t auth_status{}, alert_setting{}, sound_setting{}, badge_setting{};
    const auto settings_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        const auto st = s.x[1];
        auth_status = static_cast<std::int64_t>(f.send(st, "authorizationStatus"));
        alert_setting = static_cast<std::int64_t>(f.send(st, "alertSetting"));
        sound_setting = static_cast<std::int64_t>(f.send(st, "soundSetting"));
        badge_setting = static_cast<std::int64_t>(f.send(st, "badgeSetting"));
        settings_done = true;
    });
    static_cast<void>(f.send(center, "getNotificationSettingsWithCompletionHandler:", {settings_block}));
    require(spin(settings_done) && auth_status == 2 && alert_setting == 2 && sound_setting == 2 && badge_setting == 2,
            "getNotificationSettings reflects authorized state");
    bridge->forget_block(settings_block);

    // 2. Immediate delivery + content copy snapshot + delegate willPresentNotification:withCompletionHandler:.
    std::atomic<bool> delegate_called{false};
    std::string delegate_title;
    const auto delegate_cls = bridge->define_class("AlchemyTestUNDelegate", bridge->object_class, LIBRARY);
    bridge->method(delegate_cls, "userNotificationCenter:willPresentNotification:withCompletionHandler:",
                   [&](CpuState& s, GuestMemory&) {
                       const auto notif = s.x[3];
                       const auto req = f.send(notif, "request");
                       const auto c = f.send(req, "content");
                       delegate_title = f.cf.utf8(f.send(c, "title"));
                       delegate_called = true;
                       static_cast<void>(bridge->invoke_block(s.x[4], {0x1c}));   // banner | list | alert
                   },
                   false, "v@:@@@?");
    const auto delegate = f.send(f.send(delegate_cls, "alloc"), "init");
    static_cast<void>(f.send(center, "setDelegate:", {delegate}));

    const auto req1 = f.send(f.cls("UNNotificationRequest"), "requestWithIdentifier:content:trigger:",
                             {f.cf.string("note-1"), content, 0});
    // Mutating the mutable content after creating the request must not alter the request's snapshot.
    static_cast<void>(f.send(content, "setTitle:", {f.cf.string("Mutated")}));

    std::atomic<bool> add_done{false};
    Address add_err{1};
    const auto add_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        add_err = s.x[1];
        add_done = true;
    });
    static_cast<void>(f.send(center, "addNotificationRequest:withCompletionHandler:", {req1, add_block}));
    require(spin(add_done) && add_err == 0 && delegate_called.load() && delegate_title == "Hello",
            "immediate notification delivered through delegate with copied content");
    bridge->forget_block(add_block);
    static_cast<void>(f.send(center, "setDelegate:", {0}));

    // Verify delivered notification is queryable and removable.
    std::atomic<bool> deliv_done{false};
    std::uint64_t deliv_count{};
    const auto deliv_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        deliv_count = f.call(cf_lib, "_CFArrayGetCount", {s.x[1]});
        deliv_done = true;
    });
    static_cast<void>(f.send(center, "getDeliveredNotificationsWithCompletionHandler:", {deliv_block}));
    require(spin(deliv_done) && deliv_count == 1, "delivered notification listed");
    bridge->forget_block(deliv_block);

    // 3. Timed trigger: sits in pending, then fires into delivered.
    alchemy::CallRegs short_once{};
    short_once.set_d(0, 0.03);
    short_once.x[2] = 0;
    const auto fire_trigger = f.objc.send(f.cls("UNTimeIntervalNotificationTrigger"), "triggerWithTimeInterval:repeats:", short_once).x0;
    const auto req2 = f.send(f.cls("UNNotificationRequest"), "requestWithIdentifier:content:trigger:",
                             {f.cf.string("note-timed"), content, fire_trigger});
    std::atomic<bool> add2_done{false};
    const auto add2_block = bridge->make_block([&](CpuState&, GuestMemory&) { add2_done = true; });
    static_cast<void>(f.send(center, "addNotificationRequest:withCompletionHandler:", {req2, add2_block}));
    require(spin(add2_done), "timed notification scheduled");
    bridge->forget_block(add2_block);

    // Wait for the 30 ms timer to fire and check delivered count reaches 2.
    bool timed_delivered{};
    for (int attempt = 0; attempt < 25 && !timed_delivered; ++attempt) {
        alchemy::CallRegs run{};
        run.x[0] = mode;
        run.set_d(0, 0.02);
        run.x[1] = 1;
        static_cast<void>(f.regs(cf_lib, "_CFRunLoopRunInMode", run));
        std::atomic<bool> poll_done{false};
        std::uint64_t count{};
        const auto poll_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
            count = f.call(cf_lib, "_CFArrayGetCount", {s.x[1]});
            poll_done = true;
        });
        static_cast<void>(f.send(center, "getDeliveredNotificationsWithCompletionHandler:", {poll_block}));
        if (spin(poll_done, 10) && count == 2) timed_delivered = true;
        bridge->forget_block(poll_block);
    }
    require(timed_delivered, "timed trigger fired into delivered notifications");

    // 4. Selective & full removal + badge count.
    const auto remove_ids = f.cf.array(std::vector<Address>{f.cf.string("note-1")});
    static_cast<void>(f.send(center, "removeDeliveredNotificationsWithIdentifiers:", {remove_ids}));
    std::atomic<bool> after_rm_done{false};
    std::uint64_t after_rm_count{};
    const auto after_rm_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        after_rm_count = f.call(cf_lib, "_CFArrayGetCount", {s.x[1]});
        after_rm_done = true;
    });
    static_cast<void>(f.send(center, "getDeliveredNotificationsWithCompletionHandler:", {after_rm_block}));
    require(spin(after_rm_done) && after_rm_count == 1, "removeDeliveredNotificationsWithIdentifiers removed one");
    bridge->forget_block(after_rm_block);

    static_cast<void>(f.send(center, "removeAllDeliveredNotifications"));
    std::atomic<bool> badge_done{false};
    Address badge_err{1};
    const auto badge_block = bridge->make_block([&](CpuState& s, GuestMemory&) {
        badge_err = s.x[1];
        badge_done = true;
    });
    static_cast<void>(f.send(center, "setBadgeCount:withCompletionHandler:", {5, badge_block}));
    require(spin(badge_done) && badge_err == 0, "setBadgeCount succeeds");
    bridge->forget_block(badge_block);

    // 5. Legacy NSUserNotificationCenter delivery & removal.
    const auto legacy_center = f.send(f.cls("NSUserNotificationCenter"), "defaultUserNotificationCenter");
    const auto legacy_note = f.send(f.send(f.cls("NSUserNotification"), "alloc"), "init");
    static_cast<void>(f.send(legacy_note, "setIdentifier:", {f.cf.string("legacy-1")}));
    static_cast<void>(f.send(legacy_note, "setTitle:", {f.cf.string("Legacy")}));
    static_cast<void>(f.send(legacy_note, "setInformativeText:", {f.cf.string("Delivered")}));
    static_cast<void>(f.send(legacy_center, "deliverNotification:", {legacy_note}));
    require(f.send(legacy_note, "isPresented") == 1, "NSUserNotification isPresented after delivery");
    require(f.call(cf_lib, "_CFArrayGetCount", {f.send(legacy_center, "deliveredNotifications")}) == 1,
            "NSUserNotificationCenter deliveredNotifications has 1 item");
    static_cast<void>(f.send(legacy_center, "removeAllDeliveredNotifications"));
    require(f.call(cf_lib, "_CFArrayGetCount", {f.send(legacy_center, "deliveredNotifications")}) == 0,
            "NSUserNotificationCenter removeAllDeliveredNotifications clears list");
});

#undef LIBRARY
} // namespace
