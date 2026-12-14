// Linux host backend, area "sections".
//
// A section is a descriptor: a memfd, a file opened for its pages, or a
// POSIX shared memory object for named ones ("/alchemy.<uid>.<name>" in
// /dev/shm). Sections reach fx as the same descriptors (fx/host/linux/vm.cpp
// uses the same descriptor + 1 encoding).
#include "alchemy/host/linux/linux.hpp"
#include "alchemy/host/sections.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <climits>
#include <map>
#include <mutex>
#include <optional>

namespace alchemy::host::sections {

namespace {

using linux_backend::fd_of;
using linux_backend::handle_of;
using linux_backend::last_error;
constexpr int fixed_seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;

std::mutex g_lock;
std::map<std::uintptr_t, std::size_t>& views() {
    static auto* map = new std::map<std::uintptr_t, std::size_t>;
    return *map;
}

std::string shm_name(std::string_view name) {
    std::string result = "/alchemy." + std::to_string(getuid()) + ".";
    for (const char c : name) result += c == '/' ? '_' : c;
    return result;
}

// Unlike a Windows section, a POSIX shared memory name survives the last
// close. Each opener holds a shared flock for the life of its open file
// description, including dup and inherited handles. Serialize name changes
// and the first lock acquisition so nobody can mistake an opening or
// partially sized section for a stale one. No process owns this registry
// lock while using the section.
struct Registry {
    static const char* name() {
        static const auto* path = new std::string("/alchemy.sections." + std::to_string(getuid()));
        return path->c_str();
    }
    int fd = shm_open(name(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    bool locked{};
    bool lock() {
        if (fd < 0) return false;
        while (flock(fd, LOCK_EX) != 0) if (errno != EINTR) return false;
        locked = true;
        return true;
    }
    ~Registry() {
        // A concurrently spawned child can be suspended between fork and
        // exec with a copy of this description. Do not leave it holding the
        // registry lock while its parent prepares more handles for it.
        if (locked) {
            while (flock(fd, LOCK_UN) != 0 && errno == EINTR) {}
        }
        if (fd >= 0) ::close(fd);
    }
};

std::map<int, std::string>& names() {
    static auto* table = new std::map<int, std::string>;
    return *table;
}

std::optional<std::string> name_of(Handle section) {
    const int fd = fd_of(section);
    {
        std::lock_guard guard(g_lock);
        const auto found = names().find(fd);
        if (found != names().end()) return found->second;
    }
    // An fd received over SCM_RIGHTS or inherited at exec still holds its
    // lock, but is absent from this process's table. Check inode identity
    // before treating even a matching basename as a shared memory object.
    const auto path = "/proc/self/fd/" + std::to_string(fd);
    char buffer[512];
    const auto count = readlink(path.c_str(), buffer, sizeof(buffer));
    if (count <= 0 || static_cast<std::size_t>(count) == sizeof(buffer)) return std::nullopt;
    const std::string_view target(buffer, static_cast<std::size_t>(count));
    const auto slash = target.rfind('/');
    if (slash == target.npos || !target.substr(slash).starts_with(shm_name(""))) return std::nullopt;
    const std::string object(target.substr(slash));
    const int probe = shm_open(object.c_str(), O_RDONLY | O_CLOEXEC, 0600);
    if (probe < 0) return std::nullopt;
    const bool match = same(handle_of(probe), section);
    ::close(probe);
    if (!match) return std::nullopt;
    return object;
}

Result<Named> open_section(std::string_view name, std::optional<std::uint64_t> size, bool writable) {
    const auto object = shm_name(name);
    Registry registry;
    if (!registry.lock()) return last_error();
    int fd = shm_open(object.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC, 0600);
    OwnedHandle handle(handle_of(fd));
    if (fd < 0) {
        if (errno != ENOENT) return last_error();
    } else if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        // A killed process, an inherited descriptor or a view can outlive
        // the tracked handles. Reclaim its name on the first later lookup.
        if (shm_unlink(object.c_str()) != 0) return last_error();
        handle.reset();
    } else if (errno != EWOULDBLOCK) return last_error();

    const bool created = !handle;
    if (created) {
        if (!size) return Error::not_found;
        fd = shm_open(object.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return last_error();
        handle.reset(handle_of(fd));
        if (ftruncate(fd, static_cast<off_t>(*size)) != 0) {
            const auto error = last_error();
            shm_unlink(object.c_str());
            return error;
        }
    }
    if (flock(fd, LOCK_SH | LOCK_NB) != 0) return last_error();
    std::lock_guard guard(g_lock);
    names().emplace(fd, object);
    return Named{handle.release(), created};
}

Result<int> reopen_or_dup(int src_fd, bool writable) {
    const int flags = fcntl(src_fd, F_GETFL);
    if (flags < 0) return last_error();
    const int access = flags & O_ACCMODE;
    if (writable && access != O_RDWR) return Error::access_denied;
    if (!writable && access == O_WRONLY) return Error::access_denied;
    const auto path = "/proc/self/fd/" + std::to_string(src_fd);
    int fd = ::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0 && errno == EACCES) {
        // An inode with restrictive mode bits (e.g. shm_open(..., 0)) rejects
        // /proc/self/fd reopen even though the caller already holds an open fd
        // with sufficient access; duplicate the existing descriptor instead.
        fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
    }
    if (fd < 0) return last_error();
    return fd;
}

} // namespace

Result<Handle> create_section(std::uint64_t size, bool inheritable) {
    int fd = memfd_create("alchemy-section", MFD_CLOEXEC);
    if (fd < 0) return last_error();
    // An inheritable section's number is embedded in the command line.
    // It must survive the child's standard-stream remap unchanged.
    if (inheritable && fd < 3) {
        const OwnedHandle original(handle_of(fd));
        fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) return last_error();
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        const auto error = last_error();
        ::close(fd);
        return error;
    }
    return handle_of(fd);
}

Result<Handle> create_fixed_anonymous(std::uint64_t size) {
    if (!size || (size & 4095) || size > INT64_MAX) return Error::invalid_argument;
    const int fd = memfd_create("alchemy-fixed", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return last_error();
    OwnedHandle section(handle_of(fd));
    if (ftruncate(fd, static_cast<off_t>(size)) != 0 || fcntl(fd, F_ADD_SEALS, fixed_seals) < 0)
        return last_error();
    // Duplicates for inheritance cannot occupy vacant standard slots.
    if (fd < 3) return host::duplicate(section.get());
    return section.release();
}

bool is_fixed_anonymous(Handle section, std::uint64_t size) noexcept {
    if (!section || section.value > static_cast<std::uintptr_t>(INT_MAX) ||
        !size || (size & 4095) || size > INT64_MAX) return false;
    const int fd = fd_of(section);
    // mmap accepts lengths beyond EOF. Check the extent only after ruling
    // out both ordinary files and later truncation by another process.
    const int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & fixed_seals) != fixed_seals) return false;
    struct stat status {};
    return fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && !status.st_nlink &&
           status.st_size == static_cast<off_t>(size);
}

Result<Handle> create_file_section(Handle file, bool writable) {
    // The file's own pages: a descriptor of the file, opened as the section
    // needs it.
    const auto fd = reopen_or_dup(fd_of(file), writable);
    if (!fd) return fd.error();
    return handle_of(*fd);
}

Result<std::uintptr_t> map(Handle section, std::uint64_t offset, std::size_t size, bool writable) {
    if (size == 0) {   // the rest of the section, as MapViewOfFile maps it (a child's inherited section)
        struct stat status {};
        if (fstat(fd_of(section), &status) != 0) return last_error();
        if (status.st_size <= 0 || offset >= static_cast<std::uint64_t>(status.st_size)) return Error::invalid_argument;
        size = static_cast<std::size_t>(static_cast<std::uint64_t>(status.st_size) - offset);
    }
    void* view = mmap(nullptr, size, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED, fd_of(section),
                      static_cast<off_t>(offset));
    if (view == MAP_FAILED) return last_error();
    const auto address = reinterpret_cast<std::uintptr_t>(view);
    std::lock_guard guard(g_lock);
    views()[address] = size;
    return address;
}

Status unmap(std::uintptr_t address) {
    std::size_t size = 0;
    {
        std::lock_guard guard(g_lock);
        const auto it = views().find(address);
        if (it == views().end()) return Error::invalid_argument;
        size = it->second;
        views().erase(it);
    }
    if (munmap(reinterpret_cast<void*>(address), size) != 0) return last_error();
    return {};
}

bool same(Handle first, Handle second) noexcept {
    struct stat a {}, b {};
    return fstat(fd_of(first), &a) == 0 && fstat(fd_of(second), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// The section reopened (read-only when not `writable`, so it cannot be mapped
// writable there), for this process or handed to another one's descriptor
// broker (fd_broker.cpp).
Result<std::uint64_t> duplicate_into(Handle section, std::uint32_t target_pid, bool writable) {
    // Identify an inherited name before the copy takes the last available fd.
    const auto object = name_of(section);
    const auto opened = reopen_or_dup(fd_of(section), writable);
    if (!opened) return opened.error();
    const int fd = *opened;
    OwnedHandle copy(handle_of(fd));
    const bool local = target_pid == 0 || target_pid == static_cast<std::uint32_t>(getpid());
    if (object) {
        // Reopening via /proc creates a new open file description.
        // SCM_RIGHTS carries its lock with it into the receiving process.
        if (flock(fd, LOCK_SH | LOCK_NB) != 0) return last_error();
        if (local) {
            std::lock_guard guard(g_lock);
            names().emplace(fd, *object);
        }
    }
    if (local) return copy.release().value;
    const auto remote = linux_backend::send_descriptor(fd, target_pid);
    if (!remote) return remote.error();
    return handle_of(*remote).value;
}

Status flush(std::uintptr_t address, std::size_t size) {
    const auto page = address & ~std::uintptr_t{0xfff};
    if (msync(reinterpret_cast<void*>(page), size + (address - page), MS_SYNC) != 0) return last_error();
    return {};
}

Result<Named> open_named(std::string_view name, std::uint64_t size) {
    return open_section(name, size, true);
}

Result<Handle> open_existing(std::string_view name, bool writable) {
    const auto section = open_section(name, std::nullopt, writable);
    if (!section) return section.error();
    return section->handle;
}

} // namespace alchemy::host::sections

namespace alchemy::host::linux_backend {

void remember_section_duplicate(int source, int duplicate) {
    std::lock_guard guard(sections::g_lock);
    const auto found = sections::names().find(source);
    if (found != sections::names().end()) sections::names().emplace(duplicate, found->second);
}

bool close_named_section(int fd) noexcept {
    std::string object;
    {
        std::lock_guard guard(sections::g_lock);
        auto entry = sections::names().extract(fd);
        if (!entry) return false;
        object = std::move(entry.mapped());
    }
    sections::Registry registry;
    const bool locked = registry.lock();
    ::close(fd);
    if (!locked) return true; // a later lookup will reclaim an abandoned name
    // Probe with a separate open description. Converting our own lock to
    // exclusive would succeed even if a child still held a dup of it.
    const int probe = shm_open(object.c_str(), O_RDONLY | O_CLOEXEC, 0600);
    if (probe >= 0) {
        if (flock(probe, LOCK_EX | LOCK_NB) == 0) shm_unlink(object.c_str());
        ::close(probe);
    }
    return true;
}

} // namespace alchemy::host::linux_backend
