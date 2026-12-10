#pragma once

// Host area "desktop" (owner: install). The rules are in include/alchemy/host/host.hpp.
// Creating and removing user-facing application launchers (Windows Start Menu
// .lnk shortcuts, Linux XDG .desktop entries). When ALCHEMY_DESKTOP_DIR is set
// in the environment, shortcuts are written into that directory (for isolated
// tests and custom launcher folders).

#include "alchemy/host/host.hpp"

#include <cstdint>
#include <optional>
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

// Native host file/folder picker (Win32 IFileOpenDialog, Linux zenity/kdialog).
enum class BrowseKind : std::uint8_t { file, folder };

struct BrowseFilter {
    std::string label;                // e.g. "macOS Packages (*.dmg, *.zip, *.pkg)"
    std::string pattern;              // semicolon-separated globs, e.g. "*.dmg;*.zip;*.pkg"
};

struct BrowseRequest {
    BrowseKind kind{BrowseKind::file};
    std::string title;
    std::string initial_directory;
    std::vector<BrowseFilter> filters;
};

// Returns the selected host path, nullopt if the user cancelled, or
// Error::unsupported when no interactive native dialog is available.
[[nodiscard]] Result<std::optional<std::string>> browse_path(const BrowseRequest& request);

} // namespace alchemy::host::desktop
