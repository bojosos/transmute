#include "alchemy/alchemy_root.hpp"
#include "alchemy/app_profiles.hpp"
#include "alchemy/bundle.hpp"
#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin/launchd/client.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/launcher_script.hpp"
#include "alchemy/ui_server.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/process.hpp"
#include "alchemy/process_context.hpp"
#include "alchemy/macho.hpp"
#include "alchemy/path.hpp"
#include "alchemy/inspection.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/runtime_libraries.hpp"
#ifdef ALCHEMY_WITH_GUI
#include "alchemy/gui/install.hpp"
#endif

#include <charconv>
#include <cwchar>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>


namespace {

// UTF-8 absolute form of a host path given on the command line.
std::string absolute_text(std::string_view value) {
    const auto bytes = std::filesystem::absolute(alchemy::utf8_path(value)).u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::uint64_t number(std::string_view text) {
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = 16;
    }
    std::uint64_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
        throw std::runtime_error("expected an unsigned decimal or hexadecimal number");
    }
    return value;
}

void usage() {
    std::cout << "Alchemy: ARM64 macOS application compatibility on x64 Windows and Linux\n"
                 "Usage: alchemy [options] program [arguments...]\n"
                 "       alchemy init [--root DIRECTORY | DIRECTORY]\n"
                 "       alchemy install [--root DIRECTORY] [--links FILE] [--replace] [--no-infer]\n"
                 "                       [--no-native-links] [--desktop | --no-desktop]\n"
                 "                       [--app NAME] [--7z PATH] <Bundle.app | .zip | .pkg | .dmg>\n"
                 "       alchemy list [--root DIRECTORY] [--json]\n"
                 "       alchemy run [options] <AppName> [arguments...]\n"
                 "       alchemy uninstall [--root DIRECTORY] <AppName>\n"
                 "       alchemy env [--root DIRECTORY] [--set KEY=VALUE]... [--unset KEY]... [--json]\n"
                 "       alchemy ui [--root DIRECTORY] [--port PORT] [--runtime-dir DIRECTORY] [--no-browser] [--desktop] [--open PATH]\n"
                 "       alchemy doctor [options] program\n"
                 "       alchemy --version\n"
                 "       alchemy launchd [--root DIRECTORY] [options]  the session launchd (started on demand)\n"
                 "Options: --jit --jit-stats --load-base ADDRESS --root DIRECTORY\n"
                 "         --dylib-dir DIRECTORY --runtime-dir DIRECTORY --no-auto-runtime\n"
                 "         --instruction-limit COUNT\n"
                 "         --fd N=MODE:TARGET  the program starts with descriptor N (3..4095) open on\n"
                 "                 TARGET: a host path (file, named pipe) or handle:VALUE (an inherited\n"
                 "                 handle); MODE r, w (create/truncate), a (append) or rw\n"
                 "Doctor:  --deps --scan-bundle --json\n"
                 "Root:    guest /Applications and /Library live in the Alchemy root (--root, ALCHEMY_ROOT,\n"
                 "         or the root containing the program; install/init/list/run/env default to root in the\n"
                 "         per-user Alchemy data directory: %LOCALAPPDATA%\\Alchemy\\root on Windows,\n"
                 "         $XDG_DATA_HOME/alchemy/root or ~/.local/share/alchemy/root on Linux)\n"
#ifdef ALCHEMY_WITH_GUI
                 "Profile: ARM64 GUI runtime (AppKit/Metal/Vulkan), independent Darwin replacements\n";
#else
                 "Profile: ARM64 headless runtime, independent Darwin replacements\n";
#endif
}

std::optional<std::string> environment_value(const std::vector<std::string>& environment, std::string_view key) {
    for (const auto& entry : environment) {
        if (entry.size() > key.size() && entry.compare(0, key.size(), key) == 0 && entry[key.size()] == '=')
            return entry.substr(key.size() + 1);
    }
    return std::nullopt;
}

std::filesystem::path resolve_bottle_root(const std::optional<std::filesystem::path>& explicit_root,
                                          const std::vector<std::string>& environment) {
    if (explicit_root) return *explicit_root;
    if (const auto value = environment_value(environment, "ALCHEMY_ROOT"); value && !value->empty())
        return alchemy::utf8_path(*value);
    return alchemy::default_alchemy_root();
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20U) {
                static constexpr char hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0xfU]);
                out.push_back(hex[c & 0xfU]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

int init_root_cmd(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    std::optional<std::filesystem::path> root;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
        const auto& arg = arguments[index];
        if (arg == "--root") {
            if (++index == arguments.size()) throw std::runtime_error("--root requires a value");
            root = alchemy::utf8_path(arguments[index]);
        } else if (!arg.starts_with('-') && !root) {
            root = alchemy::utf8_path(arg);
        } else {
            throw std::runtime_error("unknown init option: " + arg);
        }
    }
    const auto created = alchemy::create_alchemy_root(resolve_bottle_root(root, environment));
    std::cout << alchemy::path_utf8(created) << '\n';
    return 0;
}

int list_apps_cmd(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    std::optional<std::filesystem::path> root;
    bool json = false;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
        const auto& arg = arguments[index];
        if (arg == "--json") json = true;
        else if (arg == "--root") {
            if (++index == arguments.size()) throw std::runtime_error("--root requires a value");
            root = alchemy::utf8_path(arguments[index]);
        } else {
            throw std::runtime_error("unknown list option: " + arg);
        }
    }
    const auto effective_root = resolve_bottle_root(root, environment);
    const auto apps = alchemy::list_installed_apps(effective_root);
    if (json) {
        std::cout << "[\n";
        for (std::size_t i = 0; i < apps.size(); ++i) {
            const auto& app = apps[i];
            std::cout << "  {\"bundle\":" << json_escape(app.bundle_name)
                      << ",\"name\":" << json_escape(app.display_name)
                      << ",\"identifier\":" << json_escape(app.identifier)
                      << ",\"version\":" << json_escape(app.version)
                      << ",\"guest_path\":" << json_escape(app.guest_path)
                      << ",\"links\":" << app.link_count << '}'
                      << (i + 1 < apps.size() ? ",\n" : "\n");
        }
        std::cout << "]\n";
        return 0;
    }
    if (apps.empty()) {
        std::cout << "No applications installed in " << alchemy::path_utf8(effective_root) << '\n';
        return 0;
    }
    for (const auto& app : apps) {
        std::cout << app.display_name;
        if (!app.version.empty()) std::cout << " (" << app.version << ")";
        std::cout << "\t" << app.guest_path;
        if (!app.identifier.empty()) std::cout << "\t" << app.identifier;
        std::cout << '\n';
    }
    return 0;
}

int uninstall_cmd(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    std::optional<std::filesystem::path> root;
    std::size_t index = 2;
    for (; index < arguments.size(); ++index) {
        const auto& arg = arguments[index];
        if (arg == "--") { ++index; break; }
        if (!arg.starts_with('-')) break;
        if (arg == "--root") {
            if (++index == arguments.size()) throw std::runtime_error("--root requires a value");
            root = alchemy::utf8_path(arguments[index]);
        } else {
            throw std::runtime_error("unknown uninstall option: " + arg);
        }
    }
    if (index + 1 != arguments.size()) throw std::runtime_error("uninstall requires one application name");
    alchemy::uninstall_app(resolve_bottle_root(root, environment), arguments[index], std::cout);
    return 0;
}

int env_cmd(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    std::optional<std::filesystem::path> root;
    std::vector<std::filesystem::path> explicit_runtimes;
    std::vector<std::pair<std::string, std::string>> to_set;
    std::vector<std::string> to_unset;
    bool json = false;
    bool allow_auto = true;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
        const auto& arg = arguments[index];
        if (arg == "--json") json = true;
        else if (arg == "--no-auto-runtime") allow_auto = false;
        else if (arg == "--root" || arg == "--runtime-dir" || arg == "--set" || arg == "--unset") {
            if (++index == arguments.size()) throw std::runtime_error(arg + " requires a value");
            if (arg == "--root") root = alchemy::utf8_path(arguments[index]);
            else if (arg == "--runtime-dir") explicit_runtimes.push_back(alchemy::utf8_path(arguments[index]));
            else if (arg == "--unset") to_unset.push_back(arguments[index]);
            else {
                const auto& kv = arguments[index];
                const auto eq = kv.find('=');
                if (eq == std::string::npos || eq == 0)
                    throw std::runtime_error("--set expects KEY=VALUE");
                to_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            }
        } else {
            throw std::runtime_error("unknown env option: " + arg);
        }
    }
    const auto effective_root = resolve_bottle_root(root, environment);
    for (const auto& [k, v] : to_set) alchemy::set_root_env(effective_root, k, v);
    for (const auto& k : to_unset) static_cast<void>(alchemy::unset_root_env(effective_root, k));

    std::error_code ec;
    const bool root_exists = std::filesystem::is_regular_file(effective_root / std::filesystem::path(alchemy::alchemy_root_marker), ec);
    const auto root_env = root_exists ? alchemy::read_root_env(effective_root)
                                      : std::vector<std::pair<std::string, std::string>>{};
    const auto effective_env = root_exists ? alchemy::apply_root_env(effective_root, environment) : environment;
    const auto runtime_dirs = alchemy::discover_runtime_directories(
        explicit_runtimes, root_exists ? std::optional<std::filesystem::path>(effective_root) : std::nullopt,
        effective_env, allow_auto);
    const auto packs = alchemy::inspect_runtime_directories(runtime_dirs);

    if (json) {
        std::cout << "{\n  \"root\": " << json_escape(alchemy::path_utf8(effective_root))
                  << ",\n  \"root_initialized\": " << (root_exists ? "true" : "false")
                  << ",\n  \"env\": {";
        for (std::size_t i = 0; i < root_env.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << json_escape(root_env[i].first) << ':' << json_escape(root_env[i].second);
        }
        std::cout << "},\n  \"runtimes\": [\n";
        for (std::size_t i = 0; i < packs.size(); ++i) {
            const auto& p = packs[i];
            std::cout << "    {\"directory\":" << json_escape(alchemy::path_utf8(p.directory))
                      << ",\"upstream\":" << json_escape(p.upstream)
                      << ",\"valid\":" << (p.valid ? "true" : "false")
                      << ",\"libraries\":" << p.libraries.size();
            if (!p.error.empty()) std::cout << ",\"error\":" << json_escape(p.error);
            std::cout << '}' << (i + 1 < packs.size() ? ",\n" : "\n");
        }
        std::cout << "  ]\n}\n";
        return 0;
    }

    std::cout << "Root: " << alchemy::path_utf8(effective_root) << (root_exists ? " (initialized)" : " (not initialized)") << '\n';
    std::cout << "Runtimes (" << packs.size() << "):\n";
    for (const auto& p : packs) {
        std::cout << "  " << alchemy::path_utf8(p.directory)
                  << " [" << (p.valid ? "ok" : ("invalid: " + p.error))
                  << ", " << p.libraries.size() << " libs]\n";
    }
    std::cout << "Environment (" << root_env.size() << "):\n";
    for (const auto& [k, v] : root_env) std::cout << "  " << k << '=' << v << '\n';
    return 0;
}

int install(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    alchemy::InstallOptions options;
    options.create_desktop_shortcut = true;
    std::optional<std::filesystem::path> root;
    std::size_t index = 2;
    for (; index < arguments.size(); ++index) {
        const auto& argument = arguments[index];
        if (argument == "--") { ++index; break; }
        if (!argument.starts_with('-')) break;
        if (argument == "--replace") options.replace = true;
        else if (argument == "--no-infer") options.infer_framework_links = false;
        else if (argument == "--no-native-links") options.allow_native_symlinks = false;
        else if (argument == "--desktop") options.create_desktop_shortcut = true;
        else if (argument == "--no-desktop") options.create_desktop_shortcut = false;
        else if (argument == "--root" || argument == "--links" || argument == "--app" || argument == "--7z") {
            if (++index == arguments.size()) throw std::runtime_error(argument + " requires a value");
            if (argument == "--root") root = alchemy::utf8_path(arguments[index]);
            else if (argument == "--links") options.links = alchemy::utf8_path(arguments[index]);
            else if (argument == "--app") options.app_name = arguments[index];
            else options.seven_zip = alchemy::utf8_path(arguments[index]);
        } else throw std::runtime_error("unknown install option: " + argument);
    }
    if (index + 1 != arguments.size()) throw std::runtime_error("install accepts one .app directory or .zip/.pkg/.dmg archive");
    options.source = alchemy::utf8_path(arguments[index]);
    options.root = resolve_bottle_root(root, environment);
    const auto result = alchemy::install_package(options, std::cout);
    std::cout << "Guest path: /Applications/" << alchemy::guest_path_string(result.destination.filename()) << '\n';
    return 0;
}

int ui_cmd(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    alchemy::UiOptions options;
    std::optional<std::filesystem::path> root;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
        const auto& argument = arguments[index];
        if (argument == "--help" || argument == "-h") { usage(); return 0; }
        if (argument == "--no-browser") options.open_browser = false;
        else if (argument == "--desktop") options.exit_on_close = true;
        else if (argument == "--no-auto-runtime") options.allow_auto_runtime = false;
        else if (argument == "--open") {
            if (++index == arguments.size()) throw std::runtime_error("--open requires a value");
            options.initial_install_path = arguments[index];
        } else if (argument == "--root" || argument == "--port" || argument == "--runtime-dir") {
            if (++index == arguments.size()) throw std::runtime_error(argument + " requires a value");
            if (argument == "--root") root = alchemy::utf8_path(arguments[index]);
            else if (argument == "--runtime-dir") options.runtime_directories.push_back(alchemy::utf8_path(arguments[index]));
            else {
                const auto p = number(arguments[index]);
                if (p > 65535) throw std::runtime_error("ui port must be 0..65535");
                options.port = static_cast<std::uint16_t>(p);
            }
        } else {
            throw std::runtime_error("unknown ui option: " + argument);
        }
    }
    if (root) {
        options.root = *root;
    } else if (const auto env_root = environment_value(environment, "ALCHEMY_ROOT"); env_root && !env_root->empty()) {
        options.root = alchemy::utf8_path(*env_root);
    } else {
        std::error_code ec;
        auto is_init = [&](const std::filesystem::path& p) {
            return !p.empty() && std::filesystem::is_regular_file(p / std::filesystem::path(alchemy::alchemy_root_marker), ec);
        };
        std::filesystem::path chosen;
        if (const auto data = alchemy::host::system::known_directory(alchemy::host::system::Directory::data); data && !data->empty()) {
            std::ifstream in(alchemy::utf8_path(*data) / "ui-last-root.txt");
            std::string line;
            if (in && std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                const auto candidate = alchemy::utf8_path(line);
                if (is_init(candidate)) chosen = candidate;
            }
        }
        if (chosen.empty()) {
            const auto def = alchemy::default_alchemy_root();
            if (is_init(def)) chosen = def;
        }
        if (chosen.empty()) {
            if (const auto exe = alchemy::host::process::image_path(alchemy::host::process::current_pid()); exe && !exe->empty()) {
                const auto exe_dir = alchemy::utf8_path(*exe).parent_path();
                for (const auto& cand : {exe_dir.parent_path() / "artifacts" / "game-tests" / "root",
                                         exe_dir.parent_path().parent_path() / "artifacts" / "game-tests" / "root"}) {
                    if (is_init(cand)) { chosen = cand; break; }
                }
            }
        }
        options.root = chosen.empty() ? alchemy::default_alchemy_root() : chosen;
    }
    return alchemy::run_ui_command(options);
}

int launch(const std::vector<std::string>& arguments, const std::vector<std::string>& environment) {
    try {
        if (arguments.size() == 1) {
            usage();
            return 1;
        }
        if (arguments[1] == "--version" || arguments[1] == "-v") {
#ifndef ALCHEMY_VERSION_STRING
#define ALCHEMY_VERSION_STRING "dev"
#endif
#ifdef ALCHEMY_WITH_GUI
            std::cout << "alchemy-fx " << ALCHEMY_VERSION_STRING << " (GUI/Metal/Vulkan)\n";
#else
            std::cout << "alchemy " << ALCHEMY_VERSION_STRING << " (headless)\n";
#endif
            return 0;
        }
        if (arguments[1] == "init") return init_root_cmd(arguments, environment);
        if (arguments[1] == "install") return install(arguments, environment);
        if (arguments[1] == "list") return list_apps_cmd(arguments, environment);
        if (arguments[1] == "uninstall") return uninstall_cmd(arguments, environment);
        if (arguments[1] == "env") return env_cmd(arguments, environment);
        if (arguments[1] == "ui") return ui_cmd(arguments, environment);
        // The session launchd (src/alchemy/darwin/launchd/): started by launchctl and SMJobSubmit.
        if (arguments[1] == "launchd") {
#ifdef ALCHEMY_WITH_GUI
            return alchemy::launchd::server_main({arguments.begin() + 2, arguments.end()}, &alchemy::launchd::make_mach_services);
#else
            return alchemy::launchd::server_main({arguments.begin() + 2, arguments.end()});
#endif
        }
        std::size_t index = 1;
#ifdef ALCHEMY_WITH_GUI
        if (arguments[index] == "msl-seed") {
            if (arguments.size() < 5) {
                std::cerr << "usage: alchemy-fx msl-seed <corpus directory> <executable> <seed root> [threads]\n";
                return 1;
            }
            const unsigned threads = arguments.size() > 5 ? static_cast<unsigned>(number(arguments[5])) : 4U;
            return alchemy::gui::seed_msl_corpus(alchemy::utf8_path(arguments[2]), alchemy::utf8_path(arguments[3]),
                                                 alchemy::utf8_path(arguments[4]), threads);
        }
#endif
        const bool inspect = arguments[index] == "doctor";
        const bool run_installed = arguments[index] == "run";
        if (inspect || run_installed) ++index;
        alchemy::RunOptions options;
        std::optional<std::filesystem::path> root;
        std::optional<alchemy::ChildLaunch> child;
        std::optional<alchemy::host::Handle> exit_channel;
        bool json = false, recursive = false, scan_bundle = false, allow_auto_runtime = true, apply_profile = true;
        for (; index < arguments.size(); ++index) {
            const auto& argument = arguments[index];
            if (argument == "--help" || argument == "-h") {
                usage();
                return 0;
            }
            if (argument == "--") { ++index; break; }
            if (!argument.starts_with('-')) break;
            if (argument == "--jit") { options.jit = true; options.launch_options.push_back(argument); }
            else if (argument == "--jit-stats") { options.jit = true; options.jit_stats = true; options.launch_options.push_back("--jit"); }
            else if (argument == "--no-auto-runtime") { allow_auto_runtime = false; options.launch_options.push_back(argument); }
            else if (argument == "--no-profile") { apply_profile = false; }
            else if (!inspect && argument == "--alchemy-child-status") {
                if (exit_channel || ++index == arguments.size()) throw std::runtime_error("invalid child exit channel");
                exit_channel = alchemy::host::Handle{static_cast<std::uintptr_t>(number(arguments[index]))};
            }
            else if (!inspect && argument == "--alchemy-child-spec") {
                // Internal: this process is a guest child (darwin_process.hpp).
                if (++index == arguments.size()) throw std::runtime_error(argument + " requires a value");
                child = alchemy::read_child_launch(arguments[index]);
            }
            else if (!inspect && argument == "--fd") {
                // A descriptor of the guest program; its children inherit it
                // through their descriptor tables, not their command lines.
                if (++index == arguments.size()) throw std::runtime_error(argument + " requires a value");
                auto descriptor = alchemy::open_root_descriptor(arguments[index]);
                for (const auto& other : options.descriptors)
                    if (other.fd == descriptor.fd) {
                        alchemy::host::close(alchemy::host::Handle{static_cast<std::uintptr_t>(descriptor.handle)});
                        throw std::runtime_error("--fd " + std::to_string(descriptor.fd) + " given twice");
                    }
                options.descriptors.push_back(std::move(descriptor));
            }
            else if (inspect && argument == "--json") json = true;
            else if (inspect && argument == "--deps") recursive = true;
            else if (inspect && argument == "--scan-bundle") scan_bundle = true;
            else if (argument == "--load-base" || argument == "--dylib-dir" || argument == "--root" ||
                     argument == "--runtime-dir" || argument == "--instruction-limit") {
                if (++index == arguments.size()) throw std::runtime_error(argument + " requires a value");
                if (argument != "--root") {
                    // Children start in the guest's working directory: directories are absolute.
                    options.launch_options.push_back(argument);
                    options.launch_options.push_back(argument == "--dylib-dir" || argument == "--runtime-dir"
                        ? absolute_text(arguments[index]) : arguments[index]);
                }
                if (argument == "--load-base") options.load_base = number(arguments[index]);
                else if (argument == "--root") root = alchemy::utf8_path(arguments[index]);
                else if (argument == "--dylib-dir") {
                    options.dylib_directories.push_back(alchemy::utf8_path(arguments[index]));
                } else if (argument == "--runtime-dir") {
                    options.runtime_directories.push_back(alchemy::utf8_path(arguments[index]));
                } else {
                    options.instruction_limit = number(arguments[index]);
                    if (options.instruction_limit == 0) throw std::runtime_error("instruction limit must be positive");
                }
            } else throw std::runtime_error("unknown option: " + argument);
        }
        if (exit_channel && (!child || !alchemy::host::process::adopt_exit_channel(*exit_channel)))
            throw std::runtime_error("invalid child exit channel");
        if (child && !child->tool.empty()) {
            // A built-in tool child (the shell): no guest program.
            if (root) alchemy::configure_alchemy_root(*root);
            const int code = alchemy::run_child_tool(*child, options.launch_options);
            alchemy::host::process::report_exit(static_cast<std::uint32_t>(code));
            return code;
        }
        if (index == arguments.size())
            throw std::runtime_error(run_installed ? "missing installed application name" : "missing guest executable path");
        // The Alchemy root: explicit, from the environment, or the root that
        // contains the program. Without one, guest paths keep the drive mapping.
        const auto& program = arguments[index++];
        if (!root) {
            if (const auto value = environment_value(environment, "ALCHEMY_ROOT"); value && !value->empty()) {
                root = alchemy::utf8_path(*value);
            } else if (run_installed) {
                root = alchemy::default_alchemy_root();
            } else if (program.starts_with('/')) {
                try {
                    const auto candidate = alchemy::default_alchemy_root();
                    std::error_code ec;
                    if (std::filesystem::is_regular_file(candidate / std::filesystem::path(alchemy::alchemy_root_marker), ec))
                        root = candidate;
                } catch (const std::exception&) {
                }
            } else {
                root = alchemy::find_alchemy_root(alchemy::utf8_path(program));
            }
        }
        if (run_installed) {
            std::error_code ec;
            if (!root || !std::filesystem::is_regular_file(*root / std::filesystem::path(alchemy::alchemy_root_marker), ec))
                throw std::runtime_error("Alchemy root is not initialized: " +
                                         (root ? alchemy::path_utf8(*root) : std::string("<default>")) +
                                         " (run 'alchemy init' or 'alchemy install <app>' first)");
        }
        if (root) alchemy::configure_alchemy_root(*root);
        std::filesystem::path path;
        std::optional<alchemy::InstalledApp> installed_app;
        if (run_installed) {
            installed_app = alchemy::resolve_installed_app(*root, program);
            path = installed_app->path;
        } else {
            // A guest-style /Applications/... program path names the root's copy.
            const auto mapped = program.starts_with('/') ? alchemy::guest_root_host_path(program) : std::nullopt;
            path = mapped ? *mapped : alchemy::utf8_path(program);
            if (inspect) {
                std::error_code ec;
                if (!std::filesystem::exists(path, ec)) {
                    std::optional<std::filesystem::path> cand = root;
                    if (!cand) {
                        try {
                            const auto def = alchemy::default_alchemy_root();
                            if (std::filesystem::is_regular_file(def / std::filesystem::path(alchemy::alchemy_root_marker), ec))
                                cand = def;
                        } catch (const std::exception&) {
                        }
                    }
                    if (cand) {
                        try {
                            const auto resolved = alchemy::resolve_installed_app(*cand, program);
                            if (!root) {
                                root = *cand;
                                alchemy::configure_alchemy_root(*root);
                            }
                            path = resolved.path;
                        } catch (const std::exception&) {
                        }
                    }
                }
            }
        }
        auto launch_env = child ? child->envp : (root ? alchemy::apply_root_env(*root, environment) : environment);
        // Darwin processes always see POSIX HOME in environ; Windows normally sets
        // USERPROFILE instead, so synthesize a guest-path HOME for top-level launches.
        if (!child && !environment_value(launch_env, "HOME")) {
            if (const auto home = alchemy::host::system::known_directory(alchemy::host::system::Directory::home)) {
                launch_env.push_back("HOME=" + alchemy::guest_path_string(alchemy::utf8_path(*home)));
            }
        }
        options.runtime_directories = alchemy::discover_runtime_directories(
            options.runtime_directories, root, launch_env, allow_auto_runtime);
        std::vector<std::string> guest_arguments(arguments.begin() + static_cast<std::ptrdiff_t>(index),
                                                 arguments.end());
        if (!child && !inspect && run_installed && apply_profile && root && installed_app) {
            const auto eff = alchemy::resolve_effective_launch(*root, *installed_app);
            launch_env = alchemy::merge_environment_overrides(std::move(launch_env), eff.env);
            if (!eff.arguments.empty()) {
                std::vector<std::string> merged = eff.arguments;
                merged.insert(merged.end(), guest_arguments.begin(), guest_arguments.end());
                guest_arguments = std::move(merged);
            }
        }
        if (!child && (!inspect || !scan_bundle)) {
            if (auto resolved = alchemy::resolve_shebang_launcher(path, guest_arguments, launch_env)) {
                path = std::move(resolved->host_path);
                guest_arguments = std::move(resolved->arguments);
                launch_env = std::move(resolved->environment);
                for (const auto& dir : resolved->dylib_directories) options.dylib_directories.push_back(dir);
                if (resolved->working_directory && !inspect) {
                    std::error_code cwd_ec;
                    std::filesystem::current_path(*resolved->working_directory, cwd_ec);
                }
            }
        }
        if (inspect) {
            if (index != arguments.size()) throw std::runtime_error("doctor accepts one image path");
            return alchemy::inspect_program(path, options, recursive, scan_bundle, json, std::cout);
        }
        // SDL2 2.x embeds a legacy Metal 1.1 (AIR 1.x / LLVM 3.x bitcode v1) shader library
        // that upstream m2v_capi cannot translate yet and SDL2 does not abort on; default to
        // OpenGL automatically when the user has not chosen an explicit SDL_RENDER_DRIVER.
        if (!child && !environment_value(launch_env, "SDL_RENDER_DRIVER") &&
            alchemy::uses_legacy_sdl2_air1_metallib(path)) {
            launch_env.push_back("SDL_RENDER_DRIVER=opengl");
        }
        if (child) options.child = std::make_shared<const alchemy::ChildLaunch>(std::move(*child));
        const auto result = alchemy::run_program(path, guest_arguments, options, {}, launch_env);
        alchemy::trace_exit_phase("process state released");
        if (options.jit_stats) {
            std::cerr << "Alchemy JIT: native guest instructions " << result.jit.native_guest_instructions
                      << ", native blocks " << result.jit.native_blocks
                      << ", fallback instructions " << result.jit.fallback_instructions << '\n';
        }
        // A child ended by a signal's default action tells its guest parent so
        // (WIFSIGNALED); a top-level process keeps the shell status 128 + signal.
        if (options.child && result.signal) {
            const auto code = alchemy::child_signal_exit_marker | static_cast<std::uint32_t>(result.signal);
            alchemy::host::process::report_exit(code);
            return static_cast<int>(code);
        }
        return static_cast<int>(result.exit_code);
    } catch (const alchemy::ForkImageConflict&) {
        return alchemy::fork_image_conflict_exit;
    } catch (const std::exception& error) {
        std::cerr << "alchemy: " << error.what() << '\n';
        return 1;
    }
}

#ifdef _WIN32
// A UTF-16 command-line argument (wmain) in UTF-8; unpaired surrogates are
// rejected, as WideCharToMultiByte(WC_ERR_INVALID_CHARS) did.
std::string utf8(std::wstring_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        std::uint32_t code = static_cast<std::uint16_t>(value[index]);
        if (code >= 0xd800 && code <= 0xdbff) {
            const std::uint32_t low = index + 1 < value.size() ? static_cast<std::uint16_t>(value[index + 1]) : 0;
            if (low < 0xdc00 || low > 0xdfff) throw std::runtime_error("invalid Unicode command line or environment");
            code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
            ++index;
        } else if (code >= 0xdc00 && code <= 0xdfff) {
            throw std::runtime_error("invalid Unicode command line or environment");
        }
        if (code < 0x80) {
            result.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            result.push_back(static_cast<char>(0xc0 | (code >> 6)));
            result.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        } else if (code < 0x10000) {
            result.push_back(static_cast<char>(0xe0 | (code >> 12)));
            result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (code >> 18)));
            result.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        }
    }
    return result;
}
#endif

// The host environment, without the hidden per-drive "=C:=C:\..." entries.
std::vector<std::string> host_environment() {
    std::vector<std::string> environment;
    for (auto& entry : alchemy::host::process::environment_block())
        if (!entry.empty() && entry.front() != '=') environment.push_back(std::move(entry));
    return environment;
}

} // namespace

#ifdef _WIN32
// --load-base from the raw arguments, before anything allocates: the options
// launch() reads, up to the program path. Empty when absent or not a number.
static std::optional<std::uint64_t> early_load_base(int argc, wchar_t** argv) {
    int index = 1;
    if (index < argc && std::wstring_view(argv[index]) == L"run") ++index;
    for (; index < argc; ++index) {
        const std::wstring_view argument(argv[index]);
        if (argument.empty() || argument[0] != L'-' || argument == L"--") return std::nullopt;
        const bool valued = argument == L"--load-base" || argument == L"--dylib-dir" || argument == L"--root" ||
                            argument == L"--runtime-dir" || argument == L"--instruction-limit" ||
                            argument == L"--alchemy-child-spec" || argument == L"--fd";
        if (!valued) continue;
        if (++index == argc) return std::nullopt;
        if (argument != L"--load-base") continue;
        // As number(): 0x-prefixed hexadecimal, else decimal.
        const std::wstring_view text(argv[index]);
        const bool hex = text.starts_with(L"0x") || text.starts_with(L"0X");
        wchar_t* end = nullptr;
        const auto value = std::wcstoull(argv[index] + (hex ? 2 : 0), &end, hex ? 16 : 10);
        if (end == argv[index] + (hex ? 2 : 0) || *end) return std::nullopt;
        return value;
    }
    return std::nullopt;
}

int wmain(int argc, wchar_t** argv) {
    // First, while nothing else has allocated: the executable's load range.
    alchemy::engine_hold_load_range<transmute::ReferenceEngine>(early_load_base(argc, argv));
    alchemy::perf::start();
    // Registered first, so it runs after the other exit hooks (the fx cache flush).
    std::atexit([] { alchemy::trace_exit_phase("host exit"); });
    try {
        std::vector<std::string> arguments;
        for (int index = 0; index < argc; ++index) arguments.push_back(utf8(argv[index]));
        return launch(arguments, host_environment());
    } catch (const std::exception& error) {
        std::cerr << "alchemy: " << error.what() << '\n';
        return 1;
    }
}
#else
int main(int argc, char** argv) {
    alchemy::perf::start();
    std::atexit([] { alchemy::trace_exit_phase("host exit"); });
    std::vector<std::string> arguments(argv, argv + argc);
    return launch(arguments, host_environment());
}
#endif
