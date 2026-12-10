#pragma once

#include "alchemy/gui/install.hpp"

// IOKit's row of the GUI installer table (src/alchemy/gui/install.cpp;
// alchemy-fx only): the read-only host IOKit registry (iokit_registry.cpp).
// Its other pieces are installed by fill::install_devices (darwin/iokit/) and
// values::KitProvider::install_iokit_gaps (iokit_gaps.cpp).
namespace alchemy::iokit {

void install_iokit_registry(gui::InstallContext& context);

} // namespace alchemy::iokit
