// Win32 host backend, area "ui": desktop notifications (UserNotifications,
// NSUserNotificationCenter; include/alchemy/host/ui.hpp). Uses Shell_NotifyIconW
// NIF_INFO to deliver native Windows Action Center toasts without MSIX/AUMID
// registration. Cloaked runs (ALCHEMY_GUI_CLOAK) and shell-less sessions
// succeed silently without creating any taskbar or toast UI.
#include "alchemy/host/ui.hpp"
#include "alchemy/host/win32/gui/cloak.hpp"
#include "alchemy/host/win32/win32.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

namespace alchemy::host::ui {
namespace {

constexpr wchar_t notification_class_name[] = L"AlchemyNotificationHost";

struct Entry {
    UINT uid{};
    bool shown{};
};

template <std::size_t N>
void copy_utf16(wchar_t (&dest)[N], std::string_view utf8) {
    const auto wide = win32::widen(utf8);
    const auto count = std::min(wide.size(), N - 1);
    std::copy_n(wide.c_str(), count, dest);
    dest[count] = 0;
}

class NotificationHost {
public:
    ~NotificationHost() {
        clear();
        if (window_) {
            DestroyWindow(window_);
            window_ = nullptr;
        }
    }

    Status post(const UserNotification& notification) {
        std::lock_guard lock(mutex_);
        const std::string key = notification.id.empty() ? ("alchemy-" + std::to_string(next_uid_)) : notification.id;
        auto& entry = entries_[key];
        const bool existed = entry.uid != 0;
        if (!existed) entry.uid = next_uid_++;

        if (alchemy::gui::win32::gui_cloak_requested() || !GetShellWindow()) return {};

        if (!ensure_window()) return win32::last_error();

        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window_;
        data.uID = entry.uid;
        data.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
        data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        data.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME | (notification.silent ? NIIF_NOSOUND : 0u);

        const std::string tip = !notification.app_name.empty() ? notification.app_name
                                                               : (!notification.title.empty() ? notification.title : "Alchemy");
        copy_utf16(data.szTip, tip);

        const std::string heading = !notification.title.empty() ? notification.title : tip;
        copy_utf16(data.szInfoTitle, heading);

        std::string body_text;
        if (!notification.subtitle.empty() && !notification.body.empty()) {
            body_text = notification.subtitle + "\n" + notification.body;
        } else if (!notification.subtitle.empty()) {
            body_text = notification.subtitle;
        } else {
            body_text = notification.body;
        }
        copy_utf16(data.szInfo, body_text);

        const DWORD op = entry.shown ? NIM_MODIFY : NIM_ADD;
        if (!Shell_NotifyIconW(op, &data)) {
            if (op == NIM_MODIFY && Shell_NotifyIconW(NIM_ADD, &data)) {
                entry.shown = true;
                return {};
            }
            return win32::last_error();
        }
        entry.shown = true;
        return {};
    }

    Status withdraw(std::string_view id) {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(std::string(id));
        if (it == entries_.end()) return {};
        if (it->second.shown && window_) {
            NOTIFYICONDATAW data{};
            data.cbSize = sizeof(data);
            data.hWnd = window_;
            data.uID = it->second.uid;
            Shell_NotifyIconW(NIM_DELETE, &data);
        }
        entries_.erase(it);
        return {};
    }

    Status clear() {
        std::lock_guard lock(mutex_);
        for (const auto& [id, entry] : entries_) {
            static_cast<void>(id);
            if (entry.shown && window_) {
                NOTIFYICONDATAW data{};
                data.cbSize = sizeof(data);
                data.hWnd = window_;
                data.uID = entry.uid;
                Shell_NotifyIconW(NIM_DELETE, &data);
            }
        }
        entries_.clear();
        return {};
    }

private:
    bool ensure_window() {
        if (window_) return true;
        const auto module = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = module;
        wc.lpszClassName = notification_class_name;
        RegisterClassExW(&wc);
        window_ = CreateWindowExW(0, notification_class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, module, nullptr);
        return window_ != nullptr;
    }

    std::mutex mutex_;
    HWND window_{};
    UINT next_uid_{1};
    std::map<std::string, Entry> entries_;
};

NotificationHost& notification_host() {
    static NotificationHost host;
    return host;
}

} // namespace

Result<bool> notifications_supported() { return true; }
Status post_notification(const UserNotification& notification) { return notification_host().post(notification); }
Status withdraw_notification(std::string_view id) { return notification_host().withdraw(id); }
Status clear_notifications() { return notification_host().clear(); }

} // namespace alchemy::host::ui
