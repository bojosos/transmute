#pragma once

// Host area "desktop" (owner: install). The rules are in include/alchemy/host/host.hpp.
// Creating and removing user-facing application launchers (Windows Start Menu
// .lnk shortcuts, Linux XDG .desktop entries). When ALCHEMY_DESKTOP_DIR is set
// in the environment, shortcuts are written into that directory (for isolated
// tests and custom launcher folders).

#include "alchemy/host/host.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace alchemy::host::desktop {

struct Shortcut {
    std::string id;                   // safe file stem (e.g. "Demo")
    std::string name;                 // human-readable display name
    std::string executable;           // host path to launcher binary (alchemy-fx / alchemy)
    std::vector<std::string> arguments;
    std::string working_directory;    // optional
    std::string icon_path;            // optional (.ico on Windows, .png on Linux)
    std::string comment;              // optional description
};

// Creates or replaces the desktop shortcut and returns its created host path.
[[nodiscard]] Result<std::string> create_shortcut(const Shortcut& shortcut);
// Removes the desktop shortcut at `path` (succeeding if already absent).
[[nodiscard]] Status remove_shortcut(std::string_view path);

} // namespace alchemy::host::desktop
