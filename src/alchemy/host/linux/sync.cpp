// Linux host backend, area "sync".
//
// Events and unnamed semaphores are eventfds, processes are pidfds.
// wait_any polls them and, for the kinds a wait
// consumes (auto-reset events, semaphores), takes the signal with a
// non-blocking read; a waiter that loses that race polls again.
//
// Mutexes are robust pthread mutexes, shared through a mapping for named
// objects. Owner exit hands the lock to the next waiter even when a guest
// is killed before it can unlock. A lone indefinite wait blocks in pthread.
//
// Named semaphores (shared by name between this user's
// processes) are FIFOs in $XDG_RUNTIME_DIR/alchemy-sync (else
// /tmp/alchemy-sync.<uid>): the count is the bytes waiting in the FIFO, a
// wait reads one, a release writes them. Every process that has one open
// holds it read-write, so a FIFO nobody holds (whose bytes are gone) is
// recognised and made afresh. A named semaphore's maximum is in a ".max" file
// beside it.
#include "alchemy/host/linux/linux.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/time.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace alchemy::host::sync {

namespace {

using linux_backend::fd_of;
using linux_backend::handle_of;
using linux_backend::last_error;

enum class Kind : std::uint8_t { manual_event, auto_event, mutex, semaphore };

struct MutexImage {
    std::uint32_t ready;
    pthread_mutex_t lock;
};

struct MutexView {
    dev_t device{};
    ino_t inode{};
    MutexImage* image{};
    ~MutexView() { if (image) munmap(image, sizeof(MutexImage)); }
};

struct Object {
    Kind kind{};
    bool fifo{};                 // a named semaphore: one byte per count
    std::shared_ptr<MutexView> mutex;
    std::uint32_t count{};       // an unnamed semaphore's count
    std::uint32_t maximum{};     // a semaphore's maximum (0: none)
};

std::mutex g_lock;
std::map<int, Object>& kinds() {
    static auto* map = new std::map<int, Object>;
    return *map;
}

std::optional<Object> object_of(int fd) {
    std::lock_guard guard(g_lock);
    const auto it = kinds().find(fd);
    if (it == kinds().end()) return std::nullopt;
    return it->second;
}

Result<Handle> make(Kind kind, unsigned initial, std::uint32_t maximum = 0) {
    const int flags = EFD_CLOEXEC | EFD_NONBLOCK | (kind == Kind::semaphore ? EFD_SEMAPHORE : 0);
    const int fd = eventfd(initial, flags);
    if (fd < 0) return last_error();
    std::lock_guard guard(g_lock);
    kinds()[fd] = Object{kind, false, {}, static_cast<std::uint32_t>(initial), maximum};
    return handle_of(fd);
}

// Takes the signal of a consuming object; false if another waiter got it first.
bool take(int fd) {
    const auto object = object_of(fd);
    if (!object || object->kind == Kind::manual_event) return true;
    bool taken = false;
    if (object->fifo) {
        char token = 0;
        taken = ::read(fd, &token, 1) == 1;
    } else {
        std::uint64_t value = 0;
        taken = ::read(fd, &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value));
    }
    if (taken) {
        std::lock_guard guard(g_lock);
        if (auto it = kinds().find(fd); it != kinds().end()) {
            if (it->second.kind == Kind::semaphore && !it->second.fifo && it->second.count) --it->second.count;
        }
    }
    return taken;
}

Status signal(Handle object, std::uint64_t count) {
    if (::write(fd_of(object), &count, sizeof(count)) != static_cast<ssize_t>(sizeof(count))) return last_error();
    return {};
}

Status put_tokens(int fd, std::uint32_t count) {
    const std::string tokens(count, '\x01');
    if (::write(fd, tokens.data(), tokens.size()) != static_cast<ssize_t>(tokens.size())) return last_error();
    return {};
}

std::string sync_directory() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string directory = runtime && *runtime ? std::string(runtime) + "/alchemy-sync" : "/tmp/alchemy-sync." + std::to_string(getuid());
    mkdir(directory.c_str(), 0700);
    return directory;
}

std::string fifo_path(std::string_view name) {
    std::string file;
    for (const char c : name) file += (c == '/' || c == '\\') ? '_' : c;
    return sync_directory() + "/" + file;
}

// flock serializes initialization only. Publish the marker last so a
// creator that exits during initialization leaves a retryable image.
Status initialize_mutex(MutexView& view, int fd, bool named) {
    if (named && ftruncate(fd, sizeof(MutexImage)) != 0) return last_error();
    void* memory = mmap(nullptr, sizeof(MutexImage), PROT_READ | PROT_WRITE,
                        named ? MAP_SHARED : MAP_ANONYMOUS | MAP_PRIVATE, named ? fd : -1, 0);
    if (memory == MAP_FAILED) return last_error();
    view.image = static_cast<MutexImage*>(memory);
    if (view.image->ready) return {};
    pthread_mutexattr_t attributes;
    int error = pthread_mutexattr_init(&attributes);
    if (error) return linux_backend::error(error);
    if (named) error = pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (!error) error = pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    if (!error) error = pthread_mutex_init(&view.image->lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    if (error) return linux_backend::error(error);
    view.image->ready = 1;
    return {};
}

Status acquire(MutexView& view, bool block) {
    auto* lock = &view.image->lock;
    int error = block ? pthread_mutex_lock(lock) : pthread_mutex_trylock(lock);
    if (error == EBUSY) return Error::timed_out;
    if (error == EOWNERDEAD) {
        // As with WAIT_ABANDONED, the caller now owns the mutex.
        error = pthread_mutex_consistent(lock);
        if (error) pthread_mutex_unlock(lock);
    }
    return error ? Status(linux_backend::error(error)) : Status{};
}

// Opens the named FIFO read-write; `created` says whether this call made it
// (a FIFO nobody held counts as made afresh). Error::not_found when it does
// not exist and `create` is false; Error::exists for an exclusive create of
// one in use.
Result<int> open_named(std::string_view name, bool create, bool exclusive, bool& created) {
    const auto path = fifo_path(name);
    created = false;
    // A FIFO with no reader is stale: its bytes went with its last holder.
    // Keep the probe until our reader is attached. Closing it before the
    // second open can lose every token when the previous holder also exits.
    const int probe = ::open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (probe < 0 && errno != ENOENT && errno != ENXIO) return last_error();
    OwnedHandle keep_alive(handle_of(probe));
    const bool live = probe >= 0;
    if (!live) {
        if (!create) return Error::not_found;
        if (mkfifo(path.c_str(), 0600) != 0 && errno != EEXIST) return last_error();
        created = true;
    } else if (exclusive) {
        return Error::exists;
    }
    const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return last_error();
    OwnedHandle handle(handle_of(fd));
    struct stat info{};
    if (fstat(fd, &info)) return last_error();
    if (!S_ISFIFO(info.st_mode) || info.st_uid != getuid()) return Error::invalid_argument;
    return fd_of(handle.release());
}

Result<Handle> named_semaphore(std::string_view name, bool create, bool exclusive,
                               std::uint32_t initial, std::uint32_t maximum) {
    // Two simultaneous first opens must publish exactly one initial count
    // and maximum. Normal wait and release do not take this registry lock.
    const int directory = ::open(sync_directory().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return last_error();
    OwnedHandle registry(handle_of(directory));
    if (flock(directory, LOCK_EX)) return last_error();
    bool created = false;
    const auto fd = open_named(name, create, exclusive, created);
    if (!fd) return fd.error();
    OwnedHandle handle(handle_of(*fd));
    const auto max_path = fifo_path(name) + ".max";
    if (created) {
        if (initial) {
            const auto sent = put_tokens(*fd, initial);
            if (!sent) return sent.error();
        }
        if (!(std::ofstream(max_path) << maximum << std::flush)) return Error::io;
    } else if (!(std::ifstream(max_path) >> maximum)) return Error::io;
    std::lock_guard guard(g_lock);
    kinds()[*fd] = Object{Kind::semaphore, true, {}, 0, maximum};
    return handle.release();
}

struct Watch {
    int cancel{-1};
    std::thread thread;
};
std::map<int, Watch*>& watches() {
    static auto* map = new std::map<int, Watch*>;
    return *map;
}

} // namespace

Result<Handle> create_event(bool manual_reset, bool initially_set) {
    return make(manual_reset ? Kind::manual_event : Kind::auto_event, initially_set ? 1 : 0);
}

Status set_event(Handle event) {
    if (const auto entry = object_of(fd_of(event)); entry && entry->mutex) return Error::invalid_argument;
    // An eventfd counts; an event is set or not, so drain before setting.
    std::uint64_t value = 0;
    while (::read(fd_of(event), &value, sizeof(value)) > 0) {
    }
    return signal(event, 1);
}

Status reset_event(Handle event) {
    if (const auto entry = object_of(fd_of(event)); entry && entry->mutex) return Error::invalid_argument;
    std::uint64_t value = 0;
    while (::read(fd_of(event), &value, sizeof(value)) > 0) {
    }
    return {};
}

Result<std::size_t> wait_any(std::span<const Handle> handles, std::optional<std::uint64_t> timeout_ns) {
    if (handles.empty() || handles.size() > max_wait_handles) return Error::invalid_argument;
    pollfd fds[max_wait_handles];
    std::array<std::shared_ptr<MutexView>, max_wait_handles> mutexes;
    bool has_mutex = false;
    const auto start = time::monotonic_ns();
    const auto deadline = timeout_ns ? start + std::min(*timeout_ns, UINT64_MAX - start) : 0;
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto fd = fd_of(handles[i]);
        const auto object = object_of(fd);
        if (object && object->mutex) {
            if (handles.size() == 1 && (!timeout_ns || !*timeout_ns)) {
                const auto locked = acquire(*object->mutex, !timeout_ns);
                if (!locked) return locked.error();
                return std::size_t{0};
            }
            mutexes[i] = object->mutex;
            has_mutex = true;
        }
        fds[i] = {mutexes[i] ? -1 : fd, POLLIN, 0};
    }
    bool first = true;
    for (;;) {
        int wait_ms = -1;
        if (timeout_ns) {
            const auto now = time::monotonic_ns();
            if (now >= deadline) wait_ms = 0;
            else wait_ms = static_cast<int>(std::min<std::uint64_t>(1 + (deadline - now - 1) / 1000000, 0x7fffffff));
        }
        // pthread locks are not pollable. For mixed or timed waits check
        // them in the same index order as the descriptors, including at t=0.
        if (has_mutex) wait_ms = first ? 0 : (wait_ms < 0 ? 2 : std::min(2, wait_ms));
        const int ready = poll(fds, handles.size(), wait_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return last_error();
        }
        first = false;
        for (std::size_t i = 0; i < handles.size(); ++i) {
            if (mutexes[i]) {
                const auto locked = acquire(*mutexes[i], false);
                if (locked) return i;
                if (locked.error() != Error::timed_out) return locked.error();
            } else if (fds[i].revents & POLLNVAL) return Error::bad_handle;
            else if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) && take(fds[i].fd)) return i;
        }
        if (timeout_ns && time::monotonic_ns() >= deadline) return Error::timed_out;
    }
}

Result<Handle> watch_once(Handle object, void (*callback)(void* context), void* context) {
    if (const auto entry = object_of(fd_of(object)); entry && entry->mutex) return Error::unsupported;
    const int cancel = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (cancel < 0) return last_error();
    auto* watch = new Watch{cancel, {}};
    const int target = fd_of(object);
    try {
        watch->thread = std::thread([cancel, target, callback, context] {
            pollfd fds[2] = {{target, POLLIN, 0}, {cancel, POLLIN, 0}};
            for (;;) {
                if (poll(fds, 2, -1) < 0) {
                    if (errno == EINTR) continue;
                    return;
                }
                if (fds[1].revents) return;   // unwatched
                if (fds[0].revents && take(target)) break;
            }
            callback(context);
        });
    } catch (...) {
        ::close(cancel);
        delete watch;
        return Error::no_memory;
    }
    std::lock_guard guard(g_lock);
    watches()[cancel] = watch;
    return handle_of(cancel);
}

void unwatch(Handle watch_handle, bool wait_for_callback) noexcept {
    Watch* watch = nullptr;
    {
        std::lock_guard guard(g_lock);
        const auto it = watches().find(fd_of(watch_handle));
        if (it == watches().end()) return;
        watch = it->second;
        watches().erase(it);
    }
    const std::uint64_t one = 1;
    static_cast<void>(::write(watch->cancel, &one, sizeof(one)));
    if (wait_for_callback && watch->thread.get_id() != std::this_thread::get_id()) watch->thread.join();
    else watch->thread.detach();
    ::close(watch->cancel);
    delete watch;
}

Result<Handle> create_mutex(std::string_view name) {
    const bool named = !name.empty();
    const int fd = named ? ::open((fifo_path(name) + ".mutex.v1").c_str(),
                                  O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)
                         : eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) return last_error();
    OwnedHandle handle(handle_of(fd));
    auto view = std::make_shared<MutexView>();
    if (named) {
        struct stat info{};
        if (fstat(fd, &info)) return last_error();
        if (!S_ISREG(info.st_mode) || info.st_uid != getuid()) return Error::permission;
        view->device = info.st_dev;
        view->inode = info.st_ino;
        if (flock(fd, LOCK_EX)) return last_error();
        // The per-thread robust list contains virtual addresses. Two handles
        // for the same lock in this process must use the same mapping.
        std::lock_guard guard(g_lock);
        for (const auto& [other, entry] : kinds()) {
            if (entry.mutex && entry.mutex->device == info.st_dev && entry.mutex->inode == info.st_ino) {
                view = entry.mutex;
                break;
            }
        }
    }
    if (!view->image) {
        const auto result = initialize_mutex(*view, fd, named);
        if (!result) return result.error();
    }
    std::lock_guard guard(g_lock);
    if (named && flock(fd, LOCK_UN)) return last_error();
    kinds()[fd] = Object{Kind::mutex, false, std::move(view), 0, 0};
    return handle.release();
}

Status unlock_mutex(Handle mutex) {
    const auto object = object_of(fd_of(mutex));
    if (!object || !object->mutex) return Error::invalid_argument;
    const int error = pthread_mutex_unlock(&object->mutex->image->lock);
    return error ? Status(linux_backend::error(error)) : Status{};
}

Result<Handle> create_semaphore(std::string_view name, std::uint32_t initial, std::uint32_t maximum, bool exclusive) {
    if (!name.empty()) return named_semaphore(name, true, exclusive, initial, maximum);
    return make(Kind::semaphore, initial, maximum);
}

Result<Handle> open_semaphore(std::string_view name) {
    return named_semaphore(name, false, false, 0, 0);
}

Status release_semaphore(Handle semaphore, std::uint32_t count) {
    const int fd = fd_of(semaphore);
    std::unique_lock guard(g_lock);
    const auto it = kinds().find(fd);
    if (it == kinds().end() || it->second.kind != Kind::semaphore) return Error::invalid_argument;
    auto& object = it->second;
    std::uint32_t current = object.count;
    if (object.fifo) {
        int waiting = 0;
        ioctl(fd, FIONREAD, &waiting);
        current = static_cast<std::uint32_t>(waiting);
    }
    if (object.maximum && current + count > object.maximum) return Error::out_of_range;
    if (!object.fifo) object.count += count;
    const bool fifo = object.fifo;
    guard.unlock();
    return fifo ? put_tokens(fd, count) : signal(semaphore, count);
}

} // namespace alchemy::host::sync

namespace alchemy::host::linux_backend {

void forget(int fd) noexcept {
    {
        std::lock_guard guard(sync::g_lock);
        sync::kinds().erase(fd);
    }
    forget_process(fd);
    forget_listener(fd);
}

} // namespace alchemy::host::linux_backend
