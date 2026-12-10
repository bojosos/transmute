#pragma once

// Device frameworks (src/alchemy/darwin/iokit/): IOKit HID (backed by
// host::input gamepads), power & notification services, ForceFeedback,
// DiskArbitration, IOBluetooth, CoreBluetooth, GameController (backed by
// host::input + CoreHaptics), CoreWLAN, CoreLocation and LocalAuthentication.

#include "alchemy/gui/fill_provider.hpp"
#include "alchemy/host/input.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace alchemy::gui::fill {

// Shared per-process gamepad hub owned by install_devices(): coordinates
// host::input::poll_gamepads() across IOKit HID and GameController.framework,
// and identifies Alchemy IOHIDDevice objects for +[GCController supportsHIDDevice:].
struct GamepadHub {
    virtual ~GamepadHub() = default;
    using Listener = std::function<void(const std::vector<host::input::GamepadSnapshot>&)>;
    virtual void add_listener(Listener listener) = 0;
    virtual std::vector<host::input::GamepadSnapshot> poll_now() = 0;
    virtual void ensure_watcher() = 0;
    virtual bool is_hid_device(Address object) const = 0;
};

void install_iokit_devices(InstallContext& context, const std::shared_ptr<GamepadHub>& hub);
void install_game_controller(InstallContext& context, const std::shared_ptr<GamepadHub>& hub);
void install_peripherals(InstallContext& context);

} // namespace alchemy::gui::fill
