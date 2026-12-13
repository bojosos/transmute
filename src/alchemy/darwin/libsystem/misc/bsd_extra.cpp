#include "alchemy/darwin/kit/export_fill/export_fill.hpp"
#include "alchemy/darwin/libsystem/install.hpp"
#include "alchemy/darwin_version.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <atomic>
#include <climits>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// BSD libc leftovers (fill-only):
//   <string.h>    memrchr, strchrnul, explicit_bzero
//   <inttypes.h>  wcstoimax, wcstoumax; <wctype.h> wctrans, towctrans
//   <stdlib.h>    psort, psort_r, psort_b (the qsort forms), sranddev, devname_r, getbsize,
//                 rpmatch; arc4random_stir and arc4random_addrandom do nothing (arc4random
//                 reads the host's random source on every call, there is no pool to stir)
//   <stdio.h>     tempnam (over access and mktemp), fgetwln (over fgetln)
//   <unistd.h>    getwd; mkfifoat, mknodat, mkpathat_np (relative to a directory descriptor); setmode, getmode
//   <libproc.h>   proc_track_dirty, proc_set_dirty, proc_get_dirty, proc_clear_dirty (this process's own
//                 state; no launchd acts on it), proc_libversion
//   <membership.h> mbr_gid_to_uuid, mbr_uuid_to_id (the compatibility UUIDs); getpwuuid, getpwuuid_r
//   <execinfo.h>  backtrace_from_fp, backtrace_image_offsets
//   minherit (vm_inherit), statfs64/fstatfs64/getfsstat64/getmntinfo64, atof_l, querylocale
//   <time.h>      timeoff, strptime_l (the "C" locale); ualarm is process/process_model.cpp's
//   <unistd.h>    getpass; <readpassphrase.h> readpassphrase (echo off on a terminal)
//   <pwd.h>/<grp.h> user_from_uid, group_from_gid, uid_from_user, gid_from_group
//   <execinfo.h>  backtrace_symbols_fd
//   <sys/resource.h> getiopolicy_np, setiopolicy_np (kept per process and per thread;
//                 the host's I/O scheduler gets no hint)
//   <pthread.h>   pthread_is_threaded_np
//   <secure/_*.h> __stpcpy_chk, __stpncpy_chk, __memccpy_chk, __chk_fail_overflow
//   <stdio.h>     fmtcheck
//   <ctype.h>     __istype, __isctype, __tolower_l, __toupper_l, _CurrentRuneLocale (the C
//                 locale, over misc/locale.cpp's rune table)
//   <sys/mount.h> getvfsbyname (the file system types of the mounted volumes, as getfsstat reports them)
//   <time.h>      getdate, getdate_err (the DATEMSK templates through strptime, POSIX's defaults)
//   QLab's: _dyld_is_objc_constant (no shared cache, so nothing is one), os_system_version_get_current_version
//                 (darwin_version.hpp's macOS), voucher_adopt (each thread's adopted voucher)
namespace alchemy::export_fill {
namespace {

constexpr std::uint32_t enotty_value = 25;

[[noreturn]] void buffer_overflow() { throw std::runtime_error("Alchemy: detected buffer overflow (abort)"); }

// A guest buffer per guest thread, kept for the process's life (the "static"
// result buffers of the BSD interfaces, made per thread).
class ThreadBuffers {
public:
    ThreadBuffers(ProcessContext& process, std::uint64_t size) : process_(process), size_(size) {}
    std::uint64_t get() {
        const auto thread = process_.current_thread();
        const auto identity = thread ? thread->identity : 0;
        std::lock_guard lock(mutex_);
        auto& address = buffers_[identity];
        if (!address) address = process_.allocate_guest(size_);
        return address;
    }
private:
    ProcessContext& process_;
    std::uint64_t size_;
    std::mutex mutex_;
    std::map<std::uint64_t, std::uint64_t> buffers_;
};

std::string bounded_string(const GuestMemory& m, std::uint64_t address, std::size_t maximum) {
    if (!address) throw Errno{efault};
    const auto bytes = m.read_string(address, 1, maximum);
    return {bytes.begin(), bytes.end()};
}

// Length of a complete printable multibyte scalar at the start of text.
// Malformed and incomplete sequences fall back to vis's byte escapes.
std::size_t vis_utf8_length(std::string_view text) {
    const auto first = static_cast<unsigned char>(text.front());
    if (first < 0xc2 || first > 0xf4) return 0;
    const std::size_t n = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (text.size() < n) return 0;
    std::uint32_t scalar = first & (0x7fU >> n);
    for (std::size_t i = 1; i < n; ++i) {
        const auto next = static_cast<unsigned char>(text[i]);
        if ((next & 0xc0) != 0x80) return 0;
        scalar = (scalar << 6) | (next & 0x3fU);
    }
    if (scalar < 0xa0 || (n == 3 && scalar < 0x800) || (n == 4 && scalar < 0x10000) ||
        (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff ||
        (scalar >= 0xfdd0 && scalar <= 0xfdef) || (scalar & 0xffffU) >= 0xfffe) return 0;
    return n;
}

// ---- fmtcheck: the argument types a printf format consumes ----
enum class Arg { integer, long_integer, long_long, size, ptrdiff, intmax, character_pointer, wide_pointer, pointer,
                 real, long_real, count_int, count_short, count_char, count_long, count_long_long, count_size,
                 count_intmax, count_ptrdiff, wide_character, invalid };

// nullopt when the format cannot be checked (positional arguments, unknown conversions).
std::optional<std::vector<Arg>> format_arguments(std::string_view format) {
    std::vector<Arg> result;
    for (std::size_t at = 0; at < format.size(); ++at) {
        if (format[at] != '%') continue;
        if (++at >= format.size()) return std::nullopt;
        if (format[at] == '%') continue;
        while (at < format.size() && std::string_view("-+ #0'").find(format[at]) != std::string_view::npos) ++at;
        const auto digits = [&] { while (at < format.size() && format[at] >= '0' && format[at] <= '9') ++at; };
        if (at < format.size() && format[at] == '*') { result.push_back(Arg::integer); ++at; } else {
            const auto start = at;
            digits();
            if (at < format.size() && format[at] == '$' && at != start) return std::nullopt;
        }
        if (at < format.size() && format[at] == '.') {
            ++at;
            if (at < format.size() && format[at] == '*') { result.push_back(Arg::integer); ++at; } else digits();
        }
        enum class Length { none, hh, h, l, ll, j, z, t, big_l } length = Length::none;
        if (at < format.size()) {
            const auto c = format[at];
            const auto next = at + 1 < format.size() ? format[at + 1] : '\0';
            if (c == 'h' && next == 'h') { length = Length::hh; at += 2; }
            else if (c == 'l' && next == 'l') { length = Length::ll; at += 2; }
            else if (c == 'h') { length = Length::h; ++at; }
            else if (c == 'l') { length = Length::l; ++at; }
            else if (c == 'q') { length = Length::ll; ++at; }
            else if (c == 'j') { length = Length::j; ++at; }
            else if (c == 'z') { length = Length::z; ++at; }
            else if (c == 't') { length = Length::t; ++at; }
            else if (c == 'L') { length = Length::big_l; ++at; }
        }
        if (at >= format.size()) return std::nullopt;
        const auto conversion = format[at];
        Arg arg = Arg::invalid;
        switch (conversion) {
        case 'd': case 'i': case 'o': case 'u': case 'x': case 'X':
            switch (length) {
            case Length::none: case Length::hh: case Length::h: arg = Arg::integer; break;
            case Length::l: arg = Arg::long_integer; break;
            case Length::ll: arg = Arg::long_long; break;
            case Length::j: arg = Arg::intmax; break;
            case Length::z: arg = Arg::size; break;
            case Length::t: arg = Arg::ptrdiff; break;
            case Length::big_l: break;
            }
            break;
        case 'D': case 'O': case 'U': if (length == Length::none) arg = Arg::long_integer; break;
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
            if (length == Length::none || length == Length::l) arg = Arg::real;
            else if (length == Length::big_l) arg = Arg::long_real;
            break;
        case 'c': arg = length == Length::l ? Arg::wide_character : (length == Length::none ? Arg::integer : Arg::invalid); break;
        case 'C': if (length == Length::none) arg = Arg::wide_character; break;
        case 's': arg = length == Length::l ? Arg::wide_pointer : (length == Length::none ? Arg::character_pointer : Arg::invalid); break;
        case 'S': if (length == Length::none) arg = Arg::wide_pointer; break;
        case 'p': if (length == Length::none) arg = Arg::pointer; break;
        case 'n':
            switch (length) {
            case Length::none: arg = Arg::count_int; break;
            case Length::hh: arg = Arg::count_char; break;
            case Length::h: arg = Arg::count_short; break;
            case Length::l: arg = Arg::count_long; break;
            case Length::ll: arg = Arg::count_long_long; break;
            case Length::j: arg = Arg::count_intmax; break;
            case Length::z: arg = Arg::count_size; break;
            case Length::t: arg = Arg::count_ptrdiff; break;
            case Length::big_l: break;
            }
            break;
        default: break;
        }
        if (arg == Arg::invalid) return std::nullopt;
        result.push_back(arg);
    }
    return result;
}

} // namespace

void install_libsystem_bsd_extra(Provider& p) {
    auto& process = p.process();

    // ---- <string.h> ----
    // void* memrchr(const void* s, int c, size_t n): the last c in the n bytes.
    p.libsystem("_memrchr", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto c = static_cast<std::uint8_t>(s.x[1]);
        std::array<std::uint8_t, 4096> chunk{};
        for (auto end = s.x[2]; end > 0;) {
            const auto size = std::min<std::uint64_t>(end, chunk.size());
            const auto start = end - size;
            m.read_bytes(s.x[0] + start, std::span(chunk.data(), static_cast<std::size_t>(size)));
            for (auto index = size; index > 0; --index)
                if (chunk[static_cast<std::size_t>(index - 1)] == c) return s.x[0] + start + index - 1;
            end = start;
        }
        return 0;
    }, 0);
    // char* strchrnul(const char* s, int c): the first c, or the terminating NUL.
    p.libsystem("_strchrnul", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto c = static_cast<std::uint8_t>(s.x[1]);
        for (auto at = s.x[0];; ++at) {
            const auto value = m.read8(at);
            if (value == c || value == 0) return at;
        }
    }, 0);
    p.libsystem("_explicit_bzero", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (s.x[1]) m.fill_bytes(s.x[0], 0, s.x[1]);
        return 0;
    });

    // ---- <fstab.h> ----
    // setfsent/getfsent/endfsent, getfsspec/getfsfile: as Libinfo, the entries of /etc/fstab and the root file
    // system. No guest /etc/fstab exists, so there is one entry: "/", from statfs("/") (its device as fs_spec,
    // its type, "rw" or "ro"). struct fstab {fs_spec, fs_file, fs_vfstype, fs_mntops, fs_type; int fs_freq,
    // fs_passno} is 48 bytes, rebuilt on each pass.
    struct Fstab { std::mutex mutex; std::uint64_t entry{}, buffer{}; bool given{}; std::string spec; };
    const auto fstab = std::make_shared<Fstab>();
    const auto root_entry = [&process, p, fstab]() -> std::uint64_t {   // fstab->mutex held
        transmute::GuestMemory& memory = process.main_engine();
        if (!fstab->buffer) fstab->buffer = process.allocate_guest(2168 + 1100, 16);
        const auto info = fstab->buffer, strings = fstab->buffer + 2168;
        const auto slash = strings;
        memory.write8(slash, '/'); memory.write8(slash + 1, 0);
        if (p.call(libsystem_library, "_statfs", {slash, info}) != 0) return 0;
        const bool read_only = (memory.read32(info + 64) & 1U) != 0;   // f_flags MNT_RDONLY
        const auto mode = strings + 8;
        memory.write8(mode, 'r'); memory.write8(mode + 1, read_only ? 'o' : 'w'); memory.write8(mode + 2, 0);
        if (!fstab->entry) fstab->entry = process.allocate_guest(48, 8);
        memory.write64(fstab->entry, info + 1112);        // f_mntfromname
        memory.write64(fstab->entry + 8, slash);
        memory.write64(fstab->entry + 16, info + 72);     // f_fstypename
        memory.write64(fstab->entry + 24, mode);
        memory.write64(fstab->entry + 32, mode);          // FSTAB_RW / FSTAB_RO
        memory.write32(fstab->entry + 40, 0);
        memory.write32(fstab->entry + 44, 1);
        bool terminated{};
        const auto spec = memory.read_string(info + 1112, 1, 1024, &terminated);
        fstab->spec.assign(spec.begin(), spec.end());
        return fstab->entry;
    };
    p.libsystem("_setfsent", [fstab](CpuState&, GuestMemory&) -> std::uint64_t {
        std::lock_guard lock(fstab->mutex); fstab->given = false; return 1;
    });
    p.libsystem("_endfsent", [fstab](CpuState&, GuestMemory&) -> std::uint64_t {
        std::lock_guard lock(fstab->mutex); fstab->given = false; return 0;
    });
    p.libsystem("_getfsent", [fstab, root_entry](CpuState&, GuestMemory&) -> std::uint64_t {
        std::lock_guard lock(fstab->mutex);
        if (fstab->given) return 0;
        fstab->given = true;
        return root_entry();
    });
    p.libsystem("_getfsspec", [fstab, root_entry](CpuState& s, GuestMemory& m) -> std::uint64_t {
        std::lock_guard lock(fstab->mutex);
        const auto entry = root_entry();
        bool terminated{};
        const auto name = m.read_string(s.x[0], 1, 1024, &terminated);
        return entry && std::string(name.begin(), name.end()) == fstab->spec ? entry : 0;
    });
    p.libsystem("_getfsfile", [fstab, root_entry](CpuState& s, GuestMemory& m) -> std::uint64_t {
        std::lock_guard lock(fstab->mutex);
        bool terminated{};
        const auto name = m.read_string(s.x[0], 1, 1024, &terminated);
        return std::string(name.begin(), name.end()) == "/" ? root_entry() : 0;
    });

    // ---- <unistd.h> break ----
    // void* sbrk(int increment) and void* brk(const void*), as Libc's emulation (emulated/brk.c):
    // a 4 MiB region allocated on first use is handed out in order; a non-positive increment
    // answers the current break; more than what is left, and every brk, fail with ENOMEM.
    struct Break { std::mutex mutex; std::uint64_t current{}, remaining{4 * 1024 * 1024}; bool ready{}; };
    const auto heap = std::make_shared<Break>();
    p.libsystem("_sbrk", [&process, heap](CpuState& s, GuestMemory&) -> std::uint64_t {
        std::lock_guard lock(heap->mutex);
        if (!heap->ready) { heap->current = process.allocate_guest(heap->remaining, 16384); heap->ready = true; }
        const auto size = static_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[0]));
        if (size <= 0) return heap->current;
        if (static_cast<std::uint64_t>(size) > heap->remaining) throw Errno{enomem};
        heap->current += static_cast<std::uint64_t>(size);
        heap->remaining -= static_cast<std::uint64_t>(size);
        return heap->current - static_cast<std::uint64_t>(size);
    });
    p.libsystem("_brk", [](CpuState&, GuestMemory&) -> std::uint64_t { throw Errno{enomem}; });

    // ---- wide characters ----
    p.libsystem("_wcstoimax", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "_wcstoll", {s.x[0], s.x[1], s.x[2]}); });
    p.libsystem("_wcstoumax", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "_wcstoull", {s.x[0], s.x[1], s.x[2]}); });
    // wctrans_t wctrans(const char*): "tolower" 1, "toupper" 2; 0 (EINVAL) for others.
    p.libsystem("_wctrans", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto name = bounded_string(m, s.x[0], 64);
        if (name == "tolower") return 1;
        if (name == "toupper") return 2;
        throw Errno{einval};
    }, 0);
    p.libsystem("_towctrans", [p](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (s.x[1] == 1) return p.call(libsystem_library, "_towlower", {s.x[0]});
        if (s.x[1] == 2) return p.call(libsystem_library, "_towupper", {s.x[0]});
        p.process().set_errno(einval);
        return static_cast<std::uint32_t>(s.x[0]);
    });

    // ---- <stdlib.h> ----
    // psort, psort_r, psort_b: the sorts qsort, qsort_r and qsort_b do (same arguments).
    for (const auto& [name, sort] : std::array<std::pair<const char*, const char*>, 3>{{
             {"_psort", "_qsort"}, {"_psort_r", "_qsort_r"}, {"_psort_b", "_qsort_b"}}}) {
        const std::string target = sort;
        p.libsystem(name, [p, target](CpuState& s, GuestMemory&) -> std::uint64_t {
            static_cast<void>(p.call(libsystem_library, target, {s.x[0], s.x[1], s.x[2], s.x[3], s.x[4]}));
            return 0;
        });
    }
    p.libsystem("_sranddev", [p](CpuState&, GuestMemory&) -> std::uint64_t {
        static_cast<void>(p.call(libsystem_library, "_srand", {p.call(libsystem_library, "_arc4random", {}) & 0xffffffffULL}));
        return 0;
    });
    p.libsystem("_arc4random_stir", [](CpuState&, GuestMemory&) -> std::uint64_t { return 0; });
    p.libsystem("_arc4random_addrandom", [](CpuState&, GuestMemory&) -> std::uint64_t { return 0; });
    // char* devname_r(dev_t, mode_t, char* buf, int len): devname's name in buf (truncated), or NULL.
    p.libsystem("_devname_r", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto length = static_cast<std::int32_t>(s.x[3]);
        if (!s.x[2] || length <= 0) throw Errno{einval};
        const auto name = p.call(libsystem_library, "_devname", {s.x[0], s.x[1]});
        if (!name) return 0;
        auto text = bounded_string(m, name, 1024);
        if (text.size() >= static_cast<std::size_t>(length)) text.resize(static_cast<std::size_t>(length) - 1);
        put_string(m, s.x[2], text);
        return s.x[2];
    }, 0);
    // char* getbsize(int* headerlen, long* blocksize): BLOCKSIZE ("<n>[kmg]", 512 bytes to
    // 1 GB; 512 when unset or not understood, with a warning) and its column header.
    const auto bsize_header = process.allocate_guest(32);
    p.libsystem("_getbsize", [p, bsize_header](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto warn = [&p, &m](std::string_view message) {
            if (!p.process().resolve(libsystem_library, "_warnx")) return;
            const auto text = p.malloc(message.size() + 1);
            put_string(m, text, message);
            static_cast<void>(p.call(libsystem_library, "_warnx", {text}));
            static_cast<void>(p.call(libsystem_library, "_free", {text}));
        };
        std::int64_t count = 512;
        std::string form;
        std::int64_t unit = 1;
        const auto name = p.malloc(10);
        put_string(m, name, "BLOCKSIZE");
        const auto environment = p.call(libsystem_library, "_getenv", {name});
        static_cast<void>(p.call(libsystem_library, "_free", {name}));
        if (environment) {
            const auto text = bounded_string(m, environment, 64);
            std::size_t at = 0;
            std::int64_t parsed = 0;
            while (at < text.size() && text[at] >= '0' && text[at] <= '9' && parsed < (1LL << 40)) parsed = parsed * 10 + (text[at++] - '0');
            if (at == 0) parsed = 1;
            bool valid = true;
            if (at < text.size()) {
                switch (text[at]) {
                case 'k': case 'K': form = "K"; unit = 1024; break;
                case 'm': case 'M': form = "M"; unit = 1024 * 1024; break;
                case 'g': case 'G': form = "G"; unit = 1024 * 1024 * 1024; break;
                default: valid = false; break;
                }
                if (valid && at + 1 != text.size()) valid = false;
            }
            if (!valid) { warn(text + ": unknown blocksize"); parsed = 512; form.clear(); unit = 1; }
            count = parsed;
            if (count * unit > (1LL << 30)) { warn("maximum blocksize is 1G"); count = 1; form = "G"; unit = 1LL << 30; }
            else if (count * unit < 512) { warn("minimum blocksize is 512"); count = 512; form.clear(); unit = 1; }
        }
        const auto header = std::to_string(count) + form + "-blocks";
        put_string(m, bsize_header, header);
        if (s.x[0]) m.write32(s.x[0], static_cast<std::uint32_t>(header.size()));
        if (s.x[1]) m.write64(s.x[1], static_cast<std::uint64_t>(count * unit));
        return bsize_header;
    }, 0);
    // int rpmatch(const char*): 1 for a yes ("y"/"Y"), 0 for a no ("n"/"N"), -1 otherwise ("C" locale).
    p.libsystem("_rpmatch", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto first = m.read8(s.x[0]);
        if (first == 'y' || first == 'Y') return 1;
        if (first == 'n' || first == 'N') return 0;
        return static_cast<std::uint64_t>(-1);
    });

    // char* tempnam(const char* dir, const char* prefix): a malloc'd name that does not exist yet,
    // in the first writable directory of TMPDIR, dir, P_tmpdir ("/var/tmp/") and "/tmp", from up
    // to five prefix characters ("tmp." without one) and mktemp's random ones.
    p.libsystem("_tempnam", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto writable = [&p, &m](const std::string& directory) {
            if (directory.empty()) return false;
            const auto path = p.malloc(directory.size() + 1);
            put_string(m, path, directory);
            const auto result = static_cast<std::int32_t>(p.call(libsystem_library, "_access", {path, 2}));
            static_cast<void>(p.call(libsystem_library, "_free", {path}));
            return result == 0;
        };
        std::vector<std::string> candidates;
        const auto name = p.malloc(7);
        put_string(m, name, "TMPDIR");
        if (const auto environment = p.call(libsystem_library, "_getenv", {name})) candidates.push_back(bounded_string(m, environment, 1024));
        static_cast<void>(p.call(libsystem_library, "_free", {name}));
        if (s.x[0]) candidates.push_back(bounded_string(m, s.x[0], 1024));
        candidates.emplace_back("/var/tmp/");
        candidates.emplace_back("/tmp");
        std::string directory;
        for (const auto& candidate : candidates) if (writable(candidate)) { directory = candidate; break; }
        if (directory.empty()) throw Errno{enoent};
        const auto prefix = s.x[1] ? bounded_string(m, s.x[1], 1024).substr(0, 5) : std::string("tmp.");
        const auto path = directory + (directory.back() == '/' ? "" : "/") + prefix + "XXXXXX";
        const auto result = p.malloc(path.size() + 1);
        put_string(m, result, path);
        if (!p.call(libsystem_library, "_mktemp", {result})) {
            const auto error = p.guest_errno();
            static_cast<void>(p.call(libsystem_library, "_free", {result}));
            throw Errno{error ? error : eexist};
        }
        return result;
    }, 0);

    // char* getwd(char* buf): getcwd into buf (MAXPATHLEN, 1024); on failure the error text is there.
    p.libsystem("_getwd", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (p.call(libsystem_library, "_getcwd", {s.x[0], 1024})) return s.x[0];
        const auto error = p.guest_errno();
        const auto text = bounded_string(m, p.call(libsystem_library, "_strerror", {error}), 1023);
        put_string(m, s.x[0], text);
        p.process().set_errno(error);
        return 0;
    }, 0);
    // The *at forms that take a directory descriptor: the path joined to the directory's own
    // (fcntl F_GETPATH) unless it is absolute or the descriptor is AT_FDCWD (-2).
    const auto at_path = [p](GuestMemory& m, std::uint64_t descriptor, std::uint64_t path) -> std::uint64_t {
        const auto text = bounded_string(m, path, 1024);
        if (static_cast<std::int32_t>(descriptor) == -2 || (!text.empty() && text[0] == '/')) return 0;
        const auto directory = p.malloc(1024);
        CallRegs registers;
        registers.x[0] = descriptor & 0xffffffffULL;
        registers.x[1] = 50;   // F_GETPATH
        registers.push_variadic(directory);
        if (static_cast<std::int32_t>(p.call_regs(libsystem_library, "_fcntl", registers)) < 0) {
            const auto error = p.guest_errno();
            static_cast<void>(p.call(libsystem_library, "_free", {directory}));
            throw Errno{error ? error : ebadf};
        }
        auto joined = bounded_string(m, directory, 1024);
        static_cast<void>(p.call(libsystem_library, "_free", {directory}));
        if (joined.empty() || joined.back() != '/') joined += '/';
        joined += text;
        const auto result = p.malloc(joined.size() + 1);
        put_string(m, result, joined);
        return result;   // the caller frees it
    };
    // int mkfifoat(int fd, const char* path, mode_t) / mknodat(int fd, const char* path, mode_t, dev_t) /
    // int mkpathat_np(int fd, const char* path, mode_t): mkfifo, mknod and mkpath_np relative to fd.
    for (const auto& [name, target] : std::array<std::pair<const char*, const char*>, 3>{{
             {"_mkfifoat", "_mkfifo"}, {"_mknodat", "_mknod"}, {"_mkpathat_np", "_mkpath_np"}}}) {
        const std::string function = target;
        const bool status = function == "_mkpath_np";   // mkpath_np returns an error number
        p.libsystem(name, [p, at_path, function, status](CpuState& s, GuestMemory& m) -> std::uint64_t {
            std::uint64_t joined = 0;
            try { joined = at_path(m, s.x[0], s.x[1]); }
            catch (const Errno& error) { if (status) return error.value; throw; }
            const auto result = p.call(libsystem_library, function, {joined ? joined : s.x[1], s.x[2], s.x[3]});
            const auto error = p.guest_errno();
            if (joined) static_cast<void>(p.call(libsystem_library, "_free", {joined}));
            if (!status && static_cast<std::int32_t>(result) != 0) throw Errno{error};
            return result & 0xffffffffULL;
        });
    }
    // wchar_t* fgetwln(FILE*, size_t* len): fgetln's line widened (C locale), in a per-stream
    // buffer valid until the next call on that stream; not terminated.
    struct WideLines { std::mutex mutex; std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> buffers; };
    auto wide_lines = std::make_shared<WideLines>();
    p.libsystem("_fgetwln", [p, wide_lines](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto length_cell = p.malloc(8);
        const auto line = p.call(libsystem_library, "_fgetln", {s.x[0], length_cell});
        const auto length = m.read64(length_cell);
        static_cast<void>(p.call(libsystem_library, "_free", {length_cell}));
        if (!line) return 0;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
        if (length) m.read_bytes(line, bytes);
        std::uint64_t buffer;
        {
            std::lock_guard lock(wide_lines->mutex);
            auto& entry = wide_lines->buffers[s.x[0]];
            if (entry.second < length) {
                const auto grown = p.call(libsystem_library, "_realloc", {entry.first, std::max<std::uint64_t>(length, 64) * 4});
                if (!grown) throw Errno{enomem};
                entry = {grown, std::max<std::uint64_t>(length, 64)};
            }
            buffer = entry.first;
        }
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            if (bytes[index] > 127) throw Errno{92};   // EILSEQ: the C locale is ASCII
            m.write32(buffer + index * 4, bytes[index]);
        }
        if (s.x[1]) m.write64(s.x[1], length);
        return buffer;
    }, 0);

    // ---- libproc ----
    // Dirty tracking (launchd's idle exit): this process's own state, kept here; another
    // process's needs launchd's rights (EPERM). Errors are returned, as libproc does.
    struct Dirty { std::mutex mutex; std::uint32_t tracking{}; bool dirty{}; };
    auto dirty = std::make_shared<Dirty>();
    const auto own = [p](std::uint64_t pid) { return static_cast<std::int32_t>(pid) == static_cast<std::int32_t>(p.call(libsystem_library, "_getpid", {})); };
    // int proc_track_dirty(pid_t, uint32_t flags): PROC_DIRTY_TRACK 1, ALLOW_IDLE_EXIT 2, DEFER 4, LAUNCH_IN_PROGRESS 8.
    p.libsystem("_proc_track_dirty", [dirty, own](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (!own(s.x[0])) return eperm;
        const auto flags = static_cast<std::uint32_t>(s.x[1]);
        if (flags & ~0xfU) return einval;
        std::lock_guard lock(dirty->mutex);
        dirty->tracking = flags;
        return 0;
    });
    // int proc_set_dirty(pid_t, bool dirty): EINVAL until tracking is on.
    p.libsystem("_proc_set_dirty", [dirty, own](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (!own(s.x[0])) return eperm;
        std::lock_guard lock(dirty->mutex);
        if (!(dirty->tracking & 1)) return einval;
        dirty->dirty = (s.x[1] & 0xff) != 0;
        return 0;
    });
    // int proc_get_dirty(pid_t, uint32_t* flags): TRACKED 1, ALLOWS_IDLE_EXIT 2, IS_DIRTY 4, LAUNCH_IS_IN_PROGRESS 8.
    p.libsystem("_proc_get_dirty", [dirty, own](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!own(s.x[0])) return eperm;
        if (!s.x[1]) return einval;
        std::lock_guard lock(dirty->mutex);
        std::uint32_t flags = 0;
        if (dirty->tracking & 1) flags |= 1;
        if (dirty->tracking & 2) flags |= 2;
        if (dirty->dirty) flags |= 4;
        if (dirty->tracking & 8) flags |= 8;
        m.write32(s.x[1], flags);
        return 0;
    });
    // int proc_clear_dirty(pid_t, uint32_t flags): PROC_DIRTY_LAUNCH_IN_PROGRESS (8) ends the launch.
    p.libsystem("_proc_clear_dirty", [dirty, own](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (!own(s.x[0])) return eperm;
        std::lock_guard lock(dirty->mutex);
        dirty->tracking &= ~(static_cast<std::uint32_t>(s.x[1]) & 8U);
        return 0;
    });
    // int proc_libversion(int* major, int* minor): libproc 1.1.
    p.libsystem("_proc_libversion", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (s.x[0]) m.write32(s.x[0], 1);
        if (s.x[1]) m.write32(s.x[1], 1);
        return 0;
    });

    // ---- membership: the compatibility UUIDs (user FFFFEEEE-DDDD-CCCC-BBBB-AAAA<uid>, group
    // ABCDEFAB-CDEF-ABCD-EFAB-CDEF<gid>) ----
    constexpr std::array<std::uint8_t, 12> user_prefix{0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa};
    constexpr std::array<std::uint8_t, 12> group_prefix{0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef};
    // int mbr_gid_to_uuid(gid_t, uuid_t)
    p.libsystem("_mbr_gid_to_uuid", [group_prefix](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[1]) return einval;
        m.write_bytes(s.x[1], group_prefix);
        const auto gid = static_cast<std::uint32_t>(s.x[0]);
        for (unsigned index = 0; index < 4; ++index) m.write8(s.x[1] + 12 + index, static_cast<std::uint8_t>(gid >> (24 - index * 8)));
        return 0;
    });
    // The id and type (ID_TYPE_UID 0, ID_TYPE_GID 1) a compatibility UUID names.
    const auto uuid_id = [user_prefix, group_prefix](GuestMemory& m, std::uint64_t uuid) -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
        std::array<std::uint8_t, 16> bytes{};
        m.read_bytes(uuid, bytes);
        const auto id = static_cast<std::uint32_t>(bytes[12]) << 24 | static_cast<std::uint32_t>(bytes[13]) << 16 |
                        static_cast<std::uint32_t>(bytes[14]) << 8 | bytes[15];
        if (std::equal(user_prefix.begin(), user_prefix.end(), bytes.begin())) return std::pair{id, 0U};
        if (std::equal(group_prefix.begin(), group_prefix.end(), bytes.begin())) return std::pair{id, 1U};
        return std::nullopt;
    };
    // int mbr_uuid_to_id(const uuid_t, id_t* id, int* type): ENOENT for other UUIDs.
    p.libsystem("_mbr_uuid_to_id", [uuid_id](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[0] || !s.x[1] || !s.x[2]) return einval;
        const auto found = uuid_id(m, s.x[0]);
        if (!found) return enoent;
        m.write32(s.x[1], found->first);
        m.write32(s.x[2], found->second);
        return 0;
    });
    // struct passwd* getpwuuid(uuid_t) / int getpwuuid_r(uuid_t, struct passwd*, char*, size_t, struct passwd**)
    p.libsystem("_getpwuuid", [p, uuid_id](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[0]) return 0;
        const auto found = uuid_id(m, s.x[0]);
        if (!found || found->second != 0) return 0;
        return p.call(libsystem_library, "_getpwuid", {found->first});
    }, 0);
    p.libsystem("_getpwuuid_r", [p, uuid_id](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (s.x[4]) m.write64(s.x[4], 0);
        if (!s.x[0]) return einval;
        const auto found = uuid_id(m, s.x[0]);
        if (!found || found->second != 0) return 0;   // not found: *result NULL, no error
        return p.call(libsystem_library, "_getpwuid_r", {found->first, s.x[1], s.x[2], s.x[3], s.x[4]}) & 0xffffffffULL;
    });

    // ---- <execinfo.h> ----
    // int backtrace_from_fp(void* fp, void** array, int size): the return addresses of the frame
    // chain from fp ({previous fp, lr} records; pointer authentication bits cleared).
    p.libsystem("_backtrace_from_fp", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto size = static_cast<std::int32_t>(s.x[2]);
        std::int32_t count = 0;
        for (auto frame = s.x[0]; frame && !(frame & 15) && count < size && m.query_region(frame);) {
            const std::uint64_t next = m.read64(frame), address = m.read64(frame + 8) & 0x0000ffffffffffffULL;
            if (!address) break;
            m.write64(s.x[1] + static_cast<std::uint64_t>(count++) * 8, address);
            if (next <= frame) break;
            frame = next;
        }
        return static_cast<std::uint32_t>(count);
    });
    // void backtrace_image_offsets(void* const* array, struct image_offset* offsets, int size):
    // {uuid_t of the image (its LC_UUID), uint32_t offset from its header} per address; zeros for
    // an address in no image.
    p.libsystem("_backtrace_image_offsets", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto size = static_cast<std::int32_t>(s.x[2]);
        const auto info = p.malloc(32);   // Dl_info
        for (std::int32_t index = 0; index < size; ++index) {
            const auto address = m.read64(s.x[0] + static_cast<std::uint64_t>(index) * 8);
            const auto entry = s.x[1] + static_cast<std::uint64_t>(index) * 20;
            m.fill_bytes(entry, 0, 20);
            if (!address || !p.call(libsystem_library, "_dladdr", {address, info})) continue;
            const auto header = m.read64(info + 8);
            if (!header || m.read32(header) != 0xfeedfacfU) continue;
            auto cursor = header + 32;
            for (std::uint32_t command = 0, commands = m.read32(header + 16); command < commands; ++command) {
                const auto kind = m.read32(cursor), length = m.read32(cursor + 4);
                if (length < 8) break;
                if (kind == 0x1b) { m.copy_bytes(entry, cursor + 8, 16); break; }   // LC_UUID
                cursor += length;
            }
            m.write32(entry + 16, static_cast<std::uint32_t>(address - header));
        }
        static_cast<void>(p.call(libsystem_library, "_free", {info}));
        return 0;
    });

    // int minherit(void* address, size_t length, int inherit): vm_inherit on this task's range.
    p.libsystem("_minherit", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto task = p.process().resolve(libsystem_library, "_mach_task_self_");
        const auto inherit = static_cast<std::uint32_t>(s.x[2]);
        if (!task || inherit > 2) throw Errno{einval};
        if (p.call(libsystem_library, "_vm_inherit", {m.read32(task->address), s.x[0], s.x[1], inherit}) & 0xffffffffULL) throw Errno{einval};
        return 0;
    });
    // statfs64 / fstatfs64 / getfsstat64 / getmntinfo64: on arm64 the 64-bit-inode forms are the plain ones.
    for (const auto& [name, target] : std::array<std::pair<const char*, const char*>, 4>{{
             {"_statfs64", "_statfs"}, {"_fstatfs64", "_fstatfs"}, {"_getfsstat64", "_getfsstat"}, {"_getmntinfo64", "_getmntinfo"}}}) {
        const std::string function = target;
        p.libsystem(name, [p, function](CpuState& s, GuestMemory&) -> std::uint64_t {
            return p.call(libsystem_library, function, {s.x[0], s.x[1], s.x[2]});
        });
    }
    // double atof_l(const char*, locale_t): strtod_l's value.
    p.libsystem("_atof_l", [&process](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto strtod = process.resolve(libsystem_library, "_strtod_l");
        if (!strtod) throw std::runtime_error("Darwin atof_l requires strtod_l");
        CallRegs registers;
        registers.x[0] = s.x[0]; registers.x[1] = 0; registers.x[2] = s.x[1];
        const auto result = EngineAdapter(process.calling_engine()).call_regs(strtod->address, registers);
        s.v[0][0] = result.v[0][0]; s.v[0][1] = result.v[0][1];
        return result.x0;
    });
    // _querylocale is installed by install_darwin_locale (misc/locale.cpp).

    // ---- setmode(3)/getmode(3) ----
    // void* setmode(const char* mode): an octal mode or chmod(1) symbolic clauses ([ugoa]*[+-=][rwxXstugo]*...),
    // checked here and kept (with the umask of the moment) in a malloc'd block; getmode applies it.
    constexpr std::uint32_t mode_magic = 0x31534d41;   // "AMS1"
    p.libsystem("_setmode", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto text = bounded_string(m, s.x[0], 1024);
        if (text.empty()) throw Errno{einval};
        const bool octal = text.find_first_not_of("01234567") == std::string::npos;
        if (octal) { if (text.size() > 5 || std::stoul(text, nullptr, 8) > 07777) throw Errno{einval}; }
        else {
            std::size_t at = 0;
            while (true) {
                while (at < text.size() && std::string_view("ugoa").find(text[at]) != std::string_view::npos) ++at;
                if (at == text.size() || std::string_view("+-=").find(text[at]) == std::string_view::npos) throw Errno{einval};
                while (at < text.size() && std::string_view("+-=").find(text[at]) != std::string_view::npos) {
                    ++at;
                    while (at < text.size() && std::string_view("rwxXstugo").find(text[at]) != std::string_view::npos) ++at;
                }
                if (at == text.size()) break;
                if (text[at] != ',') throw Errno{einval};
                ++at;
            }
        }
        const auto mask = static_cast<std::uint32_t>(p.call(libsystem_library, "_umask", {0}));
        static_cast<void>(p.call(libsystem_library, "_umask", {mask}));
        const auto block = p.malloc(8 + text.size() + 1);
        m.write32(block, mode_magic);
        m.write32(block + 4, mask & 0777);
        put_string(m, block + 8, text);
        return block;
    }, 0);
    // mode_t getmode(const void* set, mode_t mode): the mode with the set's changes; the file type stays.
    p.libsystem("_getmode", [mode_magic](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto original = static_cast<std::uint32_t>(s.x[1] & 0xffff);
        if (!s.x[0] || m.read32(s.x[0]) != mode_magic) return original;
        const auto mask = m.read32(s.x[0] + 4);
        const auto text = bounded_string(m, s.x[0] + 8, 1024);
        if (text.find_first_not_of("01234567") == std::string::npos)
            return (original & ~07777U) | (static_cast<std::uint32_t>(std::stoul(text, nullptr, 8)) & 07777U);
        auto mode = original;
        std::size_t at = 0;
        while (at <= text.size()) {
            std::uint32_t who = 0;
            for (; at < text.size() && std::string_view("ugoa").find(text[at]) != std::string_view::npos; ++at)
                who |= text[at] == 'u' ? 04700U : text[at] == 'g' ? 02070U : text[at] == 'o' ? 01007U : 07777U;
            const bool implicit = who == 0;
            if (implicit) who = 07777U;
            while (at < text.size() && std::string_view("+-=").find(text[at]) != std::string_view::npos) {
                const auto op = text[at++];
                std::uint32_t bits = 0;
                for (; at < text.size() && std::string_view("rwxXstugo").find(text[at]) != std::string_view::npos; ++at) {
                    switch (text[at]) {
                    case 'r': bits |= 0444; break;
                    case 'w': bits |= 0222; break;
                    case 'x': bits |= 0111; break;
                    case 'X': if ((original & 0170000) == 0040000 || (mode & 0111)) bits |= 0111; break;
                    case 's': bits |= 06000; break;
                    case 't': bits |= 01000; break;
                    // Copy another class's current bits to every class.
                    case 'u': { const auto v = (mode >> 6) & 7; bits |= v << 6 | v << 3 | v; break; }
                    case 'g': { const auto v = (mode >> 3) & 7; bits |= v << 6 | v << 3 | v; break; }
                    case 'o': { const auto v = mode & 7; bits |= v << 6 | v << 3 | v; break; }
                    default: break;
                    }
                }
                auto affected = bits & who;
                if (implicit) affected &= ~mask;
                if (op == '+') mode |= affected;
                else if (op == '-') mode &= ~affected;
                else { mode &= ~(who & (implicit ? ~mask & 07777U : 07777U)); mode |= affected; }
            }
            if (at >= text.size()) break;
            ++at;   // ','
        }
        return mode & 0xffff;
    });

    // ---- <time.h> ----
    // time_t timeoff(struct tm*, long offset): tm read as the time `offset` seconds east of UTC.
    p.libsystem("_timeoff", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[0]) throw Errno{efault};
        m.write32(s.x[0] + 32, 0);   // tm_isdst
        const auto time = static_cast<std::int64_t>(p.call(libsystem_library, "_timegm", {s.x[0]}));
        if (time == -1) return static_cast<std::uint64_t>(-1);
        return static_cast<std::uint64_t>(time - static_cast<std::int64_t>(s.x[1]));
    });
    p.libsystem("_strptime_l", [p](CpuState& s, GuestMemory&) -> std::uint64_t {
        return p.call(libsystem_library, "_strptime", {s.x[0], s.x[1], s.x[2]});
    }, 0);

    // ---- passphrases ----
    // readpassphrase(prompt, buf, size, flags): the prompt on the terminal (or standard error),
    // one line from it (or standard input) with echo off unless RPP_ECHO_ON; NULL on errors.
    constexpr std::uint64_t rpp_echo_on = 0x01, rpp_require_tty = 0x02, rpp_force_lower = 0x04, rpp_force_upper = 0x08,
                            rpp_seven_bit = 0x10, rpp_stdin = 0x20;
    const auto read_passphrase = [p](GuestMemory& m, std::uint64_t prompt, std::uint64_t buffer, std::uint64_t size,
                                     std::uint64_t flags) -> std::uint64_t {
        if (!buffer || !size) throw Errno{einval};
        const auto call = [&p](std::string_view name, std::initializer_list<std::uint64_t> arguments) {
            return p.call(libsystem_library, name, arguments);
        };
        std::int64_t input = 0, output = 2;
        bool opened = false;
        if (!(flags & rpp_stdin)) {
            const auto path = p.malloc(9);
            put_string(m, path, "/dev/tty");
            const auto descriptor = static_cast<std::int32_t>(call("_open", {path, 2}));
            static_cast<void>(call("_free", {path}));
            if (descriptor >= 0) { input = output = descriptor; opened = true; }
            else if (flags & rpp_require_tty) throw Errno{enotty_value};
        }
        const auto termios = p.malloc(72);
        bool restore = false;
        if (!(flags & rpp_echo_on) && call("_isatty", {static_cast<std::uint64_t>(input)}) == 1 &&
            static_cast<std::int32_t>(call("_tcgetattr", {static_cast<std::uint64_t>(input), termios})) == 0) {
            std::array<std::uint8_t, 72> bytes{};
            m.read_bytes(termios, bytes);
            const auto local = m.read64(termios + 24);
            m.write64(termios + 24, (local & ~0x8ULL) | 0x10ULL);   // ECHO off, ECHONL on
            restore = static_cast<std::int32_t>(call("_tcsetattr", {static_cast<std::uint64_t>(input), 2, termios})) == 0;
            m.write_bytes(termios, bytes);
        }
        if (prompt) {
            const auto text = bounded_string(m, prompt, 4096);
            if (!text.empty()) static_cast<void>(call("_write", {static_cast<std::uint64_t>(output), prompt, text.size()}));
        }
        const auto byte = p.malloc(1);
        std::uint64_t length = 0;
        bool failed = false;
        while (true) {
            const auto got = static_cast<std::int64_t>(call("_read", {static_cast<std::uint64_t>(input), byte, 1}));
            if (got < 0) { failed = true; break; }
            if (got == 0) break;
            auto c = m.read8(byte);
            if (c == '\n' || c == '\r') break;
            if (flags & rpp_seven_bit) c &= 0x7f;
            if ((flags & rpp_force_lower) && c >= 'A' && c <= 'Z') c = static_cast<std::uint8_t>(c + 32);
            if ((flags & rpp_force_upper) && c >= 'a' && c <= 'z') c = static_cast<std::uint8_t>(c - 32);
            if (length + 1 < size) m.write8(buffer + length++, c);
        }
        const auto error = failed ? p.guest_errno() : 0;
        m.write8(buffer + length, 0);
        if (restore) static_cast<void>(call("_tcsetattr", {static_cast<std::uint64_t>(input), 2, termios}));
        static_cast<void>(call("_free", {byte}));
        static_cast<void>(call("_free", {termios}));
        if (opened) static_cast<void>(call("_close", {static_cast<std::uint64_t>(input)}));
        if (failed) throw Errno{error ? error : eio};
        return buffer;
    };
    p.libsystem("_readpassphrase", [read_passphrase](CpuState& s, GuestMemory& m) -> std::uint64_t {
        return read_passphrase(m, s.x[0], s.x[1], s.x[2], s.x[3]);
    }, 0);
    // char* getpass(const char* prompt): at most 128 characters, in a per-thread buffer.
    auto passwords = std::make_shared<ThreadBuffers>(process, 129);
    p.libsystem("_getpass", [read_passphrase, passwords](CpuState& s, GuestMemory& m) -> std::uint64_t {
        return read_passphrase(m, s.x[0], passwords->get(), 129, 0);
    }, 0);

    // ---- users and groups (pwcache) ----
    // user_from_uid(uid, nouser) / group_from_gid(gid, nogroup): the name; else NULL when
    // no* is set, or the number as text (per-thread buffer).
    auto numbers = std::make_shared<ThreadBuffers>(process, 16);
    for (const auto group : {false, true}) {
        p.libsystem(group ? "_group_from_gid" : "_user_from_uid", [p, numbers, group](CpuState& s, GuestMemory& m) -> std::uint64_t {
            const auto id = static_cast<std::uint32_t>(s.x[0]);
            if (const auto entry = p.call(libsystem_library, group ? "_getgrgid" : "_getpwuid", {id})) return m.read64(entry);
            if (s.x[1]) return 0;
            const auto buffer = numbers->get();
            put_string(m, buffer, std::to_string(id));
            return buffer;
        }, 0);
        // uid_from_user(name, uid_t*) / gid_from_group(name, gid_t*): 0, or -1 for an unknown name.
        p.libsystem(group ? "_gid_from_group" : "_uid_from_user", [p, group](CpuState& s, GuestMemory& m) -> std::uint64_t {
            const auto entry = p.call(libsystem_library, group ? "_getgrnam" : "_getpwnam", {s.x[0]});
            if (!entry) return static_cast<std::uint64_t>(-1);
            if (s.x[1]) m.write32(s.x[1], m.read32(entry + 16));   // pw_uid / gr_gid
            return 0;
        });
    }

    // ---- <execinfo.h> ----
    // void backtrace_symbols_fd(void* const* array, int size, int fd): backtrace_symbols' lines on fd.
    p.libsystem("_backtrace_symbols_fd", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto count = static_cast<std::int32_t>(s.x[1]);
        if (count <= 0) return 0;
        const auto lines = p.call(libsystem_library, "_backtrace_symbols", {s.x[0], static_cast<std::uint64_t>(count)});
        if (!lines) return 0;
        const auto newline = p.malloc(1);
        m.write8(newline, '\n');
        for (std::int32_t index = 0; index < count; ++index) {
            const auto line = m.read64(lines + static_cast<std::uint64_t>(index) * 8);
            if (!line) continue;
            const auto text = bounded_string(m, line, 4096);
            static_cast<void>(p.call(libsystem_library, "_write", {static_cast<std::uint32_t>(s.x[2]), line, text.size()}));
            static_cast<void>(p.call(libsystem_library, "_write", {static_cast<std::uint32_t>(s.x[2]), newline, 1}));
        }
        static_cast<void>(p.call(libsystem_library, "_free", {newline}));
        static_cast<void>(p.call(libsystem_library, "_free", {lines}));
        return 0;
    });

    // ---- I/O policies ----
    // getiopolicy_np(type, scope) / setiopolicy_np(type, scope, policy): IOPOL_SCOPE_PROCESS (0)
    // and IOPOL_SCOPE_DARWIN_BG (2) per process, IOPOL_SCOPE_THREAD (1) per thread; unset
    // policies read as 0 (IOPOL_DEFAULT). IOPOL_TYPE_DISK (0) takes IOPOL_DEFAULT ..
    // IOPOL_STANDARD (0..5); the vfs types (2..) take small flag values.
    struct Policies { std::mutex mutex; std::map<std::tuple<std::int32_t, std::int32_t, std::uint64_t>, std::int32_t> values; };
    auto policies = std::make_shared<Policies>();
    const auto policy_key = [&process](std::int32_t type, std::int32_t scope) {
        if (type < 0 || type == 1 || type > 15 || scope < 0 || scope > 2) throw Errno{einval};
        const auto thread = process.current_thread();
        return std::tuple{type, scope, scope == 1 && thread ? thread->identity : 0};
    };
    p.libsystem("_getiopolicy_np", [policies, policy_key](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto key = policy_key(static_cast<std::int32_t>(s.x[0]), static_cast<std::int32_t>(s.x[1]));
        std::lock_guard lock(policies->mutex);
        const auto found = policies->values.find(key);
        return found == policies->values.end() ? 0 : static_cast<std::uint32_t>(found->second);
    });
    p.libsystem("_setiopolicy_np", [policies, policy_key](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto type = static_cast<std::int32_t>(s.x[0]), policy = static_cast<std::int32_t>(s.x[2]);
        const auto key = policy_key(type, static_cast<std::int32_t>(s.x[1]));
        if (policy < 0 || policy > (type == 0 ? 5 : 7)) throw Errno{einval};
        std::lock_guard lock(policies->mutex);
        policies->values[key] = policy;
        return 0;
    });

    // int pthread_is_threaded_np(void): nonzero once the process has had a second thread (also one
    // that has ended).
    p.libsystem("_pthread_is_threaded_np", [&process](CpuState&, GuestMemory&) -> std::uint64_t {
        return process.threads_seen() > 1 ? 1 : 0;
    });

    // ---- fortified string functions ----
    p.libsystem("___chk_fail_overflow", [](CpuState&, GuestMemory&) -> std::uint64_t { buffer_overflow(); });
    // char* __stpcpy_chk(dst, src, dstlen)
    p.libsystem("___stpcpy_chk", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto bytes = m.read_string(s.x[1], 1, 1ULL << 30);
        if (bytes.size() + 1 > s.x[2]) buffer_overflow();
        m.write_bytes(s.x[0], bytes);
        m.write8(s.x[0] + bytes.size(), 0);
        return s.x[0] + bytes.size();
    }, 0);
    // char* __stpncpy_chk(dst, src, n, dstlen): stpncpy (NUL padding to n).
    p.libsystem("___stpncpy_chk", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (s.x[2] > s.x[3]) buffer_overflow();
        const auto bytes = m.read_string(s.x[1], 1, static_cast<std::size_t>(s.x[2]));
        m.write_bytes(s.x[0], bytes);
        if (bytes.size() < s.x[2]) m.fill_bytes(s.x[0] + bytes.size(), 0, s.x[2] - bytes.size());
        return s.x[0] + bytes.size();
    }, 0);
    // void* __memccpy_chk(dst, src, c, n, dstlen): memccpy; the bytes it copies must fit.
    p.libsystem("___memccpy_chk", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto c = static_cast<std::uint8_t>(s.x[2]);
        for (std::uint64_t index = 0; index < s.x[3]; ++index) {
            if (index >= s.x[4]) buffer_overflow();
            const auto value = m.read8(s.x[1] + index);
            m.write8(s.x[0] + index, value);
            if (value == c) return s.x[0] + index + 1;
        }
        return 0;
    }, 0);

    // const char* fmtcheck(const char* suspect, const char* default): suspect when the
    // arguments it consumes are a prefix of default's (same types), else default.
    p.libsystem("_fmtcheck", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[0]) return s.x[1];
        const auto suspect = format_arguments(bounded_string(m, s.x[0], 1 << 16));
        const auto fallback = format_arguments(bounded_string(m, s.x[1], 1 << 16));
        if (!suspect || !fallback || suspect->size() > fallback->size()) return s.x[1];
        return std::equal(suspect->begin(), suspect->end(), fallback->begin()) ? s.x[0] : s.x[1];
    }, 0);

    // ---- <ctype.h> out-of-line helpers ("C" locale) ----
    // __istype(c, mask) / __isctype(c, mask) (0 outside 0..255): whether c has any of mask's classes.
    p.libsystem("___istype", [p](CpuState& s, GuestMemory&) -> std::uint64_t {
        return p.call(libsystem_library, "___maskrune", {s.x[0] & 0xffffffffULL, s.x[1] & 0xffffffffULL}) ? 1 : 0;
    });
    p.libsystem("___isctype", [p](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto c = static_cast<std::int32_t>(s.x[0]);
        if (c < 0 || c > 255) return 0;
        return p.call(libsystem_library, "___maskrune", {static_cast<std::uint32_t>(c), s.x[1] & 0xffffffffULL}) ? 1 : 0;
    });
    p.libsystem("___tolower_l", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "___tolower", {s.x[0]}); });
    p.libsystem("___toupper_l", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "___toupper", {s.x[0]}); });
    // <xlocale/_ctype.h>'s ___tolower_l / ___toupper_l (C names with three underscores), which inline
    // tolower_l and toupper_l call for characters outside the ASCII table.
    p.libsystem("____tolower_l", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "___tolower", {s.x[0]}); });
    p.libsystem("____toupper_l", [p](CpuState& s, GuestMemory&) -> std::uint64_t { return p.call(libsystem_library, "___toupper", {s.x[0]}); });
    // bool _dyld_is_objc_constant(DyldObjCConstantKind, const void*): whether the address is one of the dyld
    // shared cache's prebuilt Objective-C constants (strings, classes, selectors). Alchemy loads no shared
    // cache, so none is; callers then treat the object as an ordinary one.
    p.libsystem("__dyld_is_objc_constant", [](CpuState&, GuestMemory&) -> std::uint64_t { return 0; }, 0);
    // int os_system_version_get_current_version(struct os_system_version_s {unsigned major, minor, patch;}*):
    // the macOS version every other interface reports; 0, or EINVAL for NULL.
    p.libsystem("_os_system_version_get_current_version", [](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (!s.x[0]) return einval;
        m.write32(s.x[0], static_cast<std::uint32_t>(macos_major));
        m.write32(s.x[0] + 4, static_cast<std::uint32_t>(macos_minor));
        m.write32(s.x[0] + 8, static_cast<std::uint32_t>(macos_patch));
        return 0;
    }, einval);
    // voucher_t voucher_adopt(voucher_t): makes the voucher (its reference passes to the thread) the calling
    // thread's and returns the one it replaces (the caller owns that reference). Nothing here makes vouchers
    // from Mach messages, so a thread's voucher is only what it adopted.
    struct Vouchers { std::mutex mutex; std::map<std::uint64_t, std::uint64_t> adopted; };
    auto vouchers = std::make_shared<Vouchers>();
    p.libsystem("_voucher_adopt", [&process, vouchers](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto thread = process.current_thread();
        const auto identity = thread ? thread->identity : 0;
        std::lock_guard lock(vouchers->mutex);
        auto& slot = vouchers->adopted[identity];
        return std::exchange(slot, s.x[0]);
    }, 0);
    // voucher_t voucher_copy(void) (and voucher_copy_without_importance): the calling thread's voucher, retained
    // (os_retain), or NULL when it adopted none: the Swift task runtime records it for each job it creates.
    for (const auto* name : {"_voucher_copy", "_voucher_copy_without_importance"})
        p.libsystem(name, [p, &process, vouchers](CpuState&, GuestMemory&) -> std::uint64_t {
            const auto thread = process.current_thread();
            const auto identity = thread ? thread->identity : 0;
            std::uint64_t voucher{};
            {
                std::lock_guard lock(vouchers->mutex);
                if (const auto found = vouchers->adopted.find(identity); found != vouchers->adopted.end()) voucher = found->second;
            }
            return voucher ? p.call(libsystem_library, "_os_retain", {voucher}) : 0;
        }, 0);
    // int getvfsbyname(const char* name, struct vfsconf* vfc): a file system type is configured when a mounted
    // volume has it (getfsstat). struct vfsconf: vfc_reserved1 @0, vfc_name[15] @4, vfc_typenum @20 (statfs's
    // f_type), vfc_refcount @24 (the volumes of that type), vfc_flags @28 (MNT_LOCAL), reserved @32 and @36.
    p.libsystem("_getvfsbyname", [p](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto name = bounded_string(m, s.x[0], 64);
        if (!s.x[1]) throw Errno{efault};
        constexpr std::uint64_t statfs_size = 2168;
        const auto count = p.call(libsystem_library, "_getfsstat", {0, 0, 2});
        if (count == UINT32_MAX || count == UINT64_MAX || !count) throw Errno{enoent};
        const auto buffer = p.malloc(count * statfs_size);
        const auto filled = p.call(libsystem_library, "_getfsstat", {buffer, count * statfs_size, 2});
        std::uint32_t references{}, flags{}, type{};
        for (std::uint64_t k = 0; filled <= count && k < filled; ++k) {
            const auto entry = buffer + k * statfs_size;
            if (bounded_string(m, entry + 72, 16) != name) continue;
            ++references;
            flags |= m.read32(entry + 64) & 0x1000U;
            type = m.read32(entry + 60);
        }
        p.call(libsystem_library, "_free", {buffer});
        if (!references || name.size() > 14) throw Errno{enoent};
        m.fill_bytes(s.x[1], 0, 40);
        m.write_bytes(s.x[1] + 4, std::span(reinterpret_cast<const std::uint8_t*>(name.data()), name.size()));
        m.write32(s.x[1] + 20, type);
        m.write32(s.x[1] + 24, references);
        m.write32(s.x[1] + 28, flags);
        return 0;
    });
    // struct tm* getdate(const char* string): the first DATEMSK template line strptime matches in full, with
    // POSIX's defaults for what the template leaves out (the current time; a time already past today means
    // tomorrow; a weekday alone means its next occurrence, today included; a month before the current one
    // means next year; a month without a day its first), normalized by mktime. Failures set getdate_err:
    // 1 no DATEMSK, 2 cannot open, 3 cannot stat, 4 not a regular file, 5 read error, 7 no template
    // matches, 8 invalid date. The result is per thread.
    const auto getdate_err = p.data(libsystem_library, "_getdate_err", 4);
    auto dates = std::make_shared<ThreadBuffers>(process, 64);
    p.libsystem("_getdate", [p, getdate_err, dates](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto fail = [&m, getdate_err](std::uint32_t code) -> std::uint64_t { m.write32(getdate_err, code); return 0; };
        if (!s.x[0]) return fail(8);
        const auto input = bounded_string(m, s.x[0], 1024);
        const auto guest_text = [&p, &m](std::string_view value) {
            const auto address = p.malloc(value.size() + 1);
            m.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
            m.write8(address + value.size(), 0);
            return address;
        };
        const auto key = guest_text("DATEMSK");
        const auto template_path = p.call(libsystem_library, "_getenv", {key});
        p.call(libsystem_library, "_free", {key});
        if (!template_path) return fail(1);
        const auto mode = guest_text("r");
        const auto file = p.call(libsystem_library, "_fopen", {template_path, mode});
        p.call(libsystem_library, "_free", {mode});
        if (!file) return fail(2);
        const auto status = p.malloc(144);
        const bool stat_ok = p.call(libsystem_library, "_fstat", {p.call(libsystem_library, "_fileno", {file}), status}) == 0;
        const auto file_mode = m.read32(status + 4) & 0xffffU;   // st_mode (16 bits)
        p.call(libsystem_library, "_free", {status});
        if (!stat_ok || (file_mode & 0170000) != 0100000) { p.call(libsystem_library, "_fclose", {file}); return fail(stat_ok ? 4 : 3); }
        // The current local time, for the defaults.
        const auto clock = p.malloc(8 + 64);
        m.write64(clock, p.call(libsystem_library, "_time", {0}));
        p.call(libsystem_library, "_localtime_r", {clock, clock + 8});
        std::array<std::int32_t, 9> now{};
        for (std::size_t k = 0; k < now.size(); ++k) now[k] = static_cast<std::int32_t>(m.read32(clock + 8 + k * 4));
        const auto line = p.malloc(16), result = dates->get();
        m.write64(line, 0); m.write64(line + 8, 0);
        constexpr std::int32_t unset = INT32_MIN;
        enum : std::size_t { sec, min, hour, mday, mon, year, wday };
        std::uint32_t outcome = 7;
        for (;;) {
            const auto length = p.call(libsystem_library, "_getline", {line, line + 8, file});
            if (length == UINT64_MAX) { if (p.call(libsystem_library, "_ferror", {file})) outcome = 5; break; }
            auto format = bounded_string(m, m.read64(line), 4096);
            while (!format.empty() && (format.back() == '\n' || format.back() == '\r')) format.pop_back();
            if (format.empty()) continue;
            const auto format_address = guest_text(format);
            m.fill_bytes(result, 0, 64);
            for (std::size_t k = 0; k < 8; ++k) m.write32(result + k * 4, static_cast<std::uint32_t>(unset));
            const auto end = p.call(libsystem_library, "_strptime", {s.x[0], format_address, result});
            p.call(libsystem_library, "_free", {format_address});
            if (!end) continue;
            if (input.find_first_not_of(" \t\n", static_cast<std::size_t>(end - s.x[0])) != std::string::npos) continue;
            std::array<std::int32_t, 8> tm{};
            for (std::size_t k = 0; k < tm.size(); ++k) tm[k] = static_cast<std::int32_t>(m.read32(result + k * 4));
            const bool has_time = tm[hour] != unset || tm[min] != unset || tm[sec] != unset;
            const bool has_date = tm[mday] != unset || tm[mon] != unset || tm[year] != unset;
            if (!has_time) { tm[hour] = now[hour]; tm[min] = now[min]; tm[sec] = now[sec]; }
            else {
                if (tm[hour] == unset) tm[hour] = now[hour];
                if (tm[min] == unset) tm[min] = 0;
                if (tm[sec] == unset) tm[sec] = 0;
            }
            if (!has_date && tm[wday] != unset) {
                tm[year] = now[year]; tm[mon] = now[mon];
                tm[mday] = now[mday] + (tm[wday] - now[wday] + 7) % 7;
            } else if (!has_date) {
                tm[year] = now[year]; tm[mon] = now[mon]; tm[mday] = now[mday];
                const auto given = (tm[hour] * 60 + tm[min]) * 60 + tm[sec], current = (now[hour] * 60 + now[min]) * 60 + now[sec];
                if (given < current) ++tm[mday];
            } else {
                const bool has_year = tm[year] != unset;
                if (!has_year) tm[year] = now[year];
                if (tm[mon] == unset) tm[mon] = now[mon];
                else if (!has_year && tm[mon] < now[mon]) ++tm[year];
                if (tm[mday] == unset) tm[mday] = 1;
            }
            for (std::size_t k = 0; k < 6; ++k) m.write32(result + k * 4, static_cast<std::uint32_t>(tm[k]));
            m.write32(result + 32, static_cast<std::uint32_t>(-1));   // tm_isdst: mktime decides
            outcome = p.call(libsystem_library, "_mktime", {result}) == UINT64_MAX ? 8 : 0;
            break;
        }
        p.call(libsystem_library, "_free", {m.read64(line)});
        p.call(libsystem_library, "_free", {line});
        p.call(libsystem_library, "_free", {clock});
        p.call(libsystem_library, "_fclose", {file});
        if (outcome) return fail(outcome);
        return result;
    }, 0);
    // ---- BSD <vis.h> encoding/decoding family ----
    {
        constexpr std::uint32_t kEnospc = 28;
        constexpr int kVisOctal = 0x0001, kVisCstyle = 0x0002, kVisSp = 0x0004, kVisTab = 0x0008,
                      kVisNl = 0x0010, kVisSafe = 0x0020, kVisNoslash = 0x0040, kVisHttp1808 = 0x0080,
                      kVisGlob = 0x0100, kVisMimeStyle = 0x0200, kVisShell = 0x2000, kVisNoLocale = 0x4000,
                      kVisDq = 0x8000, kVisAll = 0x10000, kUnvisEnd = 0x1000;
        const auto vis_encode_one = [](unsigned char c, int flag, unsigned char nextc, std::string_view extra) -> std::string {
            auto hex_digit = [](unsigned v) -> char { return static_cast<char>(v < 10 ? ('0' + v) : ('a' + v - 10)); };
            auto hex_upper = [](unsigned v) -> char { return static_cast<char>(v < 10 ? ('0' + v) : ('A' + v - 10)); };
            const bool is_extra = extra.find(static_cast<char>(c)) != std::string_view::npos;
            if (flag & kVisHttp1808) {
                const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                                std::string_view("$-_.+!*'(),").find(static_cast<char>(c)) != std::string_view::npos;
                if (!ok || is_extra || (flag & kVisAll)) {
                    return std::string{'%', hex_digit(c >> 4), hex_digit(c & 0x0f)};
                }
                return std::string(1, static_cast<char>(c));
            }
            if (flag & kVisMimeStyle) {
                const bool ok = (c >= 33 && c <= 126 && c != '=' && c != '\\') ||
                                ((c == ' ' || c == '\t') && nextc != '\n' && nextc != '\r');
                if (!ok || is_extra || (flag & kVisAll)) {
                    return std::string{'=', hex_upper(c >> 4), hex_upper(c & 0x0f)};
                }
                return std::string(1, static_cast<char>(c));
            }
            const bool is_graph = (c >= 33 && c <= 126);
            const bool need_glob = (flag & kVisGlob) && (c == '*' || c == '?' || c == '[' || c == '#');
            const bool need_shell = (flag & kVisShell) &&
                std::string_view("'\";`&<>|(){}]%$!^~").find(static_cast<char>(c)) != std::string_view::npos;
            const bool need_dq = (flag & kVisDq) && (c == '"');
            const bool is_safe_pass = (flag & kVisSafe) && (c == '\b' || c == '\a' || c == '\r');
            const bool is_white_pass = (c == ' ' && !(flag & kVisSp)) ||
                                       (c == '\t' && !(flag & kVisTab)) ||
                                       (c == '\n' && !(flag & kVisNl));
            if (!(flag & kVisAll) && !is_extra && !need_glob && !need_shell && !need_dq &&
                ((is_graph && c != '\\') || is_white_pass || is_safe_pass)) {
                return std::string(1, static_cast<char>(c));
            }
            if (c == '\\' && !(flag & kVisAll) && !is_extra) {
                return (flag & kVisNoslash) ? std::string("\\") : std::string("\\\\");
            }
            if (flag & kVisCstyle) {
                switch (c) {
                case '\n': return "\\n";
                case '\r': return "\\r";
                case '\b': return "\\b";
                case '\a': return "\\a";
                case '\v': return "\\v";
                case '\t': return "\\t";
                case '\f': return "\\f";
                case ' ': return "\\s";
                case '\0':
                    if (nextc < '0' || nextc > '7') return "\\0";
                    return "\\000";
                default: break;
                }
            }
            if ((flag & kVisOctal) || is_extra || is_graph || c == ' ' || c == '\t' || c == '\n') {
                return std::string{'\\', static_cast<char>('0' + ((c >> 6) & 7)),
                                   static_cast<char>('0' + ((c >> 3) & 7)),
                                   static_cast<char>('0' + (c & 7))};
            }
            std::string out;
            unsigned char ch = c;
            if (ch & 0x80) {
                out += flag & kVisNoslash ? "M" : "\\M";
                ch &= 0x7f;
                if (ch < 32 || ch == 127) {
                    out += '^';
                    out += static_cast<char>(ch == 127 ? '?' : (ch + '@'));
                } else {
                    out += '-';
                    out += static_cast<char>(ch);
                }
                return out;
            }
            out += flag & kVisNoslash ? "^" : "\\^";
            out += static_cast<char>(ch == 127 ? '?' : (ch + '@'));
            return out;
        };

        const auto write_vis = [](GuestMemory& m, std::uint64_t dst, std::uint64_t limit, const std::string& value) {
            if (!dst) throw Errno{einval};
            if (value.size() >= limit) throw Errno{kEnospc};
            if (value.size() > UINT64_MAX - dst) throw Errno{efault};
            m.write_bytes(dst, std::span(reinterpret_cast<const std::uint8_t*>(value.c_str()), value.size() + 1));
        };
        // The character interfaces return the address of the terminating NUL.
        const auto add_vis = [&](const char* name, bool bounded, bool extra_chars) {
            p.libsystem(name, [=](CpuState& s, GuestMemory& m) -> std::uint64_t {
                const unsigned i = bounded ? 2 : 1;
                const auto extra = extra_chars && s.x[i + 3] ? guest_string(m, s.x[i + 3]) : std::string{};
                const auto encoded = vis_encode_one(static_cast<unsigned char>(s.x[i]),
                    static_cast<int>(s.x[i + 1]), static_cast<unsigned char>(s.x[i + 2]), extra);
                write_vis(m, s.x[0], bounded ? s.x[1] : UINT64_MAX, encoded);
                return s.x[0] + encoded.size();
            }, 0);
        };
        add_vis("_vis", false, false);
        add_vis("_nvis", true, false);
        add_vis("_svis", false, true);
        add_vis("_snvis", true, true);

        const auto encode_vis = [vis_encode_one, p](std::string_view src, int flag, std::string_view extra,
                                                     bool byte_mode = false) {
            std::string out;
            out.reserve(src.size() * 2);
            std::optional<bool> utf8;
            if (byte_mode) utf8 = false;
            for (std::size_t i = 0; i < src.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(src[i]);
                if (c >= 0x80 && !(flag & (kVisNoLocale | kVisHttp1808 | kVisMimeStyle | kVisAll))) {
                    if (!utf8.has_value()) utf8 = p.call(libsystem_library, "____mb_cur_max", {}) > 1;
                    if (*utf8) {
                        const auto remaining = std::string_view(src).substr(i);
                        const auto n = vis_utf8_length(remaining);
                        if (n && extra.find(remaining.substr(0, n)) == std::string_view::npos) {
                            out.append(src, i, n);
                            i += n - 1;
                            continue;
                        }
                    }
                }
                const unsigned char nextc = (i + 1 < src.size()) ? static_cast<unsigned char>(src[i + 1]) : 0;
                out += vis_encode_one(c, flag, nextc, extra);
            }
            return out;
        };

        p.libsystem("_stravis", [=](CpuState& s, GuestMemory& m) -> std::uint64_t {
            if (!s.x[0]) throw Errno{einval};
            m.write64(s.x[0], 0);
            const auto src = s.x[1] ? guest_string(m, s.x[1], 1024 * 1024) : std::string{};
            const auto out = encode_vis(src, static_cast<int>(s.x[2]), {});
            const auto dst = p.malloc(out.size() + 1);
            write_vis(m, dst, out.size() + 1, out);
            m.write64(s.x[0], dst);
            return out.size();
        });

        // Darwin orders the optional bound immediately after dst. The x
        // variants take a binary length, including any embedded zero bytes.
        const auto add_string_vis = [&](const char* name, bool bounded, bool binary, bool extra_chars, bool conversion = false) {
            p.libsystem(name, [=](CpuState& s, GuestMemory& m) -> std::uint64_t {
                if (!s.x[0]) throw Errno{einval};
                unsigned index = bounded ? 2 : 1;
                const auto input = s.x[index++];
                std::string src;
                if (binary) {
                    const auto size = s.x[index++];
                    if (size > INT_MAX / 4) throw Errno{84}; // EOVERFLOW
                    if (size && !input) throw Errno{efault};
                    if (bounded && size >= s.x[1]) throw Errno{kEnospc};
                    src.resize(static_cast<std::size_t>(size));
                    if (size) m.read_bytes(input, std::span(reinterpret_cast<std::uint8_t*>(src.data()), src.size()));
                } else if (input) src = guest_string(m, input, 1024 * 1024);
                const auto flags = static_cast<int>(s.x[index++]);
                const auto extra_addr = extra_chars ? s.x[index++] : 0;
                const auto extra = extra_addr ? guest_string(m, extra_addr) : std::string{};
                const auto error = conversion ? s.x[index] : 0;
                const bool bytes = (flags & kVisNoLocale) || (error && m.read32(error));
                const auto out = encode_vis(src, flags, extra, bytes);
                write_vis(m, s.x[0], bounded ? s.x[1] : UINT64_MAX, out);
                // Darwin accepts an existing conversion error as a request for byte mode
                // and reports byte mode to the caller when VIS_NOLOCALE was requested.
                if (error && (flags & kVisNoLocale)) m.write32(error, 1);
                return out.size();
            });
        };
        add_string_vis("_strvis", false, false, false);
        add_string_vis("_strnvis", true, false, false);
        add_string_vis("_strvisx", false, true, false);
        add_string_vis("_strnvisx", true, true, false);
        add_string_vis("_strsvis", false, false, true);
        add_string_vis("_strsnvis", true, false, true);
        add_string_vis("_strsvisx", false, true, true);
        add_string_vis("_strsnvisx", true, true, true);
        add_string_vis("_strenvisx", true, true, false, true);
        add_string_vis("_strsenvisx", true, true, true, true);

        // Stateful BSD unvis(char* cp, int c, int* astate, int flag)
        const auto unvis_step = [](unsigned char& out, int c, int& astate, int flag) -> int {
            constexpr int kUnvisValid = 1, kUnvisValidPush = 2, kUnvisNoChar = 3, kUnvisSynBad = -1;
            constexpr int kVisNoEscape = 0x0800;
            constexpr int kSGround = 0, kSStart = 1, kSMeta = 2, kSMeta1 = 3, kSCtrl = 4, kSOctal2 = 5, kSOctal3 = 6,
                          kSHex1 = 7, kSHex2 = 8, kSMime1 = 9, kSMime2 = 10, kSEatCr = 11,
                          kSCstyleHex1 = 12;
            const auto hex_val = [](int ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            const int state = astate & 0xff;
            if (flag & kUnvisEnd) {
                if (state == kSOctal2 || state == kSOctal3 || state == kSHex2) { astate = kSGround; return kUnvisValid; }
                return state == kSGround ? kUnvisNoChar : kUnvisSynBad;
            }
            const unsigned char uc = static_cast<unsigned char>(c);
            switch (state) {
            case kSGround:
                out = 0;
                if (uc == '\\' && !(flag & kVisNoEscape)) { astate = kSStart; return kUnvisNoChar; }
                if ((flag & kVisHttp1808) && uc == '%') { astate = kSHex1; return kUnvisNoChar; }
                if ((flag & kVisMimeStyle) && uc == '=') { astate = kSMime1; return kUnvisNoChar; }
                out = uc;
                return kUnvisValid;
            case kSStart:
                switch (uc) {
                case '\\': out = '\\'; astate = kSGround; return kUnvisValid;
                case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
                    out = static_cast<unsigned char>(uc - '0'); astate = kSOctal2; return kUnvisNoChar;
                case 'M': out = 0x80; astate = kSMeta; return kUnvisNoChar;
                case '^': out = 0; astate = kSCtrl; return kUnvisNoChar;
                case 'n': out = '\n'; astate = kSGround; return kUnvisValid;
                case 'r': out = '\r'; astate = kSGround; return kUnvisValid;
                case 'b': out = '\b'; astate = kSGround; return kUnvisValid;
                case 'a': out = '\a'; astate = kSGround; return kUnvisValid;
                case 'v': out = '\v'; astate = kSGround; return kUnvisValid;
                case 't': out = '\t'; astate = kSGround; return kUnvisValid;
                case 'f': out = '\f'; astate = kSGround; return kUnvisValid;
                case 's': out = ' '; astate = kSGround; return kUnvisValid;
                case 'E': out = 0x1b; astate = kSGround; return kUnvisValid;
                case 'x': astate = kSCstyleHex1; return kUnvisNoChar;
                case '\n': case '$': astate = kSGround; return kUnvisNoChar;
                default:
                    astate = kSGround;
                    if (uc < 33 || uc > 126) return kUnvisSynBad;
                    out = uc;
                    return kUnvisValid;
                }
            case kSMeta:
                if (uc == '-') { astate = kSMeta1; return kUnvisNoChar; }
                if (uc == '^') { astate = kSCtrl; return kUnvisNoChar; }
                astate = kSGround; return kUnvisSynBad;
            case kSMeta1:
                out = static_cast<unsigned char>(out | uc);
                astate = kSGround;
                return kUnvisValid;
            case kSCtrl:
                if (uc == '?') out = static_cast<unsigned char>(out | 0x7f);
                else out = static_cast<unsigned char>(out | (uc & 0x1f));
                astate = kSGround;
                return kUnvisValid;
            case kSOctal2:
                if (uc >= '0' && uc <= '7') {
                    out = static_cast<unsigned char>((out << 3) | (uc - '0'));
                    astate = kSOctal3;
                    return kUnvisNoChar;
                }
                astate = kSGround;
                return kUnvisValidPush;
            case kSOctal3:
                astate = kSGround;
                if (uc >= '0' && uc <= '7') {
                    out = static_cast<unsigned char>((out << 3) | (uc - '0'));
                    return kUnvisValid;
                }
                return kUnvisValidPush;
            case kSCstyleHex1:
            case kSHex1:
                if (const int v = hex_val(uc); v >= 0) { out = static_cast<unsigned char>(v); astate = kSHex2; return kUnvisNoChar; }
                astate = kSGround;
                return state == kSCstyleHex1 ? kUnvisSynBad : kUnvisValidPush;
            case kSHex2:
                astate = kSGround;
                if (const int v = hex_val(uc); v >= 0) { out = static_cast<unsigned char>((out << 4) | v); return kUnvisValid; }
                return kUnvisValidPush;
            case kSMime1:
                if (uc == '\n' || uc == '\r') { astate = kSEatCr; return kUnvisNoChar; }
                if (const int v = hex_val(uc); v >= 0 && uc <= 'F') { out = static_cast<unsigned char>(v << 4); astate = kSMime2; return kUnvisNoChar; }
                astate = kSGround; return kUnvisSynBad;
            case kSMime2:
                astate = kSGround;
                if (const int v = hex_val(uc); v >= 0 && uc <= 'F') { out = static_cast<unsigned char>(out | v); return kUnvisValid; }
                return kUnvisSynBad;
            case kSEatCr:
                if (uc == '\n' || uc == '\r') return kUnvisNoChar;
                if (uc == '=') { astate = kSMime1; return kUnvisNoChar; }
                astate = kSGround;
                out = uc;
                return kUnvisValid;
            default:
                astate = kSGround;
                return kUnvisSynBad;
            }
        };

        p.libsystem("_unvis", [unvis_step](CpuState& s, GuestMemory& m) -> std::uint64_t {
            if (!s.x[0] || !s.x[2]) throw Errno{einval};
            unsigned char out = m.read8(s.x[0]);
            int state = static_cast<int>(m.read32(s.x[2]));
            const int rc = unvis_step(out, static_cast<int>(s.x[1]), state, static_cast<int>(s.x[3]));
            m.write8(s.x[0], out);
            m.write32(s.x[2], static_cast<std::uint32_t>(state));
            return static_cast<std::uint64_t>(static_cast<std::int64_t>(rc));
        });

        const auto run_strunvis = [unvis_step, write_vis](GuestMemory& m, std::uint64_t dst, std::size_t dlen,
            bool bounded_dst, std::uint64_t src_addr, int flag) -> std::uint64_t {
            if (!dst || !src_addr) throw Errno{einval};
            const auto src = guest_string(m, src_addr, 1024 * 1024);
            std::string out;
            out.reserve(src.size());
            int state = 0;
            unsigned char ch = 0;
            std::size_t i = 0;
            while (i < src.size()) {
                const int rc = unvis_step(ch, static_cast<unsigned char>(src[i]), state, flag);
                if (rc == 1) { out.push_back(static_cast<char>(ch)); ++i; }
                else if (rc == 2) { out.push_back(static_cast<char>(ch)); } // push back src[i]
                else if (rc == 0 || rc == 3) { ++i; }
                else { throw Errno{einval}; }
            }
            // Only a completed trailing octal or hex escape contributes a final byte.
            if (unvis_step(ch, 0, state, kUnvisEnd) == 1) out.push_back(static_cast<char>(ch));
            write_vis(m, dst, bounded_dst ? dlen : UINT64_MAX, out);
            return static_cast<std::uint64_t>(out.size());
        };

        p.libsystem("_strunvis", [run_strunvis](CpuState& s, GuestMemory& m) -> std::uint64_t {
            return run_strunvis(m, s.x[0], 0, false, s.x[1], 0);
        });
        p.libsystem("_strunvisx", [run_strunvis](CpuState& s, GuestMemory& m) -> std::uint64_t {
            return run_strunvis(m, s.x[0], 0, false, s.x[1], static_cast<int>(s.x[2]));
        });
        p.libsystem("_strnunvis", [run_strunvis](CpuState& s, GuestMemory& m) -> std::uint64_t {
            return run_strunvis(m, s.x[0], static_cast<std::size_t>(s.x[1]), true, s.x[2], 0);
        });
        p.libsystem("_strnunvisx", [run_strunvis](CpuState& s, GuestMemory& m) -> std::uint64_t {
            return run_strunvis(m, s.x[0], static_cast<std::size_t>(s.x[1]), true, s.x[2], static_cast<int>(s.x[3]));
        });
    }

    // _RuneLocale* _CurrentRuneLocale: the C locale's table.
    if (const auto rune = process.resolve(libsystem_library, "__DefaultRuneLocale")) {
        std::array<std::uint8_t, 8> pointer{};
        for (unsigned index = 0; index < 8; ++index) pointer[index] = static_cast<std::uint8_t>(rune->address >> (8 * index));
        static_cast<void>(p.data(libsystem_library, "__CurrentRuneLocale", 8, pointer));
    }
}

} // namespace alchemy::export_fill
