#pragma once

#include "alchemy/darwin/libsystem/fonts_view.hpp"

#include <span>
#include <string_view>

namespace alchemy::libsystem {

// These guest directories have no host backing. Keep their inode suffixes,
// link counts and children consistent across stat, readdir and URL queries.
enum class SystemDirectory { none, system, library, frameworks, applications };

inline SystemDirectory system_directory(std::string_view name) {
    while (name.ends_with('/')) name.remove_suffix(1);
    if (name == "/System") return SystemDirectory::system;
    if (name == "/System/Applications") return SystemDirectory::applications;
    if (name == "/System/Library") return SystemDirectory::library;
    if (name == "/System/Library/Frameworks") return SystemDirectory::frameworks;
    return SystemDirectory::none;
}

inline std::span<const char* const> system_children(SystemDirectory directory) {
    static constexpr const char* root_entries[] = {"Applications", "Library"};
    static constexpr const char* library_entries[] = {"Frameworks", "Fonts"};
    if (directory == SystemDirectory::system) return root_entries;
    if (directory == SystemDirectory::library) return std::span{library_entries}.first(host_fonts_directory() ? 2 : 1);
    return {};
}

} // namespace alchemy::libsystem
