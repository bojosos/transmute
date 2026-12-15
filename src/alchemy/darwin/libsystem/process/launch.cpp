// Darwin child processes over host::process: launch specification, target
// resolution, process creation in a kill-on-close job, and the built-in
// shell (include/alchemy/darwin_process.hpp, docs/ALCHEMY_PROCESS.md).
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/host/crypto.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/vm.hpp"
#include "alchemy/path.hpp"
#include "alchemy/process_tree.hpp"
#include "../fs/guest_metadata.hpp"
#include "open_file_status.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <thread>

namespace alchemy {
namespace {

constexpr std::uint32_t eperm = 1, enoent = 2, eio = 5, e2big = 7, enoexec = 8, enomem = 12,
    eacces = 13, einval = 22, enametoolong = 63;

std::string lower(std::string value) {
    for (auto& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return value;
}

std::string text_of(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::optional<std::string> env_value(const std::vector<std::string>& envp, std::string_view key) {
    for (const auto& entry : envp)
        if (entry.size() > key.size() && entry.compare(0, key.size(), key) == 0 && entry[key.size()] == '=')
            return entry.substr(key.size() + 1);
    return std::nullopt;
}

void env_set(std::vector<std::string>& envp, std::string_view key, std::string_view value) {
    const auto entry = std::string(key) + "=" + std::string(value);
    for (auto& item : envp)
        if (item.size() > key.size() && item.compare(0, key.size(), key) == 0 && item[key.size()] == '=') { item = entry; return; }
    envp.push_back(entry);
}

void env_unset(std::vector<std::string>& envp, std::string_view key) {
    std::erase_if(envp, [&](const std::string& item) {
        return item.size() > key.size() && item.compare(0, key.size(), key) == 0 && item[key.size()] == '=';
    });
}

// A path in the host's own form (native separators), UTF-8.
std::string native_text(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// ---- launch specification -------------------------------------------------------
constexpr std::array<char, 8> spec_magic{'A', 'L', 'C', 'H', 'S', 'P', 'C', '2'};
// Ordinary launches retain the existing format. A fork prefixes the regular
// fields with its event and snapshot length. The snapshot follows the fields
// so the parent can write it directly into the inherited section.
constexpr std::array<char, 8> fork_magic{'A', 'L', 'C', 'H', 'F', 'R', 'K', '1'};
// Suspended children acknowledge their stop but have no fork snapshot.
constexpr std::array<char, 8> stopped_magic{'A', 'L', 'C', 'H', 'S', 'T', 'P', '1'};
constexpr std::size_t max_spec_fields = 16U * 1024 * 1024;
constexpr std::uint64_t launch_ready_timeout_ns = 30'000'000'000ULL;

class SpecWriter {
public:
    void u32(std::uint32_t value) { for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i))); }
    void u64(std::uint64_t value) { u32(static_cast<std::uint32_t>(value)); u32(static_cast<std::uint32_t>(value >> 32)); }
    void blob(std::span<const std::uint8_t> value) {
        if (bytes.size() > max_spec_fields || value.size() > max_spec_fields - bytes.size())
            throw ProcessError(e2big, "child launch specification is too large");
        u32(static_cast<std::uint32_t>(value.size()));
        bytes.insert(bytes.end(), value.begin(), value.end());
    }
    void string(std::string_view value) { blob(std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size())); }
    void strings(const std::vector<std::string>& values) { u32(static_cast<std::uint32_t>(values.size())); for (const auto& value : values) string(value); }
    std::vector<std::uint8_t> bytes;
};

class SpecReader {
public:
    explicit SpecReader(std::span<const std::uint8_t> value) : data(value) {}
    std::uint32_t u32() {
        need(4); std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(data[at + static_cast<std::size_t>(i)]) << (8 * i);
        at += 4; return value;
    }
    std::uint64_t u64() { const auto low = u32(); return low | (static_cast<std::uint64_t>(u32()) << 32); }
    std::span<const std::uint8_t> remaining() const { return data.subspan(at); }
    std::vector<std::uint8_t> blob() { const auto size = u32(); need(size); std::vector<std::uint8_t> value(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + size)); at += size; return value; }
    std::string string() { const auto value = blob(); return {value.begin(), value.end()}; }
    std::vector<std::string> strings() { const auto count = u32(); if (count > (1U << 20)) bad(); std::vector<std::string> values; for (std::uint32_t i = 0; i < count; ++i) values.push_back(string()); return values; }
private:
    void need(std::size_t count) { if (count > data.size() - at) bad(); }
    [[noreturn]] static void bad() { throw std::runtime_error("Alchemy child launch specification is malformed"); }
    std::span<const std::uint8_t> data;
    std::size_t at{};
};
} // namespace

// Host-only pages. Only their creator allocates slots, and a slot is
// never reused: a descendant can still hold it after every local close.
struct OpenFileStatus::Page {
    static constexpr std::size_t bytes = 4096;
    static constexpr std::uint64_t magic = 0x3153545346444c41ULL; // ALDFSTS1
    struct Cell { std::uint64_t token; std::uint32_t bits; };
    static constexpr std::size_t capacity = (bytes - 8) / sizeof(Cell);
    struct Layout { std::uint64_t signature; Cell cells[capacity]; };
    static_assert(sizeof(Layout) <= bytes);
    static_assert(alignof(Cell) >= std::atomic_ref<std::uint32_t>::required_alignment);

    host::OwnedHandle section;
    Layout* view{};
    std::uint32_t next{};

    explicit Page(host::OwnedHandle handle) : section(std::move(handle)) {
        const auto mapped = host::sections::map(section.get(), 0, bytes, true);
        if (!mapped) throw ProcessError(libsystem::darwin_spawn_errno(mapped.error()), "cannot map open file status");
        view = reinterpret_cast<Layout*>(*mapped);
    }
    ~Page() { static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(view))); }
};

std::uint64_t OpenFileStatus::section_handle() const noexcept {
    return local_.load(std::memory_order_acquire) == published ? page_->section.get().value : 0;
}

class OpenFileStatusTransport {
    using Page = OpenFileStatus::Page;
    static constexpr std::uint32_t tag = 0x3153464f; // OFS1
    std::map<std::uintptr_t, host::Handle> exported_;

    static bool supported(ChildFdKind kind) {
        return kind == ChildFdKind::handle || kind == ChildFdKind::directory || kind == ChildFdKind::random;
    }

    static std::shared_ptr<Page> create_page() {
        const auto section = host::sections::create_fixed_anonymous(Page::bytes);
        if (!section) throw ProcessError(libsystem::darwin_spawn_errno(section.error()), "cannot create open file status");
        auto page = std::make_shared<Page>(host::OwnedHandle(*section));
        // A per-cell identity catches a stale handle or a corrupted slot
        // index even if it happens to select another live open description.
        auto& layout = *page->view;
        if (!host::crypto::random(std::as_writable_bytes(std::span(layout.cells))))
            throw ProcessError(eio, "cannot initialize open file status");
        layout.signature = Page::magic;
        for (auto& cell : layout.cells) cell.bits = UINT32_MAX;
        return page;
    }

    static void promote(OpenFileStatus& status) {
        if (status.local_.load(std::memory_order_acquire) == OpenFileStatus::published) return;
        static std::mutex gate;
        static std::weak_ptr<Page> current;
        std::lock_guard lock(gate);
        auto bits = status.local_.load(std::memory_order_acquire);
        if (bits == OpenFileStatus::published) return;
        auto page = current.lock();
        if (!page || page->next == Page::capacity) {
            page = create_page();
            current = page;
        }
        status.page_ = page;
        status.slot_ = page->next++;
        status.word_ = &page->view->cells[status.slot_].bits;
        // Until this CAS wins the mapped word is private. A racing local
        // update forces a retry with its new bits, never a stale overwrite.
        do {
            std::atomic_ref(*status.word_).store(bits, std::memory_order_relaxed);
        } while (!status.local_.compare_exchange_weak(bits, OpenFileStatus::published,
                                                       std::memory_order_release, std::memory_order_relaxed));
    }

public:
    template<class Duplicate>
    void encode(ChildFd& fd, const Duplicate& duplicate) {
        if (!fd.status || !supported(fd.kind)) return;
        if (!fd.blob.empty()) throw ProcessError(einval, "conflicting descriptor metadata");
        auto& status = *fd.status;
        promote(status);
        const auto& page = *status.page_;
        auto& handle = exported_[page.section.get().value];
        if (!handle) handle = duplicate(page.section.get());
        SpecWriter fields;
        fields.u32(tag); fields.u64(handle.value); fields.u32(status.slot_);
        fields.u64(page.view->cells[status.slot_].token);
        fd.blob = std::move(fields.bytes);
    }

    static void decode(ChildLaunch& launch, host::Handle mapping, const std::set<std::uint64_t>& inherited) {
        std::map<std::uint64_t, std::shared_ptr<Page>> pages;
        std::map<std::pair<std::uint64_t, std::uint32_t>, std::shared_ptr<OpenFileStatus>> slots;
        for (auto& fd : launch.fds) {
            if (!supported(fd.kind) || fd.blob.empty()) continue;
            SpecReader fields(fd.blob);
            if (fields.u32() != tag) throw std::runtime_error("unknown open file status format");
            const auto handle = fields.u64();
            const auto index = fields.u32();
            const auto token = fields.u64();
            if (fd.fd < 0 || fd.fd >= 4096 || (fd.kind == ChildFdKind::handle) != (fd.handle != 0) ||
                !fields.remaining().empty() || !handle || handle >= UINTPTR_MAX || index >= Page::capacity ||
                handle == mapping.value || inherited.contains(handle) ||
                (launch.ready_event && handle == launch.ready_event->get().value))
                throw std::runtime_error("invalid open file status reference");
            auto& page = pages[handle];
            if (!page) {
                const host::Handle section{static_cast<std::uintptr_t>(handle)};
                if (!host::sections::is_fixed_anonymous(section, Page::bytes))
                    throw std::runtime_error("invalid open file status section");
                page = std::make_shared<Page>(host::OwnedHandle(section));
            }
            auto& cell = page->view->cells[index];
            if (page->view->signature != Page::magic || cell.token != token ||
                (std::atomic_ref(cell.bits).load(std::memory_order_relaxed) & ~OpenFileStatus::mask))
                throw std::runtime_error("invalid open file status slot");
            auto& status = slots[{handle, index}];
            if (!status) {
                status = std::make_shared<OpenFileStatus>();
                status->page_ = page;
                status->slot_ = index;
                status->word_ = &cell.bits;
                // The parent may have changed the flags since the launch
                // was encoded. Never initialize an imported cell.
                status->local_.store(OpenFileStatus::published, std::memory_order_release);
            }
            fd.status = status;
            fd.blob.clear();
        }
    }
};

namespace {

std::vector<std::uint8_t> encode(const ChildLaunch& launch, host::Handle ready, std::size_t snapshot_size) {
    SpecWriter w;
    const auto& magic = launch.start_suspended ? stopped_magic : ready ? fork_magic : spec_magic;
    for (const auto c : magic) w.bytes.push_back(static_cast<std::uint8_t>(c));
    if (ready) {
        w.u64(ready.value);
        w.u32(static_cast<std::uint32_t>(snapshot_size));
    }
    w.string(launch.tool);
    w.string(text_of(launch.host_program));
    w.string(launch.guest_program);
    w.strings(launch.argv);
    w.strings(launch.envp);
    w.string(text_of(launch.cwd));
    w.u32(launch.pid); w.u32(launch.ppid); w.u32(launch.pgid); w.u32(launch.sid);
    w.u32(launch.umask); w.u32(launch.ignored_signals); w.u32(launch.signal_mask);
    w.u32(static_cast<std::uint32_t>(launch.fds.size()));
    for (const auto& fd : launch.fds) {
        w.u32(static_cast<std::uint32_t>(fd.fd)); w.u32(static_cast<std::uint32_t>(fd.kind));
        w.u64(fd.handle); w.u64(fd.flags); w.u32(static_cast<std::uint32_t>(fd.standard));
        w.string(fd.path); w.blob(fd.blob);
        w.u32(static_cast<std::uint32_t>(fd.socket_domain)); w.u32(static_cast<std::uint32_t>(fd.socket_type));
        w.u32(static_cast<std::uint32_t>(fd.socket_protocol));
        w.u32(fd.terminal); w.u32(fd.terminal_master ? 1U : 0U);
    }
    w.u32(static_cast<std::uint32_t>(launch.special_ports.size()));
    for (const auto& [which, wire] : launch.special_ports) { w.u32(which); w.blob(wire); }
    // Keep launch records without overrides byte-compatible. The optional
    // tail belongs to the fields, before any independent fork snapshot.
    if (!launch.resource_limits.empty() || !launch.subsystem_root_path.empty()) {
        w.u32(static_cast<std::uint32_t>(launch.resource_limits.size()));
        for (const auto& [resource, pair] : launch.resource_limits) {
            w.u32(static_cast<std::uint32_t>(resource));
            w.u64(pair[0]); w.u64(pair[1]);
        }
        if (!launch.subsystem_root_path.empty()) w.string(launch.subsystem_root_path);
    }
    if (w.bytes.size() > max_spec_fields) throw ProcessError(e2big, "child launch specification is too large");
    return std::move(w.bytes);
}

ChildLaunch decode(std::span<const std::uint8_t> bytes, host::Handle mapping) {
    const bool forked = bytes.size() >= fork_magic.size() && std::memcmp(bytes.data(), fork_magic.data(), fork_magic.size()) == 0;
    const bool suspended = bytes.size() >= stopped_magic.size() && std::memcmp(bytes.data(), stopped_magic.data(), stopped_magic.size()) == 0;
    if (bytes.size() < spec_magic.size() || (!forked && !suspended && std::memcmp(bytes.data(), spec_magic.data(), spec_magic.size()) != 0))
        throw std::runtime_error("Alchemy child launch specification has an unknown format");
    ChildLaunch launch;
    launch.start_suspended = suspended;
    auto fields = bytes.subspan(spec_magic.size());
    std::uint32_t snapshot_size = 0;
    if (forked || suspended) {
        SpecReader header(fields);
        const auto ready = header.u64();
        snapshot_size = header.u32();
        if (!ready || ready >= UINTPTR_MAX || ready == mapping.value || (forked != (snapshot_size != 0)) ||
            snapshot_size > max_fork_snapshot_size || snapshot_size > header.remaining().size())
            throw std::runtime_error("Alchemy child readiness header is malformed");
        fields = header.remaining().first(header.remaining().size() - snapshot_size);
        launch.ready_event = std::make_shared<host::OwnedHandle>(host::Handle{static_cast<std::uintptr_t>(ready)});
    }
    if (bytes.size() - snapshot_size > max_spec_fields) throw std::runtime_error("Alchemy child launch specification is too large");
    SpecReader r(fields);
    launch.tool = r.string();
    launch.host_program = utf8_path(r.string());
    launch.guest_program = r.string();
    launch.argv = r.strings();
    launch.envp = r.strings();
    launch.cwd = utf8_path(r.string());
    launch.pid = r.u32(); launch.ppid = r.u32(); launch.pgid = r.u32(); launch.sid = r.u32();
    launch.umask = r.u32(); launch.ignored_signals = r.u32(); launch.signal_mask = r.u32();
    const auto count = r.u32();
    if (count > 4096) throw std::runtime_error("Alchemy child launch specification has too many descriptors");
    std::set<std::uint64_t> inherited_handles;
    for (std::uint32_t i = 0; i < count; ++i) {
        ChildFd fd;
        fd.fd = static_cast<int>(r.u32()); fd.kind = static_cast<ChildFdKind>(r.u32());
        fd.handle = r.u64(); fd.flags = r.u64(); fd.standard = static_cast<int>(r.u32());
        fd.path = r.string(); fd.blob = r.blob();
        fd.socket_domain = static_cast<std::int32_t>(r.u32()); fd.socket_type = static_cast<std::int32_t>(r.u32());
        fd.socket_protocol = static_cast<std::int32_t>(r.u32());
        fd.terminal = r.u32(); fd.terminal_master = r.u32() != 0;
        if (fd.handle && (fd.handle >= UINTPTR_MAX || fd.handle == mapping.value ||
                          !inherited_handles.insert(fd.handle).second))
            throw std::runtime_error("Alchemy child descriptor has an invalid or repeated handle");
        if (fd.terminal) {
            if (fd.kind != ChildFdKind::socket || !fd.handle)
                throw std::runtime_error("Alchemy child terminal has no attributes section");
            fd.terminal_section = fd.handle;
        }
        launch.fds.push_back(std::move(fd));
    }
    const auto specials = r.u32();
    if (specials > 16) throw std::runtime_error("Alchemy child launch specification has too many special ports");
    for (std::uint32_t i = 0; i < specials; ++i) {
        const auto which = r.u32();
        launch.special_ports.emplace_back(which, r.blob());
    }
    if (!r.remaining().empty()) {
        const auto limits = r.u32();
        if (limits > 9 || (!limits && r.remaining().empty()))
            throw std::runtime_error("Alchemy child resource count is invalid");
        for (std::uint32_t i = 0; i < limits; ++i) {
            const auto resource = r.u32();
            const auto soft = r.u64(), hard = r.u64();
            if (resource > 8 || soft > hard || !launch.resource_limits.emplace(resource, std::array{soft, hard}).second)
                throw std::runtime_error("Alchemy child resource limits are invalid");
        }
        if (!r.remaining().empty()) {
            if (r.remaining().size() >= sizeof(std::uint32_t) + darwin_path_max)
                throw std::runtime_error("Alchemy child subsystem path is too long");
            launch.subsystem_root_path = r.string();
            if (launch.subsystem_root_path.empty() || launch.subsystem_root_path.find('\0') != std::string::npos)
                throw std::runtime_error("Alchemy child subsystem path is invalid");
        }
    }
    if (!r.remaining().empty()) throw std::runtime_error("Alchemy child launch specification has trailing data");
    if (launch.ready_event) {
        for (const auto& fd : launch.fds)
            if (fd.handle == launch.ready_event->get().value)
                throw std::runtime_error("Alchemy readiness event aliases an inherited descriptor");
    }
    if (forked) {
        if (!launch.tool.empty() || launch.host_program.empty())
            throw std::runtime_error("Alchemy fork requires a guest executable");
        const auto snapshot = bytes.last(snapshot_size);
        launch.fork_snapshot.assign(snapshot.begin(), snapshot.end());
    }
    OpenFileStatusTransport::decode(launch, mapping, inherited_handles);
    return launch;
}

// ---- guest paths ------------------------------------------------------------------------------
bool is_shell_path(std::string_view path) {
    return path == "/bin/sh" || path == "/bin/bash" || path == "/usr/bin/sh" || path == "/usr/bin/bash" ||
        path == "/bin/zsh" || path == "/usr/bin/zsh" || path == "/bin/dash";
}
bool is_env_path(std::string_view path) { return path == "/usr/bin/env" || path == "/bin/env"; }
// launchctl: only "asuser <uid> <program> [arguments]" (resolve_exec).
bool is_launchctl_path(std::string_view path) { return path == "/bin/launchctl"; }
// macOS system programs Alchemy answers itself (run_child_tool): their guest
// binaries do not exist, but guest build systems and installers call them.
std::string_view system_tool(std::string_view path) {
    if (path == "/bin/echo") return "echo";
    if (path == "/bin/ls") return "ls";
    if (path == "/bin/sleep") return "sleep";
    if (path == "/usr/bin/uname") return "uname";
    if (path == "/usr/bin/sw_vers") return "sw_vers";
    if (path == "/usr/sbin/sysctl") return "sysctl";
    if (path == "/usr/bin/vm_stat") return "vm_stat";
    if (path == "/usr/sbin/lsof" || path == "/usr/bin/lsof") return "lsof";
    if (path == "/usr/bin/grep" || path == "/bin/grep") return "grep";
    if (path == "/usr/bin/gencat") return "gencat";
    if (path == "/usr/libexec/ApplicationFirewall/socketfilterfw") return "socketfilterfw";
    return {};
}
bool is_python_path(std::string_view path) {
    for (const std::string_view directory : {"/usr/bin/", "/usr/local/bin/", "/opt/homebrew/bin/"}) {
        if (!path.starts_with(directory)) continue;
        const auto name = path.substr(directory.size());
        if (name == "python" || name == "python3") return true;
        if (name.starts_with("python3.") && name.size() > 8 &&
            std::all_of(name.begin() + 8, name.end(), [](char c) { return c >= '0' && c <= '9'; })) return true;
    }
    return false;
}

enum class FileKind { missing, denied, directory, bundle, macho, script, text, windows, elf, other };

FileKind classify(const std::filesystem::path& host, const ExecEnvironment& environment, std::string* first_line = nullptr) {
    std::error_code error;
    const auto status = std::filesystem::status(host, error);
    if (error == std::errc::permission_denied) return FileKind::denied;
    if (error || !std::filesystem::exists(status)) return FileKind::missing;
    if (std::filesystem::is_directory(status)) {
        const auto name = lower(text_of(host.filename()));
        return name.ends_with(".app") ? FileKind::bundle : FileKind::directory;
    }
    if (!std::filesystem::is_regular_file(status)) return FileKind::other;
    // Stat projects host files onto guest uid and gid 1000. The superuser
    // still needs at least one execute bit.
    const auto mode = libsystem::explicit_mode(host);
    const unsigned execute = environment.user_id == 0 ? 0111U : environment.user_id == 1000 ? 0100U :
                             environment.group_id == 1000 ? 0010U : 0001U;
    if (mode && !(*mode & execute)) return FileKind::denied;
    std::ifstream input(host, std::ios::binary);
    if (!input) return FileKind::denied;
    std::array<char, 512> head{};
    input.read(head.data(), head.size());
    const auto count = static_cast<std::size_t>(input.gcount());
    if (count >= 4) {
        const auto b = reinterpret_cast<const unsigned char*>(head.data());
        const std::uint32_t le = b[0] | (b[1] << 8) | (b[2] << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
        if (le == 0xfeedfacfU || le == 0xfeedfaceU || le == 0xbebafecaU || le == 0xbfbafecaU) return FileKind::macho;
        if (le == 0x464c457fU) return FileKind::elf;
    }
    if (count >= 2 && head[0] == '#' && head[1] == '!') {
        if (first_line) {
            std::string line(head.data() + 2, count - 2);
            const auto end = line.find('\n');
            if (end == std::string::npos && count == head.size())
                throw ProcessError(enoexec, "#! line of " + text_of(host) + " exceeds 510 bytes");
            if (end != std::string::npos) line.resize(end);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            *first_line = line;
        }
        return FileKind::script;
    }
    if (count >= 2 && head[0] == 'M' && head[1] == 'Z') return FileKind::windows;
    // A readable data file does not implicitly become a shell program.
    // Imported Mach-O images and #! scripts retain their existing defaults.
    if (mode && !input.bad() && std::all_of(head.begin(), head.begin() + count, [](unsigned char ch) {
        return (ch >= 0x20 && ch != 0x7f) || ch == '\n' || ch == '\r' || ch == '\t';
    })) return FileKind::text;
    return FileKind::other;
}

std::optional<std::filesystem::path> python_alias(const ExecEnvironment& environment) {
    if (const auto value = env_value(environment.host_environment, "ALCHEMY_GUEST_PYTHON"); value && !value->empty()) {
        const auto host = utf8_path(*value);
        if (classify(host, environment) == FileKind::macho) return host;
    }
    const auto& main = environment.main_executable;
    if (main.empty()) return std::nullopt;
    if (lower(text_of(main.filename())).starts_with("python3")) return main;
    // The bundled interpreter of an application: <X.app>/Contents/Resources/<version>/python/bin/python3*.
    for (auto at = main.parent_path(); !at.empty() && at != at.parent_path(); at = at.parent_path()) {
        if (lower(text_of(at.filename())) != "contents" || !lower(text_of(at.parent_path().filename())).ends_with(".app")) continue;
        std::error_code error;
        std::vector<std::filesystem::path> found;
        for (std::filesystem::directory_iterator version(at / "Resources", error), end; !error && version != end; version.increment(error)) {
            const auto bin = version->path() / "python" / "bin";
            std::error_code inner;
            for (std::filesystem::directory_iterator file(bin, inner), last; !inner && file != last; file.increment(inner)) {
                const auto name = lower(text_of(file->path().filename()));
                if (name.starts_with("python3") && classify(file->path(), environment) == FileKind::macho) found.push_back(file->path());
            }
        }
        std::sort(found.begin(), found.end());
        if (!found.empty()) return found.back();   // python3.11 sorts after python3
        break;
    }
    return std::nullopt;
}

std::vector<std::string> split_path(const std::vector<std::string>& envp) {
    const auto value = env_value(envp, "PATH").value_or("/usr/bin:/bin");
    std::vector<std::string> result;
    std::size_t start = 0;
    for (;;) {
        const auto end = value.find(':', start);
        result.push_back(value.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return result;
}

} // namespace

std::uint32_t darwin_wait_status(std::uint32_t code) noexcept {
    if ((code & 0xffffff00U) == child_signal_exit_marker) return code & 0x7f;
    if (code >= 0xc0000000U) {
        switch (code) {
        case 0xc0000005U: case 0xc00000fdU: return 11;   // access violation, stack overflow: SIGSEGV
        case 0xc000001dU: case 0xc0000096U: return 4;    // illegal or privileged instruction: SIGILL
        case 0xc0000094U: case 0xc0000095U: return 8;    // integer divide by zero, overflow: SIGFPE
        case 0xc000013aU: return 2;                      // console Ctrl+C: SIGINT
        case 0xc0000409U: return 6;                      // fail-fast: SIGABRT
        default: return 9;                               // ended externally: SIGKILL
        }
    }
    return (code & 0xff) << 8;
}

bool virtual_program(std::string_view guest_path, const ExecEnvironment& environment) {
    if (is_shell_path(guest_path) || is_env_path(guest_path) || is_launchctl_path(guest_path) || !system_tool(guest_path).empty()) return true;
    return is_python_path(guest_path) && python_alias(environment).has_value();
}

bool guest_executable(std::string_view guest_path, const ExecEnvironment& environment) {
    if (is_shell_path(guest_path) || is_env_path(guest_path) || is_launchctl_path(guest_path) || !system_tool(guest_path).empty()) return true;
    if (is_python_path(guest_path)) return python_alias(environment).has_value();
    try {
        const auto kind = classify(environment.map_path(guest_path), environment);
        return kind == FileKind::macho || kind == FileKind::script || kind == FileKind::bundle || kind == FileKind::text;
    } catch (...) { return false; }
}

std::string search_path(std::string_view file, const std::vector<std::string>& envp, const ExecEnvironment& environment) {
    if (file.empty()) throw ProcessError(enoent, "empty program name");
    if (file.find('/') != std::string_view::npos) return std::string(file);
    bool denied = false;
    for (const auto& directory : split_path(envp)) {
        std::string_view dir = directory.empty() ? std::string_view(".") : std::string_view(directory);
        while (dir.size() > 1 && dir.back() == '/') dir.remove_suffix(1);
        const auto candidate = std::string(dir) + (dir == "/" ? "" : "/") + std::string(file);
        if (candidate.size() >= darwin_path_max) continue;
        if (is_shell_path(candidate) || is_env_path(candidate) || is_launchctl_path(candidate) || !system_tool(candidate).empty()) return candidate;
        if (is_python_path(candidate)) { if (python_alias(environment)) return candidate; continue; }
        try {
            const auto host = environment.map_path(candidate);
            const auto kind = classify(host, environment);
            if (kind == FileKind::missing) continue;
            if (kind == FileKind::directory || kind == FileKind::denied) { denied = true; continue; }
            // System directories may also expose the host's commands (for
            // example /usr/bin/echo on Linux). Keep looking for the Darwin
            // program. Explicit paths and app directories retain ENOEXEC.
            if ((kind == FileKind::elf || kind == FileKind::windows) &&
                (dir == "/usr/bin" || dir == "/bin" || dir == "/usr/sbin" || dir == "/sbin")) continue;
            return candidate;
        } catch (const ProcessError&) { continue; } catch (const std::exception&) { continue; }
    }
    throw ProcessError(denied ? eacces : enoent, std::string(file) + ": not found in PATH");
}

ExecTarget resolve_exec(std::string_view guest_path, std::vector<std::string> argv, std::vector<std::string>& envp,
                        const ExecEnvironment& environment, ExecFallback fallback) {
    std::string path(guest_path);
    for (int depth = 0; depth < 6; ++depth) {
        if (path.empty()) throw ProcessError(enoent, "empty program path");
        if (path.size() >= darwin_path_max) throw ProcessError(enametoolong, "program path is too long");
        if (is_shell_path(path)) return {"sh", {}, path, std::move(argv)};
        if (const auto tool = system_tool(path); !tool.empty()) return {std::string(tool), {}, path, std::move(argv)};
        if (is_env_path(path)) {
            // env [-i] [NAME=VALUE ...] [utility [argument ...]], resolved here
            // (the env process would exec the utility with the same pid).
            std::size_t index = 1;
            for (; index < argv.size(); ++index) {
                const auto& item = argv[index];
                if (item == "-i" || item == "-") { envp.clear(); continue; }
                if (item == "-u" && index + 1 < argv.size()) { env_unset(envp, argv[++index]); continue; }
                if (item == "--") { ++index; break; }
                if (item.starts_with('-')) throw ProcessError(einval, "env: unsupported option " + item);
                const auto equals = item.find('=');
                if (equals == std::string::npos || equals == 0) break;
                env_set(envp, item.substr(0, equals), item.substr(equals + 1));
            }
            if (index >= argv.size()) return {"env", {}, path, std::move(argv)};
            path = search_path(argv[index], envp, environment);
            argv.erase(argv.begin(), argv.begin() + static_cast<std::ptrdiff_t>(index));
            continue;
        }
        if (is_launchctl_path(path)) {
            // launchctl asuser <uid> <program> [arguments]: the program in that
            // user's launchd bootstrap. Alchemy has one user session, so for the
            // caller's own user (or from root) it is the program itself, resolved
            // here as exec would. Every other launchctl use is the built-in tool
            // talking to the session launchd (darwin/launchd/launchctl.cpp); it
            // finds the Alchemy root from the calling program.
            if (argv.size() < 4 || argv[1] != "asuser") return {"launchctl", environment.main_executable, path, std::move(argv)};
            const auto& user = argv[2];
            if (user.empty() || user.size() > 10 || !std::all_of(user.begin(), user.end(), [](char c) { return c >= '0' && c <= '9'; }))
                throw ProcessError(einval, "launchctl asuser: bad uid " + user);
            const auto uid = static_cast<std::uint32_t>(std::stoul(user));
            if (uid != environment.user_id && environment.user_id != 0)
                throw ProcessError(eperm, "launchctl asuser " + user + ": not this process's user (" + std::to_string(environment.user_id) + ")");
            path = search_path(argv[3], envp, environment);
            argv.erase(argv.begin(), argv.begin() + 3);
            continue;
        }
        if (is_python_path(path)) {
            const auto alias = python_alias(environment);
            if (!alias) throw ProcessError(enoent, path + ": no guest Python is configured (ALCHEMY_GUEST_PYTHON, or a bundled "
                "<App>.app/Contents/Resources/*/python/bin/python3*)");
            return {"", *alias, path, std::move(argv)};
        }
        const auto host = environment.map_path(path);
        std::string line;
        switch (classify(host, environment, &line)) {
        case FileKind::missing: throw ProcessError(enoent, path + ": no such file");
        case FileKind::denied: throw ProcessError(eacces, path + ": permission denied");
        case FileKind::directory: throw ProcessError(eacces, path + ": is a directory");
        case FileKind::bundle:
        case FileKind::macho: return {"", host, path, std::move(argv)};
        case FileKind::windows:
            throw ProcessError(enoexec, path + ": is a Windows executable; Alchemy never runs host programs from guest paths");
        case FileKind::elf:
            throw ProcessError(enoexec, path + ": is an ELF executable; Alchemy never runs host programs from guest paths");
        case FileKind::text:
            if (depth == 0 && fallback == ExecFallback::shell) {
                if (argv.empty()) argv.emplace_back("sh");
                argv.insert(argv.begin() + 1, path);
                if (path.starts_with('-')) argv.insert(argv.begin() + 1, "--");
                return {"sh", {}, "/bin/sh", std::move(argv)};
            }
            [[fallthrough]];
        case FileKind::other: throw ProcessError(enoexec, path + ": not a Mach-O program or #! script");
        case FileKind::script: {
            std::size_t at = 0;
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) ++at;
            auto end = at;
            while (end < line.size() && line[end] != ' ' && line[end] != '\t') ++end;
            const auto interpreter = line.substr(at, end - at);
            while (end < line.size() && (line[end] == ' ' || line[end] == '\t')) ++end;
            auto argument = line.substr(end);
            while (!argument.empty() && (argument.back() == ' ' || argument.back() == '\t')) argument.pop_back();
            if (interpreter.empty()) throw ProcessError(enoexec, path + ": empty #! interpreter");
            std::vector<std::string> next{interpreter};
            if (!argument.empty()) next.push_back(argument);
            next.push_back(path);
            if (argv.size() > 1) next.insert(next.end(), argv.begin() + 1, argv.end());
            argv = std::move(next);
            path = interpreter;
            continue;
        }
        }
    }
    throw ProcessError(enoexec, std::string(guest_path) + ": too many nested #! interpreters");
}

// ---- process creation -------------------------------------------------------------------------
SpawnedProcess spawn_child(const SpawnRequest& request) {
    return spawn_fork_child(request, {});
}

static SpawnedProcess spawn_once(const SpawnRequest& request, std::span<const host::OwnedHandle> sections) {
    using libsystem::darwin_spawn_errno;
    const auto snapshot_size = request.fork_snapshot.size();
    if (snapshot_size > max_fork_snapshot_size) throw ProcessError(e2big, "fork snapshot exceeds 64 MiB");
    if (request.fds.size() > 4096) throw ProcessError(e2big, "too many descriptors in child launch");
    struct Owned {
        std::vector<host::Handle> handles;
        ~Owned() { for (const auto handle : handles) host::close(handle); }
    } owned;
    owned.handles.reserve(request.fds.size() * 2 + 2); // descriptors, status pages, readiness event and launch section
    const auto duplicate_for_child = [](host::Handle source) -> host::Handle {
        if (!source) return {};
        const auto copy = host::process::inheritable(source);
        if (!copy) throw ProcessError(darwin_spawn_errno(copy.error()), "cannot pass a descriptor to the child (DuplicateHandle)");
        return *copy;
    };
    const auto inheritable = [&](host::Handle source) -> host::Handle {
        const auto copy = duplicate_for_child(source);
        if (copy) owned.handles.push_back(copy);
        return copy;
    };
    host::Handle ready;
    if (snapshot_size || request.start_suspended) {
        if (snapshot_size && (request.start_suspended || !request.target.tool.empty() || request.target.host_program.empty()))
            throw ProcessError(einval, "fork requires a guest executable");
        const auto event = host::sync::create_event(true, false);
        if (!event) throw ProcessError(darwin_spawn_errno(event.error()), "cannot create the child readiness event");
        const host::OwnedHandle original(*event);
        ready = inheritable(original.get());
    }
    ChildLaunch launch;
    launch.start_suspended = request.start_suspended;
    launch.tool = request.target.tool;
    launch.host_program = request.target.host_program;
    launch.guest_program = request.target.guest_program;
    launch.argv = request.target.argv;
    launch.envp = request.envp;
    launch.cwd = request.cwd;
    launch.pid = request.pid; launch.ppid = request.ppid; launch.pgid = request.pgid; launch.sid = request.sid;
    launch.umask = request.umask; launch.ignored_signals = request.ignored_signals; launch.signal_mask = request.signal_mask;
    launch.resource_limits = request.resource_limits;
    launch.subsystem_root_path = request.subsystem_root_path;
    std::array<host::Handle, 3> standard{};
    host::OwnedHandle diagnostics;
    OpenFileStatusTransport statuses;
    std::vector<std::pair<std::size_t, host::Handle>> sockets;
    for (const auto& fd : request.fds) {
        ChildFd entry = fd;
        if (fd.kind == ChildFdKind::standard) {
            using host::process::Standard;
            const auto source = host::process::standard_handle(fd.standard == 0 ? Standard::input : fd.standard == 1 ? Standard::output : Standard::error);
            if (!source) continue;   // no host stream: the descriptor is closed
            entry.kind = ChildFdKind::handle;
            entry.flags = fd.standard == 0 ? 0 : 1;
            entry.handle = inheritable(source).value;
        } else if (fd.kind == ChildFdKind::handle) {
            entry.handle = inheritable(host::Handle{static_cast<std::uintptr_t>(fd.handle)}).value;
        } else if (fd.kind == ChildFdKind::socket) {
            sockets.emplace_back(launch.fds.size(), host::Handle{static_cast<std::uintptr_t>(fd.handle)});
            // A spawned parent can close both PTY ends before its child even
            // enters main. Reserve the original number through child import.
            if (fd.terminal && !fd.terminal_section)
                throw ProcessError(eio, "cannot pass a private terminal to a child");
            entry.handle = fd.terminal ? inheritable(host::Handle{static_cast<std::uintptr_t>(fd.terminal_section)}).value : 0;
        }
        // Only unchanged host streams serve both the runtime and the guest.
        // A guest redirection must have a single owner: keeping its pipe as
        // a host stream too would delay EOF until the whole child exits.
        if (fd.kind == ChildFdKind::standard && fd.fd == fd.standard && fd.fd >= 0 && fd.fd < 3)
            standard[static_cast<std::size_t>(entry.fd)] = host::Handle{static_cast<std::uintptr_t>(entry.handle)};
        else if (fd.fd == 2) {
            // Host diagnostics stay on the original stderr, outside the
            // guest descriptor table and its close/dup2 lifetime.
            diagnostics.reset(duplicate_for_child(host::process::standard_handle(host::process::Standard::error)));
            standard[2] = diagnostics.get();
        }
        statuses.encode(entry, inheritable);
        launch.fds.push_back(std::move(entry));
    }
    // Room for the socket records written once the child's id is known (a
    // host socket export is under a kilobyte).
    auto bytes = encode(launch, ready, snapshot_size);
    const auto capacity = sizeof(std::uint64_t) + bytes.size() + snapshot_size + sockets.size() * (1024 + 64) + 4096;
    const auto mapping = host::sections::create_section(capacity, true);
    if (!mapping) throw ProcessError(darwin_spawn_errno(mapping.error()), "cannot create the child launch specification");
    owned.handles.push_back(*mapping);

    host::process::Spawn options;
    const auto self = host::process::image_path(host::process::current_pid());
    if (!self) throw ProcessError(eio, "cannot read the Alchemy executable path");
    options.program = *self;
    options.arguments = request.launch_options;
    {
        std::ostringstream handle_text;
        handle_text << std::hex << mapping->value;
        options.arguments.push_back("--alchemy-child-spec");
        options.arguments.push_back(handle_text.str());
    }
    if (request.target.tool.empty()) {
        options.arguments.push_back("--");
        options.arguments.push_back(native_text(request.target.host_program));
    }
    std::error_code ignored;
    if (!request.cwd.empty() && std::filesystem::is_directory(request.cwd, ignored)) options.working_directory = native_text(request.cwd);
    options.standard_input = standard[0];
    options.standard_output = standard[1];
    options.standard_error = standard[2];
    options.inherit = owned.handles;
    if (!sections.empty() && !snapshot_size) throw ProcessError(einval, "section inheritance requires a process fork");
    for (const auto& section : sections) options.inherit.push_back(section.get());
    options.new_group = request.new_session || request.new_group;
    options.suspended = true;
    options.exit_channel_option = "--alchemy-child-status";
    // The root of an Alchemy process tree (started from the host) puts its children in its
    // kill-on-close job, and their descendants join it too (nested jobs), so nothing outlives
    // the tree. Deeper processes don't add their own: as on Darwin, a child outlives the
    // parent that spawned it (GoogleUpdater's launcher starts its server and exits at once).
    const auto self_record = process_tree::self();
    options.end_with_parent = !self_record || self_record->ppid <= 1;
    const auto spawned = host::process::spawn(options);
    if (!spawned) {
        if (spawned.error() == host::Error::out_of_range) throw ProcessError(e2big, "child command line is too long");
        throw ProcessError(darwin_spawn_errno(spawned.error()), "cannot start the Alchemy child process");
    }
    struct Started {
        const host::process::Child& value; bool forked; bool keep{};
        ~Started() {
            if (!keep) {
                const auto stopped = host::process::terminate(value.process, 1);
                if (forked && (stopped || host::process::exit_code(value.process)))
                    static_cast<void>(host::process::wait_exit(value.process));
                host::close(value.process);
            }
            host::close(value.thread);
        }
    } started{*spawned, snapshot_size != 0};
    if (request.special_ports) launch.special_ports = request.special_ports(spawned->pid);
    if (!sockets.empty() || !launch.special_ports.empty()) {
        for (const auto& [index, socket] : sockets) {
            auto blob = host::net::export_socket(socket, spawned->pid);
            if (!blob) throw ProcessError(eio, "cannot pass a socket to the child (WSADuplicateSocketW)");
            launch.fds[index].blob = std::move(*blob);
        }
        bytes = encode(launch, ready, snapshot_size);
    }
    if (bytes.size() > capacity - sizeof(std::uint64_t) - snapshot_size)
        throw ProcessError(enomem, "child launch specification overflow");
    {
        const auto view = host::sections::map(*mapping, 0, static_cast<std::size_t>(capacity), true);
        if (!view) throw ProcessError(darwin_spawn_errno(view.error()), "cannot write the child launch specification");
        auto* target = reinterpret_cast<std::uint8_t*>(*view);
        const auto size = static_cast<std::uint64_t>(bytes.size() + snapshot_size);
        std::memcpy(target, &size, sizeof(size));
        std::memcpy(target + sizeof(size), bytes.data(), bytes.size());
        if (snapshot_size)
            std::memcpy(target + sizeof(size) + bytes.size(), request.fork_snapshot.data(), snapshot_size);
        static_cast<void>(host::sections::unmap(*view));
    }
    if (const auto resumed = host::process::resume(spawned->thread); !resumed)
        throw ProcessError(darwin_spawn_errno(resumed.error()), "cannot resume the child");
    if (ready) {
        // The child can finish before we wake. A signalled event takes
        // precedence over process exit so a fast _exit still succeeds.
        const std::array wait_for{ready, spawned->process};
        const auto result = host::sync::wait_any(wait_for, launch_ready_timeout_ns);
        if (!result) {
            if (result.error() == host::Error::timed_out)
                throw ProcessError(libsystem::darwin::etimedout, snapshot_size ?
                    "fork child timed out during restoration" : "spawned child did not acknowledge suspension");
            throw ProcessError(darwin_spawn_errno(result.error()), "cannot wait for the child to become ready");
        }
        if (*result != 0) {
            if (!snapshot_size) throw ProcessError(eio, "child exited before acknowledging suspension");
            const auto code = host::process::exit_code(spawned->process);
            if (code && *code == fork_image_conflict_exit) throw ForkImageConflict{};
            throw ProcessError(eio, "fork child exited before restoring guest state");
        }
    }
    started.keep = true;
    // The spawn-only mode records child argv without enabling exit diagnostics.
    static const bool trace = [] {
        const auto value = host::process::environment("ALCHEMY_TRACE_PROCESS");
        return value && (*value == "spawn" || value->starts_with("1"));
    }();
    if (trace) {
        std::ostringstream line;
        line << "[alchemy process] child " << spawned->pid << " of " << host::process::current_pid() << ": "
             << (request.target.tool.empty() ? request.target.guest_program : request.target.tool);
        for (const auto& argument : request.target.argv) line << " '" << argument << "'";
        line << " (" << request.fds.size() << " descriptors)\n";
        const auto text = line.str();
        static_cast<void>(host::files::write(host::process::standard_handle(host::process::Standard::error),
                                             std::as_bytes(std::span(text.data(), text.size()))));
    }
    return {reinterpret_cast<void*>(spawned->process.value), spawned->pid};
}

SpawnedProcess spawn_fork_child(const SpawnRequest& request, std::span<const host::OwnedHandle> sections) {
    for (unsigned attempt = 0;; ++attempt) {
        try {
            return spawn_once(request, sections);
        } catch (const ForkImageConflict&) {
            // The previous process and its handles have been released. Only
            // retry a pre-acknowledgement image placement conflict, once.
            if (attempt != 0) throw ProcessError(enomem, "fork child could not reserve the original image addresses");
        }
    }
}

ChildLaunch read_child_launch(std::string_view handle_text) {
    std::uintptr_t value = 0;
    const auto [end, error] = std::from_chars(handle_text.data(), handle_text.data() + handle_text.size(), value, 16);
    if (error != std::errc{} || end != handle_text.data() + handle_text.size() || !value || value == UINTPTR_MAX)
        throw std::runtime_error("invalid --alchemy-child-spec handle");
    const host::OwnedHandle mapping(host::Handle{value});
    // The whole section (size 0); its extent bounds the recorded size.
    const auto view = host::sections::map(mapping.get(), 0, 0, false);
    if (!view) throw std::runtime_error("cannot read the Alchemy child launch specification");
    struct Unmap { std::uintptr_t view; ~Unmap() { static_cast<void>(host::sections::unmap(view)); } } unmap{*view};
    const auto region = host::vm::query(*view);
    std::uint64_t size = 0;
    if (!region || region->size < sizeof(size)) throw std::runtime_error("Alchemy child launch specification is truncated");
    std::memcpy(&size, reinterpret_cast<const void*>(*view), sizeof(size));
    if (size > region->size - sizeof(size) || size > max_spec_fields + max_fork_snapshot_size)
        throw std::runtime_error("Alchemy child launch specification is truncated or oversized");
    return decode(std::span(reinterpret_cast<const std::uint8_t*>(*view) + sizeof(size), static_cast<std::size_t>(size)), mapping.get());
}

void acknowledge_fork(const ChildLaunch& launch) {
    if (!launch.ready_event || !*launch.ready_event || launch.fork_snapshot.empty())
        throw std::runtime_error("Alchemy fork acknowledgement without an active restore");
    const host::OwnedHandle event(std::move(*launch.ready_event));
    std::vector<std::uint8_t>().swap(launch.fork_snapshot);
    if (!host::sync::set_event(event.get())) throw std::runtime_error("cannot acknowledge Alchemy fork restoration");
}

void await_spawn_resume(const ChildLaunch& launch) {
    if (!launch.start_suspended) return;
    if (!launch.ready_event || !*launch.ready_event || !launch.fork_snapshot.empty())
        throw std::runtime_error("Alchemy suspended spawn has no readiness event");
    if (!process_tree::stop_self(17 /* SIGSTOP */, [&] {
        const host::OwnedHandle event(std::move(*launch.ready_event));
        if (!host::sync::set_event(event.get())) throw std::runtime_error("cannot acknowledge Alchemy child suspension");
    })) throw std::runtime_error("cannot publish Alchemy child suspension");
}

// ---- descriptors of the root process ----------------------------------------------------------
ChildFd open_root_descriptor(std::string_view spec) {
    const auto fail = [&](std::string_view why) {
        return std::runtime_error("--fd " + std::string(spec) + ": " + std::string(why));
    };
    const auto equals = spec.find('=');
    const auto colon = spec.find(':', equals == std::string_view::npos ? 0 : equals);
    if (equals == std::string_view::npos || colon == std::string_view::npos) throw fail("expected N=MODE:TARGET");
    int fd = 0;
    const auto number = spec.substr(0, equals);
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), fd);
    if (number.empty() || error != std::errc{} || end != number.data() + number.size())
        throw fail("the descriptor is not a number");
    // 0-2 are the host standard streams (the launcher's own redirections).
    if (fd < 3 || fd >= 4096) throw fail("the descriptor must be 3..4095");
    const auto mode = spec.substr(equals + 1, colon - equals - 1);
    const auto target = spec.substr(colon + 1);
    // Darwin status flags: O_RDONLY 0, O_WRONLY 1, O_RDWR 2, O_APPEND 8.
    std::uint64_t flags = 0;
    auto access = host::files::Access::read;
    if (mode == "r") flags = 0;
    else if (mode == "w") { flags = 1; access = host::files::Access::write; }
    else if (mode == "a") { flags = 1 | 8; access = host::files::Access::write; }
    else if (mode == "rw") { flags = 2; access = host::files::Access::read_write; }
    else throw fail("the mode must be r, w, a or rw");
    if (target.empty()) throw fail("no target");
    ChildFd result;
    result.fd = fd; result.kind = ChildFdKind::handle; result.flags = flags;
    if (target.starts_with("handle:")) {
        // A host handle this process inherited: the descriptor takes over a
        // private duplicate, so guest children see it only through their table.
        auto text = target.substr(7);
        int base = 10;
        if (text.starts_with("0x") || text.starts_with("0X")) { text.remove_prefix(2); base = 16; }
        std::uintptr_t value = 0;
        const auto [handle_end, handle_error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
        if (text.empty() || handle_error != std::errc{} || handle_end != text.data() + text.size() || !value)
            throw fail("the handle is not a number");
        const host::Handle inherited{value};
        if (host::files::kind(inherited) == host::files::Kind::unknown) throw fail("not an open file or pipe handle");
        const auto copy = host::duplicate(inherited);
        if (!copy) throw fail("cannot take the handle (" + std::string(host::name(copy.error())) + ")");
        host::close(inherited);
        result.handle = copy->value;
        return result;
    }
    // A host path: a file or a named pipe. Pipes and devices open as they
    // are; a file opened for w is truncated, w/a/rw create a missing file.
    // The guest can clear O_APPEND with F_SETFL or use pwrite. Keep the
    // handle positionable and request append placement on sequential writes.
    auto opened = host::files::open(target, access, host::files::Create::open_existing);
    if (!opened && opened.error() == host::Error::not_found && mode != "r")
        opened = host::files::open(target, access, host::files::Create::open_or_create);
    if (!opened) throw fail("cannot open (" + std::string(host::name(opened.error())) + ")");
    host::OwnedHandle owned(*opened);
    if (host::files::kind(owned.get()) == host::files::Kind::file) {
        if (mode == "w") {
            if (const auto truncated = host::files::set_size(owned.get(), 0); !truncated)
                throw fail("cannot truncate (" + std::string(host::name(truncated.error())) + ")");
        }
        result.path = std::string(target);
    }
    result.handle = owned.release().value;
    return result;
}

} // namespace alchemy
