#pragma once

// The Alchemy root: a host directory that holds installed macOS content.
// Guest /Applications and /Library map to <root>/Applications and
// <root>/Library (see path.hpp). Installed bundles keep their macOS symbolic
// links through a project-owned link representation recorded in
// <root>/.alchemy/links/*.tsv:
//   * a native relative symlink when the host lets an unprivileged process
//     create one (Developer Mode);
//   * otherwise an NTFS junction for a directory link and a hard link (or,
//     where hard links are unavailable, a copy) for a file link.
// The manifest preserves each link's original target text, so guest
// readlink/lstat/realpath and dyld-style path resolution see the macOS link
// even when the host representation is a junction or hard link.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy {

struct InstalledLink {
    std::string path;            // root-relative, '/'-separated (Applications/X.app/...)
    std::string target;          // original link text, relative to the link's directory
    bool directory{};            // the final target is a directory
    std::string representation;  // symlink | junction | hardlink | copy
};

// Marker file identifying a directory as an Alchemy root.
inline constexpr std::string_view alchemy_root_marker = ".alchemy-root";

// root in the per-user Alchemy data directory (host::system::known_directory:
// %LOCALAPPDATA%\Alchemy\root on Windows, $XDG_DATA_HOME/alchemy/root or
// ~/.local/share/alchemy/root on Linux), else $HOME/.alchemy/root.
[[nodiscard]] std::filesystem::path default_alchemy_root();
// Nearest ancestor of start (inclusive) that carries the root marker.
[[nodiscard]] std::optional<std::filesystem::path> find_alchemy_root(const std::filesystem::path& start);
// Creates the root layout, including System/Library and the standard usr directories.
std::filesystem::path create_alchemy_root(const std::filesystem::path& root);

// Process-wide configuration, made once before guest execution. It enables
// guest root directory mapping and loads every link manifest without creating directories.
// Throws when the directory is not an Alchemy root or a manifest is invalid.
void configure_alchemy_root(const std::filesystem::path& root);
void clear_alchemy_root();
[[nodiscard]] std::optional<std::filesystem::path> configured_alchemy_root();

// Host path with recorded portable links resolved like realpath(3) does for
// native links; paths outside the configured root are returned unchanged.
[[nodiscard]] std::filesystem::path resolve_installed_links(const std::filesystem::path& host);
// std::filesystem::canonical followed by resolve_installed_links.
[[nodiscard]] std::filesystem::path installed_real_path(const std::filesystem::path& host);
// The recorded link whose own path is host (its parent directories resolved);
// nullopt when host is not a recorded link.
[[nodiscard]] std::optional<InstalledLink> installed_link(const std::filesystem::path& host);
[[nodiscard]] std::size_t installed_link_count();

// Run-time links: a guest symlink(2) inside the configured root when the host
// refuses an unprivileged symbolic link. `target` is the link text relative
// to the link's directory; it must resolve to an existing file (hard link, or
// a copy where hard links are unavailable) or directory (junction). The link
// is recorded in <root>/.alchemy/links/runtime.tsv. Dangling targets are not
// representable and fail. Throws std::system_error with a POSIX errno value
// (EEXIST, ENOENT, EXDEV for a link outside the root) or runtime_error.
void create_runtime_link(const std::filesystem::path& link, const std::string& target);
// Forgets the recorded link at `host` after the guest removed it (runtime.tsv
// is rewritten; links of installed bundles are forgotten for this process).
void forget_installed_link(const std::filesystem::path& host);

// Link list file: one "relative/path<TAB>target" line per link, relative to
// the source bundle directory; '#' starts a comment line.
[[nodiscard]] std::vector<InstalledLink> read_link_list(const std::filesystem::path& file);

struct InstallOptions {
    std::filesystem::path source;                 // an extracted .app directory (or .zip/.pkg/.dmg for install_package)
    std::filesystem::path root;                   // the Alchemy root
    std::optional<std::filesystem::path> links;   // link list recovered from the disk image
    bool infer_framework_links{true};             // repair 0-byte framework placeholders
    bool replace{};                               // replace an existing installation
    bool allow_native_symlinks{true};             // try unprivileged native symlinks first
    bool create_desktop_shortcut{false};          // create a host Start Menu / XDG desktop launcher
    std::optional<std::filesystem::path> seven_zip;  // optional explicit 7z/7zz executable for .dmg / xz-pbzx
    std::optional<std::string> app_name;          // selector when an archive contains multiple .app bundles
};

struct InstallResult {
    std::filesystem::path destination;
    std::filesystem::path manifest;
    std::size_t files{}, directories{};
    std::size_t bytes{};
    std::vector<InstalledLink> links;
    std::vector<std::string> inferred;            // link paths repaired by inference
    std::optional<std::filesystem::path> desktop_shortcut;
    std::optional<std::filesystem::path> desktop_icon;
};

// Copies the bundle into <root>/Applications/<name>.app, recreates its links,
// verifies every link resolves, then writes the manifest. Unsupported link
// forms (absolute targets, targets leaving the bundle, ambiguous framework
// versions) fail explicitly before anything is written.
InstallResult install_app(const InstallOptions& options, std::ostream& log);

// Installs an application from a .app directory, .zip archive, .pkg installer
// (XAR + gzip/bzip2/pbzx + CPIO), or .dmg disk image (via 7z/7zz).
InstallResult install_package(const InstallOptions& options, std::ostream& log);

// Extracts the largest embedded PNG from a bundle's .icns icon and writes a
// host-native icon file (.ico on Windows, .png on Linux) under
// <root>/.alchemy/icons/<App>.{ico,png}. Returns nullopt if no usable icon exists.
[[nodiscard]] std::optional<std::filesystem::path> extract_bundle_icon(
    const std::filesystem::path& bundle, const std::filesystem::path& root);
// Extracts the largest embedded PNG bytes directly from a bundle's .icns resource.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> extract_bundle_icon_png(
    const std::filesystem::path& bundle);

// Per-root environment overrides stored in <root>/.alchemy/config.tsv.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> read_root_env(const std::filesystem::path& root);
void set_root_env(const std::filesystem::path& root, std::string_view key, std::string_view value);
bool unset_root_env(const std::filesystem::path& root, std::string_view key);
[[nodiscard]] std::vector<std::string> apply_root_env(const std::filesystem::path& root,
                                                      std::vector<std::string> environment);

struct InstalledApp {
    std::string bundle_name;          // "Demo.app"
    std::string display_name;         // CFBundleDisplayName, CFBundleName, or stem
    std::string identifier;           // CFBundleIdentifier
    std::string version;              // CFBundleShortVersionString or CFBundleVersion
    std::string executable;           // CFBundleExecutable
    std::string icon_file;            // CFBundleIconFile or CFBundleIconName
    std::filesystem::path path;       // <root>/Applications/Demo.app
    std::string guest_path;           // /Applications/Demo.app
    std::size_t link_count{};
};

[[nodiscard]] std::vector<InstalledApp> list_installed_apps(const std::filesystem::path& root);
[[nodiscard]] InstalledApp resolve_installed_app(const std::filesystem::path& root, std::string_view query);
void uninstall_app(const std::filesystem::path& root, std::string_view query, std::ostream& log);

} // namespace alchemy
