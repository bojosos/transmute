// Alchemy root configuration and the project-owned link table (see
// include/alchemy/alchemy_root.hpp). Project-authored, MIT.

#include "alchemy/alchemy_root.hpp"
#include "alchemy/bundle.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/path.hpp"
#include "alchemy/install/install_internal.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include <fstream>
#include <map>
#include <stdexcept>
#include <system_error>

namespace alchemy {
namespace install_detail {

std::string generic_text(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    std::string value(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    while (value.size() > 1 && value.back() == '/' && !(value.size() == 3 && value[1] == ':')) value.pop_back();
    return value;
}

std::string link_key(std::string_view value) {
    std::string result(value);
    for (auto& character : result) if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    return result;
}

std::vector<std::string> split(std::string_view value) {
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (begin <= value.size()) {
        const auto end = value.find('/', begin);
        const auto part = value.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin);
        if (!part.empty()) parts.emplace_back(part);
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return parts;
}

std::string join(const std::vector<std::string>& parts, std::size_t begin, std::size_t end) {
    std::string value;
    for (auto index = begin; index < end && index < parts.size(); ++index) {
        if (!value.empty()) value += '/';
        value += parts[index];
    }
    return value;
}

std::optional<std::string> normalize_relative(std::string_view value) {
    std::vector<std::string> result;
    for (auto& part : split(value)) {
        if (part == ".") continue;
        if (part == "..") {
            if (result.empty()) return std::nullopt;
            result.pop_back();
        } else result.push_back(std::move(part));
    }
    return join(result, 0, result.size());
}

std::string parent_of(std::string_view value) {
    const auto slash = value.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(value.substr(0, slash));
}

std::optional<std::string> resolve_relative(std::string value, const LinkMap& links, bool resolve_last) {
    for (int round = 0; round < 40; ++round) {
        const auto parts = split(value);
        const auto limit = resolve_last ? parts.size() : (parts.empty() ? 0 : parts.size() - 1);
        bool changed = false;
        std::string prefix;
        for (std::size_t index = 0; index < limit; ++index) {
            prefix = prefix.empty() ? parts[index] : prefix + "/" + parts[index];
            const auto found = links.find(link_key(prefix));
            if (found == links.end()) continue;
            const auto parent = parent_of(prefix);
            auto joined = parent.empty() ? found->second.target : parent + "/" + found->second.target;
            if (index + 1 < parts.size()) joined += "/" + join(parts, index + 1, parts.size());
            const auto normalized = normalize_relative(joined);
            if (!normalized) return std::nullopt;
            value = *normalized;
            changed = true;
            break;
        }
        if (!changed) return value;
    }
    return std::nullopt; // ELOOP
}

} // namespace install_detail

using namespace install_detail;

namespace {

struct RootState {
    std::optional<std::filesystem::path> root;
    std::string generic;
    LinkMap links;
};

RootState& state() {
    static RootState value;
    return value;
}

std::optional<std::string> root_relative(const std::filesystem::path& host) {
    const auto& current = state();
    if (!current.root) return std::nullopt;
    const auto value = generic_text(host.lexically_normal());
    if (value.size() <= current.generic.size() + 1 || value[current.generic.size()] != '/' ||
        !path_detail::same_host_prefix(value, current.generic)) return std::nullopt;
    return value.substr(current.generic.size() + 1);
}

} // namespace

namespace {
std::optional<std::filesystem::path> environment_path(const char* name) {
    const auto value = host::process::environment(name);
    if (!value || value->empty()) return std::nullopt;
    return utf8_path(*value);
}
} // namespace

std::filesystem::path default_alchemy_root() {
    if (const auto data = host::system::known_directory(host::system::Directory::data)) return utf8_path(*data) / "root";
    if (const auto home = environment_path("HOME")) return *home / ".alchemy" / "root";
    throw std::runtime_error("cannot select a default Alchemy root (no per-user data directory, HOME unset); pass --root");
}

std::optional<std::filesystem::path> find_alchemy_root(const std::filesystem::path& start) {
    std::error_code error;
    auto current = std::filesystem::absolute(start, error);
    if (error) return std::nullopt;
    current = current.lexically_normal();
    for (int depth = 0; depth < 128 && !current.empty(); ++depth) {
        if (std::filesystem::is_regular_file(current / std::filesystem::path(alchemy_root_marker), error)) return current;
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return std::nullopt;
}

std::filesystem::path create_alchemy_root(const std::filesystem::path& root) {
    std::filesystem::create_directories(root);
    const auto canonical = std::filesystem::canonical(root);
    const auto marker = canonical / std::filesystem::path(alchemy_root_marker);
    if (!std::filesystem::exists(marker)) {
        std::ofstream output(marker, std::ios::binary);
        output << "alchemy-root\t1\n";
        if (!output) throw std::runtime_error("cannot write the Alchemy root marker: " + generic_text(marker));
    }
    // Frameworks and the system tools need discoverable parent directories.
    // Their provider-backed images do not have placeholder files on disk.
    for (const auto* directory : {"Applications", "Library", ".alchemy/links", ".alchemy/Volumes", "System/Library/Frameworks",
                                  "Users", "etc", "usr/bin", "usr/lib", "usr/libexec", "usr/local", "usr/sbin", "var/log"}) {
        std::filesystem::create_directories(canonical / std::filesystem::path(directory));
    }
    return canonical;
}

LinkMap read_manifest(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read link manifest: " + generic_text(file));
    std::string line;
    if (!std::getline(input, line) || line != "alchemy-links\t1")
        throw std::runtime_error("unsupported link manifest header: " + generic_text(file));
    LinkMap result;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        std::size_t begin = 0;
        for (;;) {
            const auto tab = line.find('\t', begin);
            fields.push_back(line.substr(begin, tab == std::string::npos ? std::string::npos : tab - begin));
            if (tab == std::string::npos) break;
            begin = tab + 1;
        }
        if (fields.size() != 5 || fields[0] != "link" || (fields[1] != "dir" && fields[1] != "file") ||
            fields[3].empty() || fields[4].empty() || fields[4].front() == '/' || !normalize_relative(fields[3]))
            throw std::runtime_error("invalid link manifest entry in " + generic_text(file) + ": " + line);
        InstalledLink link{fields[3], fields[4], fields[1] == "dir", fields[2]};
        result.insert_or_assign(link_key(link.path), std::move(link));
    }
    return result;
}

void configure_alchemy_root(const std::filesystem::path& root) {
    const auto canonical = std::filesystem::canonical(root);
    if (!std::filesystem::is_regular_file(canonical / std::filesystem::path(alchemy_root_marker)))
        throw std::runtime_error("not an Alchemy root (missing " + std::string(alchemy_root_marker) + "): " + generic_text(canonical));
    LinkMap links;
    const auto directory = canonical / ".alchemy" / "links";
    std::error_code error;
    if (std::filesystem::is_directory(directory, error)) {
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (entry.path().extension() != ".tsv") continue;
            for (auto& [key, link] : read_manifest(entry.path())) links.insert_or_assign(key, std::move(link));
        }
    }
    auto& current = state();
    current.root = canonical;
    current.generic = generic_text(canonical);
    current.links = std::move(links);
    guest_root_mapping().host_generic = current.generic;
    invalidate_case_cache();
}

void clear_alchemy_root() {
    state() = {};
    guest_root_mapping().host_generic.clear();
    invalidate_case_cache();
}

std::optional<std::filesystem::path> configured_alchemy_root() { return state().root; }

std::size_t installed_link_count() { return state().links.size(); }

namespace {
std::filesystem::path runtime_manifest() {
    return *state().root / ".alchemy" / "links" / "runtime.tsv";
}
// Records this process's change to its run-time links (`added` under `key`, or the removal of `key`) in
// runtime.tsv. Every process of a root writes that file (a browser and its helpers do), so the change is merged
// into what the file holds now rather than replacing it with this process's view; records whose link no longer
// exists are dropped, and the merged set becomes this process's view too.
void write_runtime_manifest(const std::string& key, const InstalledLink* added) {
    auto& current = state();
    const auto file = runtime_manifest();
    std::filesystem::create_directories(file.parent_path());
    LinkMap merged;
    std::error_code error;
    if (std::filesystem::is_regular_file(file, error)) {
        try { merged = read_manifest(file); } catch (const std::runtime_error&) { merged.clear(); }
    }
    // This process's own run-time records too: one an older writer dropped is kept while its link exists.
    for (const auto& [name, link] : current.links)
        if (link.representation.rfind("runtime-", 0) == 0) merged.try_emplace(name, link);
    if (added) merged.insert_or_assign(key, *added);
    else merged.erase(key);
    for (auto entry = merged.begin(); entry != merged.end();) {
        const auto host = utf8_path(current.generic + "/" + entry->second.path).make_preferred();
        if (!std::filesystem::exists(std::filesystem::symlink_status(host, error))) entry = merged.erase(entry);
        else ++entry;
    }
    const auto temporary = std::filesystem::path(file).concat(".tmp" + std::to_string(host::process::current_pid()));
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << "alchemy-links\t1\n";
        for (const auto& [name, link] : merged) {
            static_cast<void>(name);
            if (link.representation.rfind("runtime-", 0) != 0) continue;
            output << "link\t" << (link.directory ? "dir" : "file") << '\t' << link.representation << '\t'
                   << link.path << '\t' << link.target << '\n';
        }
        if (!output) throw std::runtime_error("cannot write link manifest " + generic_text(temporary));
    }
    std::filesystem::rename(temporary, file);
    for (auto entry = current.links.begin(); entry != current.links.end();) {
        if (entry->second.representation.rfind("runtime-", 0) == 0 && !merged.contains(entry->first)) entry = current.links.erase(entry);
        else ++entry;
    }
    for (const auto& [name, link] : merged) current.links.insert_or_assign(name, link);
}
[[noreturn]] void link_error(int code, const std::string& what) {
    throw std::system_error(code, std::generic_category(), "Alchemy run-time link: " + what);
}
} // namespace

void create_runtime_link(const std::filesystem::path& link, const std::string& target) {
    auto& current = state();
    const auto relative = root_relative(link);
    if (!current.root || !relative) link_error(EXDEV, "link outside the Alchemy root: " + generic_text(link));
    if (target.empty() || target.front() == '/' || target.find_first_of(std::string_view("\t\n\r\0", 4)) != std::string::npos)
        link_error(EINVAL, "unsupported link text: " + target);
    std::error_code error;
    if (std::filesystem::exists(std::filesystem::symlink_status(link, error))) link_error(EEXIST, generic_text(link));
    // A record without its link is stale (another process removed the link): the new link replaces it.
    if (installed_link(link)) current.links.erase(link_key(*relative));
    const auto parent = parent_of(*relative);
    const auto joined = normalize_relative(parent.empty() ? target : parent + "/" + target);
    if (!joined) link_error(EXDEV, "link target leaves the Alchemy root: " + target);
    const auto resolved = resolve_relative(*joined, current.links, true);
    if (!resolved) link_error(ELOOP, target);
    const auto host_target = utf8_path(current.generic + "/" + *resolved).make_preferred();
    const auto status = std::filesystem::status(host_target, error);
    if (!std::filesystem::exists(status)) link_error(ENOENT, "dangling link target " + target);
    InstalledLink record{*relative, target, std::filesystem::is_directory(status), {}};
    if (record.directory) {
#ifdef _WIN32
        make_junction(link, host_target);
        record.representation = "runtime-junction";
#else
        std::filesystem::create_directory_symlink(host_target, link);
        record.representation = "runtime-symlink";
#endif
    } else {
        std::filesystem::create_hard_link(host_target, link, error);
        if (!error) record.representation = "runtime-hardlink";
        else {
            std::filesystem::copy_file(host_target, link);
            record.representation = "runtime-copy";
        }
    }
    current.links.insert_or_assign(link_key(record.path), record);
    write_runtime_manifest(link_key(record.path), &record);
}

void forget_installed_link(const std::filesystem::path& host) {
    auto& current = state();
    const auto relative = root_relative(host);
    if (!current.root || !relative) return;
    const auto parent = parent_of(*relative);
    const auto resolved_parent = parent.empty() ? std::optional<std::string>(std::string())
                                                : resolve_relative(parent, current.links, true);
    if (!resolved_parent) return;
    const auto name = relative->substr(parent.empty() ? 0 : parent.size() + 1);
    const auto key = link_key(resolved_parent->empty() ? name : *resolved_parent + "/" + name);
    const auto found = current.links.find(key);
    if (found == current.links.end()) return;
    const bool runtime = found->second.representation.rfind("runtime-", 0) == 0;
    current.links.erase(found);
    if (runtime) write_runtime_manifest(key, nullptr);
}

std::filesystem::path resolve_installed_links(const std::filesystem::path& host) {
    const auto relative = root_relative(host);
    if (!relative || state().links.empty()) return host;
    const auto resolved = resolve_relative(*relative, state().links, true);
    if (!resolved || *resolved == *relative) return host;
    return utf8_path(state().generic + "/" + *resolved).make_preferred();
}

std::filesystem::path installed_real_path(const std::filesystem::path& host) {
    std::error_code error;
    auto canonical = std::filesystem::canonical(host, error);
    if (error) canonical = host.lexically_normal();
    return resolve_installed_links(canonical);
}

std::optional<InstalledLink> installed_link(const std::filesystem::path& host) {
    const auto relative = root_relative(host);
    if (!relative || state().links.empty()) return std::nullopt;
    const auto resolved = resolve_relative(*relative, state().links, false);
    if (!resolved) return std::nullopt;
    const auto found = state().links.find(link_key(*resolved));
    if (found == state().links.end()) return std::nullopt;
    return found->second;
}

std::vector<InstalledLink> read_link_list(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read link list: " + generic_text(file));
    std::vector<InstalledLink> result;
    std::string line;
    std::size_t number = 0;
    while (std::getline(input, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (number == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        if (line.empty() || line.front() == '#') continue;
        const auto tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 == line.size() || line.find('\t', tab + 1) != std::string::npos)
            throw std::runtime_error("invalid link list line " + std::to_string(number) + ": expected path<TAB>target");
        InstalledLink link;
        link.path = line.substr(0, tab);
        link.target = line.substr(tab + 1);
        for (auto& character : link.path) if (character == '\\') character = '/';
        result.push_back(std::move(link));
    }
    return result;
}

namespace {

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::filesystem::path root_config_path(const std::filesystem::path& root) {
    return root / ".alchemy" / "config.tsv";
}

void write_root_env_file(const std::filesystem::path& root,
                         const std::vector<std::pair<std::string, std::string>>& entries) {
    const auto canonical = create_alchemy_root(root);
    const auto file = root_config_path(canonical);
    std::filesystem::create_directories(file.parent_path());
    const auto tmp = std::filesystem::path(file).concat(".tmp" + std::to_string(host::process::current_pid()));
    {
        std::ofstream output(tmp, std::ios::binary | std::ios::trunc);
        output << "alchemy-config\t1\n";
        for (const auto& [k, v] : entries) output << "env\t" << k << '\t' << v << '\n';
        if (!output) throw std::runtime_error("cannot write Alchemy root config: " + generic_text(tmp));
    }
    std::filesystem::rename(tmp, file);
}

void validate_env_pair(std::string_view key, std::string_view value) {
    if (key.empty() || key.find_first_of("=\t\r\n") != std::string_view::npos || key.find('\0') != std::string_view::npos)
        throw std::runtime_error("invalid environment variable name: " + std::string(key));
    if (value.find_first_of("\t\r\n") != std::string_view::npos || value.find('\0') != std::string_view::npos)
        throw std::runtime_error("environment variable value cannot contain tab, newline or NUL");
}

} // namespace

namespace install_detail {

void remove_desktop_records(const std::filesystem::path& root, const std::string& bundle_name, std::ostream& log) {
    std::error_code error;
    const auto record = root / ".alchemy" / "desktop" / utf8_path(bundle_name + ".tsv");
    if (!std::filesystem::is_regular_file(record, error)) return;
    std::ifstream input(record, std::ios::binary);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto tab = line.find('\t');
        if (tab == std::string::npos || tab + 1 >= line.size()) continue;
        const auto kind = line.substr(0, tab);
        const auto target = line.substr(tab + 1);
        if (kind == "shortcut" || kind == "icon") {
            const auto path = utf8_path(target);
            if (std::filesystem::exists(std::filesystem::symlink_status(path, error))) {
                std::filesystem::remove(path, error);
                log << "Removed " << kind << ' ' << target << '\n';
            }
        }
    }
    input.close();
    std::filesystem::remove(record, error);
}

} // namespace install_detail

std::vector<std::pair<std::string, std::string>> read_root_env(const std::filesystem::path& root) {
    std::vector<std::pair<std::string, std::string>> entries;
    std::error_code error;
    const auto file = root_config_path(root);
    if (!std::filesystem::is_regular_file(file, error)) return entries;
    std::ifstream input(file, std::ios::binary);
    if (!input) return entries;
    std::string line;
    if (!std::getline(input, line)) return entries;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != "alchemy-config\t1")
        throw std::runtime_error("unsupported Alchemy root config header: " + generic_text(file));
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const auto tab1 = line.find('\t');
        if (tab1 == std::string::npos) continue;
        const auto tab2 = line.find('\t', tab1 + 1);
        if (tab2 == std::string::npos) continue;
        if (line.substr(0, tab1) != "env") continue;
        const auto key = line.substr(tab1 + 1, tab2 - tab1 - 1);
        const auto val = line.substr(tab2 + 1);
        auto it = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.first == key; });
        if (it != entries.end()) it->second = val;
        else entries.emplace_back(key, val);
    }
    return entries;
}

void set_root_env(const std::filesystem::path& root, std::string_view key, std::string_view value) {
    validate_env_pair(key, value);
    auto entries = read_root_env(root);
    auto it = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.first == key; });
    if (it != entries.end()) it->second = std::string(value);
    else entries.emplace_back(std::string(key), std::string(value));
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    write_root_env_file(root, entries);
}

bool unset_root_env(const std::filesystem::path& root, std::string_view key) {
    auto entries = read_root_env(root);
    const auto before = entries.size();
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const auto& e) { return e.first == key; }),
                  entries.end());
    if (entries.size() == before) return false;
    write_root_env_file(root, entries);
    return true;
}

std::vector<std::string> apply_root_env(const std::filesystem::path& root, std::vector<std::string> environment) {
    const auto overrides = read_root_env(root);
    for (const auto& [key, val] : overrides) {
        const std::string entry = key + "=" + val;
        bool replaced = false;
        for (auto& existing : environment) {
            if (existing.size() > key.size() && existing.compare(0, key.size(), key) == 0 && existing[key.size()] == '=') {
                existing = entry;
                replaced = true;
                break;
            }
        }
        if (!replaced) environment.push_back(entry);
    }
    return environment;
}

std::vector<InstalledApp> list_installed_apps(const std::filesystem::path& root) {
    std::vector<InstalledApp> apps;
    std::error_code error;
    const auto canonical = std::filesystem::canonical(root, error);
    const auto base = error ? root : canonical;
    const auto apps_dir = base / "Applications";
    if (!std::filesystem::is_directory(apps_dir, error)) return apps;
    for (const auto& entry : std::filesystem::directory_iterator(apps_dir, error)) {
        if (!entry.is_directory(error)) continue;
        const auto name = generic_text(entry.path().filename());
        if (ascii_lower(entry.path().extension().generic_string()) != ".app") continue;
        InstalledApp app;
        app.bundle_name = name;
        app.path = entry.path();
        app.guest_path = "/Applications/" + name;
        app.display_name = generic_text(entry.path().stem());
        try {
            const auto info = read_bundle_info(entry.path());
            app.executable = info.executable;
            app.identifier = info.identifier;
            app.version = info.version;
            app.icon_file = info.icon_file;
            if (!info.display_name.empty()) app.display_name = info.display_name;
            else if (!info.name.empty()) app.display_name = info.name;
        } catch (const std::exception&) {
        }
        const auto manifest = base / ".alchemy" / "links" / utf8_path(name + ".tsv");
        if (std::filesystem::is_regular_file(manifest, error)) {
            try { app.link_count = read_manifest(manifest).size(); } catch (const std::exception&) {}
        }
        apps.push_back(std::move(app));
    }
    std::sort(apps.begin(), apps.end(), [](const InstalledApp& a, const InstalledApp& b) {
        return ascii_lower(a.bundle_name) < ascii_lower(b.bundle_name);
    });
    return apps;
}

InstalledApp resolve_installed_app(const std::filesystem::path& root, std::string_view query) {
    if (query.empty()) throw std::runtime_error("application name must not be empty");
    const auto apps = list_installed_apps(root);
    const auto q_lower = ascii_lower(query);
    const auto q_stem = q_lower.ends_with(".app") ? q_lower.substr(0, q_lower.size() - 4) : q_lower;

    // 1. Exact bundle name match (case-sensitive, then case-insensitive)
    for (const auto& app : apps) if (app.bundle_name == query) return app;
    for (const auto& app : apps) {
        const auto lower = ascii_lower(app.bundle_name);
        if (lower == q_lower || lower == q_stem + ".app") return app;
    }
    // 2. Display name or bundle identifier match
    std::vector<const InstalledApp*> matches;
    for (const auto& app : apps) {
        if (ascii_lower(app.display_name) == q_lower ||
            (!app.identifier.empty() && ascii_lower(app.identifier) == q_lower))
            matches.push_back(&app);
    }
    if (matches.size() == 1) return *matches.front();
    if (matches.size() > 1) {
        std::string names;
        for (const auto* m : matches) {
            if (!names.empty()) names += ", ";
            names += m->bundle_name;
        }
        throw std::runtime_error("ambiguous application name '" + std::string(query) + "': matches " + names);
    }
    throw std::runtime_error("no installed application matching '" + std::string(query) + "' in " + generic_text(root));
}

void uninstall_app(const std::filesystem::path& root, std::string_view query, std::ostream& log) {
    const auto canonical = std::filesystem::canonical(root);
    const auto app = resolve_installed_app(canonical, query);
    if (const auto status = host::files::remove_tree(path_utf8(app.path)); !status)
        throw std::runtime_error("cannot remove " + generic_text(app.path) + ": " + std::string(host::name(status.error())));
    log << "Removed " << generic_text(app.path) << '\n';
    std::error_code error;
    const auto manifest = canonical / ".alchemy" / "links" / utf8_path(app.bundle_name + ".tsv");
    if (std::filesystem::remove(manifest, error)) log << "Removed link manifest " << generic_text(manifest) << '\n';
    install_detail::remove_desktop_records(canonical, app.bundle_name, log);
}

} // namespace alchemy
