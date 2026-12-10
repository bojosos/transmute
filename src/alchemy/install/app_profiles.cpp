// Per-application launch profiles and built-in compatibility presets ("recipes").
// Pure C++20, zero OS headers.

#include "alchemy/app_profiles.hpp"
#include "alchemy/install/install_internal.hpp"
#include "alchemy/path.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace alchemy {
namespace {

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string sanitize_profile_stem(std::string_view bundle_name) {
    std::string out;
    out.reserve(bundle_name.size());
    for (unsigned char c : bundle_name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.empty()) out = "app";
    return out;
}

std::filesystem::path profile_path(const std::filesystem::path& root, std::string_view bundle_name) {
    return root / ".alchemy" / "profiles" / utf8_path(sanitize_profile_stem(bundle_name) + ".tsv");
}

std::string escape_tsv(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

std::string unescape_tsv(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            ++i;
            switch (text[i]) {
            case '\\': out.push_back('\\'); break;
            case 't': out.push_back('\t'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            default: out.push_back(text[i]); break;
            }
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

void upsert_env(std::vector<std::pair<std::string, std::string>>& list,
                std::string_view key, std::string_view value) {
    if (key.empty()) return;
    for (auto& [k, v] : list) {
        if (k == key) {
            v = std::string(value);
            return;
        }
    }
    list.emplace_back(std::string(key), std::string(value));
}

bool contains_any(std::string_view haystack, std::initializer_list<std::string_view> needles) {
    for (const auto needle : needles) {
        if (!needle.empty() && haystack.find(needle) != std::string_view::npos) return true;
    }
    return false;
}

} // namespace

std::vector<AppRecipe> builtin_app_recipes() {
    return {
        {
            "godot",
            "Godot Engine",
            "verified",
            "auto",
            {},
            {},
            "Runs out of the box via OpenGL3 or MoltenVK Vulkan passthrough; choose the Vulkan preset to launch with --rendering-driver vulkan.",
            false,
        },
        {
            "supertux",
            "SuperTux",
            "verified",
            "opengl",
            {},
            {{"SDL_RENDER_DRIVER", "opengl"}},
            "Uses direct GPU OpenGL presentation automatically (smooth 60 FPS with hardware cursor transparency).",
            false,
        },
        {
            "devilutionx",
            "DevilutionX",
            "verified",
            "opengl",
            {},
            {{"SDL_RENDER_DRIVER", "opengl"}},
            "SDL2 classic engine; uses direct OpenGL presentation automatically.",
            false,
        },
        {
            "endless-sky",
            "Endless Sky",
            "verified",
            "auto",
            {},
            {},
            "Runs via native OpenGL 3.3 Core Profile with direct GPU presentation.",
            false,
        },
        {
            "blender",
            "Blender",
            "playable",
            "auto",
            {},
            {},
            "Uses Metal-on-Vulkan backend; full Python & macOS bundle library layout supported.",
            false,
        },
        {
            "ppsspp",
            "PPSSPP",
            "playable",
            "vulkan",
            {"--graphics=vulkan"},
            {},
            "Vulkan/MoltenVK passthrough renders directly on the host Vulkan GPU.",
            false,
        },
        {
            "dolphin",
            "Dolphin Emulator",
            "playable",
            "vulkan",
            {},
            {},
            "Supports MoltenVK passthrough and Metal-on-Vulkan rendering.",
            false,
        },
        {
            "retroarch",
            "RetroArch",
            "playable",
            "vulkan",
            {},
            {},
            "Supports Vulkan/MoltenVK and OpenGL cores with host gamepad mapping.",
            false,
        },
        {
            "vscode",
            "Visual Studio Code",
            "experimental",
            "auto",
            {"--no-sandbox", "--disable-gpu-sandbox"},
            {},
            "Electron/Chromium app: disables macOS Seatbelt sandbox flags that do not exist outside XNU.",
            false,
        },
        {
            "obsidian",
            "Obsidian",
            "experimental",
            "auto",
            {"--no-sandbox", "--disable-gpu-sandbox"},
            {},
            "Electron app: disables macOS Seatbelt sandbox flags automatically.",
            false,
        },
        {
            "chromium",
            "Chromium / Chrome",
            "experimental",
            "auto",
            {"--no-sandbox", "--disable-gpu-sandbox"},
            {},
            "Disables macOS Seatbelt sandbox flags for headless/windowed execution.",
            false,
        },
        {
            "qlab",
            "QLab",
            "playable",
            "auto",
            {},
            {},
            "Requires the bundled Swift runtime pack (alchemy-swift-arm64).",
            true,
        },
    };
}

std::optional<AppRecipe> match_app_recipe(std::string_view identifier,
                                          std::string_view bundle_name,
                                          std::string_view display_name) {
    const std::string id = ascii_lower(identifier);
    const std::string bundle = ascii_lower(bundle_name);
    const std::string disp = ascii_lower(display_name);
    const auto find_by_id = [](std::string_view slug) -> std::optional<AppRecipe> {
        for (auto& r : builtin_app_recipes()) {
            if (r.id == slug) return std::move(r);
        }
        return std::nullopt;
    };

    if (contains_any(id, {"org.godotengine"}) || contains_any(bundle, {"godot"}) || contains_any(disp, {"godot"}))
        return find_by_id("godot");
    if (contains_any(id, {"supertux"}) || contains_any(bundle, {"supertux"}) || contains_any(disp, {"supertux"}))
        return find_by_id("supertux");
    if (contains_any(id, {"devilutionx"}) || contains_any(bundle, {"devilutionx"}) || contains_any(disp, {"devilutionx"}))
        return find_by_id("devilutionx");
    if (contains_any(id, {"endless-sky", "endless_sky"}) || contains_any(bundle, {"endless sky", "endless-sky"}) ||
        contains_any(disp, {"endless sky"}))
        return find_by_id("endless-sky");
    if (contains_any(id, {"org.blenderfoundation.blender"}) || contains_any(bundle, {"blender.app"}) || disp == "blender")
        return find_by_id("blender");
    if (contains_any(id, {"ppsspp"}) || contains_any(bundle, {"ppsspp"}) || contains_any(disp, {"ppsspp"}))
        return find_by_id("ppsspp");
    if (contains_any(id, {"org.dolphin-emu"}) || contains_any(bundle, {"dolphin.app"}) || disp == "dolphin")
        return find_by_id("dolphin");
    if (contains_any(id, {"libretro.retroarch"}) || contains_any(bundle, {"retroarch"}) || contains_any(disp, {"retroarch"}))
        return find_by_id("retroarch");
    if (contains_any(id, {"com.microsoft.vscode", "com.vscodium"}) ||
        contains_any(bundle, {"visual studio code", "vscodium"}) || contains_any(disp, {"visual studio code"}))
        return find_by_id("vscode");
    if (contains_any(id, {"md.obsidian"}) || contains_any(bundle, {"obsidian.app"}) || disp == "obsidian")
        return find_by_id("obsidian");
    if (contains_any(id, {"com.google.chrome", "org.chromium.chromium"}) ||
        contains_any(bundle, {"google chrome", "chromium.app"}))
        return find_by_id("chromium");
    if (contains_any(id, {"com.figure53.qlab"}) || contains_any(bundle, {"qlab"}))
        return find_by_id("qlab");
    return std::nullopt;
}

std::vector<std::string> split_launch_args(std::string_view text) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quote = false;
    char quote_char = 0;
    bool token_started = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_quote) {
            if (c == quote_char) {
                in_quote = false;
            } else if (c == '\\' && quote_char == '"' && i + 1 < text.size()) {
                cur.push_back(text[++i]);
            } else {
                cur.push_back(c);
            }
        } else if (c == '"' || c == '\'') {
            in_quote = true;
            quote_char = c;
            token_started = true;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (token_started) {
                out.push_back(std::move(cur));
                cur.clear();
                token_started = false;
            }
        } else {
            cur.push_back(c);
            token_started = true;
        }
    }
    if (token_started) out.push_back(std::move(cur));
    return out;
}

AppProfile read_app_profile(const std::filesystem::path& root, std::string_view bundle_name) {
    AppProfile profile;
    const auto file = profile_path(root, bundle_name);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return profile;
    std::ifstream in(file, std::ios::binary);
    if (!in) return profile;
    std::string line;
    bool seen_header = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (!seen_header) {
            seen_header = true;
            if (line == "alchemy-profile\t1") continue;
        }
        const auto tab1 = line.find('\t');
        if (tab1 == std::string::npos) continue;
        const std::string_view key(line.data(), tab1);
        const std::string_view rest(line.data() + tab1 + 1, line.size() - tab1 - 1);
        if (key == "preset") {
            const auto val = unescape_tsv(rest);
            if (val == "auto" || val == "opengl" || val == "vulkan") profile.preset = val;
        } else if (key == "args") {
            profile.args = unescape_tsv(rest);
        } else if (key == "use_recipe") {
            profile.use_recipe = (rest != "0" && rest != "false");
        } else if (key == "env") {
            const auto tab2 = rest.find('\t');
            if (tab2 != std::string_view::npos) {
                const auto ek = unescape_tsv(rest.substr(0, tab2));
                const auto ev = unescape_tsv(rest.substr(tab2 + 1));
                upsert_env(profile.env, ek, ev);
            }
        }
    }
    profile.customized = true;
    return profile;
}

void write_app_profile(const std::filesystem::path& root, std::string_view bundle_name, const AppProfile& profile) {
    const auto file = profile_path(root, bundle_name);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const auto tmp = std::filesystem::path(file).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot write app profile: " + path_utf8(file));
        const std::string preset =
            (profile.preset == "opengl" || profile.preset == "vulkan") ? profile.preset : "auto";
        out << "alchemy-profile\t1\n";
        out << "preset\t" << escape_tsv(preset) << '\n';
        out << "args\t" << escape_tsv(profile.args) << '\n';
        out << "use_recipe\t" << (profile.use_recipe ? "1" : "0") << '\n';
        for (const auto& [k, v] : profile.env) {
            if (k.empty() || k.find('=') != std::string::npos) continue;
            out << "env\t" << escape_tsv(k) << '\t' << escape_tsv(v) << '\n';
        }
        if (!out) throw std::runtime_error("failed writing app profile: " + path_utf8(file));
    }
    std::filesystem::rename(tmp, file);
}

bool reset_app_profile(const std::filesystem::path& root, std::string_view bundle_name) {
    std::error_code ec;
    return std::filesystem::remove(profile_path(root, bundle_name), ec);
}

EffectiveLaunch resolve_effective_launch(const std::filesystem::path& root,
                                         const InstalledApp& app,
                                         std::optional<std::string_view> preset_override,
                                         std::optional<std::string_view> args_override) {
    EffectiveLaunch out;
    out.recipe = match_app_recipe(app.identifier, app.bundle_name, app.display_name);
    const auto profile = read_app_profile(root, app.bundle_name);

    std::string chosen_preset = profile.preset;
    if (preset_override && !preset_override->empty()) {
        chosen_preset = std::string(*preset_override);
    } else if (!profile.customized && out.recipe && profile.use_recipe && !out.recipe->recommended_preset.empty()) {
        chosen_preset = out.recipe->recommended_preset;
    }
    if (chosen_preset != "opengl" && chosen_preset != "vulkan") chosen_preset = "auto";
    out.preset = chosen_preset;

    // 1. Recipe defaults (if enabled)
    if (out.recipe && profile.use_recipe) {
        for (const auto& [k, v] : out.recipe->default_env) upsert_env(out.env, k, v);
        for (const auto& a : out.recipe->default_args) out.arguments.push_back(a);
    }

    // 2. Preset behavior
    const std::string lower_bundle = ascii_lower(app.bundle_name);
    if (chosen_preset == "opengl") {
        upsert_env(out.env, "SDL_RENDER_DRIVER", "opengl");
        if (lower_bundle.find("supertux") != std::string::npos) {
            out.arguments.push_back("--renderer");
            out.arguments.push_back("opengl");
        }
    } else if (chosen_preset == "vulkan") {
        if (lower_bundle.find("godot") != std::string::npos) {
            out.arguments.push_back("--rendering-driver");
            out.arguments.push_back("vulkan");
        } else if (lower_bundle.find("ppsspp") != std::string::npos &&
                   std::find(out.arguments.begin(), out.arguments.end(), "--graphics=vulkan") == out.arguments.end()) {
            out.arguments.push_back("--graphics=vulkan");
        }
    }

    // 3. Per-app saved env overrides
    for (const auto& [k, v] : profile.env) upsert_env(out.env, k, v);

    // 4. Saved args or per-launch args override
    const std::string_view raw_args = args_override ? *args_override : std::string_view(profile.args);
    for (const auto& a : split_launch_args(raw_args)) out.arguments.push_back(a);

    return out;
}

std::vector<std::string> merge_environment_overrides(
    std::vector<std::string> environment,
    const std::vector<std::pair<std::string, std::string>>& overrides) {
    for (const auto& [key, value] : overrides) {
        if (key.empty()) continue;
        bool updated = false;
        for (auto& entry : environment) {
            if (entry.size() > key.size() && entry.compare(0, key.size(), key) == 0 && entry[key.size()] == '=') {
                entry = key + "=" + value;
                updated = true;
                break;
            }
        }
        if (!updated) environment.push_back(key + "=" + value);
    }
    return environment;
}

bool has_app_shortcut(const std::filesystem::path& root, std::string_view bundle_name) {
    std::error_code ec;
    const auto rec = root / ".alchemy" / "desktop" / utf8_path(std::string(bundle_name) + ".tsv");
    if (!std::filesystem::is_regular_file(rec, ec)) return false;
    std::ifstream in(rec, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("shortcut\t")) {
            const auto sc_path = utf8_path(line.substr(9));
            return std::filesystem::exists(sc_path, ec);
        }
    }
    return false;
}

} // namespace alchemy
