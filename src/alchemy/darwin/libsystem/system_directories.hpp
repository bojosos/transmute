#pragma once

#include "alchemy/darwin/libsystem/fonts_view.hpp"
#include "alchemy/darwin_version.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::libsystem {

// Shared by readdir, FTS and the guest directory listing tool. Entries use
// Darwin d_type values and exclude the caller-supplied "." and "..".
struct DirectoryEntry { std::string name; std::uint8_t type; };
[[nodiscard]] std::uint32_t snapshot_directory(const std::filesystem::path& directory, bool guest_root,
                                               std::vector<DirectoryEntry>& entries);

// These guest directories have no host backing. Keep their inode suffixes,
// link counts and children consistent across stat, readdir and URL queries.
enum class SystemDirectory { none, system, library, frameworks, applications, core_services };

inline SystemDirectory system_directory(std::string_view name) {
    while (name.ends_with('/')) name.remove_suffix(1);
    if (name == "/System") return SystemDirectory::system;
    if (name == "/System/Applications") return SystemDirectory::applications;
    if (name == "/System/Library") return SystemDirectory::library;
    if (name == "/System/Library/Frameworks") return SystemDirectory::frameworks;
    if (name == "/System/Library/CoreServices") return SystemDirectory::core_services;
    return SystemDirectory::none;
}

struct SystemEntry { const char* name; bool directory{true}; };

inline std::span<const SystemEntry> system_children(SystemDirectory directory) {
    static constexpr SystemEntry root_entries[] = {{"Applications"}, {"Library"}};
    static constexpr SystemEntry library_entries[] = {{"Frameworks"}, {"CoreServices"}, {"Fonts"}};
    static constexpr SystemEntry core_entries[] = {{"SystemVersion.plist", false}};
    if (directory == SystemDirectory::system) return root_entries;
    if (directory == SystemDirectory::library) return std::span{library_entries}.first(host_fonts_directory() ? 3 : 2);
    if (directory == SystemDirectory::core_services) return core_entries;
    return {};
}

inline constexpr std::string_view system_version_path = "/System/Library/CoreServices/SystemVersion.plist";

inline std::string_view system_version_plist() {
    static const std::string xml = [] {
        std::string result = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n<dict>\n";
        for (const auto& [key, value] : system_version_fields) {
            result.append("  <key>").append(key).append("</key><string>").append(value).append("</string>\n");
        }
        result += "</dict>\n</plist>\n";
        return result;
    }();
    return xml;
}

} // namespace alchemy::libsystem
