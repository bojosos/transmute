#include "alchemy/darwin/iokit/devices.hpp"

#include "alchemy/darwin/corehaptics/install.hpp"
#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/darwin_threads.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace alchemy::gui::fill {
namespace {

class SharedGamepadHub final : public GamepadHub, public std::enable_shared_from_this<SharedGamepadHub> {
public:
    explicit SharedGamepadHub(InstallContext& context)
        : process_(context.process), objc_(context.objc), bridge_(security::bridge()) {}

    void add_listener(Listener listener) override {
        std::lock_guard lock(mutex_);
        listeners_.push_back(std::move(listener));
    }

    std::vector<host::input::GamepadSnapshot> poll_now() override {
        // The watcher and synchronous HID/GC queries can race. Keep sampling
        // and publishing in the same order, including enqueueing callbacks:
        // a delayed old snapshot would otherwise undo a newer button press.
        // Listeners enqueue guest callbacks on their queues or run loops.
        std::lock_guard poll_lock(poll_mutex_);
        const auto polled = host::input::poll_gamepads();
        const std::vector<host::input::GamepadSnapshot> snapshots = polled ? *polled : std::vector<host::input::GamepadSnapshot>{};

        std::vector<std::uint32_t> removed_ids;
        std::vector<Listener> listeners_copy;
        {
            std::lock_guard lock(mutex_);
            std::set<std::uint32_t> current_ids;
            for (const auto& s : snapshots) current_ids.insert(s.info.id);
            for (const auto old_id : known_ids_) {
                if (!current_ids.contains(old_id)) removed_ids.push_back(old_id);
            }
            known_ids_ = std::move(current_ids);
            listeners_copy = listeners_;
        }
        for (const auto id : removed_ids) corehaptics::notify_gamepad_disconnected(id);
        for (const auto& fn : listeners_copy) fn(snapshots);
        return snapshots;
    }

    void ensure_watcher() override {
        if (watcher_started_.exchange(true)) return;
        const auto queue = bridge_->call(libsystem, "_dispatch_get_global_queue", {0, 0});
        if (!queue) return;
        auto self = shared_from_this();
        bridge_->dispatch_async(queue, [self = std::move(self)] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                if (guest_worker_must_stop(self->process_)) throw GuestThreadStop{};
                static_cast<void>(self->poll_now());
            }
        });
    }

    bool is_hid_device(Address object) const override {
        if (!object) return false;
        const auto cls = objc_.find_class("__AlchemyIOHIDDevice");
        if (!cls) return false;
        const auto obj_cls = objc_.object_class(object);
        return obj_cls == cls;
    }

private:
    ProcessContext& process_;
    ObjcRuntime& objc_;
    std::shared_ptr<security::Bridge> bridge_;
    std::mutex poll_mutex_;
    std::mutex mutex_;
    std::set<std::uint32_t> known_ids_;
    std::vector<Listener> listeners_;
    std::atomic<bool> watcher_started_{false};
};

} // namespace

void install_devices(InstallContext& context) {
    auto hub = std::make_shared<SharedGamepadHub>(context);
    install_iokit_devices(context, hub);
    install_game_controller(context, hub);
    install_peripherals(context);
}

} // namespace alchemy::gui::fill
