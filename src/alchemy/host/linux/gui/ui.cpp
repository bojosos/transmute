// Linux host backend, area "ui": desktop queries, the frame timer, shell
// hand-offs and spell checking (include/alchemy/host/ui.hpp). The window
// server, monitors() and window_client_size() are in window_server.cpp; the
// run loop's waits in run_loop.cpp; sample_thread_stack in sample.cpp.
//
// - Idle time is the X ScreenSaver extension's; the keyboard kind follows
//   the XKB layout (_XKB_RULES_NAMES): jp is JIS, us ANSI, others ISO.
// - Appearance and accessibility come from the desktop's GSettings where its
//   schemas are installed (GIO loaded at run time): org.gnome.desktop.interface
//   color-scheme, gtk-theme and enable-animations; org.gnome.desktop.a11y
//   interface high-contrast and applications screen-reader-enabled. GTK_THEME
//   overrides the theme; without GSettings, GTK 3's settings.ini answers;
//   without either, the defaults (light, animations on, no high contrast, no
//   screen reader).
// - The desktop picture is org.gnome.desktop.background's picture-uri (or
//   picture-uri-dark in dark appearance) when it names a file; setting it
//   writes picture-uri and picture-uri-dark through GSettings when writable.
// - Revealing asks the desktop's file manager to show and select the items
//   (org.freedesktop.FileManager1.ShowItems on the session bus); without
//   one, xdg-open opens their folders. Opening hands the target to xdg-open.
// - Spelling is Hunspell's (libhunspell-1.7.so.0, loaded at run time), with
//   the dictionaries in /usr/share/hunspell (apt install hunspell-en-us ...).
//   Without the library there are no languages.
// - Native dialogs: run_file_dialog tries org.freedesktop.portal.FileChooser
//   over libsystemd's sd-bus (loaded at run time) and falls back to GTK 3's
//   GtkFileChooserNative / GtkFileChooserDialog (libgtk-3.so.0, loaded at run
//   time); show_alert uses GTK 3's GtkMessageDialog. Cloaked or headless runs
//   refuse modal dialogs immediately with Error::unsupported.
#include "alchemy/host/linux/gui/x11.hpp"
#include "alchemy/host/linux/linux.hpp"
#include "alchemy/host/ui.hpp"

#include <xcb/screensaver.h>

#include <dlfcn.h>
#include <poll.h>
#include <spawn.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <type_traits>
#include <vector>

extern char** environ;

namespace alchemy::host::ui {

namespace {

std::string environment(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

// ---- GTK settings ----
// The [Settings] keys of GTK 3's settings.ini (the desktop writes them).
std::map<std::string, std::string> gtk_settings() {
    std::map<std::string, std::string> values;
    auto base = environment("XDG_CONFIG_HOME");
    if (base.empty()) base = environment("HOME").empty() ? std::string() : environment("HOME") + "/.config";
    if (base.empty()) return values;
    std::ifstream file(base + "/gtk-3.0/settings.ini");
    std::string line;
    while (std::getline(file, line)) {
        const auto equals = line.find('=');
        if (equals == std::string::npos || line.empty() || line[0] == '#' || line[0] == '[') continue;
        const auto trim = [](std::string text) {
            const auto first = text.find_first_not_of(" \t\r");
            const auto last = text.find_last_not_of(" \t\r");
            return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
        };
        values[trim(line.substr(0, equals))] = trim(line.substr(equals + 1));
    }
    return values;
}

bool truthy(const std::string& value) { return value == "1" || value == "true" || value == "TRUE"; }

// ---- GIO (GSettings and GDBus), loaded at run time ----
struct Gio {
    using Source = void;
    using Schema = void;
    using Object = void;
    using Variant = void;
    struct Error { std::uint32_t domain; int code; char* message; };
    Source* (*schema_source_default)() = nullptr;
    Schema* (*schema_lookup)(Source*, const char*, int) = nullptr;
    int (*schema_has_key)(Schema*, const char*) = nullptr;
    void (*schema_unref)(Schema*) = nullptr;
    Object* (*settings_new)(const char*) = nullptr;
    int (*get_boolean)(Object*, const char*) = nullptr;
    char* (*get_string)(Object*, const char*) = nullptr;
    int (*is_writable)(Object*, const char*) = nullptr;
    int (*set_string)(Object*, const char*, const char*) = nullptr;
    void (*settings_sync)() = nullptr;
    void (*free)(void*) = nullptr;
    void (*object_unref)(Object*) = nullptr;
    Object* (*bus_get_sync)(int, void*, Error**) = nullptr;
    Variant* (*call_sync)(Object*, const char*, const char*, const char*, const char*, Variant*, const void*, int, int, void*, Error**) = nullptr;
    Variant* (*variant_new)(const char*, ...) = nullptr;
    void (*variant_unref)(Variant*) = nullptr;
    void (*error_free)(Error*) = nullptr;
    char* (*filename_to_uri)(const char*, const char*, Error**) = nullptr;
    char* (*filename_from_uri)(const char*, char**, Error**) = nullptr;
};

const Gio* gio() {
    static const Gio* const api = []() -> const Gio* {
        void* library = dlopen("libgio-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!library) return nullptr;
        auto* loaded = new Gio;
        const auto bind = [&](auto& slot, const char* name) { slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(library, name)); return slot != nullptr; };
        if (!bind(loaded->schema_source_default, "g_settings_schema_source_get_default") || !bind(loaded->schema_lookup, "g_settings_schema_source_lookup") ||
            !bind(loaded->schema_has_key, "g_settings_schema_has_key") || !bind(loaded->schema_unref, "g_settings_schema_unref") ||
            !bind(loaded->settings_new, "g_settings_new") || !bind(loaded->get_boolean, "g_settings_get_boolean") ||
            !bind(loaded->get_string, "g_settings_get_string") || !bind(loaded->free, "g_free") || !bind(loaded->object_unref, "g_object_unref") ||
            !bind(loaded->bus_get_sync, "g_bus_get_sync") || !bind(loaded->call_sync, "g_dbus_connection_call_sync") ||
            !bind(loaded->variant_new, "g_variant_new") || !bind(loaded->variant_unref, "g_variant_unref") ||
            !bind(loaded->error_free, "g_error_free") || !bind(loaded->filename_to_uri, "g_filename_to_uri") ||
            !bind(loaded->filename_from_uri, "g_filename_from_uri")) {
            delete loaded;
            return nullptr;
        }
        // Optional write helpers for set_desktop_picture.
        bind(loaded->is_writable, "g_settings_is_writable");
        bind(loaded->set_string, "g_settings_set_string");
        bind(loaded->settings_sync, "g_settings_sync");
        return loaded;
    }();
    return api;
}

// A GSettings key, when the desktop installs its schema (g_settings_new
// aborts on an unknown schema or key, so both are looked up first).
template <class T, class Read>
std::optional<T> gsetting(const char* schema_id, const char* key, Read read) {
    const auto* g = gio();
    if (!g) return std::nullopt;
    auto* source = g->schema_source_default();
    auto* schema = source ? g->schema_lookup(source, schema_id, 1) : nullptr;
    if (!schema) return std::nullopt;
    const bool has = g->schema_has_key(schema, key) != 0;
    g->schema_unref(schema);
    if (!has) return std::nullopt;
    auto* settings = g->settings_new(schema_id);
    if (!settings) return std::nullopt;
    std::optional<T> value = read(*g, settings);
    g->object_unref(settings);
    return value;
}
std::optional<bool> gsetting_bool(const char* schema_id, const char* key) {
    return gsetting<bool>(schema_id, key, [key](const Gio& g, void* settings) { return g.get_boolean(settings, key) != 0; });
}
std::optional<std::string> gsetting_string(const char* schema_id, const char* key) {
    return gsetting<std::string>(schema_id, key, [key](const Gio& g, void* settings) {
        char* text = g.get_string(settings, key);
        std::string value = text ? text : "";
        g.free(text);
        return value;
    });
}

std::string theme_name() {
    if (auto theme = environment("GTK_THEME"); !theme.empty()) return theme;
    if (auto theme = gsetting_string("org.gnome.desktop.interface", "gtk-theme"); theme && !theme->empty()) return *theme;
    const auto settings = gtk_settings();
    const auto it = settings.find("gtk-theme-name");
    return it == settings.end() ? std::string() : it->second;
}

// ---- launching helpers (detached: nobody waits for the desktop's tools) ----
Status launch(const std::vector<std::string>& arguments) {
    std::vector<char*> argv;
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    pid_t child = 0;
    const int error = posix_spawnp(&child, argv[0], nullptr, nullptr, argv.data(), environ);
    if (error) return error == ENOENT ? Error::not_found : Error::io;
    std::thread([child] {
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }).detach();
    return {};
}

// ---- Hunspell ----
struct Hunspell;
struct HunspellApi {
    Hunspell* (*create)(const char* affix, const char* dictionary) = nullptr;
    int (*spell)(Hunspell*, const char* word) = nullptr;
    int (*suggest)(Hunspell*, char*** list, const char* word) = nullptr;
    void (*free_list)(Hunspell*, char*** list, int count) = nullptr;
    char* (*encoding)(Hunspell*) = nullptr;
};

const HunspellApi* hunspell() {
    static const HunspellApi* const api = []() -> const HunspellApi* {
        void* library = nullptr;
        for (const char* name : {"libhunspell-1.7.so.0", "libhunspell-1.6.so.0", "libhunspell.so"})
            if ((library = dlopen(name, RTLD_NOW | RTLD_LOCAL))) break;
        if (!library) return nullptr;
        auto* loaded = new HunspellApi;
        loaded->create = reinterpret_cast<decltype(loaded->create)>(dlsym(library, "Hunspell_create"));
        loaded->spell = reinterpret_cast<decltype(loaded->spell)>(dlsym(library, "Hunspell_spell"));
        loaded->suggest = reinterpret_cast<decltype(loaded->suggest)>(dlsym(library, "Hunspell_suggest"));
        loaded->free_list = reinterpret_cast<decltype(loaded->free_list)>(dlsym(library, "Hunspell_free_list"));
        loaded->encoding = reinterpret_cast<decltype(loaded->encoding)>(dlsym(library, "Hunspell_get_dic_encoding"));
        if (!loaded->create || !loaded->spell || !loaded->suggest || !loaded->free_list || !loaded->encoding) return nullptr;
        return loaded;
    }();
    return api;
}

constexpr const char* kDictionaries = "/usr/share/hunspell";

// "en-US" for en_US.dic beside en_US.aff.
std::vector<std::string> dictionary_languages() {
    std::set<std::string> found;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kDictionaries, error)) {
        const auto path = entry.path();
        if (path.extension() != ".dic") continue;
        auto affix = path;
        affix.replace_extension(".aff");
        if (!std::filesystem::exists(affix, error)) continue;
        auto tag = path.stem().string();
        std::replace(tag.begin(), tag.end(), '_', '-');
        found.insert(tag);
    }
    return {found.begin(), found.end()};
}

struct Speller {
    Hunspell* handle{};
    bool utf8{};
};

// One speller per language, made on first use (never freed: they live for the process).
const Speller* speller(std::string_view language) {
    static std::mutex mutex;
    static auto* spellers = new std::map<std::string, Speller, std::less<>>;
    const auto* api = hunspell();
    if (!api) return nullptr;
    std::lock_guard lock(mutex);
    if (const auto it = spellers->find(language); it != spellers->end()) return it->second.handle ? &it->second : nullptr;
    std::string stem(language);
    std::replace(stem.begin(), stem.end(), '-', '_');
    Speller made;
    const auto base = std::string(kDictionaries) + "/" + stem;
    std::error_code error;
    if (stem.find('/') == std::string::npos && std::filesystem::exists(base + ".dic", error) && std::filesystem::exists(base + ".aff", error)) {
        made.handle = api->create((base + ".aff").c_str(), (base + ".dic").c_str());
        if (made.handle) {
            const char* encoding = api->encoding(made.handle);
            made.utf8 = encoding && (std::strcmp(encoding, "UTF-8") == 0 || std::strcmp(encoding, "utf-8") == 0);
        }
    }
    auto& slot = (*spellers)[std::string(language)] = made;
    return slot.handle ? &slot : nullptr;
}

// UTF-16 to the dictionary's encoding (UTF-8, else Latin-1 with '?' past it).
std::string encode(const Speller& speller, std::u16string_view word) {
    std::string out;
    for (std::size_t i = 0; i < word.size(); ++i) {
        char32_t c = word[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < word.size() && word[i + 1] >= 0xdc00 && word[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (word[++i] - 0xdc00);
        if (!speller.utf8) {
            out += c < 0x100 ? static_cast<char>(c) : '?';
        } else if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xc0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xe0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3f));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        }
    }
    return out;
}

std::u16string decode(const Speller& speller, const char* text) {
    std::u16string out;
    for (const auto* p = reinterpret_cast<const unsigned char*>(text); *p;) {
        char32_t c = *p++;
        if (speller.utf8 && c >= 0xc0) {
            const int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
            c &= extra == 3 ? 0x07 : extra == 2 ? 0x0f : 0x1f;
            for (int k = 0; k < extra && (*p & 0xc0) == 0x80; ++k) c = (c << 6) | (*p++ & 0x3f);
        }
        if (c >= 0x10000) {
            out += static_cast<char16_t>(0xd800 + ((c - 0x10000) >> 10));
            out += static_cast<char16_t>(0xdc00 + ((c - 0x10000) & 0x3ff));
        } else {
            out += static_cast<char16_t>(c);
        }
    }
    return out;
}

// Word characters: letters (anything past ASCII counts) and inner apostrophes.
bool word_character(char16_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c >= 0xc0 || c == u'\'' || c == 0x2019;
}

} // namespace

// ---- desktop queries ----
Result<std::uint32_t> idle_ms() {
    linux_gui::AnyConnection any;
    if (!any.connection) return Error::unsupported;
    const auto* extension = xcb_get_extension_data(any.connection, &xcb_screensaver_id);
    if (!extension || !extension->present) return Error::unsupported;
    auto* reply = xcb_screensaver_query_info_reply(any.connection, xcb_screensaver_query_info(any.connection, any.screen->root), nullptr);
    if (!reply) return Error::unsupported;
    const std::uint32_t idle = reply->ms_since_user_input;
    std::free(reply);
    return idle;
}

Result<KeyboardKind> keyboard_kind() {
    linux_gui::AnyConnection any;
    std::string layout;
    if (any.connection) {
        static constexpr char name[] = "_XKB_RULES_NAMES";
        if (auto* atom = xcb_intern_atom_reply(any.connection, xcb_intern_atom(any.connection, 1, sizeof(name) - 1, name), nullptr)) {
            if (atom->atom != XCB_NONE)
                if (auto* reply = xcb_get_property_reply(
                        any.connection, xcb_get_property(any.connection, 0, any.screen->root, atom->atom, XCB_ATOM_STRING, 0, 1024), nullptr)) {
                    // rules \0 model \0 layout \0 variant \0 options
                    const auto* data = static_cast<const char*>(xcb_get_property_value(reply));
                    const std::string all(data, static_cast<std::size_t>(xcb_get_property_value_length(reply)));
                    std::size_t at = 0;
                    for (int field = 0; field < 2 && at != std::string::npos; ++field) at = all.find('\0', at) + 1;
                    if (at != std::string::npos && at < all.size()) layout = all.substr(at, all.find('\0', at) - at);
                    std::free(reply);
                }
            std::free(atom);
        }
    }
    if (layout.empty()) return KeyboardKind::ansi;   // no X keyboard: the common case
    layout = layout.substr(0, layout.find(','));     // the first (active by default) layout
    if (layout == "jp") return KeyboardKind::jis;
    if (layout == "us" || layout == "cn" || layout == "kr" || layout == "th" || layout == "il") return KeyboardKind::ansi;
    return KeyboardKind::iso;
}

Result<bool> reduce_motion() {
    if (const auto animations = gsetting_bool("org.gnome.desktop.interface", "enable-animations")) return !*animations;
    const auto settings = gtk_settings();
    const auto it = settings.find("gtk-enable-animations");
    return it != settings.end() && !truthy(it->second);
}

Result<bool> high_contrast() {
    if (gsetting_bool("org.gnome.desktop.a11y.interface", "high-contrast").value_or(false)) return true;
    const auto theme = theme_name();
    return theme.find("HighContrast") != std::string::npos || theme.find("high-contrast") != std::string::npos;
}

Result<bool> screen_reader() {
    return gsetting_bool("org.gnome.desktop.a11y.applications", "screen-reader-enabled").value_or(false);
}

Result<bool> dark_appearance() {
    const auto theme = theme_name();
    if (theme.find(":dark") != std::string::npos || theme.find("-dark") != std::string::npos || theme.find("-Dark") != std::string::npos)
        return true;
    if (environment("GTK_THEME").empty())
        if (const auto scheme = gsetting_string("org.gnome.desktop.interface", "color-scheme")) {
            if (*scheme == "prefer-dark") return true;
            if (*scheme == "prefer-light") return false;
        }
    const auto settings = gtk_settings();
    const auto it = settings.find("gtk-application-prefer-dark-theme");
    return it != settings.end() && truthy(it->second);
}

Result<std::array<std::uint8_t, 3>> pixel_under_pointer() {
    linux_gui::AnyConnection any;
    if (!any.connection) return Error::unsupported;
    auto* pointer = xcb_query_pointer_reply(any.connection, xcb_query_pointer(any.connection, any.screen->root), nullptr);
    if (!pointer) return Error::unsupported;
    const auto x = pointer->root_x, y = pointer->root_y;
    std::free(pointer);
    auto* image = xcb_get_image_reply(
        any.connection, xcb_get_image(any.connection, XCB_IMAGE_FORMAT_Z_PIXMAP, any.screen->root, x, y, 1, 1, ~0u), nullptr);
    if (!image) return Error::unsupported;
    std::array<std::uint8_t, 3> rgb{};
    if (xcb_get_image_data_length(image) >= 4 && image->depth >= 24) {
        const auto* bgrx = xcb_get_image_data(image);   // TrueColor 24/32: BGRX on little-endian hosts
        rgb = {bgrx[2], bgrx[1], bgrx[0]};
    }
    std::free(image);
    return rgb;
}

// ---- the shell ----
Status shell_open(std::string_view target, std::string_view verb, std::string_view) {
    if (target.empty()) return Error::invalid_argument;
    if (!verb.empty() && verb != "open") return Error::unsupported;   // xdg-open only opens
    return launch({"xdg-open", std::string(target)});
}

namespace {
// The desktop's file manager shows and selects `paths`
// (org.freedesktop.FileManager1.ShowItems); false when there is none.
bool show_items(std::span<const std::string> paths) {
    const auto* g = gio();
    if (!g || paths.empty()) return false;
    Gio::Error* error = nullptr;
    auto* bus = g->bus_get_sync(2 /* G_BUS_TYPE_SESSION */, nullptr, &error);
    if (!bus) {
        if (error) g->error_free(error);
        return false;
    }
    std::vector<char*> uris;
    for (const auto& path : paths) {
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(path, ec);
        if (ec) continue;
        if (char* uri = g->filename_to_uri(absolute.string().c_str(), nullptr, nullptr)) uris.push_back(uri);
    }
    if (uris.empty()) {
        g->object_unref(bus);
        return false;
    }
    uris.push_back(nullptr);
    // (^ass): the URIs and an empty startup id. The call waits up to 2 s for the file manager.
    auto* reply = g->call_sync(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems",
                               g->variant_new("(^ass)", uris.data(), ""), nullptr, 0, 2000, nullptr, &error);
    for (auto* uri : uris) g->free(uri);
    g->object_unref(bus);
    if (!reply) {
        if (error) g->error_free(error);
        return false;
    }
    g->variant_unref(reply);
    return true;
}
} // namespace

Status reveal_file(std::string_view path) {
    if (path.empty()) return Error::invalid_argument;
    const std::string one[] = {std::string(path)};
    if (show_items(one)) return {};
    const auto folder = std::filesystem::path(std::string(path)).parent_path();
    return launch({"xdg-open", folder.empty() ? std::string(".") : folder.string()});
}

Status reveal_files(std::span<const std::string> paths) {
    if (show_items(paths)) return {};
    std::set<std::string> folders;
    for (const auto& path : paths) {
        const auto folder = std::filesystem::path(path).parent_path().string();
        if (folders.insert(folder).second)
            if (const auto opened = launch({"xdg-open", folder.empty() ? std::string(".") : folder}); !opened) return opened;
    }
    return {};
}

void add_recent_document(std::string_view) {}

// The desktop background's picture file (GSettings), in dark appearance its
// dark variant where set; "" when there is none or it is not a file.
Result<std::string> desktop_picture() {
    const auto* g = gio();
    std::optional<std::string> uri;
    if (dark_appearance().value_or(false)) uri = gsetting_string("org.gnome.desktop.background", "picture-uri-dark");
    if (!uri || uri->empty()) uri = gsetting_string("org.gnome.desktop.background", "picture-uri");
    if (!g || !uri || uri->empty()) return std::string();
    char* path = g->filename_from_uri(uri->c_str(), nullptr, nullptr);
    std::string result = path ? path : "";
    g->free(path);
    return result;
}
Status set_desktop_picture(std::string_view path) {
    const auto* g = gio();
    if (!g || !g->is_writable || !g->set_string) return Error::unsupported;
    std::string uri;
    if (!path.empty()) {
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(std::string(path), ec);
        if (ec) return Error::invalid_argument;
        Gio::Error* error = nullptr;
        char* converted = g->filename_to_uri(absolute.string().c_str(), nullptr, &error);
        if (!converted) {
            if (error) g->error_free(error);
            return Error::invalid_argument;
        }
        uri = converted;
        g->free(converted);
    }
    auto* source = g->schema_source_default();
    auto* schema = source ? g->schema_lookup(source, "org.gnome.desktop.background", 1) : nullptr;
    if (!schema) return Error::unsupported;
    const bool has_light = g->schema_has_key(schema, "picture-uri") != 0;
    const bool has_dark = g->schema_has_key(schema, "picture-uri-dark") != 0;
    g->schema_unref(schema);
    if (!has_light && !has_dark) return Error::unsupported;
    auto* settings = g->settings_new("org.gnome.desktop.background");
    if (!settings) return Error::unsupported;
    bool wrote = false;
    if (has_light && g->is_writable(settings, "picture-uri"))
        wrote = (g->set_string(settings, "picture-uri", uri.c_str()) != 0) || wrote;
    if (has_dark && g->is_writable(settings, "picture-uri-dark"))
        wrote = (g->set_string(settings, "picture-uri-dark", uri.c_str()) != 0) || wrote;
    if (wrote && g->settings_sync) g->settings_sync();
    g->object_unref(settings);
    return wrote ? Status{} : Status{Error::unsupported};
}

// ---- the frame timer: a timerfd ----
Result<FrameTimer> FrameTimer::create() {
    const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0) return Error::no_memory;
    FrameTimer timer;
    timer.handle_ = OwnedHandle(linux_backend::handle_of(fd));
    return timer;
}
FrameTimer::FrameTimer() = default;
FrameTimer::FrameTimer(FrameTimer&&) noexcept = default;
FrameTimer& FrameTimer::operator=(FrameTimer&&) noexcept = default;
FrameTimer::~FrameTimer() = default;

Status FrameTimer::wait(std::uint64_t delay_ns, std::uint32_t limit_ms) {
    if (!handle_) return Error::invalid_argument;
    const int fd = linux_backend::fd_of(handle_.get());
    itimerspec spec{};
    const auto delay = std::max<std::uint64_t>(delay_ns, 1);
    spec.it_value.tv_sec = static_cast<time_t>(delay / 1'000'000'000);
    spec.it_value.tv_nsec = static_cast<long>(delay % 1'000'000'000);
    if (timerfd_settime(fd, 0, &spec, nullptr) != 0) return Error::io;
    pollfd entry{fd, POLLIN, 0};
    int ready = 0;
    while ((ready = ::poll(&entry, 1, static_cast<int>(std::min<std::uint32_t>(limit_ms, 0x7fffffff)))) < 0 && errno == EINTR) {
    }
    std::uint64_t expirations = 0;
    static_cast<void>(::read(fd, &expirations, sizeof(expirations)));
    const itimerspec off{};
    timerfd_settime(fd, 0, &off, nullptr);
    return {};
}

// ---- dialogs ----
namespace {

bool is_cloaked() {
    const auto value = environment("ALCHEMY_GUI_CLOAK");
    return !value.empty() && value != "0";
}

bool has_display() {
    return !environment("DISPLAY").empty() || !environment("WAYLAND_DISPLAY").empty();
}

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::optional<std::string> file_uri_to_path(std::string_view uri) {
    constexpr std::string_view prefix = "file://";
    if (uri.size() <= prefix.size()) return std::nullopt;
    for (std::size_t i = 0; i < prefix.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(uri[i])) != prefix[i]) return std::nullopt;
    const std::string_view rest = uri.substr(prefix.size());
    const std::size_t slash = rest.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    const std::string_view encoded = rest.substr(slash);
    std::string decoded;
    decoded.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = hex_nibble(encoded[i + 1]);
            const int lo = hex_nibble(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(encoded[i]);
    }
    return decoded;
}

std::string clean_extension(std::string_view ext) {
    while (!ext.empty() && ext.front() == '.') ext.remove_prefix(1);
    return std::string(ext);
}

// ---- sd-bus (libsystemd.so.0, loaded at run time) for xdg-desktop-portal ----
struct BusError {
    const char* name = nullptr;
    const char* message = nullptr;
    int need_free = 0;
};

struct SdBusApi {
    int (*open_user)(void** bus) = nullptr;
    void* (*flush_close_unref)(void* bus) = nullptr;
    void* (*unref)(void* bus) = nullptr;
    int (*get_unique_name)(void* bus, const char** unique) = nullptr;
    int (*call_method)(void* bus, const char* destination, const char* path, const char* interface, const char* member,
                       BusError* error, void** reply, const char* types, ...) = nullptr;
    int (*call)(void* bus, void* message, std::uint64_t usec, BusError* error, void** reply) = nullptr;
    int (*message_new_method_call)(void* bus, void** message, const char* destination, const char* path,
                                   const char* interface, const char* member) = nullptr;
    int (*message_append_basic)(void* message, char type, const void* value) = nullptr;
    int (*message_append_array)(void* message, char type, const void* ptr, std::size_t size) = nullptr;
    int (*message_open_container)(void* message, char type, const char* contents) = nullptr;
    int (*message_close_container)(void* message) = nullptr;
    int (*message_read_basic)(void* message, char type, void* value) = nullptr;
    int (*message_enter_container)(void* message, char type, const char* contents) = nullptr;
    int (*message_exit_container)(void* message) = nullptr;
    int (*message_skip)(void* message, const char* types) = nullptr;
    void* (*message_unref)(void* message) = nullptr;
    void (*error_free)(BusError* error) = nullptr;
    int (*match_signal)(void* bus, void** slot, const char* sender, const char* path, const char* interface, const char* member,
                        int (*callback)(void* message, void* userdata, BusError* error), void* userdata) = nullptr;
    void* (*slot_unref)(void* slot) = nullptr;
    int (*process)(void* bus, void** reply) = nullptr;
    int (*wait)(void* bus, std::uint64_t timeout_usec) = nullptr;
};

const SdBusApi* sd_bus() noexcept {
    static const SdBusApi* const api = []() -> const SdBusApi* {
        void* library = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!library) return nullptr;
        auto* loaded = new SdBusApi;
        const auto bind = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(library, name));
            return slot != nullptr;
        };
        if (!bind(loaded->open_user, "sd_bus_open_user") || !bind(loaded->unref, "sd_bus_unref") ||
            !bind(loaded->get_unique_name, "sd_bus_get_unique_name") || !bind(loaded->call_method, "sd_bus_call_method") ||
            !bind(loaded->call, "sd_bus_call") || !bind(loaded->message_new_method_call, "sd_bus_message_new_method_call") ||
            !bind(loaded->message_append_basic, "sd_bus_message_append_basic") ||
            !bind(loaded->message_append_array, "sd_bus_message_append_array") ||
            !bind(loaded->message_open_container, "sd_bus_message_open_container") ||
            !bind(loaded->message_close_container, "sd_bus_message_close_container") ||
            !bind(loaded->message_read_basic, "sd_bus_message_read_basic") ||
            !bind(loaded->message_enter_container, "sd_bus_message_enter_container") ||
            !bind(loaded->message_exit_container, "sd_bus_message_exit_container") ||
            !bind(loaded->message_skip, "sd_bus_message_skip") || !bind(loaded->message_unref, "sd_bus_message_unref") ||
            !bind(loaded->error_free, "sd_bus_error_free") || !bind(loaded->match_signal, "sd_bus_match_signal") ||
            !bind(loaded->slot_unref, "sd_bus_slot_unref") || !bind(loaded->process, "sd_bus_process") ||
            !bind(loaded->wait, "sd_bus_wait")) {
            delete loaded;
            return nullptr;
        }
        bind(loaded->flush_close_unref, "sd_bus_flush_close_unref");
        return loaded;
    }();
    return api;
}

bool portal_desktop_available(const SdBusApi& api, void* bus) {
    static constexpr const char* kPortal = "org.freedesktop.portal.Desktop";
    BusError error;
    void* reply = nullptr;
    bool available = false;
    if (api.call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                        &error, &reply, "s", kPortal) >= 0 && reply) {
        int owned = 0;
        if (api.message_read_basic(reply, 'b', &owned) >= 0 && owned) available = true;
    }
    if (reply) api.message_unref(reply);
    api.error_free(&error);
    if (available) return true;
    reply = nullptr;
    error = {};
    if (api.call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListActivatableNames",
                        &error, &reply, "") >= 0 && reply) {
        if (api.message_enter_container(reply, 'a', "s") >= 0) {
            const char* name = nullptr;
            while (api.message_read_basic(reply, 's', &name) > 0) {
                if (name && std::strcmp(name, kPortal) == 0) {
                    available = true;
                    break;
                }
            }
            api.message_exit_container(reply);
        }
    }
    if (reply) api.message_unref(reply);
    api.error_free(&error);
    return available;
}

// Runs org.freedesktop.portal.FileChooser (OpenFile / SaveFile). Returns
// std::nullopt when no portal is available so the caller falls back to GTK 3.
std::optional<Result<std::optional<std::vector<std::string>>>> portal_file_dialog(const FileDialog& dialog) {
    const auto* api = sd_bus();
    if (!api) return std::nullopt;
    void* bus = nullptr;
    if (api->open_user(&bus) < 0 || !bus) return std::nullopt;
    struct CloseBus {
        const SdBusApi* api;
        void* bus;
        ~CloseBus() {
            if (!bus) return;
            if (api->flush_close_unref) api->flush_close_unref(bus);
            else api->unref(bus);
        }
    } close_bus{api, bus};
    if (!portal_desktop_available(*api, bus)) return std::nullopt;

    const char* unique_name = nullptr;
    if (api->get_unique_name(bus, &unique_name) < 0 || !unique_name || !*unique_name) return std::nullopt;
    std::string sender(unique_name);
    if (!sender.empty() && sender.front() == ':') sender.erase(sender.begin());
    std::replace(sender.begin(), sender.end(), '.', '_');
    static std::atomic<std::uint64_t> counter{0};
    const std::string token = "alchemy_" + std::to_string(static_cast<unsigned long long>(::getpid())) + "_" +
                              std::to_string(++counter);
    const std::string expected_path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

    struct PortalResponse {
        const SdBusApi* api{};
        bool done{};
        std::uint32_t code{2};
        std::vector<std::string> paths;
    };
    PortalResponse response;
    response.api = api;

    const auto on_response = [](void* msg, void* userdata, BusError*) -> int {
        auto& state = *static_cast<PortalResponse*>(userdata);
        const auto& b = *state.api;
        std::uint32_t code = 2;
        if (b.message_read_basic(msg, 'u', &code) >= 0) {
            state.code = code;
            if (code == 0 && b.message_enter_container(msg, 'a', "{sv}") >= 0) {
                while (b.message_enter_container(msg, 'e', "sv") > 0) {
                    const char* key = nullptr;
                    if (b.message_read_basic(msg, 's', &key) > 0 && key && std::strcmp(key, "uris") == 0) {
                        if (b.message_enter_container(msg, 'v', "as") >= 0) {
                            if (b.message_enter_container(msg, 'a', "s") >= 0) {
                                const char* uri = nullptr;
                                while (b.message_read_basic(msg, 's', &uri) > 0) {
                                    if (!uri) continue;
                                    if (auto path = file_uri_to_path(uri)) state.paths.push_back(std::move(*path));
                                }
                                b.message_exit_container(msg);
                            }
                            b.message_exit_container(msg);
                        }
                    } else {
                        b.message_skip(msg, "v");
                    }
                    b.message_exit_container(msg);
                }
                b.message_exit_container(msg);
            }
        }
        state.done = true;
        return 0;
    };

    void* slot = nullptr;
    if (api->match_signal(bus, &slot, "org.freedesktop.portal.Desktop", expected_path.c_str(),
                          "org.freedesktop.portal.Request", "Response", on_response, &response) < 0)
        return std::nullopt;
    struct FreeSlot {
        const SdBusApi* api;
        void** slot;
        ~FreeSlot() { if (*slot) api->slot_unref(*slot); }
    } free_slot{api, &slot};

    void* msg = nullptr;
    if (api->message_new_method_call(bus, &msg, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                     "org.freedesktop.portal.FileChooser", dialog.save ? "SaveFile" : "OpenFile") < 0 || !msg)
        return std::nullopt;
    struct FreeMsg {
        const SdBusApi* api;
        void* msg;
        ~FreeMsg() { if (msg) api->message_unref(msg); }
    } free_msg{api, msg};

    std::string parent_window;
    if (dialog.owner != 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "x11:%llx", static_cast<unsigned long long>(dialog.owner));
        parent_window = buf;
    }
    const std::string title = dialog.title.empty() ? (dialog.save ? "Save" : "Open") : dialog.title;

    const auto append_kv_string = [&](const char* key, const std::string& val) -> bool {
        return api->message_open_container(msg, 'e', "sv") >= 0 &&
               api->message_append_basic(msg, 's', key) >= 0 &&
               api->message_open_container(msg, 'v', "s") >= 0 &&
               api->message_append_basic(msg, 's', val.c_str()) >= 0 &&
               api->message_close_container(msg) >= 0 &&
               api->message_close_container(msg) >= 0;
    };
    const auto append_kv_bool = [&](const char* key, bool val) -> bool {
        const int flag = val ? 1 : 0;
        return api->message_open_container(msg, 'e', "sv") >= 0 &&
               api->message_append_basic(msg, 's', key) >= 0 &&
               api->message_open_container(msg, 'v', "b") >= 0 &&
               api->message_append_basic(msg, 'b', &flag) >= 0 &&
               api->message_close_container(msg) >= 0 &&
               api->message_close_container(msg) >= 0;
    };

    bool ok = api->message_append_basic(msg, 's', parent_window.c_str()) >= 0 &&
              api->message_append_basic(msg, 's', title.c_str()) >= 0 &&
              api->message_open_container(msg, 'a', "{sv}") >= 0 &&
              append_kv_string("handle_token", token) &&
              append_kv_bool("modal", true);
    if (ok && !dialog.ok_label.empty()) ok = append_kv_string("accept_label", dialog.ok_label);
    if (ok && !dialog.save && dialog.multiple) ok = append_kv_bool("multiple", true);
    if (ok && !dialog.save && dialog.folders) ok = append_kv_bool("directory", true);
    if (ok && dialog.save && !dialog.name.empty()) ok = append_kv_string("current_name", dialog.name);
    if (ok && !dialog.directory.empty()) {
        ok = api->message_open_container(msg, 'e', "sv") >= 0 &&
             api->message_append_basic(msg, 's', "current_folder") >= 0 &&
             api->message_open_container(msg, 'v', "ay") >= 0 &&
             api->message_append_array(msg, 'y', dialog.directory.c_str(), dialog.directory.size() + 1) >= 0 &&
             api->message_close_container(msg) >= 0 &&
             api->message_close_container(msg) >= 0;
    }
    if (ok && !dialog.extensions.empty()) {
        ok = api->message_open_container(msg, 'e', "sv") >= 0 &&
             api->message_append_basic(msg, 's', "filters") >= 0 &&
             api->message_open_container(msg, 'v', "a(sa(us))") >= 0 &&
             api->message_open_container(msg, 'a', "(sa(us))") >= 0;
        if (ok) {
            ok = api->message_open_container(msg, 'r', "sa(us)") >= 0 &&
                 api->message_append_basic(msg, 's', "Supported files") >= 0 &&
                 api->message_open_container(msg, 'a', "(us)") >= 0;
            for (const auto& ext : dialog.extensions) {
                if (!ok) break;
                const std::string cleaned = clean_extension(ext);
                if (cleaned.empty()) continue;
                const std::string pattern = "*." + cleaned;
                const std::uint32_t glob = 0;
                ok = api->message_open_container(msg, 'r', "us") >= 0 &&
                     api->message_append_basic(msg, 'u', &glob) >= 0 &&
                     api->message_append_basic(msg, 's', pattern.c_str()) >= 0 &&
                     api->message_close_container(msg) >= 0;
            }
            if (ok) ok = api->message_close_container(msg) >= 0 && api->message_close_container(msg) >= 0;
        }
        if (ok && dialog.allow_other_types) {
            const std::uint32_t glob = 0;
            ok = api->message_open_container(msg, 'r', "sa(us)") >= 0 &&
                 api->message_append_basic(msg, 's', "All files") >= 0 &&
                 api->message_open_container(msg, 'a', "(us)") >= 0 &&
                 api->message_open_container(msg, 'r', "us") >= 0 &&
                 api->message_append_basic(msg, 'u', &glob) >= 0 &&
                 api->message_append_basic(msg, 's', "*") >= 0 &&
                 api->message_close_container(msg) >= 0 &&
                 api->message_close_container(msg) >= 0 &&
                 api->message_close_container(msg) >= 0;
        }
        if (ok) ok = api->message_close_container(msg) >= 0 && api->message_close_container(msg) >= 0 && api->message_close_container(msg) >= 0;
    }
    if (ok) ok = api->message_close_container(msg) >= 0;
    if (!ok) return std::nullopt;

    BusError error;
    void* reply = nullptr;
    const int called = api->call(bus, msg, 5'000'000ULL, &error, &reply);
    api->error_free(&error);
    if (called < 0 || !reply) {
        if (reply) api->message_unref(reply);
        return std::nullopt;
    }
    const char* actual_path = nullptr;
    if (api->message_read_basic(reply, 'o', &actual_path) >= 0 && actual_path && expected_path != actual_path) {
        if (slot) { api->slot_unref(slot); slot = nullptr; }
        if (api->match_signal(bus, &slot, "org.freedesktop.portal.Desktop", actual_path,
                              "org.freedesktop.portal.Request", "Response", on_response, &response) < 0) {
            api->message_unref(reply);
            return std::nullopt;
        }
    }
    api->message_unref(reply);

    while (!response.done) {
        const int processed = api->process(bus, nullptr);
        if (processed > 0) continue;
        if (processed < 0) {
            if (processed == -EINTR) continue;
            return Result<std::optional<std::vector<std::string>>>{Error::io};
        }
        const int waited = api->wait(bus, 50'000ULL);
        if (waited < 0 && waited != -EINTR) return Result<std::optional<std::vector<std::string>>>{Error::io};
    }
    if (response.code == 0)
        return Result<std::optional<std::vector<std::string>>>{std::optional<std::vector<std::string>>{std::move(response.paths)}};
    if (response.code == 1)
        return Result<std::optional<std::vector<std::string>>>{std::optional<std::vector<std::string>>{}};
    return std::nullopt;
}

// ---- GTK 3 (libgtk-3.so.0, loaded at run time) for alerts and file dialog fallback ----
struct GSList {
    void* data;
    GSList* next;
};

struct Gtk3Api {
    int (*init_check)(int* argc, char*** argv) = nullptr;
    void* (*message_dialog_new)(void* parent, int flags, int type, int buttons, const char* fmt, ...) = nullptr;
    void (*message_dialog_format_secondary_text)(void* dialog, const char* fmt, ...) = nullptr;
    void* (*dialog_add_button)(void* dialog, const char* button_text, int response_id) = nullptr;
    void (*dialog_set_default_response)(void* dialog, int response_id) = nullptr;
    void* (*dialog_get_content_area)(void* dialog) = nullptr;
    int (*dialog_run)(void* dialog) = nullptr;
    void (*window_set_title)(void* window, const char* title) = nullptr;
    void (*window_set_default_size)(void* window, int width, int height) = nullptr;
    void (*window_set_modal)(void* window, int modal) = nullptr;
    void (*window_set_focus_on_map)(void* window, int setting) = nullptr;
    void* (*check_button_new_with_label)(const char* label) = nullptr;
    void (*toggle_button_set_active)(void* toggle, int active) = nullptr;
    int (*toggle_button_get_active)(void* toggle) = nullptr;
    void (*container_add)(void* container, void* widget) = nullptr;
    void (*widget_show)(void* widget) = nullptr;
    void (*widget_realize)(void* widget) = nullptr;
    void* (*widget_get_window)(void* widget) = nullptr;
    void (*widget_destroy)(void* widget) = nullptr;
    int (*events_pending)() = nullptr;
    int (*main_iteration)() = nullptr;
    void* (*file_chooser_native_new)(const char* title, void* parent, int action, const char* accept_label, const char* cancel_label) = nullptr;
    void* (*file_chooser_dialog_new)(const char* title, void* parent, int action, const char* first_button, ...) = nullptr;
    int (*native_dialog_run)(void* self) = nullptr;
    void (*native_dialog_destroy)(void* self) = nullptr;
    void (*file_chooser_set_select_multiple)(void* chooser, int select_multiple) = nullptr;
    void (*file_chooser_set_show_hidden)(void* chooser, int show_hidden) = nullptr;
    void (*file_chooser_set_do_overwrite_confirmation)(void* chooser, int do_overwrite) = nullptr;
    int (*file_chooser_set_current_folder)(void* chooser, const char* filename) = nullptr;
    void (*file_chooser_set_current_name)(void* chooser, const char* name) = nullptr;
    void (*file_chooser_add_filter)(void* chooser, void* filter) = nullptr;
    GSList* (*file_chooser_get_filenames)(void* chooser) = nullptr;
    void* (*file_filter_new)() = nullptr;
    void (*file_filter_set_name)(void* filter, const char* name) = nullptr;
    void (*file_filter_add_pattern)(void* filter, const char* pattern) = nullptr;
    unsigned long (*gdk_x11_window_get_xid)(void* window) = nullptr;
    void (*g_free)(void* mem) = nullptr;
    void (*g_slist_free)(GSList* list) = nullptr;
    void (*g_object_unref)(void* object) = nullptr;
};

const Gtk3Api* gtk3() noexcept {
    static const Gtk3Api* const api = []() -> const Gtk3Api* {
        void* gtk_lib = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!gtk_lib) return nullptr;
        void* gdk_lib = dlopen("libgdk-3.so.0", RTLD_NOW | RTLD_LOCAL);
        void* glib_lib = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        void* gobj_lib = dlopen("libgobject-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        const auto resolve = [&](const char* name, void* extra = nullptr) -> void* {
            if (void* sym = dlsym(gtk_lib, name)) return sym;
            if (extra)
                if (void* sym = dlsym(extra, name)) return sym;
            return nullptr;
        };
        auto* loaded = new Gtk3Api;
        const auto bind = [&](auto& slot, const char* name, void* extra = nullptr) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(resolve(name, extra));
            return slot != nullptr;
        };
        if (!bind(loaded->init_check, "gtk_init_check") ||
            !bind(loaded->message_dialog_new, "gtk_message_dialog_new") ||
            !bind(loaded->message_dialog_format_secondary_text, "gtk_message_dialog_format_secondary_text") ||
            !bind(loaded->dialog_add_button, "gtk_dialog_add_button") ||
            !bind(loaded->dialog_set_default_response, "gtk_dialog_set_default_response") ||
            !bind(loaded->dialog_get_content_area, "gtk_dialog_get_content_area") ||
            !bind(loaded->dialog_run, "gtk_dialog_run") ||
            !bind(loaded->window_set_title, "gtk_window_set_title") ||
            !bind(loaded->window_set_default_size, "gtk_window_set_default_size") ||
            !bind(loaded->window_set_modal, "gtk_window_set_modal") ||
            !bind(loaded->window_set_focus_on_map, "gtk_window_set_focus_on_map") ||
            !bind(loaded->check_button_new_with_label, "gtk_check_button_new_with_label") ||
            !bind(loaded->toggle_button_set_active, "gtk_toggle_button_set_active") ||
            !bind(loaded->toggle_button_get_active, "gtk_toggle_button_get_active") ||
            !bind(loaded->container_add, "gtk_container_add") ||
            !bind(loaded->widget_show, "gtk_widget_show") ||
            !bind(loaded->widget_realize, "gtk_widget_realize") ||
            !bind(loaded->widget_get_window, "gtk_widget_get_window") ||
            !bind(loaded->widget_destroy, "gtk_widget_destroy") ||
            !bind(loaded->events_pending, "gtk_events_pending") ||
            !bind(loaded->main_iteration, "gtk_main_iteration") ||
            !bind(loaded->file_chooser_dialog_new, "gtk_file_chooser_dialog_new") ||
            !bind(loaded->file_chooser_set_select_multiple, "gtk_file_chooser_set_select_multiple") ||
            !bind(loaded->file_chooser_set_show_hidden, "gtk_file_chooser_set_show_hidden") ||
            !bind(loaded->file_chooser_set_do_overwrite_confirmation, "gtk_file_chooser_set_do_overwrite_confirmation") ||
            !bind(loaded->file_chooser_set_current_folder, "gtk_file_chooser_set_current_folder") ||
            !bind(loaded->file_chooser_set_current_name, "gtk_file_chooser_set_current_name") ||
            !bind(loaded->file_chooser_add_filter, "gtk_file_chooser_add_filter") ||
            !bind(loaded->file_chooser_get_filenames, "gtk_file_chooser_get_filenames") ||
            !bind(loaded->file_filter_new, "gtk_file_filter_new") ||
            !bind(loaded->file_filter_set_name, "gtk_file_filter_set_name") ||
            !bind(loaded->file_filter_add_pattern, "gtk_file_filter_add_pattern") ||
            !bind(loaded->g_free, "g_free", glib_lib) ||
            !bind(loaded->g_slist_free, "g_slist_free", glib_lib) ||
            !bind(loaded->g_object_unref, "g_object_unref", gobj_lib)) {
            delete loaded;
            return nullptr;
        }
        bind(loaded->file_chooser_native_new, "gtk_file_chooser_native_new");
        bind(loaded->native_dialog_run, "gtk_native_dialog_run");
        bind(loaded->native_dialog_destroy, "gtk_native_dialog_destroy");
        bind(loaded->gdk_x11_window_get_xid, "gdk_x11_window_get_xid", gdk_lib);
        int argc = 0;
        char* empty = nullptr;
        char** argv = &empty;
        if (!loaded->init_check(&argc, &argv)) {
            delete loaded;
            return nullptr;
        }
        return loaded;
    }();
    return api;
}

void set_x11_transient_for(std::uintptr_t child_xid, std::uintptr_t owner_xid) {
    if (!child_xid || !owner_xid) return;
    linux_gui::AnyConnection any;
    if (!any.connection) return;
    const xcb_window_t parent = static_cast<xcb_window_t>(owner_xid);
    xcb_change_property(any.connection, XCB_PROP_MODE_REPLACE, static_cast<xcb_window_t>(child_xid),
                        XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &parent);
    xcb_flush(any.connection);
}

void drain_gtk_events(const Gtk3Api& gtk) {
    for (int i = 0; i < 64 && gtk.events_pending(); ++i) gtk.main_iteration();
}

Result<std::optional<std::vector<std::string>>> gtk_file_dialog(const FileDialog& dialog) {
    const auto* gtk = gtk3();
    if (!gtk) return Error::unsupported;
    constexpr int kActionOpen = 0, kActionSave = 1, kActionSelectFolder = 2;
    constexpr int kResponseAccept = -3, kResponseOk = -5, kResponseCancel = -6;
    const int action = dialog.save ? kActionSave : (dialog.folders ? kActionSelectFolder : kActionOpen);
    const std::string title = dialog.title.empty() ? (dialog.save ? "Save" : "Open") : dialog.title;
    const std::string accept_label = dialog.ok_label.empty() ? (dialog.save ? "_Save" : "_Open") : dialog.ok_label;
    const bool use_native = gtk->file_chooser_native_new && gtk->native_dialog_run && gtk->native_dialog_destroy;
    void* chooser = nullptr;
    if (use_native) {
        chooser = gtk->file_chooser_native_new(title.c_str(), nullptr, action, accept_label.c_str(), "_Cancel");
    } else {
        chooser = gtk->file_chooser_dialog_new(title.c_str(), nullptr, action, "_Cancel", kResponseCancel,
                                               accept_label.c_str(), kResponseAccept, nullptr);
    }
    if (!chooser) return Error::unsupported;
    if (!dialog.save && dialog.multiple) gtk->file_chooser_set_select_multiple(chooser, 1);
    if (dialog.show_hidden) gtk->file_chooser_set_show_hidden(chooser, 1);
    if (dialog.save) gtk->file_chooser_set_do_overwrite_confirmation(chooser, 1);
    if (!dialog.directory.empty()) gtk->file_chooser_set_current_folder(chooser, dialog.directory.c_str());
    if (dialog.save && !dialog.name.empty()) gtk->file_chooser_set_current_name(chooser, dialog.name.c_str());
    if (!dialog.extensions.empty()) {
        if (void* filter = gtk->file_filter_new()) {
            gtk->file_filter_set_name(filter, "Supported files");
            for (const auto& ext : dialog.extensions) {
                const std::string cleaned = clean_extension(ext);
                if (!cleaned.empty()) gtk->file_filter_add_pattern(filter, ("*." + cleaned).c_str());
            }
            gtk->file_chooser_add_filter(chooser, filter);
        }
    }
    if (dialog.extensions.empty() || dialog.allow_other_types) {
        if (void* all = gtk->file_filter_new()) {
            gtk->file_filter_set_name(all, "All files");
            gtk->file_filter_add_pattern(all, "*");
            gtk->file_chooser_add_filter(chooser, all);
        }
    }
    if (!use_native && dialog.owner != 0) {
        gtk->widget_realize(chooser);
        if (void* gdk_win = gtk->widget_get_window(chooser); gdk_win && gtk->gdk_x11_window_get_xid)
            set_x11_transient_for(static_cast<std::uintptr_t>(gtk->gdk_x11_window_get_xid(gdk_win)), dialog.owner);
    }
    const int response = use_native ? gtk->native_dialog_run(chooser) : gtk->dialog_run(chooser);
    std::optional<std::vector<std::string>> chosen;
    if (response == kResponseAccept || response == kResponseOk) {
        std::vector<std::string> paths;
        if (GSList* list = gtk->file_chooser_get_filenames(chooser)) {
            for (GSList* node = list; node; node = node->next) {
                if (node->data) {
                    paths.emplace_back(static_cast<const char*>(node->data));
                    gtk->g_free(node->data);
                }
            }
            gtk->g_slist_free(list);
        }
        chosen = std::move(paths);
    }
    if (use_native) {
        gtk->native_dialog_destroy(chooser);
        gtk->g_object_unref(chooser);
    } else {
        gtk->widget_destroy(chooser);
    }
    drain_gtk_events(*gtk);
    return chosen;
}

} // namespace

Result<AlertAnswer> show_alert(const AlertDialog& alert) {
    if (alert.buttons.empty()) return Error::invalid_argument;
    if (is_cloaked() || !has_display()) return Error::unsupported;
    const auto* gtk = gtk3();
    if (!gtk) return Error::unsupported;
    constexpr int kDialogModal = 1;
    constexpr int kMessageInfo = 0, kMessageWarning = 1, kMessageError = 3;
    constexpr int kButtonsNone = 0;
    constexpr int kResponseDeleteEvent = -4, kResponseCancel = -6;
    constexpr int kFirstButtonResponse = 1000;

    const int message_type = alert.icon == AlertIcon::error ? kMessageError
                           : alert.icon == AlertIcon::warning ? kMessageWarning : kMessageInfo;
    void* dialog = gtk->message_dialog_new(nullptr, kDialogModal, message_type, kButtonsNone, "%s", alert.instruction.c_str());
    if (!dialog) return Error::unsupported;
    if (!alert.caption.empty()) gtk->window_set_title(dialog, alert.caption.c_str());
    if (!alert.content.empty()) gtk->message_dialog_format_secondary_text(dialog, "%s", alert.content.c_str());
    gtk->window_set_modal(dialog, 1);
    if (alert.width > 0)
        gtk->window_set_default_size(dialog, static_cast<int>(std::clamp(alert.width, 100.0, 2000.0)), -1);
    if (alert.no_foreground) gtk->window_set_focus_on_map(dialog, 0);

    // AppKit lays index 0 (the default button) rightmost; GTK adds buttons left to right.
    for (std::size_t index = alert.buttons.size(); index-- > 0;)
        gtk->dialog_add_button(dialog, alert.buttons[index].c_str(), kFirstButtonResponse + static_cast<int>(index));
    gtk->dialog_set_default_response(dialog, kFirstButtonResponse);

    void* check = nullptr;
    if (!alert.verification.empty()) {
        check = gtk->check_button_new_with_label(alert.verification.c_str());
        if (check) {
            gtk->toggle_button_set_active(check, alert.verification_checked ? 1 : 0);
            if (void* area = gtk->dialog_get_content_area(dialog)) gtk->container_add(area, check);
            gtk->widget_show(check);
        }
    }

    gtk->widget_realize(dialog);
    std::uintptr_t native_xid = 0;
    if (void* gdk_win = gtk->widget_get_window(dialog); gdk_win && gtk->gdk_x11_window_get_xid)
        native_xid = static_cast<std::uintptr_t>(gtk->gdk_x11_window_get_xid(gdk_win));
    if (alert.owner != 0 && native_xid != 0) set_x11_transient_for(native_xid, alert.owner);

    std::exception_ptr callback_error;
    if (alert.created) {
        try {
            alert.created(native_xid);
        } catch (...) {
            callback_error = std::current_exception();
        }
    }

    AlertAnswer answer;
    bool have_answer = false;
    while (!have_answer) {
        const int response = gtk->dialog_run(dialog);
        if (response >= kFirstButtonResponse && response < kFirstButtonResponse + static_cast<int>(alert.buttons.size())) {
            answer.button = static_cast<std::size_t>(response - kFirstButtonResponse);
            have_answer = true;
        } else if (response == kResponseDeleteEvent || response == kResponseCancel) {
            if (alert.cancel_button && *alert.cancel_button < alert.buttons.size()) {
                answer.button = *alert.cancel_button;
                have_answer = true;
            } else if (!gtk->widget_get_window(dialog)) {
                break;
            }
        } else {
            break;
        }
    }
    answer.verification_checked = check ? (gtk->toggle_button_get_active(check) != 0) : false;
    gtk->widget_destroy(dialog);
    drain_gtk_events(*gtk);
    if (callback_error) std::rethrow_exception(callback_error);
    if (!have_answer) return Error::io;
    return answer;
}

Result<std::optional<std::vector<std::string>>> run_file_dialog(const FileDialog& dialog) {
    if (is_cloaked() || !has_display()) return Error::unsupported;
    if (auto portal = portal_file_dialog(dialog)) return *portal;
    return gtk_file_dialog(dialog);
}

std::vector<std::uintptr_t> disable_windows(std::span<const std::uintptr_t>, std::uintptr_t) { return {}; }
void enable_windows(std::span<const std::uintptr_t>) {}

// ---- spell checking ----
Result<std::vector<std::string>> spelling_languages() {
    if (!hunspell()) return std::vector<std::string>{};
    return dictionary_languages();
}

Result<std::vector<Misspelling>> check_spelling(std::string_view language, std::u16string_view text) {
    std::vector<Misspelling> found;
    const auto* checker = speller(language);
    if (!checker) return found;   // an unknown language finds nothing
    for (std::size_t i = 0; i < text.size();) {
        if (!word_character(text[i]) || text[i] == u'\'' || text[i] == 0x2019) {
            ++i;
            continue;
        }
        std::size_t end = i;
        while (end < text.size() && word_character(text[end])) ++end;
        std::size_t length = end - i;
        while (length && (text[i + length - 1] == u'\'' || text[i + length - 1] == 0x2019)) --length;   // trailing quote
        const auto word = encode(*checker, text.substr(i, length));
        if (!word.empty() && !hunspell()->spell(checker->handle, word.c_str())) found.push_back({i, length, false, {}});
        i = end;
    }
    return found;
}

Result<std::vector<std::u16string>> spelling_suggestions(std::string_view language, std::u16string_view word) {
    std::vector<std::u16string> guesses;
    const auto* checker = speller(language);
    if (!checker || word.empty()) return guesses;
    char** list = nullptr;
    const auto* api = hunspell();
    const int count = api->suggest(checker->handle, &list, encode(*checker, word).c_str());
    for (int i = 0; i < count; ++i) guesses.push_back(decode(*checker, list[i]));
    if (list) api->free_list(checker->handle, &list, count);
    return guesses;
}

// ---- desktop notifications (org.freedesktop.Notifications via sd-bus, notify-send fallback) ----
namespace {

std::mutex notification_mutex;
std::map<std::string, std::uint32_t> active_notifications;

void close_dbus_notification(std::uint32_t desktop_id) {
    if (!desktop_id) return;
    const auto* api = sd_bus();
    if (!api) return;
    void* bus = nullptr;
    if (api->open_user(&bus) < 0 || !bus) return;
    BusError error;
    void* reply = nullptr;
    static_cast<void>(api->call_method(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                       "org.freedesktop.Notifications", "CloseNotification", &error, &reply, "u", desktop_id));
    if (reply) api->message_unref(reply);
    api->error_free(&error);
    if (api->flush_close_unref) api->flush_close_unref(bus);
    else api->unref(bus);
}

std::optional<std::uint32_t> send_dbus_notification(const UserNotification& notification, std::uint32_t replaces_id,
                                                    const std::string& app_name, const std::string& summary,
                                                    const std::string& body) {
    const auto* api = sd_bus();
    if (!api) return std::nullopt;
    void* bus = nullptr;
    if (api->open_user(&bus) < 0 || !bus) return std::nullopt;
    const auto close_bus = [&] {
        if (api->flush_close_unref) api->flush_close_unref(bus);
        else api->unref(bus);
    };
    void* message = nullptr;
    if (api->message_new_method_call(bus, &message, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                     "org.freedesktop.Notifications", "Notify") < 0 ||
        !message) {
        close_bus();
        return std::nullopt;
    }
    const char* app_cstr = app_name.c_str();
    const char* icon_cstr = "";
    const char* summary_cstr = summary.c_str();
    const char* body_cstr = body.c_str();
    const std::int32_t expire_timeout = -1;
    bool ok = api->message_append_basic(message, 's', app_cstr) >= 0 &&
              api->message_append_basic(message, 'u', &replaces_id) >= 0 &&
              api->message_append_basic(message, 's', icon_cstr) >= 0 &&
              api->message_append_basic(message, 's', summary_cstr) >= 0 &&
              api->message_append_basic(message, 's', body_cstr) >= 0 &&
              api->message_open_container(message, 'a', "s") >= 0 &&
              api->message_close_container(message) >= 0 &&
              api->message_open_container(message, 'a', "{sv}") >= 0;
    if (ok && notification.silent) {
        const char* hint_key = "suppress-sound";
        const int flag = 1;
        ok = api->message_open_container(message, 'e', "sv") >= 0 &&
             api->message_append_basic(message, 's', hint_key) >= 0 &&
             api->message_open_container(message, 'v', "b") >= 0 &&
             api->message_append_basic(message, 'b', &flag) >= 0 &&
             api->message_close_container(message) >= 0 &&
             api->message_close_container(message) >= 0;
    }
    if (ok) ok = api->message_close_container(message) >= 0 && api->message_append_basic(message, 'i', &expire_timeout) >= 0;

    std::optional<std::uint32_t> returned;
    if (ok) {
        BusError error;
        void* reply = nullptr;
        if (api->call(bus, message, 2'000'000ULL, &error, &reply) >= 0 && reply) {
            std::uint32_t id = 0;
            if (api->message_read_basic(reply, 'u', &id) >= 0) returned = id;
        }
        if (reply) api->message_unref(reply);
        api->error_free(&error);
    }
    api->message_unref(message);
    close_bus();
    return returned;
}

} // namespace

Result<bool> notifications_supported() { return true; }

Status post_notification(const UserNotification& notification) {
    const std::string key = notification.id;
    std::uint32_t replaces_id = 0;
    {
        std::lock_guard lock(notification_mutex);
        if (!key.empty()) {
            const auto it = active_notifications.find(key);
            if (it != active_notifications.end()) replaces_id = it->second;
        }
    }
    if (is_cloaked() || !has_display()) {
        if (!key.empty()) {
            std::lock_guard lock(notification_mutex);
            active_notifications[key] = replaces_id;
        }
        return {};
    }
    const std::string app_name = notification.app_name.empty() ? "Alchemy" : notification.app_name;
    const std::string summary = notification.title.empty() ? app_name : notification.title;
    std::string body;
    if (!notification.subtitle.empty() && !notification.body.empty()) body = notification.subtitle + "\n" + notification.body;
    else if (!notification.subtitle.empty()) body = notification.subtitle;
    else body = notification.body;

    if (const auto desktop_id = send_dbus_notification(notification, replaces_id, app_name, summary, body)) {
        if (!key.empty()) {
            std::lock_guard lock(notification_mutex);
            active_notifications[key] = *desktop_id;
        }
        return {};
    }
    // Fallback to notify-send when no D-Bus notification daemon responded.
    std::vector<std::string> args = {"notify-send", "--app-name=" + app_name, "--", summary};
    if (!body.empty()) args.push_back(body);
    if (const auto status = launch(args); !status && status.error() != Error::not_found) return status;
    if (!key.empty()) {
        std::lock_guard lock(notification_mutex);
        active_notifications[key] = 0;
    }
    return {};
}

Status withdraw_notification(std::string_view id) {
    std::uint32_t desktop_id = 0;
    {
        std::lock_guard lock(notification_mutex);
        const auto it = active_notifications.find(std::string(id));
        if (it == active_notifications.end()) return {};
        desktop_id = it->second;
        active_notifications.erase(it);
    }
    if (!is_cloaked() && has_display()) close_dbus_notification(desktop_id);
    return {};
}

Status clear_notifications() {
    std::vector<std::uint32_t> ids;
    {
        std::lock_guard lock(notification_mutex);
        for (const auto& [key, desktop_id] : active_notifications) {
            static_cast<void>(key);
            if (desktop_id) ids.push_back(desktop_id);
        }
        active_notifications.clear();
    }
    if (!is_cloaked() && has_display()) {
        for (const auto desktop_id : ids) close_dbus_notification(desktop_id);
    }
    return {};
}

} // namespace alchemy::host::ui
