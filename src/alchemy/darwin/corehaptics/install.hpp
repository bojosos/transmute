#pragma once

#include "alchemy/gui/install.hpp"

#include <cstdint>

// CoreHaptics's row of the GUI installer table (src/alchemy/gui/install.cpp;
// alchemy-fx only).
namespace alchemy::corehaptics {

enum class Locality : std::uint8_t {
    default_all,
    handles,
    left_handle,
    right_handle,
};

// install.cpp (fill-only, through gui::values::Provider).
void install_corehaptics(gui::InstallContext& context);

// Creates an autoreleased (+0) CHHapticEngine bound to a host::input gamepad
// and locality (called at run time by GCDeviceHaptics -createEngineWithLocality:).
std::uint64_t create_controller_haptic_engine(ProcessContext& process,
                                              ObjcRuntime& objc,
                                              CoreFoundation& cf,
                                              std::uint32_t gamepad_id,
                                              Locality locality);

// Stops and clears active rumble players when a host::input gamepad disconnects.
void notify_gamepad_disconnected(std::uint32_t gamepad_id);

} // namespace alchemy::corehaptics
