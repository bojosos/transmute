#pragma once
// The private interface of DarwinServices (include/alchemy/darwin_services.hpp):
// helpers and DarwinServices::Impl, shared by the libSystem translation units
// that define Impl's installers (services.cpp, fs/files.cpp,
// process/identity.cpp, process/process_model.cpp, net/sockets.cpp).
// Include it first: it sets the CRT macros.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "alchemy/darwin_services.hpp"
#include "alchemy/darwin/libsystem/process/ipc_limits.hpp"
#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/alchemy_root.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/darwin_locale.hpp"
#include "alchemy/darwin_libsystem_extra.hpp"
#include "alchemy/darwin/libsystem/malloc/malloc_zones.hpp"
#include "alchemy/darwin/libsystem/fs/guest_metadata.hpp"
#include "alchemy/darwin/libsystem/fs/symlink_records.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin/libsystem/system_directories.hpp"
#include "alchemy/host/crypto.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/network_policy.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/process_tree.hpp"
#include "alchemy/record_locks.hpp"
#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin/libsystem/process/open_file_status.hpp"
#include "alchemy/darwin_support.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/darwin_vm_space.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/mach_port_events.hpp"
#include "alchemy/path.hpp"
#include "alchemy/hash_map.hpp"
#include "alchemy/perf.hpp"

#include <functional>

#include <algorithm>
#include <array>
#include <atomic>
#include <tuple>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <deque>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>   // __cpuid: the host CPU's brand and hypervisor bit (sysctl)
#endif

namespace alchemy {
namespace services_detail {   // Shared by the DarwinServices translation units.

// Darwin's usleep/nanosleep wake within microseconds; a timer-resolution
// sleep (15.6 ms by default on Windows) made Blender's idle loop usleep(5000)
// take 14-16 ms. host::time::sleep_ns sleeps the requested time.
inline void precise_sleep_for(std::chrono::steady_clock::duration duration) {
    if (duration <= std::chrono::steady_clock::duration::zero()) return;
    host::time::sleep_ns(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count()));
}

// Guest malloc bookkeeping: address -> block, sharded by address so
// malloc/free on different threads rarely share a lock and never take the
// services mutex (file operations hold it). Each shard is an open-addressing
// alchemy::hash_map (values only, no references kept across inserts).
class MallocTable {
public:
    struct Block {
        std::uint64_t size{};   // requested size (malloc_size)
        std::uint64_t base{};   // engine heap block to release (0: a mapped guest region)
    };
    void insert(std::uint64_t address, Block block) {
        auto& shard = shard_of(address);
        {
            std::lock_guard lock(shard.mutex);
            shard.blocks.insert_or_assign(address, block);
        }
        count_.fetch_add(1, std::memory_order_relaxed);
        const auto bytes = bytes_.fetch_add(block.size, std::memory_order_relaxed) + block.size;
        auto peak = peak_.load(std::memory_order_relaxed);
        while (bytes > peak && !peak_.compare_exchange_weak(peak, bytes, std::memory_order_relaxed)) {}
    }
    // heap_only: a mapped guest region (base 0) stays and is not returned.
    std::optional<Block> take(std::uint64_t address, bool heap_only = false) {
        auto& shard = shard_of(address);
        Block block;
        {
            std::lock_guard lock(shard.mutex);
            const auto found = shard.blocks.find(address);
            if (found == shard.blocks.end() || (heap_only && !found->second.base)) return std::nullopt;
            block = found->second;
            shard.blocks.erase(found);
        }
        count_.fetch_sub(1, std::memory_order_relaxed);
        bytes_.fetch_sub(block.size, std::memory_order_relaxed);
        return block;
    }
    std::optional<Block> find(std::uint64_t address) const {
        const auto& shard = shard_of(address);
        std::lock_guard lock(shard.mutex);
        const auto found = shard.blocks.find(address);
        if (found == shard.blocks.end()) return std::nullopt;
        return found->second;
    }
    [[nodiscard]] std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t bytes() const noexcept { return bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t peak() const noexcept { return peak_.load(std::memory_order_relaxed); }
    // Called with the sole guest thread paused at fork. Copy the ranges,
    // then drop the shard locks before touching guest memory.
    bool fork_ranges(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::size_t limit) const {
        for (const auto& shard : shards_) {
            std::lock_guard lock(shard.mutex);
            for (const auto& [address, block] : shard.blocks) {
                if (ranges.size() >= limit) return false;
                ranges.emplace_back(address, block.size);
            }
        }
        return true;
    }

private:
    struct Shard {
        mutable std::mutex mutex;
        hash_map<std::uint64_t, Block, address_hash> blocks;
    };
    static constexpr std::size_t shard_count = 32;
    Shard& shard_of(std::uint64_t address) { return shards_[((address >> 4) * 0x9e3779b97f4a7c15ULL) >> 59]; }
    const Shard& shard_of(std::uint64_t address) const { return shards_[((address >> 4) * 0x9e3779b97f4a7c15ULL) >> 59]; }
    std::array<Shard, shard_count> shards_;
    std::atomic<std::uint64_t> count_{}, bytes_{}, peak_{};
};

inline constexpr std::uint32_t eperm = 1, enoent = 2, eio = 5, ebadf = 9, enomem = 12,
    eacces = 13, efault = 14, eexist = 17, enotdir = 20, eisdir = 21, einval = 22,
    emfile = 24, enospc = 28, erange = 34, enosys = 78, enotempty = 66, eoverflow = 84;

inline constexpr std::size_t string_limit = 1024 * 1024;
inline constexpr std::uint64_t transfer_limit = 256ULL * 1024 * 1024;
inline constexpr std::size_t aio_list_limit = 16, aio_process_limit = 128;
// One malloc block. Larger than transfer_limit: installers read multi-GiB
// payload files into memory (an installer reads its 1.9 GB executable).
inline constexpr std::uint64_t allocation_limit = 4ULL * 1024 * 1024 * 1024;
inline constexpr std::uint32_t carry = 1U << 29;
inline constexpr std::string_view system_library = "/usr/lib/libSystem.B.dylib";

struct ServiceError { std::uint32_t value; };

// The host socket stack, started once; resolver threads count against it.
struct NetworkSession {
    std::atomic<unsigned> queries{};
    NetworkSession() {
        if (const auto started = host::net::initialize(); !started)
            throw std::runtime_error("Alchemy socket initialization failed: " + std::string(host::name(started.error())));
    }
};
struct NetworkSocket;
// A pseudo-terminal, /dev/ttys<number> (fs/terminal.cpp): a connected stream
// pair whose ends are the master and the slave. Its attributes are in the
// named section "alchemy-pty-v3-<number>", which every process that has an end
// maps, so a child's tcsetattr is what the master's writes see.
struct TerminalShared {
    std::uint64_t iflag, oflag, cflag, lflag;   // struct termios (72 bytes)
    std::uint8_t cc[20], reserved[4];
    std::uint64_t ispeed, ospeed;
    std::uint16_t rows, columns, xpixel, ypixel;   // struct winsize
    // The high halves carry the owning session's generation. A foreground
    // group from a released session must not apply to a new owner.
    std::atomic<std::uint64_t> session, foreground;
    std::uint32_t unlocked;     // unlockpt
    // EOF consumes one read. A terminal signal, by contrast, belongs to
    // every member of the foreground process group. Its high word records
    // that group and the low word changes on each delivery.
    std::atomic<std::uint32_t> eof_pending;
    static constexpr std::array<std::uint32_t, 4> signals{2, 3, 18, 28}; // INT, QUIT, TSTP, WINCH
    std::array<std::atomic<std::uint64_t>, signals.size()> events;
};
struct Terminal {
    std::uint32_t number{};
    host::Handle section;
    TerminalShared* shared{};                  // the section's view, or `local`
    std::unique_ptr<TerminalShared> local;     // when the section is gone
    std::array<std::atomic<std::uint64_t>, TerminalShared::signals.size()> observed{};
    std::mutex gate;
    // Master side: the slave end until this process first opens /dev/ttys<number>.
    std::shared_ptr<NetworkSocket> unopened;
    // Master socket reference (for flushing canonical line_buf on tcsetattr ~ICANON).
    std::weak_ptr<NetworkSocket> master_socket;
    // Master-side line discipline buffers (protected by `gate`).
    std::deque<std::uint8_t> echo_buf;
    std::vector<std::uint8_t> line_buf;
    ~Terminal();
};

struct NetworkSocket {
    std::shared_ptr<NetworkSession> session;
    // A pseudo-terminal end: the master (posix_openpt) or a slave.
    std::shared_ptr<Terminal> terminal;
    bool terminal_master{};
    std::mutex gate;
    host::Handle handle;   // a host::net socket
    std::atomic<unsigned> aliases{1};
    std::atomic<bool> closed{};
    std::atomic<std::uint32_t> status_flags{2};
    int domain{}, type{}, protocol{};
    bool listening{}, connecting{}, no_sigpipe{};
    std::atomic<bool> send_shut{};   // shutdown(SHUT_WR or SHUT_RDWR) on this socket
    // AF_UNIX: the guest pathnames of the bound (or listening) and the connected-to socket.
    std::string unix_local, unix_peer;
    std::chrono::microseconds receive_timeout{}, send_timeout{};
    std::uint64_t identity{};
    void close_handle() noexcept {
        if (!handle) return;
        host::net::close_socket(handle);
        handle = {};
    }
    void release_alias() noexcept {
        if (aliases.fetch_sub(1) != 1) return;
        closed = true;
        std::lock_guard lock(gate); close_handle();
    }
    ~NetworkSocket() { close_handle(); }
};

// The Darwin errno of a failed host call, by the table its call site used
// before the host layer (darwin/libsystem/errno.hpp): path and handle calls,
// or descriptor I/O that went through the C runtime.
inline std::uint32_t file_failure(host::Error error) { return libsystem::darwin_file_errno(error); }
inline std::uint32_t crt_failure(host::Error error) { return libsystem::darwin_crt_errno(error); }

inline std::uint32_t host_error(int error) {
    switch (error) {
    case 0: return 0;
    case EPERM: return eperm;
    case ENOENT: return enoent;
    case EACCES: return eacces;
    case EBADF: return ebadf;
    case ENOMEM: return enomem;
    case EEXIST: return eexist;
    case ENOTDIR: return enotdir;
    case EINVAL: return einval;
    case EMFILE: return emfile;
    case ENOSPC: return enospc;
    case ERANGE: return erange;
    case ENOTEMPTY: return enotempty;
    case ENAMETOOLONG: return 63;
    case EPIPE: return 32;
    default: return eio;
    }
}

// std::filesystem errors: host system errors by the path and handle table,
// generic ones as errno values.
inline std::uint32_t host_error(const std::error_code& error) {
    if (error.category() == std::system_category()) return file_failure(host::files::error(error));
    return host_error(error.default_error_condition().value());
}

// rename(2) of host paths: a file replaces an existing one even while that
// one is open elsewhere (the host's POSIX-semantics rename; Windows refuses
// MoveFileEx then with access denied). Directories and the rest keep
// std::filesystem::rename.
// A host symbolic link or junction at `path` itself (not followed): what lstat reports as a link.
inline bool is_host_link(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    const auto found = host::files::metadata(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), false);
    return found && found->symlink;
}
// rename(2) of a link (a recorded run-time link, or a host symlink or junction) moves the link itself and, like a
// rename onto a file, replaces a link or file at `to` (a directory there: EISDIR; a directory onto a link: ENOTDIR).
// A recorded link is made again at `to` from its text and its record moves with it; Windows will not move a
// junction onto an existing one.
inline void rename_link(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::error_code error;
    const auto record = installed_link(from);
    const bool from_link = record || is_host_link(from);
    const bool to_link = installed_link(to).has_value() || is_host_link(to);
    const auto to_status = std::filesystem::symlink_status(to, error);
    if (!from_link && std::filesystem::is_directory(from, error)) throw ServiceError{20};   // ENOTDIR
    if (!to_link && std::filesystem::exists(to_status) && std::filesystem::is_directory(to_status)) throw ServiceError{21};   // EISDIR
    if (to_link || std::filesystem::exists(to_status)) {
        if (!std::filesystem::remove(to, error) && error) throw ServiceError{host_error(error)};
        forget_installed_link(to);
    }
    if (record) {
        try { create_runtime_link(to, record->target); }
        catch (const std::system_error& failure) {
            throw ServiceError{failure.code().category() == std::generic_category() ? host_error(failure.code().value())
                                                                                    : host_error(failure.code())};
        }
        std::filesystem::remove(from, error);
        forget_installed_link(from);
        return;
    }
    std::filesystem::rename(from, to, error);
    if (error) throw ServiceError{host_error(error)};
}
inline void rename_path(const std::filesystem::path& from, const std::filesystem::path& to_requested, bool replace = true) {
    std::error_code error;
    const auto norm_from = from.lexically_normal();
    const auto norm_to = to_requested.lexically_normal();
    const auto existing_to = resolve_alchemy_root_case(norm_to, CaseResolveMode::full).lexically_normal();
    const auto existing_status = std::filesystem::symlink_status(existing_to, error);
    const bool target_exists = !error && std::filesystem::exists(existing_status);
    error.clear();

    if (!replace && target_exists) throw ServiceError{17};   // EEXIST

    if (target_exists && norm_from == existing_to) {
        if (norm_from == norm_to) {   // exact same path: no-op
            if (!std::filesystem::exists(std::filesystem::symlink_status(from, error))) throw ServiceError{2};
            return;
        }
        // Case-only rename (e.g. foo.txt -> Foo.txt) inside Alchemy root.
        if (installed_link(from) || installed_link(norm_to) || is_host_link(from) || is_host_link(norm_to)) {
            rename_link(from, norm_to);
        } else {
            std::filesystem::rename(from, norm_to, error);
            if (error) throw ServiceError{host_error(error)};
        }
        invalidate_case_cache(norm_from.parent_path());
        invalidate_case_cache(norm_to.parent_path());
        return;
    }

    // If a distinct entry exists at a different casing on a case-sensitive host,
    // replace it atomically first, then update casing to match `norm_to`.
    const bool replace_other_case = target_exists && existing_to != norm_to;
    const auto first_target = replace_other_case ? existing_to : norm_to;

    if (installed_link(from) || installed_link(first_target) || is_host_link(from) || is_host_link(first_target)) {
        rename_link(from, first_target);
        if (replace_other_case) rename_link(existing_to, norm_to);
        invalidate_case_cache(norm_from.parent_path());
        invalidate_case_cache(norm_to.parent_path());
        return;
    }

    if (!replace) {
        const auto bytes = from.u8string(), target = first_target.u8string();
        if (const auto renamed = host::files::rename(
                std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
                std::string(reinterpret_cast<const char*>(target.data()), target.size()), false);
            !renamed) {
            throw ServiceError{file_failure(renamed.error())};
        }
        invalidate_case_cache(norm_from.parent_path());
        invalidate_case_cache(norm_to.parent_path());
        return;
    }

    std::filesystem::rename(from, first_target, error);
    if (error) {
        const auto failure = host_error(error);
        std::error_code ignored;
        if ((failure == 13 || failure == 17) && !std::filesystem::is_directory(from, ignored)) {   // EACCES / EEXIST
            const auto bytes = from.u8string(), target = first_target.u8string();
            if (!host::files::rename(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
                                     std::string(reinterpret_cast<const char*>(target.data()), target.size()), true))
                throw ServiceError{failure};
        } else {
            throw ServiceError{failure};
        }
    }
    if (replace_other_case) {
        std::error_code case_err;
        std::filesystem::rename(existing_to, norm_to, case_err);
        if (case_err) throw ServiceError{host_error(case_err)};
    } else if (target_exists) {
        // On case-insensitive host filesystems (NTFS), replacing an existing file
        // with different casing can preserve the old directory-entry casing; a
        // case-only rename ensures the destination takes `norm_to`'s exact casing.
        std::error_code case_err;
        std::filesystem::rename(norm_to, norm_to, case_err);
    }
    invalidate_case_cache(norm_from.parent_path());
    invalidate_case_cache(norm_to.parent_path());
}

inline bool is_random_device(const std::filesystem::path& path) {
    return path == std::filesystem::path("/dev/urandom") || path == std::filesystem::path("/dev/random");
}

// /dev/null opens the host null device (NUL); the path never maps to C:\dev\null.
inline bool is_null_device(const std::filesystem::path& path) {
    return path == std::filesystem::path("/dev/null");
}

// Character devices of the guest devfs that stat, lstat and access know
// (macOS modes, owners and device numbers). /dev/console belongs to the
// console user: this process's real user. /dev/tty opens the controlling
// guest PTY when present. The random devices stay read-only.
struct DeviceNode { std::string_view path; std::uint16_t mode; bool console; std::uint32_t rdev, inode; };
inline constexpr std::array<DeviceNode, 6> device_nodes{{
    {"/dev/null", 020666, false, (3U << 24) | 2U, 0x4e554c4c},
    {"/dev/random", 020444, false, (14U << 24) | 0U, 0x524e4430},
    {"/dev/urandom", 020444, false, (14U << 24) | 1U, 0x55524e44},
    {"/dev/console", 020600, true, 0U, 0x434f4e53},
    {"/dev/tty", 020666, false, 2U << 24, 0x54545920},
    {"/dev/zero", 020666, false, (3U << 24) | 12U, 0x5a45524f},
}};

inline const DeviceNode* device_node(const std::filesystem::path& path) {
    if (!path.has_root_directory() || path.has_root_name()) return nullptr;
    const auto text = path.generic_u8string();
    for (const auto& node : device_nodes)
        if (std::string_view(reinterpret_cast<const char*>(text.data()), text.size()) == node.path) return &node;
    return nullptr;
}

// /dev/ptmx and /dev/ttys<n>, the pseudo-terminal devices (fs/terminal.cpp).
inline bool is_pseudo_terminal_path(const std::filesystem::path& path) {
    if (!path.has_root_directory() || path.has_root_name()) return false;
    const auto text = path.generic_u8string();
    const std::string_view value(reinterpret_cast<const char*>(text.data()), text.size());
    constexpr std::string_view prefix = "/dev/ttys";
    if (value == "/dev/ptmx") return true;
    if (!value.starts_with(prefix) || value.size() == prefix.size() || value.size() > prefix.size() + 6) return false;
    return value.substr(prefix.size()).find_first_not_of("0123456789") == std::string_view::npos;
}

inline bool is_terminal_device(const std::filesystem::path& path) {
    const auto* node = device_node(path);
    return node && (node->path == "/dev/console" || node->path == "/dev/tty");
}


inline void cryptographic_random(std::span<std::uint8_t> bytes) {
    if (bytes.empty()) return;
    if (!host::crypto::random(std::as_writable_bytes(bytes))) throw ServiceError{eio};
}

inline std::uint64_t add(std::uint64_t address, std::uint64_t size) {
    if (size > UINT64_MAX - address) throw ServiceError{efault};
    return address + size;
}

// ALCHEMY_TRACE_EFAULT=1: every EFAULT a libSystem call returns is reported on stderr with the call, its first
// six arguments and the guest buffer validate() refused, its region queried then and again at the report (an
// accessible region at the report means the first query saw a transient state). For intermittent "Bad address"
// reports; off by default.
struct EfaultNote {
    bool set{};
    std::uint64_t address{}, size{};
    bool write{};
    std::optional<transmute::GuestMemory::RegionInfo> region;
};
inline thread_local EfaultNote efault_note;
inline bool trace_efault() {
    static const bool on = [] { const auto value = host::process::environment("ALCHEMY_TRACE_EFAULT"); return value && value->starts_with("1"); }();
    return on;
}
inline std::string efault_region_text(const std::optional<transmute::GuestMemory::RegionInfo>& region) {
    if (!region) return "no region";
    char text[128];
    std::snprintf(text, sizeof(text), "region 0x%llx+0x%llx %c%c%c%s", static_cast<unsigned long long>(region->base),
                  static_cast<unsigned long long>(region->size), region->readable ? 'r' : '-', region->writable ? 'w' : '-',
                  region->executable ? 'x' : '-', region->mapped ? "" : " (not mapped)");
    return text;
}
inline void report_efault(std::string_view call, const std::array<std::uint64_t, 6>& x, const transmute::GuestMemory& memory) {
    char arguments[160];
    std::snprintf(arguments, sizeof(arguments), "0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx",
                  static_cast<unsigned long long>(x[0]), static_cast<unsigned long long>(x[1]),
                  static_cast<unsigned long long>(x[2]), static_cast<unsigned long long>(x[3]),
                  static_cast<unsigned long long>(x[4]), static_cast<unsigned long long>(x[5]));
    std::string line = "[alchemy efault] " + std::string(call) + "(" + arguments + ")";
    if (efault_note.set) {
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), ": %s buffer 0x%llx+0x%llx refused, ", efault_note.write ? "output" : "input",
                      static_cast<unsigned long long>(efault_note.address), static_cast<unsigned long long>(efault_note.size));
        std::optional<transmute::GuestMemory::RegionInfo> now;
        try { now = memory.query_region(efault_note.address); } catch (...) {}
        line += buffer + efault_region_text(efault_note.region) + "; now " + efault_region_text(now);
    } else {
        line += ": not from a buffer check";
    }
    efault_note = {};
    std::fprintf(stderr, "%s\n", line.c_str());
}

inline void validate(const transmute::GuestMemory& memory, std::uint64_t address,
              std::uint64_t size, bool write) {
    if (size > UINT64_MAX - address) throw ServiceError{efault};
    while (size) {
        const auto region = memory.query_region(address);
        if (!region || (write ? !region->writable : !region->readable) ||
            address < region->base || address - region->base >= region->size) {
            if (trace_efault()) efault_note = {true, address, size, write, region};
            throw ServiceError{efault};
        }
        const auto count = std::min(size, region->size - (address - region->base));
        address += count;
        size -= count;
    }
}

inline void random_guest_bytes(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) {
    validate(memory, address, size, true);
    std::array<std::uint8_t, 65536> bytes{};
    std::uint64_t written = 0;
    while (written < size) {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size - written, bytes.size()));
        cryptographic_random(std::span(bytes.data(), count));
        memory.write_bytes(address + written, std::span(bytes.data(), count)); written += count;
    }
}

inline std::uint64_t device_stat(transmute::GuestMemory& memory, std::uint64_t result, const DeviceNode& node, std::uint32_t console_user) {
    validate(memory, result, 144, true); memory.fill_bytes(result, 0, 144);
    // A stable, process-independent identity in the Alchemy virtual device
    // namespace; no Windows handle or address appears in it.
    memory.write32(result, 0x414c43);                                  // st_dev
    memory.write32(result + 4, node.mode | (1U << 16));             // st_mode, st_nlink
    memory.write64(result + 8, 0x414c434400000000ULL | node.inode);   // st_ino
    memory.write32(result + 16, node.console ? console_user : 0);     // st_uid: root, or the console user
    memory.write32(result + 20, node.console ? 4U : 0U);              // st_gid: wheel, or tty
    memory.write32(result + 24, node.rdev);                           // st_rdev
    memory.write32(result + 112, 4096);                               // st_blksize
    return 0;
}

// /dev/random or /dev/urandom (one identity per node for every open).
inline std::uint64_t random_device_stat(transmute::GuestMemory& memory, std::uint64_t result, const std::filesystem::path& name) {
    const auto* node = device_node(name);
    return device_stat(memory, result, node ? *node : device_nodes[2], 0);
}

inline std::string temporary_suffix(std::size_t length = 6) {
    constexpr std::string_view alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    std::string value;
    while (value.size() < length) {
        std::array<std::uint8_t, 16> bytes{}; cryptographic_random(bytes);
        for (const auto byte : bytes) {
            if (byte < 248) value += alphabet[byte % 62];
            if (value.size() == length) break;
        }
    }
    return value;
}

// Bytes to read at `first` and `second` in one chunk: at most `remaining`
// and `maximum`, and never past the end of either address's 4 KiB page
// (a byte-wise loop reads those pages anyway, so no new fault is possible).
inline std::size_t page_chunk(std::uint64_t first, std::uint64_t second, std::uint64_t remaining, std::size_t maximum) {
    const auto room = std::min<std::uint64_t>(4096 - (first & 4095), 4096 - (second & 4095));
    return static_cast<std::size_t>(std::min<std::uint64_t>({remaining, room, maximum}));
}

// A chunked read that may extend past the bytes a byte-wise loop would
// read: false when any of it is unmapped (the reference engine maps exact
// sizes), and the caller then repeats the chunk byte by byte.
inline bool chunk_read(const transmute::GuestMemory& memory, std::uint64_t address, std::span<std::uint8_t> bytes) {
    try { memory.read_bytes(address, bytes); return true; }
    catch (const std::exception&) { return false; }
}

inline std::string text(const transmute::GuestMemory& memory, std::uint64_t address,
                 std::size_t limit = string_limit) {
    bool terminated = false;
    std::vector<std::uint8_t> bytes;
    try { bytes = memory.read_string(address, 1, limit, &terminated); }
    catch (const std::runtime_error&) { throw ServiceError{efault}; }
    if (!terminated) throw std::runtime_error("Darwin string exceeds its checked length limit");
    return std::string(bytes.begin(), bytes.end());
}

// Do not scan beyond Darwin PATH_MAX for a terminator. An unreadable byte
// before that boundary is EFAULT, and a full unterminated path is ENAMETOOLONG.
inline std::string bounded_path(const transmute::GuestMemory& memory, std::uint64_t address) {
    bool terminated{};
    std::vector<std::uint8_t> bytes;
    try { bytes = memory.read_string(address, 1, darwin_path_max, &terminated); }
    catch (const std::runtime_error&) { throw ServiceError{efault}; }
    if (!terminated) throw ServiceError{63};
    return {bytes.begin(), bytes.end()};
}

inline void put_text(transmute::GuestMemory& memory, std::uint64_t address,
              std::string_view value) {
    memory.write_bytes(address, std::span(
        reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
    memory.write8(add(address, value.size()), 0);
}

inline std::string path_text(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

// Provider directories live in guest space. Neither an installer-created
// <root>/System nor a drive's System directory supplies their contents.
using libsystem::SystemDirectory;
using libsystem::system_directory;
inline SystemDirectory system_directory_at(const std::filesystem::path& path) {
    // Exclude drive-qualified names and ordinary paths without allocating.
    const auto& value = path.native();
    if (value.size() < 7 || value[1] != 'S' || !path.has_root_directory() || path.has_root_name()) return SystemDirectory::none;
    return system_directory(path_text(path));
}
inline bool system_file_at(const std::filesystem::path& path) {
    if (path.native().size() != libsystem::system_version_path.size()) return false;
    static const auto version = utf8_path(libsystem::system_version_path);
    return path == version;
}
inline bool virtual_system_node(const std::filesystem::path& path) {
    return system_directory_at(path) != SystemDirectory::none || system_file_at(path);
}
inline std::filesystem::path system_path(std::string_view name) {
    if (name == libsystem::system_version_path) return utf8_path(name);
    if (name.starts_with(libsystem::system_version_path) &&
        name[libsystem::system_version_path.size()] == '/') throw ServiceError{enotdir};
    if (name.back() == '/') name.remove_suffix(1);
    if (system_directory(name) != SystemDirectory::none) return utf8_path(name);
    constexpr std::string_view fonts = "/System/Library/Fonts";
    if (name == fonts || name.starts_with("/System/Library/Fonts/")) {
        if (const auto& directory = libsystem::host_fonts_directory())
            return name == fonts ? *directory : *directory / utf8_path(name.substr(fonts.size() + 1));
    }
    throw ServiceError{enoent};
}

inline std::size_t bounded_size(std::uint64_t size) {
    if (size > transfer_limit) throw ServiceError{einval};
    return static_cast<std::size_t>(size);
}

inline std::uint64_t page_round(std::uint64_t size) {
    constexpr auto mask = darwin_arm64_page_size - 1;
    if (size > UINT64_MAX - mask) throw ServiceError{einval};
    return (size + mask) & ~mask;
}

// Darwin sysctl values of Alchemy's virtual arm64 Mac (darwin_version.hpp:
// macOS 14.0, kernel 23.0.0).
// Integers keep their Darwin width; strings include the terminating NUL.
struct SysctlValue { std::vector<std::uint8_t> bytes; bool integer{}; };
inline SysctlValue sysctl_integer(std::uint64_t value, unsigned width) {
    SysctlValue result; result.integer = true;
    for (unsigned index = 0; index < width; ++index) result.bytes.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
    return result;
}
inline SysctlValue sysctl_string(std::string_view value) {
    SysctlValue result; result.bytes.assign(value.begin(), value.end()); result.bytes.push_back(0);
    return result;
}
inline std::uint64_t physical_memory() {
    if (const auto memory = host::system::memory()) return memory->physical;
    return 8ULL << 30;
}
// The host's 1, 5 and 15 minute load averages (host::system::load_average) in Darwin's fixed point: fixpt_t with
// FSCALE 2048, as struct loadavg holds them.
inline constexpr std::uint32_t load_fscale = 2048;
inline std::array<std::uint32_t, 3> load_averages_fixed() {
    const auto averages = host::system::load_average();
    if (!averages) throw ServiceError{file_failure(averages.error())};
    std::array<std::uint32_t, 3> fixed{};
    for (std::size_t index = 0; index < fixed.size(); ++index)
        fixed[index] = static_cast<std::uint32_t>(std::lround(std::max(0.0, (*averages)[index]) * load_fscale));
    return fixed;
}
inline std::string host_cpu_brand() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    std::array<int, 4> registers{};
    __cpuid(registers.data(), static_cast<int>(0x80000000U));
    if (static_cast<unsigned>(registers[0]) >= 0x80000004U) {
        std::string brand;
        for (unsigned leaf = 0x80000002U; leaf <= 0x80000004U; ++leaf) {
            __cpuid(registers.data(), static_cast<int>(leaf));
            brand.append(reinterpret_cast<const char*>(registers.data()), 16);
        }
        brand.erase(std::find(brand.begin(), brand.end(), '\0'), brand.end());
        while (!brand.empty() && brand.back() == ' ') brand.pop_back();
        while (!brand.empty() && brand.front() == ' ') brand.erase(brand.begin());
        if (!brand.empty()) return brand;
    }
#endif
    return "Alchemy virtual arm64 processor";
}
// The same boot profile backs os_variant_check and the kernel status word.
std::uint64_t os_variant_status();

inline std::optional<SysctlValue> sysctl_named(std::string_view name) {
    const auto cpus = static_cast<std::uint64_t>(std::max(1U, std::thread::hardware_concurrency()));
    if (name == "kern.wq_max_threads") return sysctl_integer(dispatch_max_queue_width, 4);
    if (name == "kern.sysv.semmni") return sysctl_integer(ipc_limits::semmni, 4);
    if (name == "kern.sysv.semmns") return sysctl_integer(ipc_limits::semmns, 4);
    if (name == "kern.sysv.semmsl") return sysctl_integer(ipc_limits::semmsl, 4);
    if (name == "kern.sysv.shmmax") return sysctl_integer(ipc_limits::shmmax, 8);
    if (name == "kern.sysv.shmmin") return sysctl_integer(ipc_limits::shmmin, 8);
    if (name == "kern.sysv.shmmni") return sysctl_integer(ipc_limits::shmmni, 8);
    if (name == "kern.sysv.shmseg") return sysctl_integer(ipc_limits::shmseg, 8);
    if (name == "kern.sysv.shmall") return sysctl_integer(ipc_limits::shmall, 8);
    if (name == "hw.pagesize" || name == "vm.pagesize") return sysctl_integer(darwin_arm64_page_size, name == "vm.pagesize" ? 4 : 8);
    if (name == "hw.cachelinesize") return sysctl_integer(128, 8);
    if (name == "hw.l1icachesize") return sysctl_integer(131072, 8);
    if (name == "hw.l1dcachesize") return sysctl_integer(65536, 8);
    if (name == "hw.l2cachesize") return sysctl_integer(4ULL << 20, 8);
    if (name == "hw.memsize" || name == "hw.memsize_usable") return sysctl_integer(physical_memory(), 8);
    if (name == "hw.ncpu" || name == "hw.activecpu" || name == "hw.physicalcpu" || name == "hw.physicalcpu_max" ||
        name == "hw.logicalcpu" || name == "hw.logicalcpu_max" || name == "hw.perflevel0.physicalcpu" ||
        name == "hw.perflevel0.physicalcpu_max" || name == "hw.perflevel0.logicalcpu" ||
        name == "hw.perflevel0.logicalcpu_max" || name == "machdep.cpu.core_count" || name == "machdep.cpu.thread_count")
        return sysctl_integer(cpus, 4);
    if (name == "hw.nperflevels" || name == "hw.packages") return sysctl_integer(1, 4);
    if (name == "hw.perflevel0.name") return sysctl_string("Performance");
    if (name == "hw.byteorder") return sysctl_integer(1234, 4);
    if (name == "hw.cputype") return sysctl_integer(0x0100000c, 4); // CPU_TYPE_ARM64
    if (name == "hw.cpusubtype") return sysctl_integer(0, 4);       // CPU_SUBTYPE_ARM64_ALL
    if (name == "hw.cpu64bit_capable") return sysctl_integer(1, 4);
    if (name == "hw.machine") return sysctl_string("arm64");
    if (name == "hw.model") return sysctl_string("AlchemyVirtual1,1");
    if (name == "hw.ephemeral_storage") return sysctl_integer(0, 4); // persistent guest root
    if (name == "machdep.cpu.brand_string") return sysctl_string(host_cpu_brand());
    if (name == "hw.optional.neon" || name == "hw.optional.AdvSIMD" || name == "hw.optional.floatingpoint" ||
        name == "hw.optional.arm64") return sysctl_integer(1, 4);
    // Features executed natively by fx and guaranteed by the reference interpreter (a64.cpp).
    if (name == "hw.optional.armv8_crc32" || name == "hw.optional.arm.FEAT_CRC32" ||
        name == "hw.optional.armv8_1_atomics" || name == "hw.optional.arm.FEAT_LSE" ||
        name == "hw.optional.arm.FEAT_DotProd" || name == "hw.optional.arm.FEAT_LRCPC" ||
        name == "hw.optional.arm.FEAT_FRINTTS" || name == "hw.optional.arm.FEAT_PMULL" ||
        name == "hw.optional.arm.FEAT_JSCVT" || name == "hw.optional.arm.FEAT_I8MM" ||
        name == "hw.optional.armv8_2_fhm" || name == "hw.optional.arm.FEAT_FHM" ||
        name == "hw.optional.armv8_2_sha3" || name == "hw.optional.arm.FEAT_SHA3" ||
        name == "hw.optional.armv8_2_sha512" || name == "hw.optional.arm.FEAT_SHA512") {
        return sysctl_integer(1, 4);
    }
    // Other optional ISA features (SVE, SME, BF16, full FP16, etc.) are reported absent.
    if (name.starts_with("hw.optional.")) return sysctl_integer(0, 4);
    // vm.loadavg: struct loadavg { fixpt_t ldavg[3]; long fscale; }, 24 bytes on arm64.
    if (name == "vm.loadavg") {
        SysctlValue value;
        value.bytes.assign(24, 0);
        const auto fixed = load_averages_fixed();
        for (std::size_t index = 0; index < 3; ++index)
            for (unsigned byte = 0; byte < 4; ++byte) value.bytes[index * 4 + byte] = static_cast<std::uint8_t>(fixed[index] >> (byte * 8));
        for (unsigned byte = 0; byte < 8; ++byte) value.bytes[16 + byte] = static_cast<std::uint8_t>(std::uint64_t{load_fscale} >> (byte * 8));
        return value;
    }
    if (name == "kern.ostype") return sysctl_string("Darwin");
    if (name == "kern.osrelease") return sysctl_string(darwin_release);
    if (name == "kern.osversion") return sysctl_string(darwin_build);
    if (name == "kern.osvariant_status") return sysctl_integer(os_variant_status(), 8);
    if (name == "kern.osproductversion") return sysctl_string(macos_product_version);
    if (name == "kern.version") return sysctl_string(darwin_kernel_version);
    if (name == "kern.hostname") return sysctl_string("alchemy");
    if (name == "kern.argmax") return sysctl_integer(1024 * 1024, 4);
    if (name == "kern.osrevision") return sysctl_integer(199506, 4);
    if (name == "kern.maxfilesperproc" || name == "kern.maxfiles") return sysctl_integer(10240, 4);
    if (name == "sysctl.proc_translated") return sysctl_integer(0, 4);
    // kern.hv_vmm_present: 1 when the kernel runs under a hypervisor. The guest
    // runs on the host's kernel, so this is the host CPU's hypervisor-present bit
    // (CPUID leaf 1, ECX bit 31); 0 where it cannot be read.
    if (name == "kern.hv_vmm_present") {
        std::uint64_t present = 0;
#if defined(_WIN32) && (defined(_M_X64) || defined(_M_IX86))
        std::array<int, 4> registers{};
        __cpuid(registers.data(), 1);
        present = (static_cast<std::uint32_t>(registers[2]) >> 31) & 1U;
#endif
        return sysctl_integer(present, 4);
    }
    return std::nullopt;
}
// Fixed Darwin MIB numbers; int widths follow the numeric interface.
struct SysctlMib { int top, second; std::string_view name; unsigned width; };
inline constexpr std::array<SysctlMib, 21> sysctl_mibs{{
    {6, 1, "hw.machine", 0}, {6, 2, "hw.model", 0}, {6, 3, "hw.ncpu", 4}, {6, 4, "hw.byteorder", 4},
    {6, 7, "hw.pagesize", 4}, {6, 16, "hw.cachelinesize", 4}, {6, 17, "hw.l1icachesize", 4},
    {6, 18, "hw.l1dcachesize", 4}, {6, 20, "hw.l2cachesize", 4}, {6, 24, "hw.memsize", 8},
    {6, 25, "hw.activecpu", 4}, {1, 1, "kern.ostype", 0}, {1, 2, "kern.osrelease", 0},
    {1, 3, "kern.osrevision", 4}, {1, 4, "kern.version", 0}, {1, 7, "kern.maxfiles", 4},
    {1, 8, "kern.argmax", 4}, {1, 10, "kern.hostname", 0}, {1, 29, "kern.maxfilesperproc", 4}, {1, 65, "kern.osversion", 0},
    {2, 2, "vm.loadavg", 0}}};
// Names without fixed numbers get private MIBs {sysctl_private, index}.
inline constexpr int sysctl_private = 0x414c;
inline constexpr std::array<std::string_view, 52> sysctl_private_names{
    "hw.physicalcpu", "hw.physicalcpu_max", "hw.logicalcpu", "hw.logicalcpu_max", "hw.perflevel0.physicalcpu",
    "hw.perflevel0.logicalcpu", "hw.nperflevels", "hw.cputype", "hw.cpusubtype", "hw.optional.neon",
    "hw.optional.AdvSIMD", "hw.optional.floatingpoint", "hw.optional.arm64", "hw.optional.armv8_crc32", "machdep.cpu.brand_string",
    "machdep.cpu.core_count", "machdep.cpu.thread_count", "kern.osproductversion", "hw.memsize_usable",
    "hw.packages", "hw.cpu64bit_capable", "kern.maxfilesperproc", "kern.maxfiles", "sysctl.proc_translated", "kern.osrevision",
    "hw.optional.arm.FEAT_CRC32", "kern.hv_vmm_present",
    "hw.optional.armv8_1_atomics", "hw.optional.arm.FEAT_LSE", "hw.optional.arm.FEAT_DotProd",
    "hw.optional.arm.FEAT_LRCPC", "hw.optional.arm.FEAT_FRINTTS", "hw.optional.arm.FEAT_PMULL",
    "hw.optional.arm.FEAT_JSCVT", "hw.optional.arm.FEAT_I8MM", "hw.optional.armv8_2_fhm",
    "hw.optional.arm.FEAT_FHM", "hw.optional.armv8_2_sha3", "hw.optional.arm.FEAT_SHA3",
    "hw.optional.armv8_2_sha512", "hw.optional.arm.FEAT_SHA512", "hw.ephemeral_storage", "kern.osvariant_status", "kern.wq_max_threads",
    "kern.sysv.semmni", "kern.sysv.semmns", "kern.sysv.semmsl", "kern.sysv.shmmax", "kern.sysv.shmmin",
    "kern.sysv.shmmni", "kern.sysv.shmseg", "kern.sysv.shmall"};

inline std::uint64_t sysctl_output(transmute::GuestMemory& memory, const SysctlValue& value, std::uint64_t output,
    std::uint64_t length, std::uint64_t replacement, std::uint64_t replacement_size) {
    if (replacement || replacement_size) throw ServiceError{eperm};
    if (!length) { if (output) throw ServiceError{einval}; return 0; }
    validate(memory, length, 8, true);
    const auto capacity = memory.read64(length);
    const auto size = static_cast<std::uint64_t>(value.bytes.size());
    if (!output) { memory.write64(length, size); return 0; }
    // A 4-byte buffer receives a 64-bit integer that fits, as Darwin's integer handlers allow.
    std::uint64_t number{};
    for (std::size_t index = value.bytes.size(); index-- > 0;) number = (number << 8) | value.bytes[index];
    if (value.integer && size == 8 && capacity == 4 && number <= UINT32_MAX) {
        validate(memory, output, 4, true); memory.write32(output, static_cast<std::uint32_t>(number)); memory.write64(length, 4); return 0;
    }
    const auto count = std::min(capacity, size);
    validate(memory, output, count, true);
    memory.write_bytes(output, std::span(value.bytes.data(), static_cast<std::size_t>(count)));
    memory.write64(length, size);
    if (capacity < size) throw ServiceError{enomem};
    return 0;
}

// struct kinfo_proc (648 bytes, arm64): extern_proc kp_proc at 0, eproc
// kp_eproc at 296.
inline std::vector<std::uint8_t> kinfo_proc(const process_tree::Record& record) {
    std::vector<std::uint8_t> bytes(648, 0);
    const auto put = [&](std::size_t offset, auto value) { std::memcpy(bytes.data() + offset, &value, sizeof value); };
    put(0, record.start_seconds);                         // p_un.__p_starttime.tv_sec
    put(8, static_cast<std::int32_t>(record.start_microseconds));   // tv_usec
    put(32, std::int32_t{0x4});                           // p_flag: P_LP64
    bytes[36] = 2;                                        // p_stat: SRUN
    put(40, static_cast<std::int32_t>(record.pid));       // p_pid
    put(44, static_cast<std::int32_t>(record.ppid));      // p_oppid
    std::memcpy(bytes.data() + 243, record.name.data(), std::min<std::size_t>(record.name.size(), 16));   // p_comm[17]
    put(296 + 16 + 80, record.uid);                       // e_pcred.p_ruid
    put(296 + 16 + 84, record.uid);                       // p_svuid
    put(296 + 16 + 88, record.gid);                       // p_rgid
    put(296 + 16 + 92, record.gid);                       // p_svgid
    put(296 + 120 + 4, record.uid);                       // e_ucred.cr_uid
    put(296 + 120 + 8, std::int16_t{1});                  // cr_ngroups
    put(296 + 120 + 12, record.gid);                      // cr_groups[0]
    put(560, static_cast<std::int32_t>(record.ppid));     // e_ppid
    put(564, static_cast<std::int32_t>(record.pgid));     // e_pgid
    put(296 + 276, std::int32_t{-1});                     // e_tdev: NODEV
    return bytes;
}

inline std::uint64_t numeric_sysctl(transmute::CpuState& state, transmute::GuestMemory& memory) {
    const auto count = state.x[1];
    if (count < 2 || count > 12) throw ServiceError{einval};
    validate(memory, state.x[0], count * 4, false);
    std::array<std::int32_t, 12> mib{};
    for (std::uint64_t index = 0; index < count; ++index) mib[index] = static_cast<std::int32_t>(memory.read32(state.x[0] + index * 4));
    if (count == 4 && mib[0] == 1 && mib[1] == 14 && mib[2] == 1) {
        // KERN_PROC_PID: the kinfo_proc of a process of the Alchemy tree
        // (process_tree.hpp), never traced; nothing (length 0) for another pid.
        SysctlValue value;
        if (const auto record = process_tree::lookup(static_cast<std::uint32_t>(mib[3]))) value.bytes = kinfo_proc(*record);
        return sysctl_output(memory, value, state.x[2], state.x[3], state.x[4], state.x[5]);
    }
    if (count != 2) throw ServiceError{enoent};
    if (mib[0] == sysctl_private && mib[1] >= 0 && static_cast<std::size_t>(mib[1]) < sysctl_private_names.size())
        return sysctl_output(memory, *sysctl_named(sysctl_private_names[static_cast<std::size_t>(mib[1])]), state.x[2], state.x[3], state.x[4], state.x[5]);
    for (const auto& entry : sysctl_mibs) {
        if (entry.top != mib[0] || entry.second != mib[1]) continue;
        auto value = *sysctl_named(entry.name);
        if (entry.width && value.integer) {
            std::uint64_t number{};
            for (std::size_t index = value.bytes.size(); index-- > 0;) number = (number << 8) | value.bytes[index];
            value = sysctl_integer(number, entry.width);
        }
        return sysctl_output(memory, value, state.x[2], state.x[3], state.x[4], state.x[5]);
    }
    throw ServiceError{enoent};
}

inline std::uint64_t sysctl_name_to_mib(transmute::GuestMemory& memory, std::string_view name, std::uint64_t output, std::uint64_t length) {
    validate(memory, length, 8, true);
    const auto capacity = memory.read64(length);
    std::array<std::int32_t, 2> mib{};
    bool found{};
    for (const auto& entry : sysctl_mibs) if (entry.name == name) { mib = {entry.top, entry.second}; found = true; break; }
    for (std::size_t index = 0; !found && index < sysctl_private_names.size(); ++index)
        if (sysctl_private_names[index] == name) { mib = {sysctl_private, static_cast<std::int32_t>(index)}; found = true; }
    if (!found) throw ServiceError{enoent};
    if (capacity < 2) throw ServiceError{enomem};
    validate(memory, output, 8, true);
    memory.write32(output, static_cast<std::uint32_t>(mib[0])); memory.write32(output + 4, static_cast<std::uint32_t>(mib[1]));
    memory.write64(length, 2);
    return 0;
}

inline std::uint64_t clock_nanoseconds(std::uint64_t clock) {
    if (clock == 0) return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    if (clock != 4 && clock != 6 && clock != 8) throw ServiceError{einval};
    // Darwin continuous clocks include suspension; uptime-raw excludes it.
    return clock == 8 ? host::time::monotonic_ns() : host::time::continuous_ns();
}

// An open file's size; `failure` is the call site's table (descriptor I/O by default).
inline std::uint64_t file_size(host::Handle file, std::uint32_t (*failure)(host::Error) = crt_failure) {
    const auto size = host::files::size(file);
    if (!size) throw ServiceError{failure(size.error())};
    return *size;
}

struct HostMetadata {
    std::uint64_t inode{}, size{}, allocated{}, links{};
    std::uint32_t device{};
    bool directory{}, symlink{}, private_owner{}, read_only{}, hidden{};
    host::files::RecordedAttributes recorded{};
    std::uint32_t darwin_flags() const {
        return (hidden ? 0x8000U : 0U) | (recorded.no_dump ? 1U : 0U) |
               (directory && !symlink && recorded.immutable_directory ? 2U : 0U);
    }
    std::array<std::array<std::uint64_t, 2>, 4> times{};   // access, modification, change, birth: {seconds, nanoseconds}
};
// Unix-epoch nanoseconds as a Darwin timespec (seconds rounded down).
inline std::array<std::uint64_t, 2> darwin_time(std::int64_t nanoseconds) {
    auto seconds = nanoseconds / 1'000'000'000, remainder = nanoseconds % 1'000'000'000;
    if (remainder < 0) { --seconds; remainder += 1'000'000'000; }
    return {static_cast<std::uint64_t>(seconds), static_cast<std::uint64_t>(remainder)};
}
inline HostMetadata host_metadata(const host::Result<host::files::Metadata>& found) {
    if (!found) throw ServiceError{file_failure(found.error())};
    const auto& value = *found;
    HostMetadata result;
    result.inode = value.inode; result.size = value.size; result.allocated = value.allocated; result.links = value.links;
    result.device = static_cast<std::uint32_t>(value.device);
    result.directory = value.directory; result.symlink = value.symlink; result.private_owner = value.owner_only; result.read_only = value.read_only;
    result.hidden = value.hidden;
    result.recorded = value.recorded;
    result.times = {darwin_time(value.accessed_ns), darwin_time(value.modified_ns), darwin_time(value.changed_ns), darwin_time(value.created_ns)};
    return result;
}
// Directory streams hash the full guest name in two parts. A virtual file
// has no native identity, so use the same value for its stat inode.
inline std::uint64_t dirent_hash(std::string_view text, std::uint64_t seed = 1469598103934665603ULL) {
    for (const auto c : text) { seed ^= static_cast<std::uint8_t>(c); seed *= 1099511628211ULL; }
    return seed;
}
// A path's metadata (nofollow: a final symbolic link's own), or an open file's.
inline HostMetadata host_metadata(const std::filesystem::path& path, bool nofollow = false) {
    const auto name = path_text(path);
    if (const auto directory = system_directory(name); directory != SystemDirectory::none) {
        HostMetadata result;
        result.device = 0x414c43;
        result.inode = 0x5359530000000000ULL | static_cast<std::uint64_t>(directory);
        result.directory = result.read_only = true;
        result.links = 2;
        for (const auto& entry : libsystem::system_children(directory)) if (entry.directory) ++result.links;
        return result;
    }
    if (name == libsystem::system_version_path) {
        HostMetadata result;
        result.device = 0x414c43;
        result.inode = dirent_hash(name);
        result.read_only = true;
        result.links = 1;
        result.size = result.allocated = libsystem::system_version_plist().size();
        return result;
    }
    return host_metadata(host::files::metadata(name, !nofollow));
}
inline HostMetadata host_metadata(host::Handle file) { return host_metadata(host::files::metadata(file)); }

inline constexpr std::uint64_t guest_file_size = 152; // sizeof(Darwin LP64 FILE)

// The guest's libc_hooks_t v1. The installer is a single-threaded SPI.
// Readers never hold a descriptor or registration lock across guest code.
struct LibcHooks {
    ProcessContext& process;
    std::array<std::atomic<std::uint64_t>, 5> slots{};
    enum Access : std::size_t { read = 1, cstring, wcstring, write };
    void notify(Access access, std::uint64_t address, std::uint64_t size = 0) const {
        const auto hook = slots[access].load(std::memory_order_relaxed);
        if (!hook || !address) return;
        const std::array arguments{address, size};
        const auto count = access == cstring || access == wcstring ? 1U : 2U;
        static_cast<void>(EngineAdapter(process.calling_engine()).call(hook, std::span(arguments).first(count)));
    }
    void file(std::uint64_t address) const { notify(write, address, guest_file_size); }
    void locale(Access access, std::uint64_t address) const {
        if (address != UINT64_MAX) notify(access, address, DarwinLocaleServices::guest_size);
    }
};

inline std::uint64_t integer_field_size(std::string_view length) {
    if (length == "hh") return 1;
    if (length == "h") return 2;
    return length.empty() || length == "L" ? 4 : 8;
}

struct MutablePrintfFormat final : std::runtime_error {
    MutablePrintfFormat() : std::runtime_error("%n used in a non-immutable format string") {}
};

// %n stores the count written so far, with the width its length modifier
// gives (hh char, h short, l/ll/q/z/t/j 64 bits, otherwise int), and a NULL
// pointer is skipped, as Apple's Libc (FreeBSD vfprintf) does. Its printf
// honours %n only in a format string in read-only memory (a literal) and
// stops the program otherwise; `counts` is null then.
inline void store_printf_count(transmute::GuestMemory* counts, std::string_view length, std::uint64_t target,
                               std::size_t written) {
    if (!target) return;
    if (!counts) throw MutablePrintfFormat{};
    validate(*counts, target, integer_field_size(length), true);
    const auto value = static_cast<std::uint64_t>(written);
    if (length == "hh") counts->write8(target, static_cast<std::uint8_t>(value));
    else if (length == "h") {
        const std::array bytes{static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8)};
        counts->write_bytes(target, bytes);
    } else if (length.empty() || length == "L") counts->write32(target, static_cast<std::uint32_t>(value));
    else counts->write64(target, value);
}

// Darwin checks the complete format, including any continuation in another mapping.
inline bool immutable_format(const transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) {
    if (size > UINT64_MAX - address) return false;
    while (size) {
        const auto region = memory.query_region(address);
        if (!region || !region->readable || region->writable || address < region->base ||
            address - region->base >= region->size) return false;
        const auto step = std::min(size, region->size - (address - region->base));
        address += step;
        size -= step;
    }
    return true;
}

// Parse the guest format and read Apple ARM64 stack slots ourselves. Only local
// host values enter snprintf; a guest pointer or va_list is never forwarded.
// POSIX numbered arguments (%n$, *m$; LLVM OpenMP's message catalog uses them): the format with the
// numbers taken out, and the argument (1-based) each of its reads takes, in order. Every Darwin arm64
// variadic argument is one 8-byte stack slot, so argument n is the n-th slot. A format whose
// conversions are not numbered answers nullopt; one that mixes both stops (POSIX leaves it undefined).
inline std::optional<std::pair<std::string, std::vector<std::size_t>>> numbered_format(std::string_view input) {
    const auto digit = [&](std::size_t at) { return at < input.size() && input[at] >= '0' && input[at] <= '9'; };
    // "digits$" at `at`: its number, `at` moved past it; else 0 and `at` unchanged.
    const auto number = [&](std::size_t& at) -> std::size_t {
        auto end = at;
        while (digit(end)) ++end;
        if (end == at || end >= input.size() || input[end] != '$') return 0;
        std::size_t value = 0;
        if (std::from_chars(input.data() + at, input.data() + end, value).ec != std::errc{} || value > 9999)
            throw std::runtime_error("Darwin printf argument number exceeds limit");
        if (!value) return 0;
        at = end + 1;
        return value;
    };
    bool numbered = false;
    for (std::size_t at = 0; at + 1 < input.size(); ++at) {
        if (input[at] != '%') continue;
        if (input[at + 1] == '%') { ++at; continue; }
        auto position = at + 1;
        if (number(position)) { numbered = true; break; }
    }
    if (!numbered) return std::nullopt;
    std::string format;
    std::vector<std::size_t> order;
    const auto mixed = [] { throw std::runtime_error("Darwin printf mixes numbered and unnumbered arguments"); };
    for (std::size_t at = 0; at < input.size();) {
        if (input[at] != '%') { format += input[at++]; continue; }
        format += input[at++];
        if (at < input.size() && input[at] == '%') { format += input[at++]; continue; }
        const auto value = number(at);
        if (!value) mixed();
        while (at < input.size() && std::string_view("-+ #0'").find(input[at]) != std::string_view::npos) format += input[at++];
        if (at < input.size() && input[at] == '*') {
            format += input[at++];
            const auto width = number(at);
            if (!width) mixed();
            order.push_back(width);
        } else {
            while (digit(at)) format += input[at++];
        }
        if (at < input.size() && input[at] == '.') {
            format += input[at++];
            if (at < input.size() && input[at] == '*') {
                format += input[at++];
                const auto precision = number(at);
                if (!precision) mixed();
                order.push_back(precision);
            } else {
                while (digit(at)) format += input[at++];
            }
        }
        while (at < input.size() && std::string_view("hlqztjL").find(input[at]) != std::string_view::npos) format += input[at++];
        if (at < input.size()) format += input[at++];
        order.push_back(value);
    }
    return std::pair{std::move(format), std::move(order)};
}

inline bool unicode_scalar(std::uint32_t c) {
    return c <= 0x10ffff && !(c >= 0xd800 && c <= 0xdfff);
}
inline std::string utf32_to_utf8(std::u32string_view text);

// Keep ordinary output contiguous. Large guest strings and runs of padding
// occupy a single record until the final count fits Darwin's int return type.
// snprintf consumes only the prefix that the caller can actually receive.
struct PrintfOutput {
    struct Run {
        std::size_t offset, size;
        std::uint64_t address;  // zero denotes repeated padding
        char fill;
    };
    std::string bytes;
    std::vector<Run> runs;
    std::size_t total{};

    [[nodiscard]] std::size_t remaining() const { return INT_MAX - total; }
    void account(std::size_t count) {
        if (count >= remaining()) throw ServiceError{eoverflow};
        total += count;
    }
    void append(std::string_view value) {
        account(value.size());
        if (value.size() > transfer_limit - bytes.size()) throw ServiceError{enomem};
        bytes.append(value);
    }
    void pad(std::size_t count, char fill) {
        if (!count) return;
        account(count);
        if (count <= 64 && bytes.size() + count <= string_limit) bytes.append(count, fill);
        else runs.push_back({bytes.size(), count, 0, fill});
    }
    void guest(const transmute::GuestMemory& memory, std::uint64_t address, std::size_t count) {
        if (!count) return;
        account(count);
        if (count > 4096 || bytes.size() + count > string_limit) {
            runs.push_back({bytes.size(), count, address, 0});
            return;
        }
        const auto start = bytes.size();
        bytes.resize(start + count);
        memory.read_bytes(address, {reinterpret_cast<std::uint8_t*>(bytes.data() + start), count});
    }
    template<class Write>
    void emit(const transmute::GuestMemory& memory, std::size_t limit, Write write) const {
        std::size_t offset = 0;
        const auto literal = [&](std::size_t end) {
            const auto count = std::min(limit, end - offset);
            if (count) write(std::string_view(bytes.data() + offset, count));
            limit -= count;
            offset = end;
        };
        for (const auto& run : runs) {
            literal(run.offset);
            if (!limit) return;
            const auto count = std::min(limit, run.size);
            std::array<char, 16384> block;
            if (!run.address) std::fill_n(block.data(), std::min(count, block.size()), run.fill);
            for (std::size_t at = 0; at < count;) {
                const auto n = std::min(count - at, block.size());
                if (run.address) memory.read_bytes(add(run.address, at), {reinterpret_cast<std::uint8_t*>(block.data()), n});
                write(std::string_view(block.data(), n));
                at += n;
            }
            limit -= count;
        }
        literal(bytes.size());
    }
    // Internal callers such as wide conversions and path construction still
    // request a single, size-limited host string.
    std::string collect(const transmute::GuestMemory& memory) && {
        if (total > string_limit) throw ServiceError{eoverflow};
        if (runs.empty()) return std::move(bytes);
        std::string result;
        result.reserve(total);
        emit(memory, total, [&](std::string_view piece) { result.append(piece); });
        return result;
    }
};

// Darwin arm64 uses binary64 for both double and long double. Converting
// the guest bits directly keeps subnormals independent of host FP controls.
inline std::string printf_hex_float(std::uint64_t bits, bool upper, std::string_view flags,
                                    std::optional<std::size_t> precision, std::uint32_t fpcr) {
    constexpr auto hidden = std::uint64_t{1} << 52;
    const bool negative = (bits >> 63) != 0;
    const auto encoded = static_cast<int>((bits >> 52) & 0x7ff);
    auto significand = bits & (hidden - 1);
    if (encoded == 0x7ff && significand) return upper ? "NAN" : "nan";

    std::string text;
    if (negative) text += '-';
    else if (flags.find('+') != flags.npos) text += '+';
    else if (flags.find(' ') != flags.npos) text += ' ';
    if (encoded == 0x7ff) return text + (upper ? "INF" : "inf");

    int exponent = 0;
    if (encoded) {
        significand |= hidden;
        exponent = encoded - 1023;
    } else if (significand) {
        const auto shift = std::countl_zero(significand) - std::countl_zero(hidden);
        significand <<= shift;
        exponent = -1022 - shift;
    }

    // Omitted precision prints exactly the necessary nibbles. With an
    // explicit precision, include every discarded bit in the tie decision.
    const auto exact = significand ? static_cast<std::size_t>(13 - std::countr_zero(significand) / 4) : 0;
    const auto places = precision.value_or(exact);
    if (places < 13) {
        const auto unit = std::uint64_t{1} << (52 - 4 * places);
        const auto tail = significand & (unit - 1);
        const auto mode = (fpcr >> 22) & 3U;
        const bool nearest = tail > unit / 2 || (tail == unit / 2 && (significand & unit));
        const bool increment = mode == 0 ? nearest : tail && (negative ? mode == 2 : mode == 1);
        if (increment) significand += unit;  // A carry can print a leading 2.
    }

    const std::string_view digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    text += upper ? "0X" : "0x";
    text += digits[significand >> 52];
    if (places || flags.find('#') != flags.npos) text += '.';
    const auto emitted = std::min<std::size_t>(places, 13);
    for (std::size_t i = 0; i < emitted; ++i)
        text += digits[(significand >> (48 - i * 4)) & 15];
    text.append(places - emitted, '0');
    text += upper ? 'P' : 'p';
    if (exponent >= 0) text += '+';
    text += std::to_string(exponent);
    return text;
}

inline PrintfOutput format_text(const transmute::GuestMemory& memory, std::string_view input, std::uint64_t& arguments,
                                transmute::GuestMemory* counts = nullptr, const LibcHooks* hooks = nullptr, std::uint32_t fpcr = 0) {
    PrintfOutput output;
    const auto numbered = numbered_format(input);
    if (numbered) input = numbered->first;
    const auto base = arguments;
    std::size_t read = 0, highest = 0;
    const auto next = [&]() {
        if (numbered) {
            if (read >= numbered->second.size()) throw std::runtime_error("Darwin printf numbered argument missing");
            const auto index = numbered->second[read++];
            highest = std::max(highest, index);
            arguments = add(base, highest * 8);
            return memory.read64(add(base, (index - 1) * 8));
        }
        const auto value = memory.read64(arguments);
        arguments = add(arguments, 8);
        return value;
    };
    const auto decimal = [&](std::size_t& at) {
        const auto start = at;
        while (at < input.size() && input[at] >= '0' && input[at] <= '9') ++at;
        std::size_t number = 0;
        if (at != start && (std::from_chars(input.data() + start, input.data() + at, number).ec != std::errc{} ||
                            number > INT_MAX)) throw ServiceError{eoverflow};
        return number;
    };
    for (std::size_t at = 0; at < input.size();) {
        if (input[at] != '%') {
            const auto end = input.find('%', at);
            output.append(input.substr(at, end - at));
            if (end == input.npos) break;
            at = end;
        }
        ++at;
        if (at == input.size()) throw std::runtime_error("Darwin printf has an incomplete conversion");
        if (input[at] == '%') { output.append("%"); ++at; continue; }
        std::string spec = "%";
        std::optional<std::size_t> string_precision;
        while (at < input.size() && std::string_view("-+ #0").find(input[at]) != std::string_view::npos)
            spec += input[at++];
        const bool zero_flag = spec.find('0') != spec.npos;
        bool left = spec.find('-') != spec.npos;
        std::size_t width = 0;
        if (at < input.size() && input[at] == '*') {
            const std::int64_t field = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(next()));
            if (field < 0) left = true;
            width = static_cast<std::size_t>(field < 0 ? -field : field);
            ++at;
        } else width = decimal(at);
        if (at < input.size() && input[at] == '.') {
            ++at;
            if (at < input.size() && input[at] == '*') {
                const auto precision = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(next()));
                if (precision >= 0) string_precision = static_cast<std::size_t>(precision);
                ++at;
            } else string_precision = decimal(at);
        }
        std::string length;
        if (at < input.size() && std::string_view("hlztjL").find(input[at]) != std::string_view::npos) {
            length += input[at++];
            if (at < input.size() && (length == "h" || length == "l") && input[at] == length[0])
                length += input[at++];
        }
        if (at == input.size()) throw std::runtime_error("Darwin printf has an incomplete conversion");
        const auto conversion = input[at++];
        if (conversion == 'n') {
            const auto target = next();
            if (hooks && counts) hooks->notify(LibcHooks::write, target, integer_field_size(length));
            store_printf_count(counts, length, target, output.total);
            continue;
        }
        if ((length == "L" && std::string_view("eEfFgGaA").find(conversion) == std::string_view::npos) ||
            ((conversion == 's' || conversion == 'c') && !length.empty() && length != "l") ||
            (std::string_view("eEfFgGaA").find(conversion) != std::string_view::npos && !length.empty() && length != "l" && length != "L") ||
            std::string_view("diuoxXcspeEfFgGaA").find(conversion) == std::string_view::npos)
            throw std::runtime_error(std::string("unsupported Darwin printf conversion %") + conversion);
        if (width >= output.remaining()) throw ServiceError{eoverflow};
        const bool integral = std::string_view("diuoxX").find(conversion) != std::string_view::npos;
        const bool floating_point = std::string_view("eEfFgGaA").find(conversion) != std::string_view::npos;
        // Never ask host snprintf to expand an untrusted width. Integer
        // precision beyond the natural digit count is just another zero run.
        const bool long_digits = integral && string_precision.value_or(0) > 64;
        if (string_precision && ((integral && !long_digits) || floating_point)) {
            if (*string_precision > string_limit) throw ServiceError{eoverflow};
            spec += '.' + std::to_string(*string_precision);
        }
        // A small stack buffer; a larger result is formatted again into a
        // buffer of its exact size (a 1 MiB zero-filled buffer per conversion
        // made every printf cost about 0.3-0.8 ms).
        char inline_buffer[512];
        std::string large;
        int count = 0;
        const char* buffer = inline_buffer;
        const auto render = [&](auto&& print) {
            count = print(inline_buffer, sizeof(inline_buffer));
            if (count >= 0 && static_cast<std::size_t>(count) >= sizeof(inline_buffer) && static_cast<std::size_t>(count) <= string_limit) {
                large.assign(static_cast<std::size_t>(count) + 1, '\0');
                count = print(large.data(), large.size());
                buffer = large.data();
            }
        };
        const auto value = next();
        if (conversion == 's') {
            if (hooks && !string_precision) hooks->notify(length == "l" ? LibcHooks::wcstring : LibcHooks::cstring, value);
            if (value && length.empty()) {
                const auto bound = std::min(output.remaining(), string_precision.value_or(INT_MAX));
                std::size_t n = 0;
                try { if (bound) n = memory.string_length(value, 1, bound, nullptr); }
                catch (const std::runtime_error&) { throw ServiceError{efault}; }
                const auto padding = width > n ? width - n : 0;
                if (!left) output.pad(padding, ' ');
                output.guest(memory, value, n);
                if (left) output.pad(padding, ' ');
                continue;
            }
            std::string string;
            if (value == 0) string = std::string_view("(null)").substr(0, string_precision.value_or(6));
            else if (length == "l") {
                // Darwin wchar_t is a Unicode scalar, unlike Windows wchar_t.
                // Narrow printf precision counts bytes and cannot split a character.
                const auto limit = std::min(string_precision.value_or(string_limit), string_limit);
                for (std::size_t i = 0; string.size() < limit; ++i) {
                    const auto c = static_cast<char32_t>(memory.read32(add(value, i * 4)));
                    if (!c) break;
                    if (!unicode_scalar(c)) throw ServiceError{92};
                    const auto encoded = utf32_to_utf8({&c, 1});
                    if (encoded.size() > limit - string.size()) break;
                    string += encoded;
                }
                if (string_precision.value_or(INT_MAX) > limit && string.size() == limit) throw ServiceError{eoverflow};
            }
            const auto padding = width > string.size() ? width - string.size() : 0;
            if (!left) output.pad(padding, ' ');
            output.append(string);
            if (left) output.pad(padding, ' ');
            continue;
        } else if (conversion == 'c' && length == "l" && static_cast<std::uint32_t>(value)) {
            const auto c = static_cast<char32_t>(value);
            if (!unicode_scalar(c)) throw ServiceError{92};
            const auto encoded = utf32_to_utf8({&c, 1});
            spec += 's';
            render([&](char* out, std::size_t size) { return std::snprintf(out, size, spec.c_str(), encoded.c_str()); });
        } else if (conversion == 'c') {
            spec += 'c';
            render([&](char* out, std::size_t size) { return std::snprintf(out, size, spec.c_str(), static_cast<int>(value & 255)); });
        } else if (conversion == 'p') {
            if (spec != "%" || !length.empty())
                throw std::runtime_error("unsupported Darwin printf pointer modifiers");
            render([&](char* out, std::size_t size) { return std::snprintf(out, size, "0x%llx", static_cast<unsigned long long>(value)); });
        } else if (conversion == 'a' || conversion == 'A') {
            large = printf_hex_float(value, conversion == 'A', spec, string_precision, fpcr);
            buffer = large.data();
            count = static_cast<int>(large.size());
        } else if (floating_point) {
            const double floating = std::bit_cast<double>(value);
            spec += conversion;
            render([&](char* out, std::size_t size) { return std::snprintf(out, size, spec.c_str(), floating); });
        } else {
            const auto wide = length == "l" || length == "ll" || length == "z" || length == "t" || length == "j";
            spec += "ll";
            spec += conversion;
            std::uint64_t integer = wide ? value : static_cast<std::uint32_t>(value);
            if (length == "hh") integer = static_cast<std::uint8_t>(value);
            if (length == "h") integer = static_cast<std::uint16_t>(value);
            if (conversion == 'd' || conversion == 'i') {
                std::int64_t signed_value = wide ? std::bit_cast<std::int64_t>(integer) :
                    std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(integer));
                if (length == "hh") signed_value = std::bit_cast<std::int8_t>(static_cast<std::uint8_t>(integer));
                if (length == "h") signed_value = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(integer));
                render([&](char* out, std::size_t size) { return std::snprintf(out, size, spec.c_str(), static_cast<long long>(signed_value)); });
            } else render([&](char* out, std::size_t size) { return std::snprintf(out, size, spec.c_str(), static_cast<unsigned long long>(integer)); });
        }
        if (count < 0 || static_cast<std::size_t>(count) > string_limit) throw ServiceError{eoverflow};
        const std::string_view rendered(buffer, static_cast<std::size_t>(count));
        std::size_t prefix = !rendered.empty() && std::string_view("+- ").find(rendered[0]) != rendered.npos ? 1 : 0;
        if (rendered.substr(prefix, 2) == "0x" || rendered.substr(prefix, 2) == "0X") prefix += 2;
        const auto zeros = long_digits ? *string_precision - (rendered.size() - prefix) : 0;
        const auto size = rendered.size() + zeros;
        const auto padding = width > size ? width - size : 0;
        const bool zero_pad = !left && zero_flag &&
            ((integral && !string_precision) || (floating_point && std::isfinite(std::bit_cast<double>(value))));
        if (!left && !zero_pad) output.pad(padding, ' ');
        output.append(rendered.substr(0, prefix));
        output.pad(zeros + (zero_pad ? padding : 0), '0');
        output.append(rendered.substr(prefix));
        if (left) output.pad(padding, ' ');
    }
    return output;
}

inline std::string format(const transmute::GuestMemory& memory, std::uint64_t format_address,
                   std::uint64_t arguments) {
    const auto input = text(memory, format_address);
    return format_text(memory, input, arguments).collect(memory);
}

// The printf family proper: %n may store into the guest when the format is a literal.
inline std::string format(transmute::GuestMemory& memory, std::uint64_t format_address, std::uint64_t arguments,
                          const LibcHooks* hooks = nullptr) {
    if (hooks) hooks->notify(LibcHooks::cstring, format_address);
    const auto input = text(memory, format_address);
    return format_text(memory, input, arguments, immutable_format(memory, format_address, input.size()) ? &memory : nullptr, hooks).collect(memory);
}

// UTF-8 -> code points (invalid sequences become U+FFFD).
inline std::u32string utf8_to_utf32(std::string_view text) {
    std::u32string out;
    for (std::size_t at = 0; at < text.size();) {
        const auto byte = static_cast<unsigned char>(text[at]);
        char32_t value = 0xFFFD;
        std::size_t length = 1;
        if (byte < 0x80) value = byte;
        else if ((byte >> 5) == 6) { length = 2; value = byte & 0x1F; }
        else if ((byte >> 4) == 14) { length = 3; value = byte & 0x0F; }
        else if ((byte >> 3) == 30) { length = 4; value = byte & 0x07; }
        else { out.push_back(0xFFFD); ++at; continue; }
        if (at + length > text.size()) { out.push_back(0xFFFD); break; }
        for (std::size_t k = 1; k < length; ++k) {
            const auto following = static_cast<unsigned char>(text[at + k]);
            if ((following >> 6) != 2) { value = 0xFFFD; length = k; break; }
            value = (value << 6) | (following & 0x3F);
        }
        out.push_back(value);
        at += length;
    }
    return out;
}

inline std::string utf32_to_utf8(std::u32string_view text) {
    std::string out;
    for (const auto c : text) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// Wide printf (swprintf, vswprintf, fwprintf) over a 32-bit guest format.
// %ls/%S and %lc/%C take wchar_t strings/characters. %s and %c use the
// destination's multibyte encoding. Width and precision of
// string conversions count characters. Every other conversion is the narrow
// printf's (format_text) with the same Apple ARM64 stack-slot arguments.
inline std::u32string wide_format_text(const transmute::GuestMemory& memory, std::uint64_t format_address, std::uint64_t arguments,
                                       transmute::GuestMemory* counts, std::uint32_t fpcr, DarwinLocaleServices::Encoding encoding) {
    std::u32string input;
    for (std::uint64_t at = 0;; ++at) {
        if (at == string_limit) throw std::runtime_error("Darwin wide printf format exceeds limit");
        const auto value = memory.read32(add(format_address, at * 4));
        if (!value) break;
        input.push_back(static_cast<char32_t>(value));
    }
    std::u32string output;
    const auto append = [&](std::u32string_view value) {
        if (value.size() > string_limit - output.size()) throw std::runtime_error("Darwin formatted output exceeds 1 MiB");
        output.append(value);
    };
    const auto next = [&]() { const auto value = memory.read64(arguments); arguments = add(arguments, 8); return value; };
    for (std::size_t at = 0; at < input.size();) {
        if (input[at] != U'%') { append(std::u32string_view(input.data() + at++, 1)); continue; }
        ++at;
        if (at == input.size()) throw std::runtime_error("Darwin wide printf has an incomplete conversion");
        if (input[at] == U'%') { append(U"%"); ++at; continue; }
        // The specification up to the conversion character (ASCII only).
        std::string spec = "%";
        bool left = false;
        std::optional<std::int64_t> width, precision;
        std::uint64_t peek = arguments;   // '*' values (format_text reads them again for narrow conversions)
        const auto read_star = [&]() {
            const auto v = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(memory.read64(peek)));
            peek = add(peek, 8);
            return v;
        };
        while (at < input.size() && std::u32string_view(U"-+ #0").find(input[at]) != std::u32string_view::npos) {
            if (input[at] == U'-') left = true;
            spec += static_cast<char>(input[at++]);
        }
        if (at < input.size() && input[at] == U'*') {
            const auto w = read_star();
            if (w < 0) { left = true; width = -static_cast<std::int64_t>(w); } else width = w;
            spec += static_cast<char>(input[at++]);
        } else {
            std::int64_t w = -1;
            while (at < input.size() && input[at] >= U'0' && input[at] <= U'9') {
                w = (w < 0 ? 0 : w) * 10 + (input[at] - U'0');
                if (w > static_cast<std::int64_t>(string_limit)) throw std::runtime_error("Darwin printf width exceeds limit");
                spec += static_cast<char>(input[at++]);
            }
            if (w >= 0) width = w;
        }
        if (at < input.size() && input[at] == U'.') {
            spec += static_cast<char>(input[at++]);
            if (at < input.size() && input[at] == U'*') {
                const auto p = read_star();
                if (p >= 0) precision = p;
                spec += static_cast<char>(input[at++]);
            } else {
                std::int64_t p = 0;
                while (at < input.size() && input[at] >= U'0' && input[at] <= U'9') {
                    p = p * 10 + (input[at] - U'0');
                    if (p > static_cast<std::int64_t>(string_limit)) throw std::runtime_error("Darwin printf precision exceeds limit");
                    spec += static_cast<char>(input[at++]);
                }
                precision = p;
            }
        }
        std::string length;
        while (at < input.size() && std::u32string_view(U"hlztjLq").find(input[at]) != std::u32string_view::npos)
            length += static_cast<char>(input[at++]);
        if (at == input.size()) throw std::runtime_error("Darwin wide printf has an incomplete conversion");
        const auto conversion = input[at++];
        const bool wide_string = (conversion == U's' && length == "l") || conversion == U'S';
        const bool wide_char = (conversion == U'c' && length == "l") || conversion == U'C';
        if (wide_string || wide_char || conversion == U's' || conversion == U'c') {
            if (!wide_string && !wide_char && !length.empty())
                throw std::runtime_error("unsupported Darwin wide printf conversion length " + length);
            arguments = peek;   // past the '*' slots
            const auto value = next();
            std::u32string text_value;
            if (wide_string) {
                if (!value) {
                    text_value = U"(null)";
                } else {
                    for (std::uint64_t i = 0;; ++i) {
                        if (precision && static_cast<std::int64_t>(i) >= *precision) break;
                        if (i == string_limit) throw std::runtime_error("Darwin wide printf string exceeds limit");
                        const auto c = memory.read32(add(value, i * 4));
                        if (!c) break;
                        text_value.push_back(static_cast<char32_t>(c));
                    }
                }
            } else if (wide_char) {
                text_value.push_back(static_cast<char32_t>(static_cast<std::uint32_t>(value)));
            } else if (conversion == U's') {
                if (!value) {
                    text_value = U"(null)";
                    if (precision && static_cast<std::int64_t>(text_value.size()) > *precision)
                        text_value.resize(static_cast<std::size_t>(*precision));
                } else {
                    std::uint32_t prefix = 0;
                    for (std::size_t i = 0; !precision || static_cast<std::int64_t>(text_value.size()) < *precision; ++i) {
                        if (i == string_limit) throw ServiceError{eoverflow};
                        const auto byte = memory.read8(add(value, i));
                        if (!byte) {
                            if (prefix) throw ServiceError{92};
                            break;
                        }
                        prefix = (prefix << 8) | byte;
                        const auto wc = DarwinLocaleServices::decode_bytes(encoding, prefix);
                        if (wc == DarwinLocaleServices::invalid) throw ServiceError{92};
                        if (wc == DarwinLocaleServices::incomplete) continue;
                        text_value.push_back(static_cast<char32_t>(wc));
                        prefix = 0;
                    }
                }
            } else {
                const auto wc = DarwinLocaleServices::decode_bytes(encoding, static_cast<std::uint8_t>(value));
                if (wc == DarwinLocaleServices::invalid || wc == DarwinLocaleServices::incomplete) throw ServiceError{92};
                text_value.push_back(static_cast<char32_t>(wc));
            }
            const auto pad = width && *width > static_cast<std::int64_t>(text_value.size())
                                 ? static_cast<std::size_t>(*width - static_cast<std::int64_t>(text_value.size())) : 0;
            if (pad > string_limit) throw std::runtime_error("Darwin printf width exceeds limit");
            if (!left) append(std::u32string(pad, U' '));
            append(text_value);
            if (left) append(std::u32string(pad, U' '));
            continue;
        }
        if (conversion > 127) throw std::runtime_error("unsupported Darwin wide printf conversion");
        if (conversion == U'n') {
            arguments = peek;   // past the '*' slots
            store_printf_count(counts, length, next(), output.size());
            continue;
        }
        spec += length;
        spec += static_cast<char>(conversion);
        const auto narrow = format_text(memory, spec, arguments, nullptr, nullptr, fpcr).collect(memory);
        std::u32string converted;
        for (const auto c : narrow) converted.push_back(static_cast<unsigned char>(c));
        append(converted);
    }
    return output;
}

// The wprintf family proper: Libc's vfwprintf stores %n whatever memory holds the format.
inline std::u32string wide_format_text(transmute::GuestMemory& memory, std::uint64_t format_address, std::uint64_t arguments,
                                       std::uint32_t fpcr, DarwinLocaleServices::Encoding encoding) {
    return wide_format_text(static_cast<const transmute::GuestMemory&>(memory), format_address, arguments, &memory, fpcr, encoding);
}

inline bool space(char character) { return character == ' ' || (character >= '\t' && character <= '\r'); }

// Decode a scalar from either a stream or a scanf input item. UINT32_MAX
// denotes a missing continuation byte or an invalid sequence.
template<class Next>
inline std::uint32_t read_utf8_scalar(std::uint32_t lead, Next next) {
    if (lead < 0x80) return lead;
    if (lead < 0xc2 || lead > 0xf4) return UINT32_MAX;
    const unsigned extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    std::uint32_t scalar = lead & (0x3fU >> extra);
    for (unsigned i = 0; i < extra; ++i) {
        const auto part = next();
        if ((part & 0xc0) != 0x80) return UINT32_MAX;
        scalar = (scalar << 6) | (part & 0x3f);
    }
    if ((extra == 2 && scalar < 0x800) || (extra == 3 && scalar < 0x10000) || !unicode_scalar(scalar))
        return UINT32_MAX;
    return scalar;
}

inline std::uint64_t scan(ProcessContext& context, transmute::GuestMemory& memory, std::uint64_t input_address,
                           std::uint64_t format_address, std::uint64_t arguments,
                           const LibcHooks* hooks = nullptr, std::uint64_t locale = 0) {
    if (hooks) {
        hooks->notify(LibcHooks::cstring, input_address);
        hooks->locale(LibcHooks::write, locale);
        hooks->notify(LibcHooks::cstring, format_address);
    }
    // Keep an independent ceiling for input. A single numeric field can be
    // much larger than the maximum format string or formatted output.
    constexpr std::size_t scan_limit = 16 * 1024 * 1024;
    const auto input = text(memory, input_address, scan_limit), specification = text(memory, format_address);
    std::size_t position = 0, assigned = 0;
    std::optional<bool> utf8;
    const auto store_integer = [&](std::uint64_t address, std::uint64_t value, std::string_view length) {
        if (hooks) hooks->notify(LibcHooks::write, address, integer_field_size(length));
        if (length == "hh") memory.write8(address, static_cast<std::uint8_t>(value));
        else if (length == "h") { memory.write8(address, static_cast<std::uint8_t>(value)); memory.write8(address + 1, static_cast<std::uint8_t>(value >> 8)); }
        else if (length == "l" || length == "ll" || length == "j" || length == "z" || length == "t") memory.write64(address, value);
        else if (length.empty()) memory.write32(address, static_cast<std::uint32_t>(value));
        else throw std::runtime_error("unsupported Darwin scanf integer length");
    };
    for (std::size_t at = 0; at < specification.size();) {
        if (space(specification[at])) { while (at < specification.size() && space(specification[at])) ++at; while (position < input.size() && space(input[position])) ++position; continue; }
        if (specification[at] != '%') {
            if (position == input.size()) return assigned == 0 ? UINT32_MAX : assigned;
            if (specification[at] != input[position]) break;
            ++at; ++position; continue;
        }
        ++at;
        if (at == specification.size()) throw std::runtime_error("incomplete Darwin scanf conversion");
        if (specification[at] == '%') {
            if (position == input.size()) return assigned == 0 ? UINT32_MAX : assigned;
            if (input[position] != '%') break;
            ++at; ++position; continue;
        }
        const bool suppress = specification[at] == '*';
        if (suppress) ++at;
        const auto width_begin = at;
        while (at < specification.size() && specification[at] >= '0' && specification[at] <= '9') ++at;
        const bool explicit_width = at != width_begin;
        std::size_t width = scan_limit;
        if (explicit_width) {
            const auto value = std::from_chars(specification.data() + width_begin, specification.data() + at, width);
            if (value.ec != std::errc{} || width == 0 || width > scan_limit) throw std::runtime_error("Darwin scanf field width exceeds limit");
        }
        std::string length;
        if (at < specification.size() && std::string_view("hljztL").find(specification[at]) != std::string_view::npos) {
            length += specification[at++];
            if (at < specification.size() && (length == "h" || length == "l") && length[0] == specification[at]) length += specification[at++];
        }
        if (at == specification.size()) throw std::runtime_error("incomplete Darwin scanf conversion");
        const auto conversion = specification[at++];
        if (std::string_view("diuoxXfFeEgGaAcsnp[").find(conversion) == std::string_view::npos)
            throw std::runtime_error(std::string("unsupported Darwin scanf conversion %") + conversion);
        std::uint64_t destination = 0;
        if (!suppress) { destination = memory.read64(arguments); arguments = add(arguments, 8); }
        if (conversion == 'n') { if (!suppress) store_integer(destination, position, length); continue; }
        if (conversion != 'c' && conversion != '[') while (position < input.size() && space(input[position])) ++position;
        if (position == input.size()) return assigned == 0 ? UINT32_MAX : assigned;
        if (conversion == 's' || conversion == 'c' || conversion == '[') {
            const auto maximum = conversion == 'c' && !explicit_width ? 1 : width;
            const bool wide = length == "l";
            if (!wide && !length.empty()) throw std::runtime_error("unsupported Darwin scanf character length");
            if (wide && !utf8) {
                const auto mb = context.resolve(system_library, locale ? "___mb_cur_max_l" : "____mb_cur_max");
                if (!mb) throw ServiceError{enosys};
                const std::array args{locale};
                utf8 = EngineAdapter(context.calling_engine()).call(mb->address, std::span(args).first(locale ? 1 : 0)) > 1;
            }
            const auto next = [&](std::string_view bytes, std::size_t& cursor) -> std::uint32_t {
                const auto lead = static_cast<unsigned char>(bytes[cursor++]);
                if (!wide || !utf8.value_or(false)) return lead;
                return read_utf8_scalar(lead, [&]() -> std::uint32_t {
                    if (cursor == bytes.size()) return UINT32_MAX;
                    return static_cast<unsigned char>(bytes[cursor++]);
                });
            };
            // Both the set and input use the same units. A first ']' is
            // literal and a descending range is three individual characters.
            std::vector<bool> member;
            bool negate = false;
            if (conversion == '[') {
                negate = at < specification.size() && specification[at] == '^';
                if (negate) ++at;
                const auto set_begin = at;
                while (at < specification.size() && (specification[at] != ']' || at == set_begin)) {
                    const auto first = next(specification, at);
                    auto last = first;
                    if (at + 1 < specification.size() && specification[at] == '-' && specification[at + 1] != ']') {
                        auto end = at + 1;
                        const auto candidate = next(specification, end);
                        if (candidate >= first) { last = candidate; at = end; }
                    }
                    if (last == UINT32_MAX) throw ServiceError{92};
                    if (member.size() <= last) member.resize(last + 1);
                    std::fill(member.begin() + first, member.begin() + last + 1, true);
                }
                if (at == specification.size()) throw std::runtime_error("incomplete Darwin scanf scan set");
                ++at;
            }
            // Width counts characters, while %n counts input bytes. On a
            // mismatch leave the first nonmatching character for the next field.
            const auto begin = position;
            std::size_t count = 0;
            while (count < maximum && position < input.size()) {
                if (conversion == 's' && space(input[position])) break;
                auto end = position;
                const auto scalar = next(input, end);
                if (scalar == UINT32_MAX) {
                    context.set_errno(92); // EILSEQ
                    return assigned ? assigned : UINT32_MAX;
                }
                if (conversion == '[' && (scalar < member.size() && member[scalar]) == negate) break;
                if (wide && !suppress) memory.write32(add(destination, count * 4), scalar);
                position = end;
                ++count;
            }
            if (!count || (conversion == 'c' && count != maximum)) break;
            if (!suppress) {
                if (wide) {
                    if (conversion != 'c') memory.write32(add(destination, count * 4), 0);
                } else {
                    if (hooks && conversion == 'c') hooks->notify(LibcHooks::write, destination, count);
                    memory.write_bytes(destination, std::span(reinterpret_cast<const std::uint8_t*>(input.data() + begin), count));
                    if (conversion != 'c') {
                        memory.write8(add(destination, count), 0);
                        if (hooks) hooks->notify(LibcHooks::cstring, destination);
                    }
                }
                ++assigned;
            }
            continue;
        }
        // strto* needs a terminator. Only copy a field if a width actually
        // shortens it, avoiding quadratic copies for repeated conversions.
        std::string bounded;
        const char* token = input.c_str() + position;
        if (width < input.size() - position) {
            bounded.assign(token, width);
            token = bounded.c_str();
        }
        char* end = nullptr;
        if (std::string_view("fFeEgGaA").find(conversion) != std::string_view::npos) {
            if (!length.empty() && length != "l" && length != "L") throw std::runtime_error("unsupported Darwin scanf float length");
            const auto number = std::strtod(token, &end);
            if (end == token) break;
            // C99 scanf greedy input item: a trailing exponent marker without digits is a matching failure.
            if (*end != '\0') {
                const std::string_view matched(token, static_cast<std::size_t>(end - token));
                const std::size_t start = (!matched.empty() && (matched[0] == '+' || matched[0] == '-')) ? 1 : 0;
                const bool is_hex = matched.size() >= start + 2 && matched[start] == '0' &&
                    (matched[start + 1] == 'x' || matched[start + 1] == 'X');
                const bool is_special = matched.size() > start &&
                    (matched[start] == 'i' || matched[start] == 'I' || matched[start] == 'n' || matched[start] == 'N');
                if (!is_special) {
                    const bool incomplete_exp = is_hex
                        ? ((*end == 'p' || *end == 'P') && matched.find_first_of("pP", start + 2) == std::string_view::npos)
                        : ((*end == 'e' || *end == 'E') && matched.find_first_of("eE", start) == std::string_view::npos);
                    if (incomplete_exp) break;
                }
            }
            if (!suppress) {
                if (hooks) hooks->notify(LibcHooks::write, destination, length.empty() ? 4 : 8);
                if (length.empty()) memory.write32(destination, std::bit_cast<std::uint32_t>(static_cast<float>(number)));
                else memory.write64(destination, std::bit_cast<std::uint64_t>(number));
                ++assigned;
            }
        } else if (conversion == 'p') {
            if (!length.empty()) throw std::runtime_error("unsupported Darwin scanf pointer length");
            if (width >= 5 && input.compare(position, 5, "(nil)") == 0) {
                if (!suppress) { store_integer(destination, 0, "l"); ++assigned; }
                position += 5;
                continue;
            }
            const auto number = std::strtoull(token, &end, 16);
            if (end == token) break;
            if (!suppress) { store_integer(destination, static_cast<std::uint64_t>(number), "l"); ++assigned; }
        } else {
            const auto base = conversion == 'i' ? 0 : (conversion == 'o' ? 8 : (conversion == 'x' || conversion == 'X' ? 16 : 10));
            const auto number = conversion == 'd' || conversion == 'i' ? static_cast<unsigned long long>(std::strtoll(token, &end, base)) : std::strtoull(token, &end, base);
            if (end == token) break;
            if (!suppress) { store_integer(destination, number, length); ++assigned; }
        }
        position += static_cast<std::size_t>(end - token);
    }
    return assigned;
}

// The Darwin errno of a failed host socket call (net/sockets.cpp,
// process/identity.cpp and process/process_model.cpp).
inline std::uint32_t network_error(host::Error error) { return libsystem::darwin_socket_errno(error); }

// A FILE not backed by a descriptor (fs/memory_streams.cpp: fmemopen, open_memstream,
// open_wmemstream, funopen). Each call moves bytes at a guest address and returns the
// count (short at the end), or throws ServiceError.
struct StreamBackend {
    virtual ~StreamBackend() = default;
    virtual std::uint64_t read(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) = 0;
    virtual std::uint64_t write(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) = 0;
    virtual std::uint64_t seek(transmute::GuestMemory& memory, std::int64_t offset, int whence) = 0;
    virtual void flush(transmute::GuestMemory&) {}
    virtual std::uint64_t close(transmute::GuestMemory& memory) = 0;
};
} // namespace services_detail
using namespace services_detail;
void remove_unix_socket_file(const std::filesystem::path& host);   // net/sockets.cpp
// Whether a host file of `size` bytes is a bound AF_UNIX socket's path (net/sockets.cpp).
bool unix_socket_path(const std::filesystem::path& host, std::uint64_t size);

class DarwinServices::Impl {
public:
    explicit Impl(ProcessContext& value) : context(value), root(
        value.working_directory.empty() ? std::filesystem::current_path().root_path() : value.working_directory.root_path()) {}
    ~Impl() {
        context.map_guest_path = {}; context.shared_location = {}; context.child_exited = {};
        context.allocate_runtime_block = {};
        context.guard_section_alias = {};
        context.export_descriptor = {}; context.import_descriptor = {}; context.descriptor_output = {};
    }
    struct FlockOwner {
        std::mutex gate;
        std::atomic<unsigned> aliases{1};
        unsigned mode{};
        host::Handle handle;   // the rendezvous file whose first byte carries the lock
        void unlock() {
            if (mode && handle) {
                if (const auto done = host::files::unlock(handle, 0, 1); !done) throw ServiceError{file_failure(done.error())};
            }
            mode = 0;
        }
        void release_alias() noexcept {
            if (aliases.fetch_sub(1) != 1) return;
            std::lock_guard lock(gate);
            try { unlock(); } catch (...) { /* Closing the owned handle releases its locks. */ }
            if (handle) host::close(handle);
            handle = {};
        }
        ~FlockOwner() {
            if (handle) host::close(handle);
        }
    };
    struct NetworkQueue;
    struct Directory;
    struct DirectoryCursor {
        std::uint64_t position{};
        std::shared_ptr<Directory> listing;
    };
    // The bytes belong to the immutable system profile. As for native files,
    // dup shares a position and the open description's I/O gate.
    struct SystemFile {
        explicit SystemFile(std::string_view data) : bytes(data) {}
        std::string_view bytes;
        std::uint64_t position{};
        std::uint64_t read_at(transmute::GuestMemory& memory, std::uint64_t address,
                              std::uint64_t size, std::uint64_t offset) const {
            if (!size || offset >= bytes.size()) return 0;
            const auto part = bytes.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
            memory.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(part.data()), part.size()));
            return part.size();
        }
    };
    struct File {
        explicit File(std::shared_ptr<std::mutex> gate = std::make_shared<std::mutex>())
            : io_gate(std::move(gate)), mutex(*io_gate) {}
        host::Handle native;   // a host::files handle (empty: none)
        int standard{-1};
        bool readable{}, writable{}, directory{}, cloexec{}, random_device{}, pipe{}, null_device{};
        bool popen_endpoint{}; // descriptor-local, set before publication and never copied by dup
        // O_NONBLOCK and O_APPEND follow the open description through dup
        // and child launch. Only the descriptor owns its close-on-exec bit.
        // Separate PTY slave opens have independent status on one transport.
        std::shared_ptr<OpenFileStatus> stream_status;
        std::atomic<bool> closed{};
        std::uint64_t flags{};
        static constexpr std::uint64_t status_mask = 4 | 8 | 0x40 | 0x80 | 0x400000;
        void initialize_status() {
            if (socket || stream_status) return;
            const auto mask = pipe || random_device || null_device ? 4U : 12U;
            stream_status = std::make_shared<OpenFileStatus>(static_cast<std::uint32_t>(flags) & mask);
        }
        std::uint64_t open_flags() const {
            return stream_status ? (flags & ~std::uint64_t{4 | 8}) | stream_status->load() : flags;
        }
        std::shared_ptr<FlockOwner> flock_owner;
        std::shared_ptr<NetworkSocket> socket;
        std::uint32_t socket_flags() const {
            return stream_status ? static_cast<std::uint32_t>(flags & 3) | stream_status->load()
                                 : socket->status_flags.load();
        }
        void set_socket_nonblocking(bool enabled) {
            if (stream_status) stream_status->store(enabled ? 4U : 0U);
            else socket->status_flags = 2U | (enabled ? 4U : 0U);
        }
        std::shared_ptr<NetworkQueue> queue;
        bool socket_alias_released{};
        bool guest_root{};   // opened as "/" (its host directory is also /Volumes/<drive>'s): path_at, F_GETPATH
        std::filesystem::path path;
        // Directory descriptors are path-backed. Retain the identity seen at
        // open so a process fork cannot silently bind a replacement directory.
        static constexpr std::uint64_t directory_flags = status_mask | 0x8000 | 0x100000;
        static std::array<std::uint64_t, 3> directory_id(const host::files::Metadata& info) {
            return {info.device, info.inode, static_cast<std::uint64_t>(info.created_ns)};
        }
        std::optional<std::array<std::uint64_t, 3>> directory_identity;
        void remember_directory(const host::files::Metadata& info) {
            if (info.directory && info.inode) directory_identity = directory_id(info);
        }
        // A path-backed descriptor cannot be allowed to change the flags
        // or namespace of an unrelated replacement at the old name.
        void verify_directory() const {
            if (!directory_identity) return;
            const auto info = host::files::metadata(path_text(path));
            if (!info) throw ServiceError{file_failure(info.error())};
            if (!info->directory || directory_id(*info) != *directory_identity) throw ServiceError{enoent};
        }
        // Duplicates share the directory cursor and its io_gate. A fresh open
        // starts at zero even if it reuses a closed descriptor number.
        std::shared_ptr<DirectoryCursor> directory_cursor;
        std::shared_ptr<SystemFile> system_file;
        std::shared_ptr<std::mutex> io_gate;
        std::mutex& mutex;
        void release_flock() noexcept {
            auto owner = std::move(flock_owner);
            if (owner) owner->release_alias();
        }
        void release_socket() noexcept {
            if (socket && !socket_alias_released) { socket_alias_released = true; socket->release_alias(); }
        }
        ~File() {
            release_socket();
            release_flock();
            if (native) host::close(native);
        }
    };
    struct VnodeState;   // EVFILT_VNODE (net/sockets.cpp)
    struct NetworkQueue {
        struct Watch {
            std::shared_ptr<File> record;
            std::uint64_t ident{}, udata{}, serial{};
            std::int16_t filter{};
            std::uint16_t flags{};
            bool enabled{true};
            std::uint32_t fflags{};        // EVFILT_MACHPORT receive options; EVFILT_TIMER units
            std::uint64_t ext0{}, ext1{};  // EVFILT_MACHPORT receive buffer (kevent64)
            // EVFILT_TIMER: next expiry (mach absolute time, nanoseconds) and period (0: absolute/one-shot).
            std::uint64_t due{}, period{};
            // EV_CLEAR: the state last delivered (data, or the newest Mach
            // message stamp); a new event needs a change from it.
            bool cleared{};
            std::uint64_t cleared_data{};
            std::shared_ptr<VnodeState> vnode;   // EVFILT_VNODE: the watched file's state
        };
        std::mutex gate;
        std::map<std::pair<std::uint64_t, std::int16_t>, Watch> watches;
        std::uint64_t serial{};
        std::condition_variable changed;
        std::uint64_t wake_epoch{};
    };
    struct StreamBuffer {
        std::uint64_t data{};   // guest storage, either caller-supplied or a tracked allocation
        std::uint32_t size{}, used{};   // size == 0 until the first I/O or an explicit setvbuf
        std::uint8_t mode{2};   // Darwin _IOFBF, _IOLBF, _IONBF
        bool owned{};
    };
    struct Stream {
        int descriptor{}; bool eof{}, error{}; int pushed{-1}; std::shared_ptr<std::recursive_mutex> lock{std::make_shared<std::recursive_mutex>()};
        std::uint64_t address{};
        std::shared_ptr<StreamBuffer> buffer{std::make_shared<StreamBuffer>()}; // protected by lock
        bool buffered_output{}; // descriptor table snapshot for fflush(NULL) and exit
        bool counted{};         // UNIX03 STREAM_MAX includes stdin, stdout and stderr
        std::optional<std::uint32_t> popen_pid; // present for a shell pipe, zero while opening or closing
        std::shared_ptr<StreamBackend> backend;   // set: the stream has no descriptor (fileno is EBADF)
        int orientation{};                        // fwide: < 0 bytes, > 0 wide, 0 not yet set
        DarwinLocaleServices::Encoding encoding{}; // bound once on wide orientation
        std::uint32_t pending_bytes{};             // incomplete wide input, most significant byte first
    };
    struct Directory {
        using Entry = libsystem::DirectoryEntry;
        std::vector<Entry> entries;
        std::uint64_t inode_seed{};
        std::size_t at{};
        std::uint64_t buffer{};
        std::optional<int> descriptor;
        void snapshot(const std::filesystem::path& directory, bool guest_root);
        std::size_t size() const { return entries.size() + 2; }   // include "." and ".."
        std::pair<std::string_view, std::uint8_t> entry_at(std::size_t index) const {
            if (index < 2) return {index ? ".." : ".", 4};
            const auto& item = entries[index - 2];
            return {item.name, item.type};
        }
        void write_entry(transmute::GuestMemory& memory, std::uint64_t address, std::size_t index, std::uint32_t length) const;
        std::uint64_t read(transmute::GuestMemory& memory, std::uint64_t address);
    };
    struct SysVSession;
    struct SysVAttachment;
    std::shared_ptr<SysVSession> sysv_session;
    struct MappingTimes {
        host::OwnedHandle file;
        bool pending{};
    };
    // A guest mmap or shmat. Splitting a SysV view into several ranges must
    // still count as just one attachment until the last range disappears.
    struct Mapping {
        std::uint64_t size{}; bool engine_reserved{};
        bool section{}, writable_section{};
        std::string object;          // host file identity ("<volume>-<index>") of a section view
        std::uint64_t file_offset{};
        std::uint64_t view{};        // bytes of the section view; the rest is past the end of the file
        std::shared_ptr<SysVAttachment> sysv{};
        std::shared_ptr<MappingTimes> times{}; // shared by pieces of this mapping, independent of the fd
    };
    ProcessContext& context;
    std::filesystem::path root;
    std::mutex mutex;
    MallocTable allocations;
    std::uint64_t malloc_zone{};
    std::map<int, std::shared_ptr<File>> files;
    std::shared_ptr<NetworkSession> network_session;
    std::uint64_t network_identity{}, network_h_errno{};
    std::set<std::uint64_t> network_results;
    std::set<std::uint64_t> network_interface_results;
    std::map<std::string, std::uint64_t> network_strings;
    std::map<std::uint64_t, Stream> streams;
    std::uint64_t pending_streams{};
    std::optional<std::array<std::string, 4>> stdio_environment;
    std::map<std::uint64_t, Directory> directories;
    std::map<std::uint64_t, Mapping> mappings;
    // Anonymous private memory with Darwin range semantics (vm/vm_space.cpp),
    // on engines that support it; `mappings` keeps file copies and views.
    DarwinVmSpace vm_space{context};
    template <class Function> static auto vm_result(Function function) {
        try { return function(); }
        catch (const DarwinVmError& error) { throw ServiceError{error.value}; }
    }
    std::atomic<std::size_t> section_mappings{};   // MAP_SHARED views in `mappings` (fast path of shared_location)
    bool track_mapping_times{};
    // copyfile_state_t (copyfile(3)): what copyfile_state_get/_set report and set.
    struct CopyState {
        std::int32_t source_fd{-1}, destination_fd{-1};
        std::uint64_t source_name{}, destination_name{};   // guest strings this state owns
        std::uint64_t status_callback{}, status_context{}, quarantine{};
        std::int64_t copied{};
        bool cloned{};
    };
    std::map<std::uint64_t, CopyState> copy_states;
    std::map<std::string, std::uint64_t> environment_strings;
    std::uint64_t environment_cell{};
    std::uint64_t environment_array{}, environment_capacity{};   // the environ array update_environment owns, in entries
    std::once_flag volumes_listed;                               // volumes_directory's drive entries
    std::mutex retired_mutex;                                    // retire_mapping: freed blocks still mapped, oldest first
    std::deque<std::pair<std::uint64_t, std::uint64_t>> retired;
    std::uint64_t retired_bytes{};
    std::uint64_t environment_pool{}, environment_pool_left{};   // where the next environment string goes
    DarwinLocaleServices locale_services;
    std::array<bool, 3> closed_standard{};
    std::array<bool, 3> standard_cloexec{};
    std::array<std::uint64_t, 3> standard_streams{};
    bool installed{};
    const bool process_fork = context.auto_process_fork || host::process::environment("ALCHEMY_FORK_MODE") == "process";
    const bool implicit_process_fork = context.auto_process_fork && !host::process::environment("ALCHEMY_FORK_MODE");
    struct SignalAction { std::uint64_t handler{}; std::uint32_t mask{}, flags{}; };
    std::array<SignalAction, 32> signal_actions{};
    std::map<std::uint64_t, std::uint32_t> signal_masks;
    // Signals whose handler ran (process/process_model.cpp's delivery): sigsuspend
    // and pause wait for the count to move. Guarded by `mutex`.
    std::condition_variable signal_handled;
    std::uint64_t handled_signals{};
    std::uint32_t last_handled_signal{};
    // Pending signals (process/process_model.cpp), under `mutex`: generated while blocked, for one thread (raise,
    // pthread_kill) or for the process (kill, the interval timer), until unblocked or taken by sigwait.
    // signal_handled is notified when one becomes pending. deliver_pending_signals(mask) runs, on the calling
    // thread, the pending signals `mask` does not block (sigprocmask after unblocking); false when there were none.
    std::map<std::uint64_t, std::uint32_t> thread_pending;
    std::uint32_t process_pending{};
    // sigaltstack per thread, under `mutex`: the alternate stack, whether it is disabled, and whether a handler runs
    // on it now (SS_ONSTACK).
    struct AlternateStack { std::uint64_t base{}, size{}; bool disabled{true}, active{}; };
    std::map<std::uint64_t, AlternateStack> alternate_stacks;
    std::function<bool(std::uint32_t)> deliver_pending_signals;
    std::function<void(std::uint64_t)> deliver_self_signal;
    void publish_signal_masks();   // caller holds mutex or is restoring the initial image
    bool deliver_parent_signals(); // caller holds no service locks
    bool child_signal_checkpoint();
    // Discards a pending `signal` everywhere (its disposition became SIG_IGN). Caller holds `mutex`.
    void discard_pending_signal(std::uint64_t signal);
    std::uint32_t pending_for_thread(std::uint64_t identity);
    bool take_pending_signal(std::uint64_t identity, std::uint32_t bit, bool& from_parent);
    // struct termios last set on the console (fs/terminal.cpp), under `mutex`.
    std::optional<std::array<std::uint8_t, 72>> console_attributes;
    // One helper for all interval timers. Deadlines are absolute on the
    // corresponding monotonic, user CPU or user + kernel CPU clock.
    struct IntervalTimer {
        std::chrono::microseconds due{}, period{};
        std::uint64_t owner{};  // the arming thread's signal mask
    };
    std::array<IntervalTimer, 3> interval_timers{};
    std::condition_variable timer_changed;
    bool timer_started{};
    std::uint64_t timer_helper{};  // parkable pthread for process fork
    DarwinResourceLimits resource_limits;
    std::mutex vnode_watchers_mutex;
    std::vector<std::weak_ptr<VnodeState>> vnode_watchers;
    std::uint64_t creation_mask{022};

    // ---- process model (process/process_model.cpp) ------------------------------------
    // A descriptor table that replaces the process table on one thread: the
    // child side of an emulated fork, or posix_spawn file actions being
    // applied. Descriptors are per-slot (cloexec), open files are shared.
    struct OverlaySlot { std::shared_ptr<File> file; bool cloexec{}; };
    struct FdOverlay {
        std::map<int, OverlaySlot> slots;
        std::filesystem::path cwd;
        std::uint64_t umask{022};
        DarwinResourceLimits resource_limits;
    };
    static inline thread_local FdOverlay* overlay = nullptr;
    struct ForkChild;
    static inline thread_local ForkChild* fork_child = nullptr;
    struct Child {
        void* process{};                 // Windows process handle (null: pseudo child)
        std::uint32_t pid{}, pgid{}, sid{};
        std::uint32_t creator_uid{};     // real uid charged at creation until this child is reaped
        std::string program;             // guest path
        bool reaped{}, waitable{true};
        std::optional<std::uint32_t> pseudo_status;   // exit status word of a pseudo child
        // The signal this process ended the child with (TerminateProcess
        // succeeded), and whether that ending can no longer be avoided by the
        // child (SIGKILL was sent): then its wait status is reported at once.
        std::uint32_t killed_by{};
        bool kill_certain{};
    };
    std::map<std::uint32_t, Child> children;
    std::multiset<std::uint32_t> pending_child_uids;  // reserved before launch, under children_mutex
    std::mutex children_mutex;
    // CPU time of the children this process reaped (getrusage RUSAGE_CHILDREN, times), and of the last child
    // each thread reaped (wait4's rusage): read while the child's handle still names it. Under children_mutex.
    struct ReapedUsage { std::uint32_t pid{}; std::uint64_t user_ns{}, system_ns{}; };
    std::uint64_t reaped_user_ns{}, reaped_system_ns{};
    std::map<std::uint64_t, ReapedUsage> last_reaped;   // by thread identity
    // EVFILT_PROC: whether `pid` is a child (nullopt: not one, or reaped),
    // and its wait status once it has ended (inner nullopt: still running).
    // Never reaps (process_model.cpp).
    std::optional<std::optional<std::uint32_t>> child_status(std::uint32_t pid);
    // Children reaped by their wait status while the host still tears their
    // process down: their pids (no reuse, kill() answers ESRCH) and handles
    // live until the host process has really exited (process_model.cpp).
    struct EndingChildren {
        std::mutex mutex;
        std::set<std::uint32_t> pids;
    };
    std::shared_ptr<EndingChildren> ending_children = std::make_shared<EndingChildren>();
    void retire_child_process(void* process, std::uint32_t pid);
    std::uint32_t next_pseudo_pid{1000001};
    std::uint32_t own_pid{}, own_ppid{}, own_pgid{}, own_sid{};
    // Credentials {uid, euid, gid, egid}. A fork child's changes stay its own
    // until exec passes them on (process/process_model.cpp).
    std::array<std::atomic<std::uint32_t>, 4> credential_ids{};
    bool superuser{};
    // getpriority/setpriority (process/identity.cpp), under `mutex`: the nice value last set (reported while the
    // host class still matches it), whether the process is in background mode, the threads that are, and
    // getpwent's position in the password database.
    std::optional<int> nice_value;
    bool process_background{};
    std::set<std::uint64_t> background_threads;
    std::size_t password_cursor{};
    std::array<std::uint32_t, 4> current_credentials() const;
    void set_credential(std::size_t index, std::uint32_t value);
    struct SpawnFileActions;
    struct SpawnAttributes;
    std::map<std::uint64_t, std::shared_ptr<SpawnFileActions>> spawn_actions;
    std::map<std::uint64_t, std::shared_ptr<SpawnAttributes>> spawn_attributes;
    void note_child_allocation(std::uint64_t address);
    bool child_owns_block(std::uint64_t address);

    void validate_locale(std::uint64_t handle) { if (!locale_services.valid(handle)) throw ServiceError{einval}; }

    using Operation = std::function<std::uint64_t(transmute::CpuState&, transmute::GuestMemory&)>;
    // The result goes to x0, and x1 is 0, as a Darwin syscall stub leaves it: XNU returns the syscall's second
    // value (0 for all but a few calls) in x1, and some callers read it. Chrome calls _sendto as a
    // two-register function and takes a nonzero x1 for a known macOS 13.3-26.0 kernel bug (crbug.com/400642488),
    // failing the write with ERR_NETWORK_CHANGED. Operations that return a pair use install_raw instead.
    void install(std::string name, Operation operation, std::uint64_t failure = UINT64_MAX) {
        auto call = trace_efault() ? name : std::string{};
        static_cast<void>(context.install_function(std::move(name),
            [this, operation = std::move(operation), failure, call = std::move(call)](auto& state, auto& memory) {
                std::array<std::uint64_t, 6> arguments{};
                if (!call.empty()) {
                    efault_note.set = false;
                    for (std::size_t index = 0; index < arguments.size(); ++index) arguments[index] = state.x[index];
                }
                try { state.x[0] = operation(state, memory); }
                catch (const ServiceError& error) {
                    if (error.value == efault && !call.empty()) report_efault(call, arguments, memory);
                    context.set_errno(error.value);
                    state.x[0] = failure;
                }
                catch (const std::bad_alloc&) { context.set_errno(enomem); state.x[0] = failure; }
                state.x[1] = 0;
            }));
    }
    std::filesystem::path path(const transmute::GuestMemory& memory, std::uint64_t address,
                               CaseResolveMode mode = CaseResolveMode::full) {
        return translate_path(text(memory, address), mode);
    }
    // A path the call changes (`write`): the system views refuse it (EROFS).
    std::filesystem::path filesystem_path(const transmute::GuestMemory& memory, std::uint64_t address, bool write = true,
                                          CaseResolveMode mode = CaseResolveMode::full) {
        const auto result = path(memory, address, mode);
        if (is_random_device(result)) throw ServiceError{eperm};
        if (write) refuse_read_only(result);
        return result;
    }
    // EROFS for the guest system files, directories and host fonts view.
    static void refuse_read_only(const std::filesystem::path& host) {
        if (virtual_system_node(host) || libsystem::in_fonts_view(host)) throw ServiceError{30};
    }
    // <root>/.alchemy/Volumes, created with one empty directory per host drive letter (C, D, ...) the first time.
    std::filesystem::path volumes_directory() {
        const auto directory = utf8_path(guest_root_mapping().host_generic + "/.alchemy/Volumes");
        std::call_once(volumes_listed, [&] {
            std::error_code error;
            std::filesystem::create_directories(directory, error);
            std::vector<libsystem::DirectoryEntry> drives;
            if (!libsystem::snapshot_directory(utf8_path("/Volumes"), false, drives))
                for (const auto& drive : drives) std::filesystem::create_directory(directory / drive.name, error);
        });
        return directory;
    }
    // Guest paths relative to /, /Volumes and /System can cross mount points.
    std::optional<std::string> virtual_directory(const std::filesystem::path& directory, bool guest_root) {
        if (guest_root) return std::string("/");
        if (system_directory_at(directory) != SystemDirectory::none) return path_text(directory);
        if (guest_root_mapping().host_generic.empty()) return std::nullopt;
        const auto text = [](const std::filesystem::path& value) {
            auto generic = path_text(value.lexically_normal());
            while (generic.size() > 1 && generic.back() == '/') generic.pop_back();
            std::transform(generic.begin(), generic.end(), generic.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return generic;
        };
        if (text(directory) == text(utf8_path(guest_root_mapping().host_generic + "/.alchemy/Volumes"))) return std::string("/Volumes");
        return std::nullopt;
    }
    std::filesystem::path translate_path(std::string_view value, CaseResolveMode mode = CaseResolveMode::full) {
        if (value.empty()) throw ServiceError{enoent};
        auto result = std::filesystem::path(std::u8string(
            reinterpret_cast<const char8_t*>(value.data()), value.size())).lexically_normal();
        // Reserved guest devices remain in their Darwin namespace and never
        // become a host filesystem pathname such as C:\dev\urandom.
        if (device_node(result) || is_pseudo_terminal_path(result)) return result;
#ifdef _WIN32
        if (result.has_root_name() && !result.has_root_directory()) throw ServiceError{einval};
        if (result.has_root_directory() && !result.has_root_name()) {
            if (value.find('\\') != std::string::npos) throw ServiceError{einval};
            const auto normalized = path_text(result);
            if (guest_system_path(normalized)) return system_path(normalized);
            // P_tmpdir is /var/tmp. With a guest root it belongs to that root,
            // otherwise use the same host temporary directory as guest /tmp.
            const auto temporary = guest_root_mapping().host_generic.empty() && normalized.starts_with("/var/")
                ? std::string_view(normalized).substr(4) : std::string_view(normalized);
            if (temporary == "/tmp" || temporary.starts_with("/tmp/")) {
                result = std::filesystem::temp_directory_path();
                if (temporary.size() > 5) result /= utf8_path(temporary.substr(5));
            } else if ((normalized == "/Volumes" || normalized == "/Volumes/") && !guest_root_mapping().host_generic.empty()) {
                // The directory above the host drives (/Volumes/C, ...): a
                // directory of the Alchemy root, so that walking a path from
                // "/" (mkdir -p) finds it, with an entry per host drive for
                // listings. Names below it are resolved as guest paths
                // (path_at), so its entries stand for the drives themselves.
                result = volumes_directory();
            } else if (normalized.starts_with("/Volumes/")) {
                // Only /Volumes/<drive letter> exists; any other volume name is absent.
                if (normalized.size() < 10 || (normalized.size() > 10 && normalized[10] != '/') ||
                    !((normalized[9] >= 'A' && normalized[9] <= 'Z') || (normalized[9] >= 'a' && normalized[9] <= 'z')))
                    throw ServiceError{enoent};
                std::string native{normalized[9], ':', '/'};
                if (normalized.size() > 11) native += normalized.substr(11);
                result = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(native.data()), native.size()));
            } else if (auto in_root = guest_root_host_path(normalized)) {
                result = std::move(*in_root); // /Applications and /Library live in the Alchemy root
            } else result = root / result.relative_path();
        }
#else
        // A POSIX host shares the guest's path syntax: the fonts view and the
        // Alchemy root's directories (/Applications, /Library, /Users, /etc,
        // /usr, ...) are mapped as on Windows; any other absolute path is the
        // host's own (there are no drives, so no /Volumes/<drive>).
        if (result.has_root_directory()) {
            const auto normalized = path_text(result);
            if (guest_system_path(normalized)) return system_path(normalized);
            if (auto in_root = guest_root_host_path(normalized, mode)) {
                result = std::move(*in_root);
            }
        }
#endif
        if (result.is_relative()) {
            std::filesystem::path cwd;
            if (overlay) cwd = overlay->cwd;
            else {
                std::lock_guard lock(mutex);
                cwd = context.working_directory;
            }
            if (system_directory_at(cwd) != SystemDirectory::none) return translate_path(path_text(cwd / result), mode);
            cwd /= result;
            result = std::move(cwd);
        }
        return resolve_alchemy_root_case(result.lexically_normal(), mode);
    }
    // Zero-filled (engine heap blocks and fresh guest mappings both are).
    std::uint64_t allocate(std::uint64_t size, std::uint64_t alignment = 16) {
        if (size > allocation_limit) throw ServiceError{enomem};
        const auto bytes = std::max<std::uint64_t>(size, 1);
        std::uint64_t address{}, base{};
        if (alignment <= 16) {
            if (const auto heap = engine_heap_allocate(context.main_engine(), bytes, 16)) address = base = *heap;
        } else if (alignment <= 4096 && bytes <= 64 * 1024) {
            // posix_memalign (Blender: ~900 per frame, 64-byte aligned): an
            // over-allocated heap block instead of a guest mapping per call.
            if (const auto heap = engine_heap_allocate(context.main_engine(), bytes + alignment, 16)) {
                base = *heap;
                address = (base + alignment - 1) & ~(alignment - 1);
            }
        }
        if (!base) address = context.allocate_guest(bytes, alignment);
        allocations.insert(address, {size, base});
        if (fork_child) note_child_allocation(address);
        return address;
    }
    // The allocator leaves' paths (HostHeap::allocate_small/release_small): an
    // engine heap block only, never a guest mapping; 0 / false: not done
    // (always, for an engine without a guest heap: it has no small blocks).
    using MainEngine = std::remove_reference_t<decltype(std::declval<ProcessContext&>().main_engine())>;
    std::uint64_t allocate_small(std::uint64_t size) noexcept {
        if constexpr (!engine_has_guest_heap<MainEngine>) {
            static_cast<void>(size);
            return 0;
        } else {
            if (fork_child) return 0;
            try {
                const auto heap = engine_heap_allocate(context.main_engine(), std::max<std::uint64_t>(size, 1), 16);
                if (!heap) return 0;
                try { allocations.insert(*heap, {size, *heap}); }
                catch (...) { engine_heap_release(context.main_engine(), *heap); return 0; }
                return *heap;
            } catch (...) { return 0; }
        }
    }
    // Nothing here fails short of a corrupt heap (a block the table holds that
    // the engine heap rejects): that ends the process (noexcept).
    bool release_small(std::uint64_t address) noexcept {
        if constexpr (!engine_has_guest_heap<MainEngine>) {
            static_cast<void>(address);
            return false;
        } else {
            if (fork_child) return false;
            const auto block = allocations.take(address, true);
            if (!block) return false;
            engine_heap_release(context.main_engine(), block->base);
            return true;
        }
    }
    void release(std::uint64_t address) {
        if (!address) return;
        // The fork child frees a block the parent allocated: after a real
        // fork that frees the child's copy only, so the parent's block stays
        // (the child's image is replaced at exec).
        if (fork_child && !child_owns_block(address)) {
            if (!allocations.find(address)) throw std::runtime_error("Darwin free received an invalid allocation");
            return;
        }
        const auto block = allocations.take(address);
        if (!block) throw std::runtime_error("Darwin free received an invalid allocation");
        if (block->base) engine_heap_release(context.main_engine(), block->base);
        else retire_mapping(address, block->size);
    }
    // A freed medium or large block (128 KiB to 16 MiB) with a guest mapping of its own stays mapped until 64 MiB of
    // later such frees push it out, as libmalloc's medium regions and large cache keep a freed block's pages for
    // a while: a stale pointer then reads old bytes, as on macOS, instead of faulting (LibreOffice's strncmp on a
    // freed buffer). Other blocks are unmapped at once.
    void retire_mapping(std::uint64_t address, std::uint64_t size) {
        constexpr std::uint64_t kept_limit = 64ULL << 20, smallest = 128ULL << 10, largest = 16ULL << 20;
        if (size < smallest || size > largest) { context.release_guest(address); return; }
        std::vector<std::uint64_t> released;
        {
            std::lock_guard lock(retired_mutex);
            retired.emplace_back(address, size);
            retired_bytes += size;
            while (retired_bytes > kept_limit) {
                released.push_back(retired.front().first);
                retired_bytes -= retired.front().second;
                retired.pop_front();
            }
        }
        for (const auto value : released) context.release_guest(value);
    }
    std::uint64_t allocation_size(std::uint64_t address, const char* operation) const {
        const auto block = allocations.find(address);
        if (!block) throw std::runtime_error(std::string("Darwin ") + operation + " received an invalid allocation");
        return block->size;
    }
    std::shared_ptr<File> file(int descriptor) {
        if (overlay) {
            const auto found = overlay->slots.find(descriptor);
            if (found == overlay->slots.end() || found->second.file->standard >= 0) throw ServiceError{ebadf};
            return found->second.file;
        }
        std::lock_guard lock(mutex);
        const auto found = files.find(descriptor);
        if (found == files.end()) throw ServiceError{ebadf};
        return found->second;
    }
    // Called with mutex held. Never use a descriptor number or a path to
    // update a mapping: either can have been reused since mmap.
    void update_mapping_time(const Mapping& mapping, std::uint64_t address, std::uint64_t length) {
        if (!mapping.times || !length) return;
        auto& times = *mapping.times;
        try {
            if (engine_take_section_writes(context.main_engine(), address, length)) times.pending = true;
        } catch (const std::exception&) { throw ServiceError{eio}; }
        if (!times.pending) return;
        const auto modified = host::files::mark_mapped_write(times.file.get());
        if (!modified) throw ServiceError{file_failure(modified.error())};
        times.pending = false;
    }

    // msync of a read-only alias also covers stores through writable aliases
    // of the same file bytes. Leave dirty pages outside that range pending.
    void sync_mapping_times(const Mapping& view, std::uint64_t into, std::uint64_t length) {
        if (!track_mapping_times || !length) return;
        const auto start = view.file_offset + into, end = start + length;
        for (const auto& [address, mapping] : mappings) {
            if (!mapping.times || mapping.object != view.object) continue;
            const auto first = std::max(start, mapping.file_offset);
            const auto last = std::min(end, mapping.file_offset + mapping.view);
            if (first < last)
                update_mapping_time(mapping, address + (first - mapping.file_offset), last - first);
        }
    }

    // Darwin munmap on engines with VM ranges: any page range, over anonymous
    // memory (DarwinVmSpace), file and shared views in `mappings` (cut; the
    // parts left keep their file identity and offsets) or both. A range with
    // nothing mapped succeeds, as on Darwin.
    std::uint64_t unmap_ranges(std::uint64_t address, std::uint64_t length) {
        if (!length || address % darwin_arm64_page_size || address > UINT64_MAX - length) throw ServiceError{einval};
        const auto end = address + page_round(length);
        bool handled = false;
        {
            std::lock_guard lock(mutex);
            auto found = mappings.lower_bound(address);
            if (found != mappings.begin() && std::prev(found)->first + std::prev(found)->second.size > address) --found;
            std::vector<std::uint64_t> bases;
            for (; found != mappings.end() && found->first < end; ++found) bases.push_back(found->first);
            for (const auto base : bases) {
                const auto mapping = mappings.at(base);
                const auto from = std::max(address, base), to = std::min(end, base + mapping.size);
                // Private file copies live in DarwinVmSpace on these engines;
                // a record here is a section view (or a whole-only reservation).
                if (!mapping.section && (from != base || to != base + mapping.size))
                    EngineAdapter::require("range unmapping for partial Darwin munmap of a private mapping");
                handled = true;
                if (mapping.times && from - base < mapping.view)
                    update_mapping_time(mapping, from, std::min(to - from, mapping.view - (from - base)));
                if (from == base && to == base + mapping.size) context.main_engine().unmap_memory(base);
                else engine_unmap_range(context.main_engine(), from, to - from);
                mappings.erase(base);
                if (mapping.section) section_mappings.fetch_sub(1);
                if (base < from) {
                    Mapping head = mapping;
                    head.size = from - base;
                    head.view = std::min(mapping.view, head.size);
                    mappings.emplace(base, head);
                    if (head.section) section_mappings.fetch_add(1);
                }
                if (to < base + mapping.size) {
                    Mapping tail = mapping;
                    tail.size = base + mapping.size - to;
                    tail.file_offset += to - base;
                    tail.view = mapping.view > to - base ? mapping.view - (to - base) : 0;
                    mappings.emplace(to, tail);
                    if (tail.section) section_mappings.fetch_add(1);
                }
            }
        }
        if (vm_space.intersects(address, end - address)) {
            handled = true;
            vm_result([&] { return vm_space.unmap(address, end - address); });
        }
        if (!handled) {
            // Darwin unmaps whatever is there; memory other providers own
            // (Mach VM pages, the malloc heap, images) is not mmap's to take.
            const auto region = engine_region_from(context.main_engine(), address);
            if (region && region->base < end && region->mapped)
                EngineAdapter::require("munmap of memory that mmap did not map (Mach VM pages, heap or image memory)");
        }
        return 0;
    }
    // One stderr line per distinct message (unsupported shared-memory requests).
    std::set<std::string> reported_notices;
    void notice(const std::string& message) {
        {
            std::lock_guard lock(mutex);
            if (!reported_notices.insert(message).second) return;
        }
        std::cerr << "alchemy: " << message << std::endl;
    }
    // "<volume serial>-<file index>": the same for every handle to one host file.
    static std::string host_file_identity(host::Handle file) {
        const auto details = host_metadata(file);
        char text[40];
        std::snprintf(text, sizeof(text), "%08x-%016llx", details.device, static_cast<unsigned long long>(details.inode));
        return text;
    }
    // mmap(MAP_SHARED) of a file or shm_open object: a view of a host file
    // section at a guest address chosen by the engine. Every Alchemy process
    // that maps the same host file sees the same pages, and stores reach the
    // file. Pages wholly past the end of the file stay inaccessible.
    // Returns 0 when the engine has no section views and the request is
    // read-only: the caller then maps a private copy of the file range.
    std::uint64_t map_shared_file(std::uint64_t address, std::uint64_t length, std::uint64_t protection, std::uint64_t flags,
                                  int descriptor, std::uint64_t offset) {
        // MAP_NORESERVE, MAP_HASSEMAPHORE and MAP_NOCACHE are accepted hints.
        constexpr std::uint64_t map_shared = 1, map_private = 2, map_fixed = 0x10, hints = 0x40 | 0x200 | 0x400;
        if (!length || length > (1ULL << 40) || (protection & ~7ULL) || (flags & map_private) ||
            (flags & ~(map_shared | map_fixed | hints)) || offset % darwin_arm64_page_size)
            throw ServiceError{einval};
        const bool fixed = (flags & map_fixed) != 0;
        if (fixed && (!address || address % darwin_arm64_page_size || address > UINT64_MAX - page_round(length)))
            throw ServiceError{einval};
        if (protection & 4) {
            notice("mmap(MAP_SHARED) with PROT_EXEC is unsupported: code is never run from a shared file view");
            throw ServiceError{eacces};
        }
        const auto size = page_round(length);
        const auto record = file(descriptor);
        if (record->directory || record->random_device || record->pipe || record->null_device || record->socket || record->queue)
            throw ServiceError{19};   // ENODEV: not a regular file
        if (!record->readable || ((protection & 2) && !record->writable)) throw ServiceError{eacces};
        host::Handle section;
        std::uint64_t view{};
        std::string object;
        std::shared_ptr<MappingTimes> times;
        {
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            const auto end = file_size(record->native, file_failure);
            // A file that ends inside a page is viewed to its end; the rest of that page reads as zeros.
            view = offset < end ? std::min<std::uint64_t>(size, end - offset) : 0;
            if (!view) {
                notice("mmap(MAP_SHARED) of a range wholly past the end of a file is unsupported (file size " +
                       std::to_string(end) + ", offset " + std::to_string(offset) + ")");
                throw ServiceError{einval};
            }
            if (record->writable) {
                const auto metadata = host::files::mapped_time_handle(record->native);
                if (!metadata) throw ServiceError{file_failure(metadata.error())};
                if (*metadata) {
                    host::OwnedHandle handle(*metadata);
                    times = std::make_shared<MappingTimes>();
                    times->file = std::move(handle);
                }
            }
            const auto created = host::sections::create_file_section(record->native, record->writable);
            if (!created) throw ServiceError{file_failure(created.error())};
            section = *created;
            try { object = host_file_identity(record->native); }
            catch (...) { host::close(section); throw; }
        }
        // The engine maps the host section (its handle value).
        const host::OwnedHandle owned(section);
        const auto engine_section = reinterpret_cast<void*>(section.value);
        if (fixed) {
            // Only replace an exact, complete guest file view. No holes,
            // anonymous memory, SysV attachments, stack or image addresses.
            std::lock_guard lock(mutex);
            const auto prior = mappings.find(address);
            if (prior == mappings.end() || !prior->second.section || prior->second.sysv ||
                prior->second.object.starts_with("anon-") || prior->second.size != size ||
                prior->second.view != size || view != size) throw ServiceError{einval};
            Mapping replacement{size, false, true, record->writable, std::move(object), offset, view};
            replacement.times = times;
            update_mapping_time(prior->second, address, size);
            if (!engine_replace_section(context.main_engine(), address, size, engine_section, offset,
                                        record->writable, (protection & 3) != 0, (protection & 2) != 0, times != nullptr))
                throw ServiceError{einval};
            if (times) track_mapping_times = true;
            prior->second = std::move(replacement);
            return address;
        }
        std::optional<std::uint64_t> mapped;
        try {
            // The address is a hint, tried first: SQLite grows a mapping in
            // place by mapping the file's next pages right after its view
            // (and remaps the whole file when that lands elsewhere).
            const auto hint = address & ~(darwin_arm64_page_size - 1);
            if (hint >= 0x100000000ULL && hint <= UINT64_MAX - size) {
                try {
                    mapped = engine_map_section(context.main_engine(), hint, size, engine_section, offset, view, record->writable,
                                                (protection & 3) != 0, (protection & 2) != 0, times != nullptr);
                } catch (const std::exception&) {
                    mapped.reset();   // in use: anywhere
                }
            }
            if (!mapped)
                mapped = engine_map_section(context.main_engine(), 0, size, engine_section, offset, view, record->writable,
                                            (protection & 3) != 0, (protection & 2) != 0, times != nullptr);
        } catch (const std::exception& error) {
            notice(std::string("mmap(MAP_SHARED) failed: ") + error.what());
            throw ServiceError{enomem};
        }
        if (!mapped) {
            // A read-only view (QFile::map, Qt's plugin metadata scan) is served
            // as a private copy by the caller: the guest cannot write through
            // it, but later writes to the file by others are not reflected.
            if (!(protection & 2)) return 0;
            notice("writable mmap(MAP_SHARED) of a file needs the fx engine (alchemy-fx); this engine has private mappings only");
            throw ServiceError{einval};
        }
        std::lock_guard lock(mutex);
        if (times) track_mapping_times = true;
        mappings.emplace(*mapped, Mapping{size, false, true, record->writable, std::move(object), offset, view, {}, std::move(times)});
        section_mappings.fetch_add(1);
        return *mapped;
    }
    // shm_open objects: host files in a per-root namespace directory, so that
    // ftruncate, fstat and mmap(MAP_SHARED) behave as for any file and every
    // Alchemy process using the same root shares them by name.
    std::filesystem::path shm_directory() {
        auto directory = configured_alchemy_root() ? *configured_alchemy_root() / ".alchemy" / "shm"
                                                   : std::filesystem::temp_directory_path() / "alchemy-shm";
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) throw ServiceError{host_error(error)};
        return directory;
    }
    std::filesystem::path shm_path(const transmute::GuestMemory& memory, std::uint64_t address) {
        constexpr std::size_t name_limit = 31;   // PSHMNAMLEN
        std::string name;
        for (std::size_t index = 0;; ++index) {
            if (index > name_limit) throw ServiceError{63};   // ENAMETOOLONG
            const auto character = static_cast<char>(memory.read8(address + index));
            if (!character) break;
            name += character;
        }
        if (name.empty() || name == "/") throw ServiceError{einval};
        // Lower-case letters, digits and ".-_" are kept; every other byte is
        // escaped, upper case too (Darwin names are case-sensitive, NTFS is not).
        std::string encoded = "shm-";
        for (const auto character : name) {
            const auto byte = static_cast<unsigned char>(character);
            if ((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
                byte == '.' || byte == '_' || byte == '-') encoded += character;
            else {
                char escape[4];
                std::snprintf(escape, sizeof(escape), "%%%02x", byte);
                encoded += escape;
            }
        }
        return shm_directory() / encoded;
    }
    std::shared_ptr<File> descriptor_file(int descriptor) {
        if (overlay) {
            const auto found = overlay->slots.find(descriptor);
            if (found == overlay->slots.end()) throw ServiceError{ebadf};
            // The process's own standard streams stay virtual (null record).
            if (found->second.file->standard == descriptor) return {};
            return found->second.file;
        }
        std::lock_guard lock(mutex);
        const auto found = files.find(descriptor);
        if (found != files.end()) return found->second;
        if (descriptor < 0 || descriptor > 2 || closed_standard[static_cast<std::size_t>(descriptor)])
            throw ServiceError{ebadf};
        return {};
    }
    bool descriptor_cloexec(int descriptor) {
        if (overlay) {
            const auto found = overlay->slots.find(descriptor);
            if (found == overlay->slots.end()) throw ServiceError{ebadf};
            return found->second.cloexec;
        }
        std::shared_ptr<File> record;
        {
            std::lock_guard lock(mutex);
            const auto found = files.find(descriptor);
            if (found != files.end()) record = found->second;
            else {
                if (descriptor < 0 || descriptor > 2 || closed_standard[static_cast<std::size_t>(descriptor)])
                    throw ServiceError{ebadf};
                return standard_cloexec[static_cast<std::size_t>(descriptor)];
            }
        }
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        return record->cloexec;
    }
    void set_descriptor_cloexec(int descriptor, bool value) {
        if (overlay) {
            const auto found = overlay->slots.find(descriptor);
            if (found == overlay->slots.end()) throw ServiceError{ebadf};
            found->second.cloexec = value;
            return;
        }
        std::shared_ptr<File> record;
        {
            std::lock_guard lock(mutex);
            const auto found = files.find(descriptor);
            if (found != files.end()) record = found->second;
            else {
                if (descriptor < 0 || descriptor > 2 || closed_standard[static_cast<std::size_t>(descriptor)])
                    throw ServiceError{ebadf};
                standard_cloexec[static_cast<std::size_t>(descriptor)] = value; return;
            }
        }
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        record->cloexec = value;
    }
    static constexpr std::uint64_t default_nproc = 2666;
    std::uint64_t nproc_soft_limit_locked() const {
        const auto& limits = overlay ? overlay->resource_limits : resource_limits;
        if (const auto found = limits.find(7); found != limits.end()) return found->second[0];
        return default_nproc;
    }
    std::uint64_t nofile_soft_limit_locked() const {
        const auto& limits = overlay ? overlay->resource_limits : resource_limits;
        if (const auto found = limits.find(8); found != limits.end())
            return found->second[0];
        return 4096;
    }
    int nofile_limit_locked() const {
        return static_cast<int>(std::min<std::uint64_t>(nofile_soft_limit_locked(), 4096));
    }
    int nofile_limit() {
        std::lock_guard lock(mutex);
        return nofile_limit_locked();
    }
    int free_descriptor_locked(int minimum) const {
        const int limit = nofile_limit_locked();
        for (int fd = minimum; fd < limit; ++fd) {
            // Unredirected standard streams have implicit entries.
            if (fd < 3 && !closed_standard[static_cast<std::size_t>(fd)]) continue;
            if (!files.contains(fd)) return fd;
        }
        throw ServiceError{emfile};
    }
    int add_file(std::shared_ptr<File> value) {
        std::lock_guard lock(mutex);
        return add_file_locked(value);
    }
    int add_file_locked(const std::shared_ptr<File>& value) {
        value->initialize_status();
        if (overlay) {
            const int limit = nofile_limit_locked();
            // POSIX: the lowest free descriptor (a closed standard stream included).
            int descriptor = 0; while (descriptor < limit && overlay->slots.contains(descriptor)) ++descriptor;
            if (descriptor >= limit) throw ServiceError{emfile};
            const bool cloexec = value->cloexec;
            overlay->slots[descriptor] = OverlaySlot{value, cloexec};
            return descriptor;
        }
        const int descriptor = free_descriptor_locked(0);
        files.emplace(descriptor, value);
        if (descriptor < 3) closed_standard[static_cast<std::size_t>(descriptor)] = false;
        return descriptor;
    }
    // POSIX drops all record locks on this file when any descriptor closes,
    // including the implicit close performed by dup2. File mutex held.
    static void release_record_locks(const File& record) {
        if (record.native && record.flock_owner && record_locks::any_held())
            record_locks::release_all(record_locks::file_key(static_cast<std::intptr_t>(record.native.value)));
    }
    void release_overlay_locks(int descriptor);
    int duplicate(int descriptor, int minimum, std::optional<int> destination = {}, bool cloexec = false) {
        const int limit = nofile_limit();
        if (minimum < 0 || minimum >= limit || (destination && (*destination < 0 || *destination >= limit)))
            throw ServiceError{destination ? ebadf : einval};
        if (overlay) {
            const auto found = overlay->slots.find(descriptor);
            if (found == overlay->slots.end()) throw ServiceError{ebadf};
            if (destination == descriptor) return descriptor;
            int result = destination.value_or(minimum);
            if (!destination) {
                while (result < limit && overlay->slots.contains(result)) ++result;
                if (result >= limit) throw ServiceError{emfile};
            } else release_overlay_locks(result);
            overlay->slots[result] = OverlaySlot{found->second.file, cloexec};
            return result;
        }
        const auto original = descriptor_file(descriptor);
        if (destination == descriptor) return descriptor;
        auto copy = std::make_shared<File>(original ? original->io_gate : std::make_shared<std::mutex>());
        if (original) {
            std::lock_guard lock(original->mutex);
            if (original->closed) throw ServiceError{ebadf};
            copy->readable = original->readable; copy->writable = original->writable;
            copy->directory = original->directory; copy->path = original->path;
            copy->system_file = original->system_file;
            if (original->directory) {
                if (!original->directory_cursor) original->directory_cursor = std::make_shared<DirectoryCursor>();
                copy->directory_cursor = original->directory_cursor;
                copy->directory_identity = original->directory_identity;
                copy->guest_root = original->guest_root;
            }
            copy->standard = original->standard; copy->flags = original->flags;
            copy->random_device = original->random_device;
            copy->pipe = original->pipe; copy->stream_status = original->stream_status; copy->null_device = original->null_device;
            copy->flock_owner = original->flock_owner;
            if (copy->flock_owner) ++copy->flock_owner->aliases;
            copy->socket = original->socket;
            copy->queue = original->queue;
            if (copy->socket) ++copy->socket->aliases;
            if (original->native) {
                // The duplicate shares the file position, as dup(2).
                const auto duplicated = host::duplicate(original->native);
                if (!duplicated) throw ServiceError{crt_failure(duplicated.error())};
                copy->native = *duplicated;
            }
        } else {
            copy->standard = descriptor; copy->readable = descriptor == 0;
            copy->writable = descriptor != 0; copy->flags = descriptor == 0 ? 0 : 1;
            copy->initialize_status();
        }
        copy->cloexec = cloexec;
        std::shared_ptr<File> replaced;
        int result;
        {
            std::lock_guard lock(mutex);
            result = destination ? *destination : free_descriptor_locked(minimum);
            const auto old = files.find(result);
            if (old != files.end()) replaced = old->second;
            files[result] = std::move(copy);
            if (result < 3) closed_standard[static_cast<std::size_t>(result)] = false;
        }
        if (replaced) {
            drain_async_io(*replaced);
            std::lock_guard lock(replaced->mutex);
            release_record_locks(*replaced);
            if (replaced->native) host::close(replaced->native);
            replaced->native = {}; replaced->closed = true;
            replaced->release_flock();
            replaced->release_socket();
        }
        return result;
    }
    std::uint64_t change_directory(std::filesystem::path directory, bool open_directory = false);
    void require_recorded_access(std::optional<std::uint32_t> permissions, unsigned requested, bool real_ids = false) const {
        if (!permissions || !requested) return;
        const auto ids = current_credentials();
        const auto uid = ids[real_ids ? 0 : 1], gid = ids[real_ids ? 2 : 3];
        if (!uid) return;
        // The stat provider projects host files onto the guest's uid/gid 1000.
        const unsigned shift = uid == 1000 ? 6 : gid == 1000 ? 3 : 0;
        if (requested & ~(*permissions >> shift)) throw ServiceError{eacces};
    }
    std::uint64_t make_directory(const std::filesystem::path& directory);
    std::array<std::uint64_t, 2> directory_statistics(const std::filesystem::path& start, bool guest_root);
    std::filesystem::path path_at(transmute::GuestMemory& memory, std::uint64_t descriptor, std::uint64_t address,
                                  CaseResolveMode mode = CaseResolveMode::full) {
        return path_at(descriptor, text(memory, address), mode);
    }
    std::filesystem::path path_at(std::uint64_t descriptor, const std::string& value,
                                  CaseResolveMode mode = CaseResolveMode::full) {
        // Joining an empty name to a directory descriptor would operate on
        // the directory itself. Darwin's *at calls require a nonempty path.
        if (value.empty()) throw ServiceError{enoent};
        const auto candidate = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
        if (candidate.is_absolute() || candidate.has_root_directory() || candidate.has_root_name() || static_cast<std::int32_t>(descriptor) == -2)
            return translate_path(value, mode);
        const auto record = file(static_cast<int>(descriptor));
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (!record->directory) throw ServiceError{enotdir};
        record->verify_directory();
        if (const auto guest = virtual_directory(record->path, record->guest_root))
            return translate_path((*guest == "/" ? std::string("/") : *guest + "/") + value, mode);
        return resolve_alchemy_root_case((record->path / candidate).lexically_normal(), mode);
    }
    std::filesystem::path filesystem_path_at(transmute::GuestMemory& memory, std::uint64_t descriptor, std::uint64_t address,
                                             CaseResolveMode mode = CaseResolveMode::full) {
        const auto result = path_at(memory, descriptor, address, mode);
        if (is_random_device(result)) throw ServiceError{eperm};
        refuse_read_only(result);
        return result;
    }
    std::uint64_t new_directory(transmute::GuestMemory& memory, const std::filesystem::path& directory_path,
                                bool guest_root, std::optional<int> descriptor = {}) {
        if (is_random_device(directory_path)) throw ServiceError{enotdir};
        Directory value;
        value.snapshot(directory_path, guest_root);
        const auto address = context.allocate_guest(16);
        std::optional<int> owned_descriptor;
        try {
            value.buffer = context.allocate_guest(1048);
            owned_descriptor = descriptor ? *descriptor : open_path(directory_path, 0x100000, 0);
            if (guest_root && !descriptor) {
                const auto record = file(*owned_descriptor);
                std::lock_guard lock(record->mutex);
                record->guest_root = true;
            }
            value.descriptor = owned_descriptor;
            memory.write64(address, 0x414c434844495221ULL);
            std::lock_guard lock(mutex); directories.emplace(address, std::move(value));
        } catch (...) {
            if (owned_descriptor && !descriptor) static_cast<void>(close(*owned_descriptor));
            if (value.buffer) context.release_guest(value.buffer);
            context.release_guest(address); throw;
        }
        return address;
    }
    // The guest's per-user temporary directory with a trailing '/': TMPDIR
    // (every Alchemy process inherits one, services.cpp) or else /tmp/ (the
    // host temporary directory, translate_path). tmpfile and confstr's
    // _CS_DARWIN_USER_* names share it; NSTemporaryDirectory's "/tmp/" is the
    // same host directory.
    std::string temporary_directory() {
        std::string value;
        { std::lock_guard lock(mutex);
          for (const auto& entry : context.environment) if (entry.starts_with("TMPDIR=")) { value = entry.substr(7); break; } }
        if (value.empty() || !value.starts_with("/")) value = "/tmp";
        if (!value.ends_with("/")) value += '/';
        return value;
    }
    int private_temporary_file(const std::filesystem::path& name, bool anonymous, std::uint32_t flags = 0) {
        if (is_random_device(name)) throw ServiceError{eperm};
        libsystem::require_mutable_entry(name);
        auto record = std::make_shared<File>();
        const auto opened = host::files::open(path_text(name), host::files::Access::read_write, host::files::Create::create_new,
            host::files::open_owner_only | (anonymous ? host::files::open_deletable : 0));
        if (!opened) throw ServiceError{file_failure(opened.error())};
        record->native = *opened;
        bool linked = true;
        try {
            record->readable = true; record->writable = true; record->path = name;
            // Publish the descriptor with its initial status and close-on-exec flags.
            record->flags = 2 | (flags & 8);
            record->cloexec = (flags & 0x1000000) != 0;
            record->flock_owner = std::make_shared<FlockOwner>();
            if (anonymous) {
                if (const auto removed = host::files::remove_open(record->native); !removed) throw ServiceError{file_failure(removed.error())};
                linked = false;
            }
            return add_file(std::move(record));
        } catch (...) {
            record.reset();
            if (linked) { std::error_code ignored; std::filesystem::remove(name, ignored); }
            throw;
        }
    }
    enum class TemporaryKind { file, directory, name_only };
    std::uint64_t create_temporary(transmute::GuestMemory& memory, std::uint64_t address,
        std::uint64_t suffix_length, TemporaryKind kind, std::uint32_t flags = 0) {
        // Darwin mkostemp(s) accepts O_APPEND, O_SHLOCK, O_EXLOCK and O_CLOEXEC.
        if (flags & ~(0x8U | 0x10U | 0x20U | 0x1000000U)) throw ServiceError{einval};
        const auto specification = text(memory, address);
        validate(memory, address, specification.size() + 1, true);
        if (suffix_length > specification.size() ||
            specification.find('/', specification.size() - static_cast<std::size_t>(suffix_length)) != std::string::npos)
            throw ServiceError{einval};
        // As Libc's mktemp family: every 'X' just before the suffix is replaced, however many
        // there are (none: the name is tried as it is).
        const auto end = specification.size() - static_cast<std::size_t>(suffix_length);
        auto offset = end;
        while (offset > 0 && specification[offset - 1] == 'X') --offset;
        const auto count = end - offset;
        // The directory part is checked first, as find_temp_path does: ENOTDIR when it is
        // not a directory (a template under /dev/null), ENOENT when it is missing.
        if (const auto slash = specification.rfind('/', offset ? offset - 1 : 0);
            kind != TemporaryKind::name_only && slash != std::string::npos && slash > 0) {
            const auto parent = translate_path(specification.substr(0, slash));
            if (device_node(parent) || is_pseudo_terminal_path(parent)) throw ServiceError{enotdir};
            refuse_read_only(parent);
            std::error_code error;
            const auto status = std::filesystem::status(parent, error);
            if (status.type() == std::filesystem::file_type::not_found) throw ServiceError{enoent};
            if (error) throw ServiceError{host_error(error)};
            if (!std::filesystem::is_directory(status)) throw ServiceError{enotdir};
        }
        for (unsigned attempt = 0; attempt < (count ? 128U : 1U); ++attempt) {
            auto candidate = specification; candidate.replace(offset, count, temporary_suffix(count));
            const auto name = translate_path(candidate);
            // A dangling link occupies the name even if it is only recorded
            // in the guest filesystem. Do not follow it or shadow it.
            if (libsystem::symlink_record(name) || installed_link(name) || is_host_link(name)) continue;
            if (kind == TemporaryKind::name_only) {
                // mktemp probes the name with lstat. ENOENT is a vacant
                // name, including when a parent directory does not exist.
                std::error_code error;
                const auto status = std::filesystem::symlink_status(name, error);
                if (error && error != std::errc::no_such_file_or_directory) throw ServiceError{host_error(error)};
                if (std::filesystem::exists(status) || device_node(name) || is_pseudo_terminal_path(name)) continue;
                put_text(memory, address, candidate);
                return address;
            }
            if (kind == TemporaryKind::directory) {
                libsystem::require_mutable_entry(name);
                if (const auto created = host::files::create_directory(path_text(name), true); !created) {
                    const auto error = file_failure(created.error()); if (error == eexist) continue; throw ServiceError{error};
                }
                try { put_text(memory, address, candidate); return address; }
                catch (...) { std::error_code ignored; std::filesystem::remove(name, ignored); throw; }
            }
            int descriptor;
            try { descriptor = private_temporary_file(name, false, flags); }
            catch (const ServiceError& error) { if (error.value == eexist) continue; throw; }
            try {
                if (flags & 0x30) static_cast<void>(flock(descriptor, (flags & 0x20) ? 2 : 1));
                put_text(memory, address, candidate);
                return static_cast<std::uint64_t>(descriptor);
            }
            catch (...) { static_cast<void>(close(descriptor)); std::error_code ignored; std::filesystem::remove(name, ignored); throw; }
        }
        throw ServiceError{eexist};
    }
    // fsync/F_FULLFSYNC of a directory descriptor: its entries reach the disk.
    // FlushFileBuffers needs a handle open for writing; NTFS journals directory
    // metadata, so a directory that cannot be opened that way is still durable.
    static void sync_directory(const std::filesystem::path& directory) {
        if (const auto synced = host::files::sync_directory(path_text(directory)); !synced) throw ServiceError{file_failure(synced.error())};
    }
    std::uint64_t flock(int descriptor, std::uint64_t operation) {
        const auto kind = operation & ~4ULL;
        if ((operation & ~15ULL) || (kind != 1 && kind != 2 && kind != 8)) throw ServiceError{einval};
        const auto record = file(descriptor);
        std::shared_ptr<FlockOwner> owner;
        struct Pin { host::Handle handle; ~Pin() { if (handle) host::close(handle); } } pin;
        {
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (!record->native || !record->flock_owner) throw ServiceError{45};
            owner = record->flock_owner;
            const auto duplicated = host::duplicate(record->native);
            if (!duplicated) throw ServiceError{file_failure(duplicated.error())};
            pin.handle = *duplicated;
        }
        std::unique_lock lock(owner->gate);
        if (record->closed || !owner->aliases) throw ServiceError{ebadf};
        if (kind == 8) { owner->unlock(); return 0; }
        if (!owner->handle) {
            // Every Alchemy process locks the same rendezvous file for one host
            // file: its name is the file's identity.
            const auto identity = host::files::identity(pin.handle);
            if (!identity) throw ServiceError{45};
            constexpr std::string_view digits = "0123456789abcdef";
            std::string key;
            for (unsigned shift = 0; shift < 64; shift += 4) key += digits[(identity->volume >> shift) & 15];
            for (const auto byte : identity->id) { key += digits[byte >> 4]; key += digits[byte & 15]; }
            const auto directory = std::filesystem::temp_directory_path() / "alchemy-flock-v1";
            std::error_code error; std::filesystem::create_directory(directory, error);
            if (error) throw ServiceError{host_error(error)};
            const auto rendezvous = host::files::open(path_text(directory / (key + ".lock")), host::files::Access::read_write,
                                                      host::files::Create::open_or_create, host::files::open_owner_only);
            if (!rendezvous) throw ServiceError{file_failure(rendezvous.error())};
            owner->handle = *rendezvous;
        }
        if (owner->mode == kind) return 0;
        owner->unlock();
        // Poll nonblocking kernel locks so close and process shutdown can end
        // waits. Neither descriptor metadata nor guest memory is leased here.
        for (;;) {
            if (record->closed || !owner->aliases) throw ServiceError{ebadf};
            if (process_exiting(context)) throw ServiceError{89};
            if (owner->mode == kind) return 0;
            if (owner->mode) owner->unlock();
            const auto locked = host::files::lock(owner->handle, 0, 1, kind == 2);
            if (locked) { owner->mode = static_cast<unsigned>(kind); return 0; }
            if (locked.error() != host::Error::would_block) throw ServiceError{file_failure(locked.error())};
            if (operation & 4) throw ServiceError{35};
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            lock.lock();
        }
    }
    // The host access of Darwin O_RDONLY, O_WRONLY or O_RDWR.
    static host::files::Access access_of(std::uint64_t flags) {
        return (flags & 3) == 0 ? host::files::Access::read : (flags & 3) == 1 ? host::files::Access::write : host::files::Access::read_write;
    }
    int open(const transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t flags, std::uint64_t mode) {
        return open_guest(text(memory, address), flags, mode);
    }
    int open_guest(std::string_view value, std::uint64_t flags, std::uint64_t mode) {
        const auto descriptor = open_path(translate_path(value), flags, mode);
        if (descriptor >= 0 && path_text(utf8_path(value).lexically_normal()) == "/") {
            const auto record = file(descriptor);
            std::lock_guard lock(record->mutex);
            record->guest_root = true;
        }
        return descriptor;
    }
    int open_path(const std::filesystem::path& name, std::uint64_t flags, std::uint64_t mode) {
        // O_SHLOCK (0x10) / O_EXLOCK (0x20), as xnu's open1: the new descriptor takes a flock lock,
        // waiting for it, or EWOULDBLOCK under O_NONBLOCK, and is closed again when it cannot have it.
        if (const auto lock_flags = flags & 0x30) {
            if (lock_flags == 0x30) throw ServiceError{einval};
            const auto descriptor = open_path(name, flags & ~0x30ULL, mode);
            try { static_cast<void>(flock(descriptor, (lock_flags == 0x20 ? 2 : 1) | (flags & 4))); }
            catch (...) { static_cast<void>(close(descriptor)); throw; }
            return descriptor;
        }
        if (flags & (3 | 8 | 0x200 | 0x400)) refuse_read_only(name);   // O_WRONLY / O_RDWR / O_APPEND / O_CREAT / O_TRUNC
        if (const auto opened = open_pseudo_terminal(name, flags)) return *opened;
        if (is_terminal_device(name)) throw ServiceError{6};   // ENXIO: no controlling terminal or console device
        if (is_random_device(name)) {
            if (flags & 0x100000) throw ServiceError{enotdir};
            if ((flags & 3) != 0) throw ServiceError{eacces};
            // As a devfs node: O_CREAT without O_EXCL opens it, O_EXCL with O_CREAT is EEXIST, and
            // the other flags (O_NOCTTY, O_NOFOLLOW, O_TRUNC, O_SHLOCK...) change nothing.
            if ((flags & 0xa00) == 0xa00) throw ServiceError{eexist};
            auto record = std::make_shared<File>(); record->random_device = true; record->readable = true;
            record->path = name; record->flags = flags; record->cloexec = (flags & 0x1000000) != 0;
            return add_file(std::move(record));
        }
        // O_NONBLOCK and O_NOCTTY have no effect on files and devices here.
        // O_EVTONLY (0x8000): a descriptor for event notification only (kqueue
        // EVFILT_VNODE); it opens like O_RDONLY and never blocks deletion.
        constexpr std::uint64_t supported = 3 | 4 | 8 | 0x100 | 0x200 | 0x400 | 0x800 | 0x1000000 | 0x100000 | 0x20000 | 0x8000;
        if ((flags & ~supported) || (flags & 3) == 3) throw ServiceError{einval};
        if (system_file_at(name)) {
            if (flags & 0x100000) throw ServiceError{enotdir};
            auto record = std::make_shared<File>();
            record->path = name;
            record->system_file = std::make_shared<SystemFile>(libsystem::system_version_plist());
            record->readable = true;
            record->flags = flags & ~0x100ULL;
            record->cloexec = (flags & 0x1000000) != 0;
            return add_file(std::move(record));
        }
        // A dangling link also occupies its name, including when it exists
        // only in the guest link table. O_EXCL|O_CREAT takes precedence over
        // O_NOFOLLOW so the host cannot create a file shadowing that link.
        const bool exclusive_create = (flags & 0xa00) == 0xa00;
        if (exclusive_create || (flags & 0x100)) {
            if (libsystem::symlink_record(name) || installed_link(name) || is_host_link(name))
                throw ServiceError{exclusive_create ? eexist : 62u};
            flags &= ~std::uint64_t{0x100};
        }
        if (overlay) mode &= ~overlay->umask;
        else { std::lock_guard lock(mutex); mode &= ~creation_mask; }
        if (is_null_device(name) || name == std::filesystem::path("/dev/zero")) {
            if (flags & 0x100000) throw ServiceError{enotdir};
            if ((flags & 0xa00) == 0xa00) throw ServiceError{eexist};
            const auto null = host::files::open_null(access_of(flags));
            if (!null) throw ServiceError{file_failure(null.error())};
            auto record = std::make_shared<File>();
            record->native = *null; record->null_device = true; record->path = name;
            record->readable = (flags & 3) != 1; record->writable = (flags & 3) != 0;
            record->flags = flags & ~0x1000000ULL; record->cloexec = (flags & 0x1000000) != 0;
            return add_file(std::move(record));
        }
        const bool system_dir = system_directory_at(name) != SystemDirectory::none;
        if (flags & 0x100000 || system_dir) {
            if (flags & (3 | 8 | 0x200 | 0x400 | 0x800)) throw ServiceError{einval};
            auto record = std::make_shared<File>();
            if (!system_dir) {
                const auto info = host::files::metadata(path_text(name), true);
                if (!info) throw ServiceError{file_failure(info.error())};
                if (!info->directory) throw ServiceError{enotdir};
                if (!(flags & 0x8000)) require_recorded_access(info->recorded.permissions, 4); // O_EVTONLY needs no read access.
                record->remember_directory(*info);
            }
            record->native = {}; record->directory = true; record->path = name;
            record->flags = flags; record->cloexec = (flags & 0x1000000) != 0;
            return add_file(std::move(record));
        }
        // A directory opened read-only (O_RDONLY, O_EVTONLY) without
        // O_DIRECTORY is a directory descriptor too, as on Darwin.
        if ((flags & 3) == 0 && !(flags & (0x200 | 0x400))) {
            const auto info = host::files::metadata(path_text(name), true);
            if (info && !(flags & 0x8000)) require_recorded_access(info->recorded.permissions, 4);
            if (info && info->directory) {
                auto record = std::make_shared<File>();
                record->remember_directory(*info);
                record->native = {}; record->directory = true; record->path = name;
                record->flags = flags; record->cloexec = (flags & 0x1000000) != 0;
                return add_file(std::move(record));
            }
        } else if (!exclusive_create) {
            const unsigned access = (flags & 3) == 1 ? 2U : (flags & 3) == 2 ? 6U : 4U;
            require_recorded_access(libsystem::explicit_mode(name), access | ((flags & 0x400) ? 2U : 0U));
        }
        // O_CREAT, O_EXCL and O_TRUNC choose how the file is created; O_APPEND
        // is the record's (every write goes to the end of the file).
        using host::files::Create;
        // O_CREAT is still legal for an existing file in an immutable
        // directory. Never pass a creating disposition to the host there,
        // even if the name disappears between our checks and the open.
        const bool immutable_parent = (flags & 0x200) && libsystem::immutable_creation_parent(name);
        if (immutable_parent && exclusive_create) {
            const auto existing = host::files::metadata(path_text(name), false);
            if (existing) throw ServiceError{eexist};
            if (existing.error() != host::Error::not_found) throw ServiceError{file_failure(existing.error())};
            throw ServiceError{eperm};
        }
        const bool can_create = (flags & 0x200) && !immutable_parent;
        const auto create = can_create ? (flags & 0x800 ? Create::create_new : (flags & 0x400 ? Create::create_or_truncate : Create::open_or_create)) :
            (flags & 0x400 ? Create::truncate_existing : Create::open_existing);
        const auto opened = host::files::open(path_text(name), access_of(flags), create,
            can_create && !(mode & 0200) ? host::files::open_create_read_only : 0);
        if (!opened && immutable_parent && opened.error() == host::Error::not_found) throw ServiceError{eperm};
        if (!opened) throw ServiceError{file_failure(opened.error())};
        if (can_create) invalidate_case_cache(name.parent_path());
        std::shared_ptr<File> record;
        try { record = std::make_shared<File>(); }
        catch (...) { host::close(*opened); throw; }
        record->native = *opened;
        record->readable = (flags & 3) != 1;
        record->writable = (flags & 3) != 0;
        record->path = name;
        record->flags = flags; record->cloexec = (flags & 0x1000000) != 0;
        record->flock_owner = std::make_shared<FlockOwner>();
        return add_file(std::move(record));
    }
    std::uint64_t close(int descriptor) {
        if (overlay) {
            // The open file stays with the parent (or closes with its last slot).
            release_overlay_locks(descriptor);
            if (!overlay->slots.erase(descriptor)) throw ServiceError{ebadf};
            return 0;
        }
        std::shared_ptr<File> record;
        {
            std::lock_guard lock(mutex);
            const auto found = files.find(descriptor);
            if (found != files.end()) {
                record = std::move(found->second); files.erase(found);
                if (descriptor < 3) closed_standard[static_cast<std::size_t>(descriptor)] = true;
            } else {
                if (descriptor < 0 || descriptor > 2 || closed_standard[static_cast<std::size_t>(descriptor)])
                    throw ServiceError{ebadf};
                closed_standard[static_cast<std::size_t>(descriptor)] = true; return 0;
            }
        }
        // Detach the descriptor before any blocking backend operation. A new
        // open or dup2 may reuse its number without this close erasing it.
        drain_async_io(*record);
        std::lock_guard file_lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (record->directory || record->system_file || record->standard >= 0 || record->random_device || record->queue) {
            record->closed = true; return 0;
        }
        if (record->socket) { record->closed = true; record->release_socket(); return 0; }
        if (!record->native) throw ServiceError{ebadf};
        release_record_locks(*record);
        host::close(record->native);
        record->native = {};
        record->closed = true;
        record->release_flock();
        return 0;
    }
    OutputResult write_file_bytes(const std::shared_ptr<File>& record, int descriptor,
                                  std::span<const std::uint8_t> data, bool append = false) {
        if (!record || record->standard >= 0)
            return context.host_output(static_cast<unsigned>(record ? record->standard : descriptor), data);
        std::lock_guard lock(record->mutex);
        if (record->closed || !record->native) return {0, ebadf};
        const auto bytes = std::as_bytes(data);
        if (record->pipe && (record->open_flags() & 4)) {
            const auto sent = host::files::try_write_pipe(record->native, bytes, pipe_buf);
            if (sent) return {*sent, 0};
            if (sent.error() == host::Error::would_block) return {0, libsystem::darwin::eagain};
            if (sent.error() == host::Error::broken_pipe) return {0, libsystem::darwin::epipe};
            return {0, file_failure(sent.error())};
        }
        // fdopen("a") can request append for one stream without changing O_APPEND on the fd.
        const auto result = !record->pipe && !record->null_device && (append || (record->open_flags() & 8))
            ? host::files::write_append(record->native, bytes) : host::files::write(record->native, bytes);
        if (result) return {*result, 0};
        if (record->pipe) return {0, result.error() == host::Error::broken_pipe ? 32U : file_failure(result.error())};
        return {0, crt_failure(result.error())};
    }
    std::uint64_t write(transmute::GuestMemory& memory, int descriptor, std::uint64_t address, std::uint64_t size,
                        bool append = false) {
        if (size > INT64_MAX) throw ServiceError{einval};
        auto record = descriptor_file(descriptor);
        if (record) {
            if (record->directory) throw ServiceError{eisdir};
            if (!record->writable) throw ServiceError{ebadf};
        } else if (descriptor == 0) throw ServiceError{ebadf};
        if (record && record->socket)
            return record->socket->terminal ? terminal_write(memory, record, address, size) : network_io(memory, record, address, size, 0, true);
        if (record && record->pipe) return pipe_write(memory, record, address, size);
        validate(memory, address, size, false);
        std::array<std::uint8_t, 65536> buffer{};
        std::uint64_t total = 0;
        while (total < size) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size - total, buffer.size()));
            memory.read_bytes(add(address, total), std::span(buffer.data(), count));
            const auto [written, error] = write_file_bytes(record, descriptor, std::span(buffer.data(), count), append);
            total += written;
            if (error || written != count) {
                if (!total && error) throw ServiceError{error};
                break;
            }
        }
        return total;
    }
    std::uint64_t read(transmute::GuestMemory& memory, int descriptor, std::uint64_t address, std::uint64_t size) {
        if (size > INT64_MAX) throw ServiceError{einval};
        auto record = descriptor_file(descriptor);
        if (record) { if (record->directory) throw ServiceError{eisdir}; if (!record->readable) throw ServiceError{ebadf}; }
        else if (descriptor != 0) throw ServiceError{ebadf};
        if (record && record->socket)
            return record->socket->terminal ? terminal_read(memory, record, address, size) : network_io(memory, record, address, size, 0, false);
        if (record && record->pipe) return pipe_read(memory, record, address, size);
        validate(memory, address, size, true);
        if (record && record->system_file) {
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            auto& data = *record->system_file;
            const auto count = data.read_at(memory, address, size, data.position);
            data.position += count;
            return count;
        }
        std::array<std::uint8_t, 65536> buffer;   // only the received bytes are copied out (no zero fill)
        std::uint64_t total = 0;
        while (total < size) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size - total, buffer.size()));
            std::int64_t received;
            if (record && record->standard < 0) { std::lock_guard lock(record->mutex);
                if (record->closed) { if (total) break; throw ServiceError{ebadf}; }
                if (record->null_device && record->path == std::filesystem::path("/dev/zero")) {
                    std::fill_n(buffer.data(), count, std::uint8_t{0});
                    received = static_cast<std::int64_t>(count);
                } else if (record->random_device) {
                    try { cryptographic_random(std::span(buffer.data(), count)); }
                    catch (const ServiceError&) { if (total) break; throw; }
                    received = static_cast<std::int64_t>(count);
                } else {
                    const auto result = host::files::read(record->native, std::as_writable_bytes(std::span(buffer.data(), count)));
                    if (!result) { if (total) break; throw ServiceError{crt_failure(result.error())}; }
                    received = static_cast<std::int64_t>(*result);
                }
            } else {
                // The host standard input; a closed pipe reads end of file.
                const auto input = host::process::standard_handle(host::process::Standard::input);
                const auto result = input ? host::files::read(input, std::as_writable_bytes(std::span(buffer.data(), count)))
                                          : host::Result<std::size_t>(host::Error::bad_handle);
                if (!result) throw ServiceError{result.error() == host::Error::bad_handle ? ebadf : eio};
                received = static_cast<std::int64_t>(*result);
            }
            memory.write_bytes(add(address, total), std::span(buffer.data(), static_cast<std::size_t>(received)));
            total += static_cast<std::uint64_t>(received);
            if (static_cast<std::uint64_t>(received) != count) break;
        }
        return total;
    }
    std::uint64_t seek(int descriptor, std::uint64_t offset, int whence) {
        if (whence < 0 || whence > 2) throw ServiceError{einval};
        auto record = descriptor_file(descriptor);
        if (!record) throw ServiceError{29}; // ESPIPE on an open virtual standard descriptor
        if (record->directory) {
            // A directory's position counts the entries read (getattrlistbulk); SEEK_END has no meaning there.
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (!record->directory_cursor) record->directory_cursor = std::make_shared<DirectoryCursor>();
            auto& cursor = *record->directory_cursor;
            const auto delta = std::bit_cast<std::int64_t>(offset);
            const auto start = whence == 0 ? 0 : whence == 1 ? static_cast<std::int64_t>(cursor.position) : -1;
            if (start < 0 || delta < -start || delta > INT64_MAX - start) throw ServiceError{einval};
            cursor.position = static_cast<std::uint64_t>(start + delta);
            if (whence == 0 && !cursor.position) cursor.listing.reset();
            return cursor.position;
        }
        if (record->random_device || record->standard >= 0 || record->socket || record->pipe) throw ServiceError{29};
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (record->system_file) {
            auto& data = *record->system_file;
            const auto delta = std::bit_cast<std::int64_t>(offset);
            const auto start = whence == 0 ? 0 : static_cast<std::int64_t>(whence == 1 ? data.position : data.bytes.size());
            if (delta < -start || delta > INT64_MAX - start) throw ServiceError{einval};
            data.position = static_cast<std::uint64_t>(start + delta);
            return data.position;
        }
        const auto result = host::files::seek(record->native, std::bit_cast<std::int64_t>(offset),
            whence == 0 ? host::files::Whence::set : whence == 1 ? host::files::Whence::current : host::files::Whence::end);
        if (!result) throw ServiceError{crt_failure(result.error())};
        return *result;
    }
    std::uint64_t positioned_io(transmute::GuestMemory& memory, int descriptor,
        std::uint64_t address, std::uint64_t size, std::uint64_t offset, bool writing) {
        return positioned_io(memory, file(descriptor), address, size, offset, writing, false);
    }
    std::uint64_t positioned_io(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
        std::uint64_t address, std::uint64_t size, std::uint64_t offset, bool writing, bool allow_append) {
        const auto count = bounded_size(size);
        if (offset > INT64_MAX || size > INT64_MAX - offset) throw ServiceError{einval};
        if (record->directory) throw ServiceError{eisdir};
        if (record->standard >= 0 || record->random_device || record->socket || record->pipe) throw ServiceError{29};
        if (writing ? !record->writable : !record->readable) throw ServiceError{ebadf};
        validate(memory, address, size, !writing);
        if (record->system_file) {
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            return record->system_file->read_at(memory, address, size, offset);
        }
        std::vector<std::uint8_t> bytes(count);
        if (writing) memory.read_bytes(address, bytes);
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        // Darwin pwrite/pwritev ignore O_APPEND. The asynchronous write
        // service separately requests append semantics on such descriptors.
        const bool append = writing && allow_append && (record->open_flags() & 8);
        // Duplicated handles share the position. The shared gate also covers
        // ordinary read/write/seek, so save/restore cannot race another alias.
        const auto previous = host::files::seek(record->native, 0, host::files::Whence::current);
        if (!previous) throw ServiceError{crt_failure(previous.error())};
        const auto data = std::as_bytes(std::span(bytes.data(), count));
        const auto result = !writing ? host::files::read_at(record->native, std::as_writable_bytes(std::span(bytes)), offset)
            : append ? host::files::write_append(record->native, data) : host::files::write_at(record->native, data, offset);
        if (const auto restored = host::files::seek(record->native, static_cast<std::int64_t>(*previous), host::files::Whence::set); !restored)
            throw ServiceError{crt_failure(restored.error())};
        if (!result) throw ServiceError{crt_failure(result.error())};
        if (!writing) memory.write_bytes(address, std::span(bytes.data(), *result));
        return static_cast<std::uint64_t>(*result);
    }
    std::uint64_t vector_io(transmute::CpuState& state, transmute::GuestMemory& memory,
        bool writing, bool positioned) {
        const auto count = static_cast<std::int32_t>(state.x[2]);
        if (count < 0 || count > 1024) throw ServiceError{einval};
        validate(memory, state.x[1], static_cast<std::uint64_t>(count) * 16, false);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> vectors;
        std::uint64_t total = 0;
        for (int index = 0; index < count; ++index) {
            const auto cell = state.x[1] + static_cast<std::uint64_t>(index) * 16;
            const auto base = memory.read64(cell), length = memory.read64(cell + 8);
            if (length > transfer_limit - total) throw ServiceError{einval};
            validate(memory, base, length, !writing);
            vectors.emplace_back(base, length); total += length;
        }
        const auto temporary = context.allocate_guest(std::max<std::uint64_t>(total, 1));
        try {
            std::uint64_t cursor = 0;
            if (writing) for (const auto& [base, length] : vectors) {
                memory.copy_bytes(temporary + cursor, base, length); cursor += length;
            }
            const auto result = positioned ? positioned_io(memory, static_cast<int>(state.x[0]), temporary,
                total, state.x[3], writing) : (writing ? write(memory, static_cast<int>(state.x[0]), temporary, total) :
                    read(memory, static_cast<int>(state.x[0]), temporary, total));
            cursor = 0;
            if (!writing) for (const auto& [base, length] : vectors) {
                const auto copied = std::min(length, result - cursor);
                memory.copy_bytes(base, temporary + cursor, copied); cursor += copied;
                if (cursor == result) break;
            }
            context.release_guest(temporary); return result;
        } catch (...) { context.release_guest(temporary); throw; }
    }
    Stream stream(std::uint64_t address, int orientation = 0) {
        std::unique_lock lock(mutex);
        auto found = streams.find(address);
        if (found == streams.end()) throw ServiceError{ebadf};
        if (fork_child) return found->second; // the worker cannot change the parent's orientation
        if (!found->second.orientation && orientation > 0) {
            // Consult the calling thread's locale outside the descriptor lock.
            lock.unlock();
            const auto encoding = locale_services.current_encoding();
            lock.lock();
            found = streams.find(address);
            if (found == streams.end()) throw ServiceError{ebadf};
            if (!found->second.orientation) found->second.encoding = encoding;
        }
        if (!found->second.orientation) found->second.orientation = orientation;
        return found->second;
    }
    std::uint64_t read_stream(transmute::GuestMemory& memory, std::uint64_t stream_address,
                              std::uint64_t address, std::uint64_t size) {
        const auto value = stream(stream_address, -1);
        std::lock_guard stream_lock(*value.lock);
        validate(memory, address, size, true);
        if (size) {
            if (!(memory.read8(stream_address + 16) & 0x14U)) {
                stream_error(memory, value);
                throw ServiceError{ebadf};
            }
            prepare_stream_buffer(memory, value);
            flush_output(memory, value);
        }
        std::uint64_t prefix = 0;
        { std::lock_guard lock(mutex); auto& current = streams.at(stream_address);
          if (size && current.pushed != -1) { memory.write8(address, static_cast<std::uint8_t>(current.pushed)); current.pushed = -1; prefix = 1; } }
        auto total = prefix;
        try {
            // A short pipe, socket or funopen read is not EOF. Keep the
            // stream lock across refills, including any ungetc prefix.
            while (total < size) {
                const auto got = value.backend
                    ? value.backend->read(memory, address + total, size - total)
                    : read(memory, value.descriptor, address + total, size - total);
                if (!got) {
                    std::lock_guard lock(mutex); streams.at(stream_address).eof = true;
                    memory.write8(stream_address + 16, static_cast<std::uint8_t>(memory.read8(stream_address + 16) | 0x20U));
                    break;
                }
                total += got;
            }
        } catch (const ServiceError& error) {
            { std::lock_guard lock(mutex); streams.at(stream_address).error = true; }
            memory.write8(stream_address + 16, static_cast<std::uint8_t>(memory.read8(stream_address + 16) | 0x40U));
            if (!total) throw;
            // fread still returns the complete items preceding this error.
            context.set_errno(error.value);
        }
        return total;
    }
    // Stream operations hold the individual recursive FILE lock across I/O,
    // never the descriptor table lock. A funopen callback can reenter stdio.
    StreamBuffer& child_buffer(transmute::GuestMemory& memory, const Stream& value);
    StreamBuffer& stream_buffer(transmute::GuestMemory& memory, const Stream& value) {
        return fork_child ? child_buffer(memory, value) : *value.buffer;
    }
    void publish_buffer(transmute::GuestMemory& memory, const Stream& value);
    void prepare_stream_buffer(transmute::GuestMemory& memory, const Stream& value);
    void configure_stream_buffer(transmute::GuestMemory& memory, const Stream& value, std::uint64_t data,
                                 std::uint8_t mode, std::uint32_t size);
    void discard_stream_buffer(const Stream& value);
    void stream_error(transmute::GuestMemory& memory, const Stream& value);
    void flush_output(transmute::GuestMemory& memory, const Stream& value);
    void flush_stream(transmute::GuestMemory& memory, const Stream& value);
    void flush_streams(transmute::GuestMemory& memory, bool exiting = false);
    std::uint64_t close_stream(transmute::GuestMemory& memory, const Stream& value);
    std::uint64_t stream_write(transmute::GuestMemory& memory, const Stream& value, std::uint64_t address, std::uint64_t size);
    std::uint64_t stream_seek(transmute::GuestMemory& memory, const Stream& value, std::uint64_t offset, int whence, bool tell = false);
    // A FILE over a backend (no descriptor: _file is -1).
    std::uint64_t new_backend_stream(std::shared_ptr<StreamBackend> backend, bool readable, bool writable,
                                     std::optional<DarwinLocaleServices::Encoding> wide = {}) {
        const auto address = context.allocate_guest(guest_file_size);
        try {
            auto& memory = static_cast<transmute::GuestMemory&>(context.calling_engine());
            memory.fill_bytes(address, 0, guest_file_size);
            memory.write64(address, address + 119);
            memory.write8(address + 16, static_cast<std::uint8_t>(readable && writable ? 18 : (readable ? 6 : 10)));
            memory.write8(address + 18, 0xff);
            memory.write8(address + 19, 0xff);
            memory.write64(address + 24, address + 119);
            memory.write32(address + 32, 1);
            Stream value;
            value.address = address;
            value.descriptor = -1;
            value.backend = std::move(backend);
            if (wide) { value.orientation = 1; value.encoding = *wide; }
            std::lock_guard lock(mutex); streams.emplace(address, std::move(value));
        } catch (...) { context.release_guest(address); throw; }
        return address;
    }
    // Reserve before fopen can create/truncate a file. Never hold the table
    // lock across guest allocation or filesystem calls.
    struct StreamSlot {
        Impl& owner;
        bool counted;
        StreamSlot(Impl& services, bool limited) : owner(services), counted(limited) {
            if (!counted) return;
            std::lock_guard lock(owner.mutex);
            const auto limit = owner.nofile_soft_limit_locked();
            if (owner.pending_streams + owner.streams.size() >= limit) {
                auto used = owner.pending_streams;
                for (const auto& entry : owner.streams) if (entry.second.counted) ++used;
                if (used >= limit) throw ServiceError{emfile};
            }
            ++owner.pending_streams;
        }
        StreamSlot(const StreamSlot&) = delete;
        ~StreamSlot() {
            if (!counted) return;
            std::lock_guard lock(owner.mutex);
            --owner.pending_streams;
        }
        void publish(Stream& value) {
            std::lock_guard lock(owner.mutex);
            value.counted = counted;
            owner.streams.emplace(value.address, std::move(value));
            if (counted) { --owner.pending_streams; counted = false; }
        }
    };
    std::uint64_t new_stream(int descriptor, std::optional<std::uint64_t> mode = {}, bool counted = true) {
        const auto record = descriptor_file(descriptor);
        if (record && record->closed) throw ServiceError{ebadf};
        const bool readable = record ? record->readable : descriptor == 0;
        const bool writable = record ? record->writable : descriptor != 0;
        const auto access = mode ? (*mode & 3) : (readable && writable ? 2U : readable ? 0U : 1U);
        if ((access != 1 && !readable) || (access != 0 && !writable)) throw ServiceError{einval};
        bool append = mode && (*mode & 8);
        if (record && append) {
            std::lock_guard lock(record->mutex);
            append = !(record->open_flags() & 8);
        }
        StreamSlot slot(*this, counted);
        return new_stream(descriptor, slot, access, append);
    }
    std::uint64_t new_stream(int descriptor, StreamSlot& slot, std::uint64_t access, bool append = false) {
        // Public Darwin FILE prefix, independently populated. Zero counters
        // force compiled getc/putc inline paths through our checked callbacks.
        const auto address = context.allocate_guest(guest_file_size);
        try {
            auto& memory = static_cast<transmute::GuestMemory&>(context.calling_engine());
            memory.fill_bytes(address, 0, guest_file_size);
            memory.write64(address, address + 119);
            memory.write8(address + 16, access == 2 ? 18 : access == 1 ? 10 : 6);
            memory.write8(address + 17, append ? 1 : 0); // __SAPP
            memory.write8(address + 18, static_cast<std::uint8_t>(descriptor));
            memory.write8(address + 19, static_cast<std::uint8_t>(descriptor >> 8));
            memory.write64(address + 24, address + 119);
            memory.write32(address + 32, 1);
            Stream value;
            value.address = address;
            value.descriptor = descriptor;
            slot.publish(value);
        } catch (...) { context.release_guest(address); throw; }
        return address;
    }
    enum class PrintfTarget { stream, buffer, allocated };
    std::uint64_t print_formatted(transmute::GuestMemory& memory, std::uint32_t fpcr, PrintfTarget target, std::uint64_t address,
                                  std::uint64_t format_address, std::uint64_t arguments, std::uint64_t capacity = INT_MAX);
    std::uint64_t output_stream(transmute::GuestMemory& memory, std::uint64_t address, std::string_view value, int orientation = -1) {
        const auto record = stream(address, orientation);
        std::lock_guard stream_lock(*record.lock);
        try {
            const auto temporary = context.allocate_guest(std::max<std::size_t>(value.size(), 1));
            try {
                memory.write_bytes(temporary, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
                std::uint64_t total = 0;
                while (total < value.size()) {
                    const auto count = stream_write(memory, record, temporary + total, value.size() - total);
                    if (!count) throw ServiceError{eio};
                    total += count;
                }
                context.release_guest(temporary);
                return total;
            } catch (...) { context.release_guest(temporary); throw; }
        }
        catch (const ServiceError&) {
            stream_error(memory, record);
            throw;
        }
    }
    // A process fork must retain pointers cached before fork, even to old
    // strings and vectors. Its snapshot already records live heap blocks.
    std::uint64_t environment_storage(std::uint64_t size) {
        return process_fork ? allocate(size) : context.allocate_guest(size);
    }
    // The guest copy of one "NAME=value" string (the caller holds `mutex`). Copies live as long as the
    // process, as getenv's results may still be in use, and come from 64 KiB blocks: a mapping of its
    // own per string was a host mapping for every value a setenv loop wrote.
    std::uint64_t environment_string(transmute::GuestMemory& memory, const std::string& value) {
        if (const auto found = environment_strings.find(value); found != environment_strings.end()) return found->second;
        const auto size = (static_cast<std::uint64_t>(value.size()) + 1 + 7) & ~std::uint64_t{7};
        std::uint64_t address;
        if (size > 4096) address = environment_storage(size);
        else {
            if (size > environment_pool_left) {
                environment_pool = environment_storage(64 * 1024);
                environment_pool_left = 64 * 1024;
            }
            address = environment_pool;
            environment_pool += size;
            environment_pool_left -= size;
        }
        put_text(memory, address, value);
        environment_strings.emplace(value, address);
        return address;
    }
    void update_environment() {
        auto& memory = context.calling_engine();
        std::vector<std::uint64_t> values;
        for (const auto& value : context.environment) values.push_back(environment_string(memory, value));
        // One array, rewritten in place and grown geometrically, as Libc's setenv reallocs environ and
        // unsetenv shifts it in place. (A new array per call is a new host mapping each time: a threaded
        // setenv loop left hundreds of thousands of them, and their teardown held up process exit for
        // over a minute.) A grown-out array stays mapped: another thread may still be reading it.
        if (values.size() + 1 > environment_capacity) {
            const auto capacity = std::max<std::uint64_t>(64, (values.size() + 1) * 2);
            environment_array = environment_storage(capacity * 8);
            environment_capacity = capacity;
        }
        for (std::size_t index = 0; index < values.size(); ++index) memory.write64(environment_array + index * 8, values[index]);
        memory.write64(environment_array + values.size() * 8, 0);
        memory.write64(environment_cell, environment_array);
    }
    std::uint64_t stat(transmute::GuestMemory& memory, std::uint64_t pathname, std::uint64_t result, bool descriptor,
                       std::optional<std::string_view> guest_name = {}) {
        validate(memory, result, 144, true);
        std::filesystem::path host;
        if (descriptor) {
            const auto record = descriptor_file(static_cast<int>(pathname));
            if (record && record->random_device) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                return random_device_stat(memory, result, record->path);
            }
            if (record && record->socket && record->socket->terminal) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                return terminal_stat(memory, result, *record->socket);
            }
            if (record && record->socket) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                memory.fill_bytes(result, 0, 144);
                memory.write32(result, 0x414c43); memory.write64(result + 8, record->socket->identity);
                memory.write8(result + 4, 0xb6); memory.write8(result + 5, 0xc1); // S_IFSOCK | 0666
                memory.write8(result + 6, 1); memory.write32(result + 112, 4096); return 0;
            }
            if (record && record->queue) throw ServiceError{45};
            if (record && record->pipe) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                memory.fill_bytes(result, 0, 144);
                memory.write32(result, 0x414c43); memory.write64(result + 8, 0x5049504500000000ULL | static_cast<std::uint32_t>(record->native.value));
                memory.write8(result + 4, 0x80); memory.write8(result + 5, 0x11); // S_IFIFO | 0600
                memory.write8(result + 6, 1); memory.write32(result + 16, 1000); memory.write32(result + 20, 1000);
                memory.write32(result + 112, 4096); return 0;
            }
            if (record && record->null_device) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                const auto* node = device_node(record->path);
                return device_stat(memory, result, node ? *node : device_nodes[0], 0);
            }
        } else {
            host = guest_name ? translate_path(*guest_name) : path(memory, pathname);
            if (is_random_device(host)) return random_device_stat(memory, result, host);
            if (const auto* node = device_node(host)) return device_stat(memory, result, *node, current_credentials()[0]);
        }
        const bool null_device = descriptor ? [&] { const auto record = descriptor_file(static_cast<int>(pathname));
            return record && (record->null_device || record->standard >= 0); }() : is_null_device(host);
        if (null_device || (descriptor && !descriptor_file(static_cast<int>(pathname)))) {
            // Alchemy owns its standard streams; no native Windows FILE or
            // handle is exposed. They are guest character devices.
            memory.fill_bytes(result, 0, 144);
            memory.write8(result + 4, 0xb6); memory.write8(result + 5, 0x21); // 0020666
            memory.write8(result + 6, 1); memory.write64(result + 8, pathname + 1);
            memory.write32(result + 16, 1000); memory.write32(result + 20, 1000);
            memory.write32(result + 112, 4096); return 0;
        }
        // One metadata query: Python's import system stats ~1500 paths at
        // startup. The permission bits and st_rdev follow what the Windows C
        // runtime's stat reports, so earlier guests see the same values.
        HostMetadata details;
        bool by_path = true;   // fstat of an open file knows no name: no execute bits from it, st_rdev 0
        if (descriptor) {
            const auto record = file(static_cast<int>(pathname));
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            host = record->path;
            by_path = record->directory || !record->native;
            record->verify_directory();
            details = by_path ? host_metadata(record->path) : host_metadata(record->native);
        } else {
            details = host_metadata(host);
        }
        // Read always, write unless read-only, execute for directories and
        // .exe/.cmd/.bat/.com, copied to group and other.
        std::uint32_t permissions = 0400 | (details.read_only ? 0 : 0200);
        if (details.directory) permissions |= 0100;
        else if (by_path) {
            auto extension = path_text(host.extension());
            for (auto& c : extension) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
            if (extension == ".exe" || extension == ".cmd" || extension == ".bat" || extension == ".com") permissions |= 0100;
        }
        permissions |= (permissions & 0700) >> 3;
        permissions |= (permissions & 0700) >> 6;
        if (details.private_owner) permissions &= details.directory ? 0700 : 0600;
        if (details.recorded.permissions) permissions = *details.recorded.permissions;
        // st_rdev: the drive number (0 = A:).
        std::uint32_t drive = 0;
        if (const auto volume = path_text(host.root_name()); by_path && volume.size() == 2 && volume[1] == ':')
            drive = static_cast<std::uint32_t>((volume[0] >= 'a' ? volume[0] - 32 : volume[0]) - 'A');
        memory.fill_bytes(result, 0, 144);
        memory.write32(result, details.device);
        memory.write64(result + 8, details.inode);
        const auto links = static_cast<std::uint16_t>(std::min<std::uint64_t>(details.links, UINT16_MAX));
        memory.write8(result + 6, static_cast<std::uint8_t>(links));
        memory.write8(result + 7, static_cast<std::uint8_t>(links >> 8));
        // Darwin uid/gid have no established host mapping.
        memory.write32(result + 16, 1000); memory.write32(result + 20, 1000);
        memory.write32(result + 116, details.darwin_flags());
        memory.write32(result + 24, drive);
        for (std::size_t index = 0; index < details.times.size(); ++index) {
            memory.write64(result + 32 + index * 16, details.times[index][0]);
            memory.write64(result + 40 + index * 16, details.times[index][1]);
        }
        memory.write64(result + 96, details.size);
        memory.write64(result + 104, (details.allocated + 511) / 512);
        memory.write32(result + 112, 4096);
        // An AF_UNIX socket's path, bound now or left by a process that ended, is a socket (S_IFSOCK),
        // as on Darwin: programs unlink a stale one before binding again (LibreOffice's single-instance pipe).
        const bool socket = by_path && !details.directory && unix_socket_path(host, details.size);
        const auto mode = static_cast<std::uint16_t>(permissions | (details.directory ? 0040000 : socket ? 0140000 : 0100000));
        memory.write8(result + 4, static_cast<std::uint8_t>(mode)); memory.write8(result + 5, static_cast<std::uint8_t>(mode >> 8));
        return 0;
    }
    // Process model (process/process_model.cpp).
    std::uint64_t pipe_read(transmute::GuestMemory& memory, const std::shared_ptr<File>& record, std::uint64_t address, std::uint64_t size);
    std::uint64_t pipe_write(transmute::GuestMemory& memory, const std::shared_ptr<File>& record, std::uint64_t address, std::uint64_t size);
    static constexpr std::size_t pipe_buf = 512;   // Darwin PIPE_BUF, also _PC_PIPE_BUF
    std::uint16_t pipe_ready(const std::shared_ptr<File>& record, std::uint16_t events, std::uint64_t* write_hint = nullptr);
    std::uint64_t pipe_available(const std::shared_ptr<File>& record);
    enum class PopenEnd { none, reader, writer };
    std::array<int, 2> create_pipe(bool cloexec, PopenEnd parent_end = PopenEnd::none);
    std::array<SignalAction, 32>& signal_table();
    // Called with mutex held. A fork worker owns a separate writable environ.
    std::uint64_t environment_location(transmute::GuestMemory& memory);
    std::vector<std::string>& mutable_environment(transmute::GuestMemory& memory);
    void publish_environment(transmute::GuestMemory& memory);
    ExecEnvironment exec_environment();
    bool is_virtual_program(std::string_view value) { return virtual_program(value, exec_environment()); }
    void install_inherited_descriptors();
    bool install_descriptor(const ChildFd& fd);   // one ChildFd as guest descriptor fd.fd
    void install_process_services();
    void publish_identity();   // process_tree record of this process
    std::uint32_t process_id() const;
    bool fork_child_handles_exit() const noexcept;
    [[noreturn]] void fork_child_exit(std::uint32_t status);
    [[noreturn]] void fork_child_signal(std::uint32_t signal);
    [[noreturn]] void fatal_signal(std::uint32_t signal, const std::string& reason);
    void install_all();
    void install_extra();
    void install_python_services();
    void install_memory_streams();   // fs/memory_streams.cpp
    void install_async_io();
    bool has_async_requests() const;
    void drain_async_io(const File&);
    bool take_async_event(const NetworkQueue&, NetworkQueue::Watch&);
    void install_process_identity();
    void install_fault_signals();    // process/fault_signals.cpp
    void install_file_services();
    void install_libsystem_files();
    void install_sysv_shm();
    void restore_sysv_attachment(host::Handle section, std::uint64_t address, Mapping& mapping);
    void detach_sysv_for_exec();
    void install_terminals();
    void install_network_services();
    // Pseudo-terminals (fs/terminal.cpp).
    struct PtyPair {
        int master{-1}, slave{-1};
        std::shared_ptr<Terminal> terminal;
    };
    std::optional<PtyPair> pending_fork_pty;
    PtyPair open_pty(transmute::GuestMemory& memory, std::uint64_t name, std::uint64_t termios, std::uint64_t winsize);
    void close_pty(const PtyPair& pair, bool keep_master = false) noexcept;
    void check_fork_pty(const PtyPair& pair);
    void claim_terminal(const std::shared_ptr<NetworkSocket>& socket);
    void login_tty(int descriptor);
    std::pair<std::shared_ptr<NetworkSocket>, std::shared_ptr<NetworkSocket>> connected_stream_pair();
    int open_master_terminal(std::uint64_t flags);
    std::optional<int> open_pseudo_terminal(const std::filesystem::path& name, std::uint64_t flags);
    std::shared_ptr<Terminal> terminal_for(std::uint32_t number);
    void attach_terminal(const std::shared_ptr<NetworkSocket>& socket, std::uint32_t number, bool master);
    std::uint64_t terminal_write(transmute::GuestMemory& memory, const std::shared_ptr<File>& record, std::uint64_t address, std::uint64_t size);
    std::uint64_t terminal_read(transmute::GuestMemory& memory, const std::shared_ptr<File>& record, std::uint64_t address, std::uint64_t size);
    bool terminal_group_in_session(std::uint32_t group);
    std::uint32_t terminal_sid() const;
    void set_foreground(TerminalShared& shared, std::uint32_t group);
    void deliver_terminal_signal(Terminal& terminal, std::uint64_t signal);
    void check_terminal_signals(Terminal& terminal);
    std::uint64_t terminal_stat(transmute::GuestMemory& memory, std::uint64_t result, const NetworkSocket& socket);
    std::optional<std::uint64_t> terminal_ioctl(transmute::GuestMemory& memory, const std::shared_ptr<File>& record, std::uint64_t request, std::uint64_t argument);
    std::shared_ptr<NetworkSocket> terminal_socket(int descriptor);   // the descriptor's terminal end, or null
    bool is_terminal(int descriptor);   // isatty(3)
    std::map<std::uint32_t, std::weak_ptr<Terminal>> terminals;   // by number, the ones open in this process
    std::uint64_t terminal_name{};   // ptsname/ttyname's buffer
    std::shared_ptr<File> network_file(int descriptor);
    int add_socket(std::shared_ptr<NetworkSocket> socket);
    std::shared_ptr<NetworkSocket> create_socket(int domain, int type, int protocol);
    struct UnixAddress;
    UnixAddress unix_address(const transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t length, bool connecting);
    std::uint64_t network_message(transmute::GuestMemory& memory, int descriptor, std::uint64_t message, std::uint64_t flags, bool sending);
    std::uint64_t network_io(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
        std::uint64_t address, std::uint64_t size, std::uint64_t flags, bool sending,
        std::uint64_t peer = 0, std::uint64_t peer_length = 0);
    std::uint16_t network_ready(const std::shared_ptr<File>& record, std::uint16_t events);
    std::uint64_t network_read_hint(const std::shared_ptr<File>& record);
    std::shared_ptr<VnodeState> vnode_watch(const std::shared_ptr<File>& record, const std::shared_ptr<NetworkQueue>& queue);
    void vnode_poll(VnodeState& state);
    void notify_vnode_path(const std::filesystem::path& target, std::uint32_t note, const std::filesystem::path& renamed_to = {});
    void remove_path(const std::filesystem::path& name, bool directory);
    void rename_and_notify(const std::filesystem::path& from, const std::filesystem::path& to, bool replace = true) {
        const auto existing_to = resolve_alchemy_root_case(to.lexically_normal(), CaseResolveMode::full).lexically_normal();
        libsystem::require_mutable_entry(from, true);
        libsystem::require_mutable_entry(existing_to, true);
        std::error_code ec;
        const bool replaced_other = replace && existing_to != from.lexically_normal() &&
            std::filesystem::exists(std::filesystem::symlink_status(existing_to, ec));
        rename_path(from, to, replace);
        if (replaced_other) notify_vnode_path(existing_to, 0x1); // NOTE_DELETE on overwritten target
        notify_vnode_path(from, 0x20, to);                       // NOTE_RENAME on moved entry
    }
    std::uint64_t network_poll(transmute::CpuState& state, transmute::GuestMemory& memory, bool select_mode);
    std::uint64_t syscall(std::uint64_t number, transmute::CpuState& state, transmute::GuestMemory& memory);

    LibcHooks libc_hooks{context};
    DarwinThreads* fork_threads{}; // installed together by DarwinProviders
    // Private bytes of vanished pthreads. Keep them mapped across another
    // process fork without creating live pthreads or registering malloc data.
    std::vector<DarwinThreads::ForkRange> inherited_thread_ranges;
    ObjcRuntime* fork_objc{};
    struct AsyncIO;
    std::shared_ptr<AsyncIO> async_io;
};

} // namespace alchemy
