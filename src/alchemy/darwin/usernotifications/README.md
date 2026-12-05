# UserNotifications

`/System/Library/Frameworks/UserNotifications.framework/Versions/A/UserNotifications` (alchemy-fx).

* **Real:** Content (with `copyWithZone:` / `mutableCopyWithZone:` isolation), actions, action icons, categories, triggers (time interval with the 60-second repeating minimum and next fire date; calendar with `NSCalendar` matching; push), notifications, requests, attachments, responses, and settings. `UNUserNotificationCenter` grants authorization, reports settings, delivers immediate notifications and run-loop-scheduled pending notifications to the host via `host::ui` (`Shell_NotifyIconW` on Windows, `org.freedesktop.Notifications` over `sd-bus` / `notify-send` on Linux; silently recorded without popups when `ALCHEMY_GUI_CLOAK` is set), invokes `userNotificationCenter:willPresentNotification:withCompletionHandler:` when the delegate implements it, tracks pending and delivered collections with selective/full removal, and stores badge counts.
* **Fallback when unavailable (`ALCHEMY_HOST=null`):** Authorization stays `UNAuthorizationStatusDenied` (1) and `addNotificationRequest:` / `setBadgeCount:` fail with `UNErrorCodeNotificationsNotAllowed` (1); `supportsContentExtensions` is `NO`.
* **Host dependencies:** `host::ui` (`notifications_supported`, `post_notification`, `withdraw_notification`, `clear_notifications`).
* **Registration:** `install_usernotifications`, one row of the installer table after the fill-only set (fill-only, through `gui::values::Provider`). Chrome 155 first linked the framework.
* **Tests:** `tests/usernotifications_tests.cpp` (ctest `alchemy_gui_usernotifications`).
