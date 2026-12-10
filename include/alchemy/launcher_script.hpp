#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace alchemy {

struct ResolvedLauncherScript {
    std::filesystem::path host_path;
    std::vector<std::string> arguments;
    std::vector<std::string> environment;
    std::optional<std::filesystem::path> working_directory;
    std::vector<std::filesystem::path> dylib_directories;
};

// If `path` is a POSIX shell wrapper script (`#!/bin/sh`, `#!/usr/bin/env bash`, etc.,
// common as Contents/MacOS/<App> in macOS .app bundles like SuperTux), evaluates its
// variable assignments, command substitutions (`dirname`, `basename`, `pwd`, `cd ... && pwd`,
// `echo ... | sed 's/...'`), `export` statements, and `exec` target to resolve the real
// guest Mach-O executable, arguments, and environment.
// Returns nullopt if `path` is not a shell shebang script. Throws std::runtime_error if
// it is a shell script whose exec target cannot be resolved cleanly.
[[nodiscard]] std::optional<ResolvedLauncherScript> resolve_shebang_launcher(
    const std::filesystem::path& path,
    const std::vector<std::string>& guest_arguments,
    const std::vector<std::string>& environment);

} // namespace alchemy
