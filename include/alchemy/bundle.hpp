#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace alchemy {

struct BundleInfo {
    std::string executable;    // CFBundleExecutable
    std::string name;          // CFBundleName
    std::string display_name;  // CFBundleDisplayName
    std::string identifier;    // CFBundleIdentifier
    std::string version;       // CFBundleShortVersionString (fallback CFBundleVersion)
    std::string icon_file;     // CFBundleIconFile (fallback CFBundleIconName)
};

[[nodiscard]] BundleInfo read_bundle_info(const std::filesystem::path& bundle);
[[nodiscard]] std::filesystem::path discover_program(const std::filesystem::path& path);
[[nodiscard]] std::vector<std::filesystem::path> bundle_macho_files(const std::filesystem::path& path);

} // namespace alchemy
