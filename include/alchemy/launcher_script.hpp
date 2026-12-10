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

// Returns true if `path` (a Mach-O executable or .app bundle) or a bundled SDL2 dylib
// embeds SDL2's legacy Metal 1.1 (AIR 1.x / LLVM 3.x bitcode v1) shader library, which
// upstream m2v_capi cannot translate yet (and which SDL2's METAL_CreateRenderer does not
// gracefully abort on). Used to default SDL_RENDER_DRIVER=opengl when unset by the user.
[[nodiscard]] bool uses_legacy_sdl2_air1_metallib(const std::filesystem::path& path);

} // namespace alchemy
