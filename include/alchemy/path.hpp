#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace alchemy {

inline std::filesystem::path utf8_path(std::string_view value) {
    std::u8string bytes;
    bytes.reserve(value.size());
    for (const auto byte : value) bytes.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    return std::filesystem::path(bytes);
}

// The host path in UTF-8, as the host API (alchemy/host/) takes paths.
inline std::string path_utf8(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

// Alchemy root mapping (alchemy_root.hpp configures it once before guest
// execution). Guest /Applications, /Library and /Users, and the system
// directories installers write (/bin, /etc, /opt, /private, /usr, /var), live under
// the root; an empty host_generic keeps the default drive-relative mapping.
struct GuestRootMapping {
    std::string host_generic;  // absolute generic UTF-8 root, no trailing '/'
};
inline GuestRootMapping& guest_root_mapping() {
    static GuestRootMapping value;
    return value;
}
inline constexpr std::array<std::string_view, 9> guest_root_directories{
    "Applications", "Library", "Users", "bin", "etc", "opt", "private", "usr", "var"};

inline bool guest_system_path(std::string_view name) {
    return name == "/System" || name.starts_with("/System/");
}

namespace path_detail {
// Host filesystem path prefix comparison (exact on POSIX, ASCII-CI on Windows).
inline bool same_host_prefix(std::string_view value, std::string_view prefix) {
    if (value.size() < prefix.size()) return false;
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        auto left = value[index], right = prefix[index];
#ifdef _WIN32
        if (left >= 'A' && left <= 'Z') left = static_cast<char>(left - 'A' + 'a');
        if (right >= 'A' && right <= 'Z') right = static_cast<char>(right - 'A' + 'a');
#endif
        if (left != right) return false;
    }
    return true;
}
// Guest Darwin root directory comparison (always ASCII case-insensitive, matching macOS APFS/HFS+).
inline bool same_ascii_ci(std::string_view value, std::string_view prefix) {
    if (value.size() < prefix.size()) return false;
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        auto left = value[index], right = prefix[index];
        if (left >= 'A' && left <= 'Z') left = static_cast<char>(left - 'A' + 'a');
        if (right >= 'A' && right <= 'Z') right = static_cast<char>(right - 'A' + 'a');
        if (left != right) return false;
    }
    return true;
}
// Matched canonical top-level directory (e.g. "Applications") when value (a
// '/'-rooted generic path) starts with one of guest_root_directories as a whole
// component, case-insensitively.
inline std::string_view matched_root_directory(std::string_view value) {
    for (const auto directory : guest_root_directories) {
        if (value.size() < directory.size() + 1 || value[0] != '/') continue;
        if (!same_ascii_ci(value.substr(1), directory)) continue;
        if (value.size() == directory.size() + 1 || value[directory.size() + 1] == '/') return directory;
    }
    return {};
}
// Length of "/<directory>" when value (a '/'-rooted generic path) starts with
// one of the root directories as a whole component.
inline std::size_t root_directory_prefix(std::string_view value) {
    const auto matched = matched_root_directory(value);
    return matched.empty() ? 0 : matched.size() + 1;
}
} // namespace path_detail

enum class CaseResolveMode : std::uint8_t {
    full,        // resolve all components inside Alchemy root; missing leaf keeps requested casing
    parent_only, // resolve parent dirs inside Alchemy root; keep final component casing verbatim
};

// Resolves `host` case-insensitively if and only if it lies inside the
// configured Alchemy root. No-op on _WIN32 (NTFS is case-insensitive) or
// outside the configured root.
[[nodiscard]] std::filesystem::path resolve_alchemy_root_case(
    const std::filesystem::path& host, CaseResolveMode mode = CaseResolveMode::full);

// Core case-insensitive component resolver inside `root` (callable on any OS
// for deterministic cross-platform unit testing). When `skip_exact_fast_path`
// is true, walks directory listings even when exact `symlink_status` hits.
[[nodiscard]] std::filesystem::path resolve_case_insensitive_relative(
    const std::filesystem::path& root, std::string_view relative,
    CaseResolveMode mode = CaseResolveMode::full, bool skip_exact_fast_path = false);

// Drops cached directory entries for `directory` (or all entries when empty).
void invalidate_case_cache(const std::filesystem::path& directory = {});

// Host location of a normalized absolute guest path inside the Alchemy root.
inline std::optional<std::filesystem::path> guest_root_host_path(
    std::string_view guest, CaseResolveMode mode = CaseResolveMode::full) {
    const auto& root = guest_root_mapping().host_generic;
    const auto top = path_detail::matched_root_directory(guest);
    if (root.empty() || top.empty()) return std::nullopt;
    std::string host_str = root;
    host_str.push_back('/');
    host_str.append(top);
    if (guest.size() > top.size() + 1) host_str.append(guest.substr(top.size() + 1));
    return resolve_alchemy_root_case(utf8_path(host_str), mode);
}

inline std::string guest_path_string(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    std::string value(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (const auto& root = guest_root_mapping().host_generic; !root.empty() &&
        path_detail::same_host_prefix(value, root) && value.size() > root.size() &&
        path_detail::root_directory_prefix(std::string_view(value).substr(root.size()))) {
        return value.substr(root.size());
    }
    if (value.size() >= 3 && value[1] == ':' && value[2] == '/' &&
        ((value[0] >= 'A' && value[0] <= 'Z') || (value[0] >= 'a' && value[0] <= 'z'))) {
        const auto drive = value[0] >= 'a' && value[0] <= 'z' ? static_cast<char>(value[0] - 'a' + 'A') : value[0];
        return std::string("/Volumes/") + drive + value.substr(2);
    }
    return value;
}

} // namespace alchemy
