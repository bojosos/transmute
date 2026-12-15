#include "alchemy/darwin/kit/export_fill/export_fill.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin/libsystem/utf8.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

// Interprocess primitives a renderer plug-in imports from libSystem.
//
// POSIX semaphore names and counts live in a session table shared by the
// Alchemy processes. A name keeps its count even with no open descriptors.
// As for SysV semaphores, the table lasts until the last provider exits.
//
// System V semaphores are in libsystem_sysv.cpp (host shared memory; the
// entries below are only their fallback when that table cannot be created).
// POSIX shared memory objects (shm_open/shm_unlink) and mmap(MAP_SHARED) are
// DarwinServices' (host files viewed through fx sections). System V shared
// memory (shmget/shmat) is not available: these calls fail with the
// documented "not available" errors (ENOSYS; shmdt EINVAL because no segment
// can have been attached) and print one diagnostic per interface.
namespace alchemy::export_fill {
namespace {

// <fcntl.h>
constexpr std::uint64_t o_creat = 0x200, o_excl = 0x800;
// <sys/semaphore.h>: SEM_VALUE_MAX
constexpr std::uint32_t sem_value_max = 32767;
constexpr std::size_t psem_name_max = 31;   // PSEMNAMLEN

// Fixed-width, initially zeroed host records. The name is never part of a
// host path. In particular '/', '\' and '_' are three distinct guest bytes.
struct Slot {
    std::uint64_t generation;
    std::uint32_t linked, count;
    char name[psem_name_max + 1];
};
static_assert(sizeof(Slot) == 48 && std::atomic_ref<std::uint32_t>::is_always_lock_free);
constexpr std::uint32_t capacity = 1024;
using Table = std::array<Slot, capacity>;

std::string wake_name(std::uint32_t index) {
    return "alchemy.psem.v2.wake." + std::to_string(index);
}

std::string semaphore_name(const GuestMemory& memory, std::uint64_t address) {
    auto name = guest_string(memory, address, psem_name_max + 1);
    if (name.size() > psem_name_max) throw Errno{enametoolong};
    if (name.empty() || !libsystem::valid_utf8(name)) throw Errno{einval};
    return name;
}

// A host semaphore pins a slot across processes, including when a waiter
// outlives sem_close. It carries a wake hint only. The count survives a
// killed poster between publishing a permit and waking a waiter, and isn't
// constrained by the capacity of a Linux FIFO.
struct Open {
    host::OwnedHandle wake;
    std::uint32_t index{};
    std::shared_ptr<Slot> slot; // alias pin on the session mapping

    void notify() const {
        // A pending hint may already fill the binary semaphore.
        static_cast<void>(host::sync::release_semaphore(wake.get(), 1));
    }
    void post() const {
        auto count = std::atomic_ref(slot->count);
        auto old = count.load(std::memory_order_relaxed);
        do {
            if (old >= sem_value_max) throw Errno{eoverflow};
        } while (!count.compare_exchange_weak(old, old + 1, std::memory_order_release, std::memory_order_relaxed));
        if (!old) notify();
    }
    bool take(bool relay_wake = false) const {
        auto count = std::atomic_ref(slot->count);
        auto old = count.load(std::memory_order_relaxed);
        while (old) {
            if (count.compare_exchange_weak(old, old - 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                if (relay_wake && old > 1) notify(); // pass a coalesced wake to the next waiter
                return true;
            }
        }
        return false;
    }
};

struct Semaphores {
    host::OwnedHandle registry;
    std::shared_ptr<Table> table;
    std::uint32_t unavailable{enosys};
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<Open>> handles;
    std::set<std::string> reported;

    // Keep the session alive even in a process which has yet to open its
    // first semaphore. A host without named objects can still run other APIs.
    Semaphores() {
        const auto lock = host::sync::create_mutex("alchemy.psem.v2.lock");
        if (!lock) { unavailable = libsystem::darwin_errno(lock.error()); return; }
        registry.reset(*lock);
        const auto shared = host::sections::open_named("alchemy.psem.v2.table", sizeof(Table));
        if (!shared) { unavailable = libsystem::darwin_errno(shared.error()); return; }
        host::OwnedHandle mapping(shared->handle);
        const auto view = host::sections::map(mapping.get(), 0, sizeof(Table), true);
        if (!view) { unavailable = libsystem::darwin_errno(view.error()); return; }
        table = std::shared_ptr<Table>(reinterpret_cast<Table*>(*view),
            [section = std::move(mapping)](Table* address) mutable noexcept {
                static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(address)));
                section.reset();
            });
    }

    struct Guard {
        host::Handle lock;
        explicit Guard(const Semaphores& state) : lock(state.registry.get()) {
            if (!state.table) throw Errno{state.unavailable};
            const std::array locks{lock};
            const auto result = host::sync::wait_any(locks, std::nullopt);
            if (!result) throw Errno{libsystem::darwin_errno(result.error())};
        }
        ~Guard() { static_cast<void>(host::sync::unlock_mutex(lock)); }
    };

    // Guard held for name lookup, publication, removal and fork attachment.
    std::uint32_t find(const std::string& name) const {
        for (std::uint32_t i = 0; i < capacity; ++i) {
            auto& slot = (*table)[i];
            if (std::atomic_ref(slot.linked).load(std::memory_order_acquire) &&
                !std::memcmp(slot.name, name.c_str(), name.size() + 1)) return i;
        }
        return capacity;
    }

    void bind(Open& opened, const std::string& name, std::uint64_t flags, std::uint32_t initial) {
        const auto existing = find(name);
        if (existing == capacity && !(flags & o_creat)) throw Errno{enoent};
        if (existing != capacity && (flags & o_creat) && (flags & o_excl)) throw Errno{eexist};
        for (std::uint32_t i = existing == capacity ? 0 : existing; i < capacity; ++i) {
            auto& slot = (*table)[i];
            const bool fresh = existing == capacity;
            if (fresh && (slot.linked || slot.generation == UINT64_MAX)) continue;
            // An unlinked slot with live handles cannot be reused. A killed
            // process loses its pins automatically, without a shared refcount.
            const auto wake = host::sync::create_semaphore(wake_name(i), 0, 1, fresh);
            if (!wake) {
                if (fresh && wake.error() == host::Error::exists) continue;
                throw Errno{libsystem::darwin_errno(wake.error())};
            }
            opened.wake.reset(*wake);
            opened.index = i;
            opened.slot = std::shared_ptr<Slot>(table, &slot);
            if (fresh) {
                slot.generation = std::max(slot.generation + 1, host::time::monotonic_ns());
                slot.count = initial;
                std::memcpy(slot.name, name.c_str(), name.size() + 1);
                // Publish last so a process dying under the robust registry
                // lock cannot expose a partially initialized name.
                std::atomic_ref(slot.linked).store(1, std::memory_order_release);
            }
            return;
        }
        throw Errno{libsystem::darwin::enospc};
    }
};

} // namespace

void install_libsystem_ipc(Provider& p) {
    auto& process = p.process();
    auto state = std::make_shared<Semaphores>();
    using Saved = ProcessContext::NamedSemaphore;
    process.capture_named_semaphores = [weak = std::weak_ptr(state)] {
        std::vector<Saved> saved;
        if (const auto owner = weak.lock()) {
            std::lock_guard lock(owner->mutex);
            saved.reserve(owner->handles.size());
            for (const auto& [address, opened] : owner->handles)
                saved.push_back({address, opened->index, opened->slot->generation, opened});
        }
        return saved;
    };
    process.restore_named_semaphores = [weak = std::weak_ptr(state), &process](std::span<const Saved> saved) {
        // The parent pins the open records until the child acknowledges the
        // restore. Never re-open by guest name: it may now name another slot.
        const auto owner = weak.lock();
        if (!owner) return false;
        std::lock_guard lock(owner->mutex);
        if (!owner->handles.empty() || process.open_named_semaphores) return false;
        if (saved.empty()) return true;
        try {
            Semaphores::Guard guard(*owner);
            decltype(owner->handles) pending;
            std::uint64_t previous{};
            for (const auto& item : saved) {
                if (item.address <= previous || item.slot >= capacity || !item.generation) return false;
                previous = item.address;
                auto& slot = (*owner->table)[item.slot];
                if (slot.generation != item.generation) return false;
                auto opened = std::make_shared<Open>();
                const auto wake = host::sync::open_semaphore(wake_name(item.slot));
                if (!wake) return false;
                opened->wake.reset(*wake);
                opened->index = item.slot;
                opened->slot = std::shared_ptr<Slot>(owner->table, &slot);
                pending.emplace(item.address, std::move(opened));
            }
            owner->handles.swap(pending);
            process.open_named_semaphores = saved.size();
            return true;
        } catch (const Errno&) { return false; }
        catch (const std::bad_alloc&) { return false; }
    };
    const auto unavailable = [&process, state](const char* name) {
        { std::lock_guard lock(state->mutex); if (!state->reported.insert(name).second) return; }
        const std::string message = std::string("Alchemy: ") + name +
            " is unsupported (no System V shared memory between Alchemy processes)\n";
        static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(message.data()), message.size())));
    };
    const auto handle = [state](std::uint64_t semaphore) {
        std::lock_guard lock(state->mutex);
        const auto found = state->handles.find(semaphore);
        if (found == state->handles.end()) throw Errno{einval};
        return found->second;
    };
    // sem_t* sem_open(const char* name, int oflag, ... /* mode_t mode, unsigned value */)
    p.libsystem("_sem_open", [&process, state](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto name = semaphore_name(m, s.x[0]);
        const auto flags = s.x[1];
        const auto initial = (flags & o_creat) ? static_cast<std::uint32_t>(variadic(s, m, 1)) : 0U;
        if (initial > sem_value_max) throw Errno{einval};
        if (!state->table) throw Errno{state->unavailable};
        // Darwin issues one token per successful open. Allocate the local
        // record before publishing a name, with rollback on every failure.
        std::uint64_t cell{};
        try {
            auto opened = std::make_shared<Open>();
            cell = process.allocate_guest(8);
            m.write64(cell, 0);
            std::lock_guard lock(state->mutex);
            Semaphores::Guard guard(*state);
            const auto [it, inserted] = state->handles.emplace(cell, opened);
            if (!inserted) throw Errno{einval};
            try { state->bind(*opened, name, flags, initial); }
            catch (...) { state->handles.erase(it); throw; }
            ++process.open_named_semaphores;
        } catch (const std::bad_alloc&) {
            process.release_guest(cell);
            throw Errno{enomem};
        } catch (...) {
            process.release_guest(cell);
            throw;
        }
        return cell;
    });
    p.libsystem("_sem_close", [&process, state](CpuState& s, GuestMemory&) -> std::uint64_t {
        std::shared_ptr<Open> value;
        {
            std::lock_guard lock(state->mutex);
            const auto found = state->handles.find(s.x[0]);
            if (found == state->handles.end()) throw Errno{einval};
            value = found->second;
            state->handles.erase(found);
            --process.open_named_semaphores;
        }
        value.reset();
        process.release_guest(s.x[0]);
        return 0;
    });
    p.libsystem("_sem_unlink", [state](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto name = semaphore_name(m, s.x[0]);
        Semaphores::Guard guard(*state);
        const auto index = state->find(name);
        if (index == capacity) throw Errno{enoent};
        std::atomic_ref((*state->table)[index].linked).store(0, std::memory_order_release);
        return 0;
    });
    p.libsystem("_sem_post", [handle](CpuState& s, GuestMemory&) -> std::uint64_t {
        handle(s.x[0])->post();
        return 0;
    });
    p.libsystem("_sem_trywait", [handle](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (!handle(s.x[0])->take()) throw Errno{eagain};
        return 0;
    });
    // Blocks in slices so a process exit request interrupts the wait (EINTR).
    p.libsystem("_sem_wait", [&process, handle](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto owner = handle(s.x[0]);
        const std::array semaphores{owner->wake.get()};
        bool consumed_wake{};
        while (!owner->take(consumed_wake)) {
            if (process_exiting(process) || process.poll_parent_signals()) throw Errno{eintr};
            const auto wake = host::sync::wait_any(semaphores, 20'000'000);
            if (!wake && wake.error() != host::Error::timed_out) throw Errno{libsystem::darwin_errno(wake.error())};
            consumed_wake = static_cast<bool>(wake);
        }
        return 0;
    });
    // semget, semctl and semop: libsystem_sysv.cpp (unavailable there too when
    // its shared table cannot be created).
    for (const auto* name : {"_shmget", "_shmat", "_shmctl"}) {
        p.libsystem(name, [unavailable, name](CpuState&, GuestMemory&) -> std::uint64_t {
            unavailable(name + 1);
            throw Errno{enosys};
        });
    }
    // System V message queues: unavailable in the same way (ENOSYS).
    for (const auto* name : {"_msgget", "_msgctl", "_msgsnd", "_msgrcv"}) {
        p.libsystem(name, [&process, state, name](CpuState&, GuestMemory&) -> std::uint64_t {
            bool first;
            { std::lock_guard lock(state->mutex); first = state->reported.insert(name + 1).second; }
            if (first) {
                const std::string message = std::string("Alchemy: ") + (name + 1) +
                    " is unsupported (no System V message queues between Alchemy processes)\n";
                static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(message.data()), message.size())));
            }
            throw Errno{enosys};
        });
    }
    // int shmdt(const void*): shmat never attaches a segment, so no address is one.
    p.libsystem("_shmdt", [](CpuState&, GuestMemory&) -> std::uint64_t { throw Errno{einval}; });
}

} // namespace alchemy::export_fill
