#pragma once

// Per-application launch profiles and built-in compatibility presets ("recipes").
// User profiles are persisted per bottle at <root>/.alchemy/profiles/<bundle>.tsv.
// Pure C++20, zero OS headers.

#include "alchemy/alchemy_root.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alchemy {

struct AppRecipe {
    std::string id;                    // stable recipe slug (e.g. "godot", "supertux")
    std::string name;                  // human-readable title
    std::string tier;                  // "verified" | "playable" | "experimental"
    std::string recommended_preset;    // "auto" | "opengl" | "vulkan"
    std::vector<std::string> default_args;
    std::vector<std::pair<std::string, std::string>> default_env;
    std::string notes;
    bool requires_swift{};
};

struct AppProfile {
    std::string preset{"auto"};        // "auto" | "opengl" | "vulkan"
    std::string args;                  // raw extra CLI argument string
    std::vector<std::pair<std::string, std::string>> env;
    bool use_recipe{true};             // apply matched built-in recipe defaults
    bool customized{};                 // true when saved on disk in this bottle
};

struct EffectiveLaunch {
    std::string preset{"auto"};
    std::vector<std::string> arguments;
    std::vector<std::pair<std::string, std::string>> env;
    std::optional<AppRecipe> recipe;
};

// Returns all built-in compatibility recipes.
[[nodiscard]] std::vector<AppRecipe> builtin_app_recipes();

// Matches an installed application against built-in compatibility recipes by
// CFBundleIdentifier, bundle name, or display name.
[[nodiscard]] std::optional<AppRecipe> match_app_recipe(std::string_view identifier,
                                                        std::string_view bundle_name,
                                                        std::string_view display_name);

// Reads, writes, or resets a bottle-scoped per-app launch profile.
[[nodiscard]] AppProfile read_app_profile(const std::filesystem::path& root, std::string_view bundle_name);
void write_app_profile(const std::filesystem::path& root, std::string_view bundle_name, const AppProfile& profile);
bool reset_app_profile(const std::filesystem::path& root, std::string_view bundle_name);

// Splits a shell-style argument string (handling single/double quotes and backslash escapes).
[[nodiscard]] std::vector<std::string> split_launch_args(std::string_view text);

// Resolves final arguments & env overrides by merging:
//   1. Built-in compatibility recipe (when profile.use_recipe is true)
//   2. Per-app saved profile (preset, args, env)
//   3. Per-launch overrides (optional preset_override / args_override)
[[nodiscard]] EffectiveLaunch resolve_effective_launch(const std::filesystem::path& root,
                                                       const InstalledApp& app,
                                                       std::optional<std::string_view> preset_override = std::nullopt,
                                                       std::optional<std::string_view> args_override = std::nullopt);

// Applies key=value overrides onto an environment vector (updating existing keys in place).
[[nodiscard]] std::vector<std::string> merge_environment_overrides(
    std::vector<std::string> environment,
    const std::vector<std::pair<std::string, std::string>>& overrides);

// Checks whether a desktop/Start Menu shortcut record exists for the app in this bottle.
[[nodiscard]] bool has_app_shortcut(const std::filesystem::path& root, std::string_view bundle_name);

// Creates or updates the desktop/Start Menu shortcut for an already-installed app.
[[nodiscard]] std::optional<std::filesystem::path> create_app_shortcut(const std::filesystem::path& root,
                                                                       const InstalledApp& app,
                                                                       std::ostream& log);

} // namespace alchemy
