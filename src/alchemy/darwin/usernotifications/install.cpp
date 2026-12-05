#include "alchemy/darwin/usernotifications/install.hpp"
#include "alchemy/gui/runloop.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/host/ui.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// UserNotifications: real local notification center bridged to host::ui
// desktop notifications (Win32 Shell_NotifyIconW toast/balloon, Linux
// org.freedesktop.Notifications via sd-bus / notify-send). On backends where
// host::ui::notifications_supported() is unavailable (null backend), falls
// back cleanly to UNAuthorizationStatusDenied / UNErrorCodeNotificationsNotAllowed.
// String constants carry the values of Apple's public headers; values marked
// "(unverified)" follow the framework's naming convention.
namespace alchemy::usernotifications {
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view user_notifications =
    "/System/Library/Frameworks/UserNotifications.framework/Versions/A/UserNotifications";
constexpr std::int64_t un_error_notifications_not_allowed = 1;
constexpr std::int64_t un_authorization_status_not_determined = 0;
constexpr std::int64_t un_authorization_status_denied = 1;
constexpr std::int64_t un_authorization_status_authorized = 2;
constexpr std::int64_t un_authorization_status_provisional = 3;

constexpr std::uint64_t un_auth_badge = 1ULL << 0;
constexpr std::uint64_t un_auth_sound = 1ULL << 1;
constexpr std::uint64_t un_auth_alert = 1ULL << 2;
constexpr std::uint64_t un_auth_provisional = 1ULL << 6;

constexpr std::uint64_t un_present_badge = 1ULL << 0;
constexpr std::uint64_t un_present_sound = 1ULL << 1;
constexpr std::uint64_t un_present_alert = 1ULL << 2;
constexpr std::uint64_t un_present_list = 1ULL << 3;
constexpr std::uint64_t un_present_banner = 1ULL << 4;

struct PendingEntry {
    std::string identifier;
    Address request{};            // +1
    gui::TimerId timer{};
    bool repeats{};
    double interval{};
};

struct DeliveredEntry {
    std::string identifier;
    Address notification{};       // +1
};

class Provider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    ~Provider() {
        std::vector<gui::TimerId> timers;
        {
            std::lock_guard lock(center_mutex_);
            for (auto& entry : pending_) {
                if (entry.timer) timers.push_back(std::exchange(entry.timer, 0));
            }
            pending_.clear();
            delivered_.clear();
        }
        if (gui::main_run_loop_available()) {
            for (const auto timer : timers) gui::main_run_loop().cancel_timer(timer);
        }
    }

    void install();

private:
    std::string guest_string(Address obj) { return obj ? cf.utf8(obj) : std::string(); }

    std::string app_display_name() {
        const auto bundle_cls = objc.find_class("NSBundle");
        if (!bundle_cls) return "Alchemy";
        const auto main_bundle = objc.send(bundle_cls, objc.selector("mainBundle"), CallRegs{}).x0;
        if (!main_bundle) return "Alchemy";
        const auto info = objc.send(main_bundle, objc.selector("infoDictionary"), CallRegs{}).x0;
        if (!info) return "Alchemy";
        for (const auto* key : {"CFBundleDisplayName", "CFBundleName"}) {
            const auto k = cf.string(key);
            const auto v = cf.dictionary_value(info, k);
            release(k);
            if (v) {
                const auto name = cf.utf8(v);
                if (!name.empty()) return name;
            }
        }
        return "Alchemy";
    }

    Address copy_content(Address source, Address target_cls) {
        const auto copy = create(target_cls);
        for (const auto* prop : {"title", "subtitle", "body", "userInfo", "attachments", "categoryIdentifier",
                                 "threadIdentifier", "sound", "badge", "targetContentIdentifier", "launchImageName",
                                 "summaryArgument", "filterCriteria"}) {
            store(copy, prop, stored(source, prop));
        }
        store_integer(copy, "summaryArgumentCount", stored_integer(source, "summaryArgumentCount"));
        store_integer(copy, "interruptionLevel", stored_integer(source, "interruptionLevel"));
        store_integer(copy, "relevanceScore", stored_integer(source, "relevanceScore"));
        return copy;
    }

    void post_to_host(const std::string& identifier, Address request_obj, bool force_silent) {
        const auto content_obj = stored(request_obj, "content");
        host::ui::UserNotification payload;
        payload.id = identifier;
        payload.app_name = app_display_name();
        if (content_obj) {
            payload.title = guest_string(stored(content_obj, "title"));
            payload.subtitle = guest_string(stored(content_obj, "subtitle"));
            payload.body = guest_string(stored(content_obj, "body"));
            payload.silent = force_silent || stored(content_obj, "sound") == 0;
        } else {
            payload.silent = force_silent;
        }
        static_cast<void>(host::ui::post_notification(payload));
    }

    void record_delivered(const std::string& identifier, Address notif) {
        Address replaced{};
        {
            std::lock_guard lock(center_mutex_);
            auto it = std::find_if(delivered_.begin(), delivered_.end(),
                                   [&](const DeliveredEntry& e) { return e.identifier == identifier; });
            if (it != delivered_.end()) {
                replaced = std::exchange(it->notification, retain(notif));
            } else {
                delivered_.push_back({identifier, retain(notif)});
            }
        }
        release(replaced);
    }

    void deliver_request(Address center_obj, Address request_obj) {
        const auto identifier = guest_string(stored(request_obj, "identifier"));
        const auto notif = create(notification_cls_);
        const auto now = bridge->cf.date(CoreFoundation::absolute_time_now());
        store(notif, "date", now);
        release(now);
        store(notif, "request", request_obj);

        const auto delegate = static_cast<Address>(stored_integer(center_obj, "delegate"));
        const auto will_present = objc.selector("userNotificationCenter:willPresentNotification:withCompletionHandler:");
        if (delegate && objc.responds(delegate, will_present)) {
            const auto held_req = retain(request_obj);
            const auto held_notif = retain(notif);
            auto delivered_once = std::make_shared<bool>(false);
            auto block_slot = std::make_shared<Address>(0);
            *block_slot = bridge->make_block([this, identifier, held_req, held_notif, delivered_once, block_slot](CpuState& s, GuestMemory&) {
                if (*delivered_once) return;
                *delivered_once = true;
                const auto options = s.x[1];
                const bool show_ui = (options & (un_present_alert | un_present_banner | un_present_list)) != 0;
                const bool with_sound = (options & un_present_sound) != 0;
                if (show_ui || with_sound) post_to_host(identifier, held_req, !with_sound);
                if ((options & (un_present_alert | un_present_banner | un_present_list | un_present_badge)) != 0)
                    record_delivered(identifier, held_notif);
                release(held_req);
                release(held_notif);
                if (const auto b = std::exchange(*block_slot, 0)) bridge->forget_block(b);
            });
            CallRegs args{};
            args.x[2] = center_obj;
            args.x[3] = notif;
            args.x[4] = *block_slot;
            static_cast<void>(objc.send(delegate, will_present, args));
            release(notif);
            return;
        }

        post_to_host(identifier, request_obj, false);
        record_delivered(identifier, notif);
        release(notif);
    }

    std::mutex center_mutex_;
    bool notifications_supported_{false};
    std::int64_t authorization_status_{un_authorization_status_denied};
    std::uint64_t granted_options_{0};
    std::int64_t badge_count_{0};
    Address notification_cls_{};
    std::vector<PendingEntry> pending_;
    std::vector<DeliveredEntry> delivered_;
};

void Provider::install() {
    ProcessContext::add_provider_library(std::string(user_notifications));
    notifications_supported_ = host::ui::notifications_supported().value_or(false);
    authorization_status_ = notifications_supported_ ? un_authorization_status_not_determined : un_authorization_status_denied;

    string(user_notifications, "_UNNotificationDefaultActionIdentifier", "com.apple.UNNotificationDefaultActionIdentifier");
    string(user_notifications, "_UNNotificationDismissActionIdentifier", "com.apple.UNNotificationDismissActionIdentifier");
    string(user_notifications, "_UNNotificationAttachmentOptionsTypeHintKey", "UNNotificationAttachmentOptionsTypeHintKey");   // (unverified)
    string(user_notifications, "_UNErrorDomain", "UNErrorDomain");

    const auto content = cls(user_notifications, "UNNotificationContent", "NSObject");
    const auto mutable_content = cls(user_notifications, "UNMutableNotificationContent", "UNNotificationContent");
    for (const auto target : {content, mutable_content}) {
        object_properties(target, {"title", "subtitle", "body", "userInfo", "attachments", "categoryIdentifier",
                                   "threadIdentifier", "sound", "badge", "targetContentIdentifier", "launchImageName",
                                   "summaryArgument", "filterCriteria"});
        integer_properties(target, {"summaryArgumentCount", "interruptionLevel"});
        real_properties(target, {"relevanceScore"});
        method(target, "copyWithZone:", [this, content](CpuState& s, GuestMemory&) {
            s.x[0] = copy_content(s.x[0], content);
        }, false, "@@:^{_NSZone=}");
        method(target, "mutableCopyWithZone:", [this, mutable_content](CpuState& s, GuestMemory&) {
            s.x[0] = copy_content(s.x[0], mutable_content);
        }, false, "@@:^{_NSZone=}");
    }

    const auto action = cls(user_notifications, "UNNotificationAction", "NSObject");
    object_properties(action, {"identifier", "title"});
    integer_properties(action, {"options"});
    const auto text_action = cls(user_notifications, "UNTextInputNotificationAction", "UNNotificationAction");
    object_properties(text_action, {"identifier", "title", "textInputButtonTitle", "textInputPlaceholder"});
    integer_properties(text_action, {"options"});
    method(action, "actionWithIdentifier:title:options:", [this](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "identifier", s.x[2]);
        store(object, "title", s.x[3]);
        store_integer(object, "options", static_cast<std::int64_t>(s.x[4]));
        s.x[0] = bridge->autorelease(object);
    }, true);
    method(text_action, "actionWithIdentifier:title:options:textInputButtonTitle:textInputPlaceholder:", [this](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "identifier", s.x[2]);
        store(object, "title", s.x[3]);
        store_integer(object, "options", static_cast<std::int64_t>(s.x[4]));
        store(object, "textInputButtonTitle", s.x[5]);
        store(object, "textInputPlaceholder", s.x[6]);
        s.x[0] = bridge->autorelease(object);
    }, true);

    const auto category = cls(user_notifications, "UNNotificationCategory", "NSObject");
    object_properties(category, {"identifier", "actions", "intentIdentifiers"});
    integer_properties(category, {"options"});
    method(category, "categoryWithIdentifier:actions:intentIdentifiers:options:", [this](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "identifier", s.x[2]);
        store(object, "actions", s.x[3]);
        store(object, "intentIdentifiers", s.x[4]);
        store_integer(object, "options", static_cast<std::int64_t>(s.x[5]));
        s.x[0] = bridge->autorelease(object);
    }, true);

    // Triggers.
    const auto trigger = cls(user_notifications, "UNNotificationTrigger", "NSObject");
    integer_properties(trigger, {"repeats"});
    const auto interval_trigger = cls(user_notifications, "UNTimeIntervalNotificationTrigger", "UNNotificationTrigger");
    method(interval_trigger, "timeInterval", [this](CpuState& s, GuestMemory&) {
        s.v[0][0] = static_cast<std::uint64_t>(stored_integer(s.x[0], "interval"));   // the double's bits
    }, false, "d@:");
    method(interval_trigger, "triggerWithTimeInterval:repeats:", [this, interval_trigger](CpuState& s, GuestMemory&) {
        const auto interval = std::bit_cast<double>(s.v[0][0]);
        if (!(interval > 0) || ((s.x[2] & 0xff) && interval < 60)) {   // the documented minimum for repeating triggers
            throw std::invalid_argument("Alchemy: UNTimeIntervalNotificationTrigger: the time interval must be greater than 0 (60 when repeating)");
        }
        const auto object = create(interval_trigger);
        store_integer(object, "interval", static_cast<std::int64_t>(s.v[0][0]));
        store_integer(object, "repeats", (s.x[2] & 0xff) ? 1 : 0);
        const auto created = bridge->cf.date(CoreFoundation::absolute_time_now());
        store(object, "created", created);
        release(created);
        s.x[0] = bridge->autorelease(object);
    }, true, "@@:dB");
    method(interval_trigger, "nextTriggerDate", [this](CpuState& s, GuestMemory&) {
        const auto created = stored(s.x[0], "created");
        const auto interval = std::bit_cast<double>(static_cast<std::uint64_t>(stored_integer(s.x[0], "interval")));
        s.x[0] = created ? bridge->autorelease(bridge->cf.date(bridge->cf.date_time(created) + interval)) : 0;
    });

    const auto calendar_trigger = cls(user_notifications, "UNCalendarNotificationTrigger", "UNNotificationTrigger");
    object_properties(calendar_trigger, {"dateComponents"});
    method(calendar_trigger, "triggerWithDateMatchingComponents:repeats:", [this, calendar_trigger](CpuState& s, GuestMemory&) {
        const auto object = create(calendar_trigger);
        store(object, "dateComponents", s.x[2]);
        store_integer(object, "repeats", (s.x[3] & 0xff) ? 1 : 0);
        s.x[0] = bridge->autorelease(object);
    }, true, "@@:@B");
    method(calendar_trigger, "nextTriggerDate", [this](CpuState& s, GuestMemory&) {
        const auto components = stored(s.x[0], "dateComponents");
        const auto calendar_class = objc.find_class("NSCalendar");
        if (!components || !calendar_class) { s.x[0] = 0; return; }
        const auto calendar = objc.send(calendar_class, objc.selector("currentCalendar"), CallRegs{}).x0;
        const auto now = bridge->cf.date(CoreFoundation::absolute_time_now());
        CallRegs registers{};
        registers.x[2] = now;
        registers.x[3] = components;
        registers.x[4] = 1 << 10;   // NSCalendarMatchNextTime
        const auto next = objc.send_if_responds(calendar, objc.selector("nextDateAfterDate:matchingComponents:options:"), registers);
        s.x[0] = next ? next->x0 : 0;
        release(now);
    });

    static_cast<void>(cls(user_notifications, "UNPushNotificationTrigger", "UNNotificationTrigger"));

    notification_cls_ = cls(user_notifications, "UNNotification", "NSObject");
    object_properties(notification_cls_, {"date", "request"});

    const auto icon = cls(user_notifications, "UNNotificationActionIcon", "NSObject");
    object_properties(icon, {"systemImageName", "templateImageName"});
    for (const auto& [selector, key] : std::initializer_list<std::pair<const char*, const char*>>{
             {"iconWithSystemImageName:", "systemImageName"}, {"iconWithTemplateImageName:", "templateImageName"}})
        method(icon, selector, [this, icon, name = key](CpuState& s, GuestMemory&) {
            const auto object = create(icon);
            store(object, name, s.x[2]);
            s.x[0] = bridge->autorelease(object);
        }, true);

    const auto request = cls(user_notifications, "UNNotificationRequest", "NSObject");
    object_properties(request, {"identifier", "content", "trigger"});
    method(request, "requestWithIdentifier:content:trigger:", [this, content](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "identifier", s.x[2]);
        if (s.x[3]) {
            const auto snapshot = copy_content(s.x[3], content);
            store(object, "content", snapshot);
            release(snapshot);
        }
        store(object, "trigger", s.x[4]);
        s.x[0] = bridge->autorelease(object);
    }, true);

    const auto attachment = cls(user_notifications, "UNNotificationAttachment", "NSObject");
    object_properties(attachment, {"identifier", "URL", "type"});
    method(attachment, "attachmentWithIdentifier:URL:options:error:", [this](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "identifier", s.x[2]);
        store(object, "URL", s.x[3]);
        if (const auto hint = s.x[4] ? cf.dictionary_value(s.x[4], cf.string("UNNotificationAttachmentOptionsTypeHintKey")) : 0)
            store(object, "type", hint);
        s.x[0] = bridge->autorelease(object);
    }, true);

    const auto response = cls(user_notifications, "UNNotificationResponse", "NSObject");
    object_properties(response, {"notification", "actionIdentifier"});
    const auto text_response = cls(user_notifications, "UNTextInputNotificationResponse", "UNNotificationResponse");
    object_properties(text_response, {"notification", "actionIdentifier", "userText"});

    const auto settings = cls(user_notifications, "UNNotificationSettings", "NSObject");
    integer_properties(settings, {"authorizationStatus", "alertSetting", "soundSetting", "badgeSetting",
                                  "notificationCenterSetting", "lockScreenSetting", "alertStyle"});

    const auto sound = cls(user_notifications, "UNNotificationSound", "NSObject");
    object_properties(sound, {"name"});
    singleton(sound, "defaultSound");
    singleton(sound, "defaultCriticalSound");
    method(sound, "soundNamed:", [this, sound](CpuState& s, GuestMemory&) {
        const auto object = create(sound);
        store(object, "name", s.x[2]);
        s.x[0] = bridge->autorelease(object);
    }, true);

    const auto center = cls(user_notifications, "UNUserNotificationCenter", "NSObject");
    singleton(center, "currentNotificationCenter");
    weak_properties(center, {"delegate"});
    object_properties(center, {"notificationCategories"});

    method(center, "requestAuthorizationWithOptions:completionHandler:", [this](CpuState& s, GuestMemory&) {
        const auto options = s.x[2];
        const auto block = s.x[3] ? bridge->block_copy(s.x[3]) : 0;
        if (!notifications_supported_) {
            if (!block) return;
            bridge->dispatch_async(bridge->main_queue(), [this, block] {
                const auto error = bridge->error("UNErrorDomain", un_error_notifications_not_allowed, "Notifications are not allowed");
                static_cast<void>(bridge->invoke_block(block, {0, error}));
                release(error);
                bridge->block_release(block);
            });
            return;
        }
        {
            std::lock_guard lock(center_mutex_);
            granted_options_ |= options;
            const bool provisional_only = (options & un_auth_provisional) != 0 &&
                                          (options & (un_auth_alert | un_auth_sound | un_auth_badge)) == 0 &&
                                          authorization_status_ != un_authorization_status_authorized;
            authorization_status_ = provisional_only ? un_authorization_status_provisional : un_authorization_status_authorized;
        }
        if (!block) return;
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            static_cast<void>(bridge->invoke_block(block, {1, 0}));
            bridge->block_release(block);
        });
    }, false, "v@:Q@?");

    method(center, "getNotificationSettingsWithCompletionHandler:", [this, settings](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, block, settings] {
            std::int64_t status{};
            std::uint64_t options{};
            {
                std::lock_guard lock(center_mutex_);
                status = authorization_status_;
                options = granted_options_;
            }
            const auto value = create(settings);
            store_integer(value, "authorizationStatus", status);
            if (!notifications_supported_ || status == un_authorization_status_denied) {
                for (const auto* key : {"alertSetting", "soundSetting", "badgeSetting", "notificationCenterSetting", "lockScreenSetting"})
                    store_integer(value, key, 1);   // UNNotificationSettingDisabled
                store_integer(value, "alertStyle", 0);
            } else if (status == un_authorization_status_not_determined) {
                for (const auto* key : {"alertSetting", "soundSetting", "badgeSetting", "notificationCenterSetting", "lockScreenSetting"})
                    store_integer(value, key, 0);   // UNNotificationSettingNotSupported / undetermined
                store_integer(value, "alertStyle", 0);
            } else {
                const bool all_default = (options & (un_auth_alert | un_auth_sound | un_auth_badge)) == 0;
                store_integer(value, "alertSetting", (all_default || (options & un_auth_alert)) ? 2 : 1);
                store_integer(value, "soundSetting", (all_default || (options & un_auth_sound)) ? 2 : 1);
                store_integer(value, "badgeSetting", (all_default || (options & un_auth_badge)) ? 2 : 1);
                store_integer(value, "notificationCenterSetting", 2);   // UNNotificationSettingEnabled
                store_integer(value, "lockScreenSetting", 2);
                store_integer(value, "alertStyle", 1);                  // UNAlertStyleBanner
            }
            static_cast<void>(bridge->invoke_block(block, {value}));
            release(value);
            bridge->block_release(block);
        });
    }, false, "v@:@?");

    method(center, "addNotificationRequest:withCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        const auto self = s.x[0];
        const auto req = s.x[2];
        const auto completion = s.x[3];
        if (!notifications_supported_) {
            complete_with_error(completion, "UNErrorDomain", un_error_notifications_not_allowed, "Notifications are not allowed", 0);
            return;
        }
        if (!req) {
            complete_with_error(completion, "UNErrorDomain", 100, "Notification request is nil", 0);
            return;
        }
        const auto identifier = guest_string(stored(req, "identifier"));
        const auto trigger_obj = stored(req, "trigger");
        const auto held_center = retain(self);
        const auto held_req = retain(req);
        const auto block = completion ? bridge->block_copy(completion) : 0;

        // Replace any existing pending request with the same identifier.
        gui::TimerId old_timer{};
        Address old_request{};
        {
            std::lock_guard lock(center_mutex_);
            auto it = std::find_if(pending_.begin(), pending_.end(),
                                   [&](const PendingEntry& e) { return e.identifier == identifier; });
            if (it != pending_.end()) {
                old_timer = it->timer;
                old_request = it->request;
                pending_.erase(it);
            }
        }
        if (old_timer && gui::main_run_loop_available()) gui::main_run_loop().cancel_timer(old_timer);
        release(old_request);

        if (!trigger_obj) {
            bridge->dispatch_async(bridge->main_queue(), [this, held_center, held_req, block] {
                deliver_request(held_center, held_req);
                if (block) {
                    static_cast<void>(bridge->invoke_block(block, {0}));
                    bridge->block_release(block);
                }
                release(held_req);
                release(held_center);
            });
            return;
        }

        const bool repeats = stored_integer(trigger_obj, "repeats") != 0;
        double delay_seconds = 0.0;
        if (const auto next_res = objc.send_if_responds(trigger_obj, objc.selector("nextTriggerDate"), CallRegs{}); next_res && next_res->x0) {
            delay_seconds = bridge->cf.date_time(next_res->x0) - CoreFoundation::absolute_time_now();
        }
        const double clamped_delay = std::max(delay_seconds, 0.001);
        const double repeat_interval = repeats ? std::max(clamped_delay, 60.0) : 0.0;

        gui::TimerId timer_id{};
        if (gui::main_run_loop_available()) {
            const auto timer_center = retain(held_center);
            timer_id = gui::main_run_loop().add_timer(
                gui::monotonic_seconds() + clamped_delay, repeat_interval, gui::common_modes,
                [this, identifier, timer_center](gui::TimerId fired_id) {
                    Address req_to_deliver{};
                    bool keep_repeating{};
                    {
                        std::lock_guard lock(center_mutex_);
                        auto it = std::find_if(pending_.begin(), pending_.end(),
                                               [&](const PendingEntry& e) { return e.timer == fired_id && e.identifier == identifier; });
                        if (it == pending_.end()) return;
                        req_to_deliver = retain(it->request);
                        keep_repeating = it->repeats;
                        if (!keep_repeating) {
                            const auto dropped = it->request;
                            pending_.erase(it);
                            release(dropped);
                        }
                    }
                    if (req_to_deliver) {
                        deliver_request(timer_center, req_to_deliver);
                        release(req_to_deliver);
                    }
                    if (!keep_repeating) release(timer_center);
                });
        }
        {
            std::lock_guard lock(center_mutex_);
            pending_.push_back({identifier, retain(held_req), timer_id, repeats, repeat_interval});
        }
        if (block) {
            bridge->dispatch_async(bridge->main_queue(), [this, block] {
                static_cast<void>(bridge->invoke_block(block, {0}));
                bridge->block_release(block);
            });
        }
        release(held_req);
        release(held_center);
    }, false, "v@:@@?");

    method(center, "getDeliveredNotificationsWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            std::vector<Address> snapshot;
            {
                std::lock_guard lock(center_mutex_);
                for (const auto& entry : delivered_) snapshot.push_back(retain(entry.notification));
            }
            const auto array = cf.array(snapshot);
            for (const auto item : snapshot) release(item);
            static_cast<void>(bridge->invoke_block(block, {array}));
            release(array);
            bridge->block_release(block);
        });
    }, false, "v@:@?");

    method(center, "getPendingNotificationRequestsWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            std::vector<Address> snapshot;
            {
                std::lock_guard lock(center_mutex_);
                for (const auto& entry : pending_) snapshot.push_back(retain(entry.request));
            }
            const auto array = cf.array(snapshot);
            for (const auto item : snapshot) release(item);
            static_cast<void>(bridge->invoke_block(block, {array}));
            release(array);
            bridge->block_release(block);
        });
    }, false, "v@:@?");

    method(center, "getNotificationCategoriesWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        const auto block = bridge->block_copy(s.x[2]);
        const auto center_obj = retain(s.x[0]);
        bridge->dispatch_async(bridge->main_queue(), [this, block, center_obj] {
            auto categories = retain(stored(center_obj, "notificationCategories"));
            if (!categories) categories = retain(objc.send(objc.find_class("NSSet"), objc.selector("set"), CallRegs{}).x0);
            static_cast<void>(bridge->invoke_block(block, {categories}));
            release(categories);
            release(center_obj);
            bridge->block_release(block);
        });
    }, false, "v@:@?");

    method(center, "setBadgeCount:withCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        const auto count = static_cast<std::int64_t>(s.x[2]);
        const auto completion = s.x[3];
        if (!notifications_supported_) {
            complete_with_error(completion, "UNErrorDomain", un_error_notifications_not_allowed, "Notifications are not allowed", 0);
            return;
        }
        {
            std::lock_guard lock(center_mutex_);
            badge_count_ = count;
        }
        if (!completion) return;
        const auto block = bridge->block_copy(completion);
        bridge->dispatch_async(bridge->main_queue(), [this, block] {
            static_cast<void>(bridge->invoke_block(block, {0}));
            bridge->block_release(block);
        });
    }, false, "v@:q@?");

    method(center, "supportsContentExtensions", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");

    method(center, "removeDeliveredNotificationsWithIdentifiers:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        std::set<std::string> targets;
        for (const auto item : cf.array_values(s.x[2])) targets.insert(guest_string(item));
        std::vector<Address> dropped;
        {
            std::lock_guard lock(center_mutex_);
            std::erase_if(delivered_, [&](const DeliveredEntry& e) {
                if (!targets.contains(e.identifier)) return false;
                dropped.push_back(e.notification);
                return true;
            });
        }
        for (const auto& id : targets) static_cast<void>(host::ui::withdraw_notification(id));
        for (const auto item : dropped) release(item);
    }, false, "v@:@");

    method(center, "removeAllDeliveredNotifications", [this](CpuState&, GuestMemory&) {
        std::vector<Address> dropped;
        {
            std::lock_guard lock(center_mutex_);
            for (const auto& e : delivered_) dropped.push_back(e.notification);
            delivered_.clear();
        }
        static_cast<void>(host::ui::clear_notifications());
        for (const auto item : dropped) release(item);
    }, false, "v@:");

    method(center, "removePendingNotificationRequestsWithIdentifiers:", [this](CpuState& s, GuestMemory&) {
        if (!s.x[2]) return;
        std::set<std::string> targets;
        for (const auto item : cf.array_values(s.x[2])) targets.insert(guest_string(item));
        std::vector<gui::TimerId> timers;
        std::vector<Address> dropped;
        {
            std::lock_guard lock(center_mutex_);
            std::erase_if(pending_, [&](const PendingEntry& e) {
                if (!targets.contains(e.identifier)) return false;
                if (e.timer) timers.push_back(e.timer);
                dropped.push_back(e.request);
                return true;
            });
        }
        if (gui::main_run_loop_available()) {
            for (const auto t : timers) gui::main_run_loop().cancel_timer(t);
        }
        for (const auto item : dropped) release(item);
    }, false, "v@:@");

    method(center, "removeAllPendingNotificationRequests", [this](CpuState&, GuestMemory&) {
        std::vector<gui::TimerId> timers;
        std::vector<Address> dropped;
        {
            std::lock_guard lock(center_mutex_);
            for (const auto& e : pending_) {
                if (e.timer) timers.push_back(e.timer);
                dropped.push_back(e.request);
            }
            pending_.clear();
        }
        if (gui::main_run_loop_available()) {
            for (const auto t : timers) gui::main_run_loop().cancel_timer(t);
        }
        for (const auto item : dropped) release(item);
    }, false, "v@:");
}

} // namespace

void install_usernotifications(gui::InstallContext& context) { std::make_shared<Provider>(context)->install(); }

} // namespace alchemy::usernotifications
