#include "alchemy/darwin_threads.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin/libsystem/mach/task_shell.hpp"
#include "alchemy/darwin/libsystem/process/scheduling.hpp"
#include "alchemy/deferred_frameworks.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/shared_wait.hpp"
#include "transmute/jit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>
#include <optional>
#include <string>

namespace alchemy {
namespace {
constexpr std::uint32_t eagain = 35;
constexpr std::uint32_t esrch = 3;
constexpr std::uint32_t ebusy = 16;
constexpr std::uint32_t einval = 22;
constexpr std::uint32_t edeadlk = 11;
constexpr std::uint32_t eperm = 1;
constexpr std::uint32_t etimedout = 60;
constexpr std::uint32_t ecanceled = 89;
constexpr std::size_t mutex_size = 64;
constexpr std::size_t cond_size = 48;
constexpr std::size_t rwlock_size = 200;
constexpr std::size_t thread_object_size = ThreadContext::pthread_object_size;
static_assert(ThreadContext::pthread_tsd_offset + ThreadContext::pthread_storage_size <= thread_object_size);
constexpr auto poll_period = std::chrono::milliseconds(10);

bool accessible(transmute::GuestMemory& memory, std::uint64_t address,
                std::uint64_t size, bool writable = true) {
    if (address == 0 || size > UINT64_MAX - address) return false;
    while (size != 0) {
        const auto region = memory.query_region(address);
        if (!region || !region->readable || (writable && !region->writable) ||
            address < region->base || address - region->base >= region->size) return false;
        const auto count = std::min(size, region->size - (address - region->base));
        address += count;
        size -= count;
    }
    return true;
}
}

struct DarwinThreads::Impl : std::enable_shared_from_this<Impl> {
    struct Worker {
        std::uint64_t handle{}, identity{};
        std::shared_ptr<ThreadContext> context;
        std::shared_ptr<transmute::ReferenceEngine> engine;
        std::thread host;
        std::mutex mutex;
        std::condition_variable changed;
        bool detached{}, joining{}, joined{}, finished{}, terminated{}, notifying{}, borrowed_stack{};
        bool mach_only{}, collecting{};
        std::shared_ptr<Worker> next_finished;   // completion list, protected by metadata
        std::pair<std::uint64_t, std::uint64_t> ended_stack{};
        // After collection these are historical addresses, not ownership
        // of a stack. Callers hold metadata while inspecting the engine.
        std::pair<std::uint64_t, std::uint64_t> stack_bounds() const {
            return engine ? engine->stack_bounds() : ended_stack;
        }
        unsigned suspend_count{};
        std::uint64_t result{};
        std::uint64_t stack_size{};   // as libpthread reports it (pthread_get_stacksize_np)
        std::uint64_t start_routine{};
        // CREATE runs in the parent, before the worker installs its own TSD.
        std::map<std::uint64_t, std::uint64_t> initial_keys;
        std::exception_ptr error;
    };
    struct Mutex {
        std::mutex gate;
        std::condition_variable changed;
        std::uint64_t owner{};
        unsigned depth{};
        unsigned type{};
        unsigned waiters{};
    };
    struct Condition {
        std::mutex gate;
        std::condition_variable changed;
        std::uint64_t generation{};
        std::uint64_t tickets{};
        unsigned waiters{};
        // pthread_cond_wait's waiters in arrival order, each with its wake flag:
        // pthread_cond_signal wakes the oldest thread blocked when it is called,
        // so a thread that starts waiting later cannot take that wakeup.
        std::deque<std::shared_ptr<bool>> queue;
    };
    struct AddressWait : Condition {
        std::uint32_t operation{};
    };
    struct Rwlock {
        struct Waiter { unsigned rank; bool write; };
        std::mutex gate;
        std::condition_variable changed;
        std::map<std::uint64_t, unsigned> readers;
        std::uint64_t writer{};
        std::deque<const Waiter*> waiters;
        bool busy() const { return writer || !readers.empty() || !waiters.empty(); }
    };
    struct Once {
        std::mutex gate;
        std::condition_variable changed;
        std::uint64_t owner{};
        bool complete{};
    };
    struct Guard {
        std::mutex gate;
        std::condition_variable changed;
        std::uint64_t owner{};
        bool complete{};
    };
    struct ThreadAttribute {
        std::uint64_t stack_size{}, stack_top{};
        bool detached{};
        std::uint64_t size() const { return stack_size ? stack_size : darwin_default_stack_size; }
    };
    static bool valid_stack_size(std::uint64_t size) {
        return size >= 16384 && size <= EngineAdapter::maximum_stack_size && size % 16384 == 0;
    }
    // Darwin's default stack for a pthread_create thread (libpthread's
    // DEFAULT_STACK_SIZE); the main thread's comes from the executable.
    static constexpr std::uint64_t darwin_default_stack_size = 512 * 1024;
    // arm64 libpthread allocates its pthread_t in the stack's allocation and adds
    // PTHREAD_T_OFFSET (12 KiB) to the stack it allocates: the thread has, and
    // pthread_get_stacksize_np reports, the attribute's size plus 12 KiB.
    static constexpr std::uint64_t pthread_t_offset = 12 * 1024;

    explicit Impl(ProcessContext& value) : process(value) {}
    ProcessContext& process;
    std::mutex metadata;
    // Bound running and not-yet-collected host workers independently of
    // guest pthreads awaiting a join. Each retained pthread_t costs 8 KiB.
    static constexpr std::size_t max_resident = 4096, max_records = 8192;
    std::size_t resident_workers{};
    std::shared_ptr<Worker> finished_head;
    std::map<std::uint64_t, std::shared_ptr<Worker>> workers;
    std::map<std::uint64_t, std::uint64_t> handles;
    // Darwin pthread_getschedparam reports the requested policy and full
    // parameter, independent of temporary priority donations. These are
    // guest settings only. Host workers receive no real-time privileges.
    std::map<std::uint64_t, pthread_sched::Scheduling> schedules;  // pthread_t -> requested state
    std::uint64_t main_handle{};
    std::map<std::uint64_t, unsigned> attributes;
    std::map<std::uint64_t, ThreadAttribute> thread_attributes;
    // Guest synchronization objects by address (every pthread_mutex_lock and
    // unlock looks one up): open-addressing tables of shared_ptr values.
    template <class T> using ObjectTable = hash_map<std::uint64_t, std::shared_ptr<T>, address_hash>;
    ObjectTable<Mutex> mutexes;
    ObjectTable<Condition> conditions;
    ObjectTable<AddressWait> address_waits;
    ObjectTable<Rwlock> rwlocks;
    // Per-thread ownership, independent of which alias was used for rdlock.
    // The total reader count lives in the shared guest mapping.
    std::map<std::pair<std::string, std::uint64_t>, unsigned> shared_rw_readers;
    ObjectTable<Once> once;
    ObjectTable<Guard> guards;
    std::map<std::uint64_t, std::uint64_t> keys;
    std::map<std::uint64_t, unsigned> mutex_shared, condition_attributes;
    std::map<std::uint64_t, std::string> names;
    using QoS = std::pair<std::uint32_t, std::int32_t>;
    std::map<std::uint64_t, QoS> thread_qos;
    static bool valid_qos(std::uint32_t qos, std::int32_t relative) {
        const bool known = qos == 0x21 || qos == 0x19 || qos == 0x15 || qos == 0x11 || qos == 0x09;
        return known && relative >= -15 && relative <= 0;
    }
    // The executing thread uses its own context for priority calculations.
    // Other pthreads read the requested values under metadata, never a live override.
    void set_qos_locked(ThreadContext& thread, std::uint32_t qos, std::int32_t relative) {
        thread_qos[thread.identity] = {qos, relative};
        thread.requested_qos = qos;
        thread.requested_relative = relative;
    }
    QoS qos_locked(std::uint64_t identity) const {
        const auto found = thread_qos.find(identity);
        return found == thread_qos.end() ? QoS{0x15U, 0} : found->second;
    }
    std::map<std::uint64_t, std::pair<unsigned, unsigned>> cancel_modes;
    // pthread_cancel requests not yet acted on, by thread identity, and how many (so cancellation points cost one
    // load while there are none).
    std::set<std::uint64_t> cancel_requests;
    std::atomic<std::size_t> cancel_count{};
    std::vector<ForkHandler> fork_handlers;
    std::vector<ForkHandler> pending_child_handlers;
    static constexpr std::uint64_t first_dynamic_key = ForkKeys::first_dynamic;   // libpthread's __pthread_tsd_start
    std::uint64_t next_key{first_dynamic_key};
    std::uint64_t worker_generation{};
    std::uint64_t exit_shim{};
    std::atomic<bool> closing{};
    // Darwin's per-thread TSD array (libpthread's tsd[], whose address TPIDRRO_EL0 holds): slot 0 the
    // thread's pthread_t, then the pthread_getspecific value of every key below 768 (the framework-
    // reserved ones below 256). Programs read their slots directly: Go scans the array for the value it
    // just stored with pthread_setspecific. Keys from 768 (left after many deletions) keep key_values.
    static constexpr std::uint64_t tsd_slots = ThreadContext::pthread_slots;
    // pthread_introspection_hook_install's hook, void (*)(unsigned event, pthread_t, void* addr, size_t),
    // called as libpthread does: CREATE (1) in the creating thread with the pthread_t's range, START (2)
    // on the new thread and TERMINATE (3) as it ends with its stack's range, DESTROY (4) when its
    // pthread_t goes. The main thread has no CREATE.
    std::atomic<std::uint64_t> introspection_hook{};
    // While a hook is installed, a new thread starts in this trampoline, so that START is called by the
    // thread's own guest code: it keeps x0 (the argument) and lr, asks ___alchemy_pthread_started (which
    // calls the hook) for the start routine, and branches to it with both restored.
    std::uint64_t start_trampoline{};
    struct HookContext { Impl* owner{}; Worker* worker{}; std::uint32_t event{}; };
    static HookContext& hook_context() { thread_local HookContext current; return current; }
    void introspect(transmute::ReferenceEngine& engine, std::uint32_t event, std::uint64_t thread,
                    std::uint64_t address, std::uint64_t size, Worker* worker = nullptr) {
        if (const auto hook = introspection_hook.load()) {
            // A hook can itself create a thread. Scope access to this callback,
            // including DESTROY after the handle has left the worker registry.
            struct Restore { HookContext previous; ~Restore() { hook_context() = previous; } };
            const Restore restore{std::exchange(hook_context(), HookContext{this, worker, event})};
            const std::array<std::uint64_t, 4> arguments{event, thread, address, size};
            static_cast<void>(EngineAdapter(engine).call(hook, arguments));
        }
    }
    std::map<std::uint64_t, std::uint64_t> tsd_arrays;   // thread identity -> array

    // Per-thread non-zero even 32-bit lock owner token for in-memory
    // os_unfair_lock (bit 0 is the contended-waiters flag). Stored at
    // tsd_array + tsd_slots * 8 so guest fast paths load it via TPIDRRO_EL0.
    static constexpr std::uint32_t unfair_token(std::uint64_t identity) noexcept {
        const auto token = static_cast<std::uint32_t>(identity << 1);
        return token ? token : 2u;
    }
    struct UnfairWaitBucket {
        std::mutex gate;
        std::condition_variable changed;
    };
    static constexpr std::size_t unfair_wait_buckets = 64;
    std::array<UnfairWaitBucket, unfair_wait_buckets> unfair_waits;
    UnfairWaitBucket& unfair_bucket(std::uint64_t address) noexcept {
        return unfair_waits[address_hash{}(address) & (unfair_wait_buckets - 1)];
    }

    // The calling thread's TSD array, made (and given to TPIDRRO_EL0) on first use.
    std::uint64_t tsd_array(ThreadContext& thread, std::uint64_t handle) {
        if (thread.pthread_storage) return thread.pthread_storage;
        // Darwin arm64 private inlines derive pthread_self from TPIDRRO_EL0
        // and load the system-wide ID from the word before the TSD slots.
        const auto array = handle + ThreadContext::pthread_tsd_offset;
        process.main_engine().write64(array - 8, ThreadContext::darwin_id(thread.identity));
        process.main_engine().fill_bytes(array, 0, ThreadContext::pthread_storage_size);
        process.main_engine().write64(array, handle);
        process.main_engine().write32(array + tsd_slots * 8, unfair_token(thread.identity));
        set_engine_thread_readonly_pointer(*thread.engine, array);
        std::lock_guard lock(metadata);
        tsd_arrays.emplace(thread.identity, array);
        thread.pthread_storage = array;
        return array;
    }
    // pthread_getspecific is hot (the Swift runtime, ObjC): the host thread keeps its array at hand.
    // Keyed by a serial, not the Impl's address: a later Impl (a new process context in the same host
    // thread) can reuse the address, and the cached array belongs to the earlier one's memory.
    struct TsdCache { std::uint64_t owner{}, identity{}, array{}; };
    static TsdCache& tsd_cache() { thread_local TsdCache cache; return cache; }
    const std::uint64_t serial = [] { static std::atomic<std::uint64_t> next{1}; return next.fetch_add(1); }();
    std::uint64_t own_tsd() {
        auto& cache = tsd_cache();
        const auto thread = process.current_thread();
        const auto identity = thread->identity;
        if (cache.owner == serial && cache.identity == identity && cache.array) return cache.array;
        if (thread->mach_only) return 0;
        const auto handle = self();
        cache = {serial, identity, tsd_array(*thread, handle)};
        set_engine_thread_readonly_pointer(process.calling_engine(), cache.array);   // from inside the thread's guest call
        return cache.array;
    }

    std::uint64_t self() {
        const auto thread = process.current_thread();
        if (thread->mach_only) return 0;
        if (ProcessContext::fork_child_guard() && thread->pthread_storage)
            return thread->engine->read64(thread->pthread_storage);
        std::lock_guard lock(metadata);
        const auto found = handles.find(thread->identity);
        if (found != handles.end()) return found->second;
        const auto handle = process.allocate_guest(thread_object_size);
        process.main_engine().write64(handle, 0x544852440001ULL);
        handles.emplace(thread->identity, handle);
        schedules.try_emplace(handle);
        return handle;
    }

    template<class T> std::shared_ptr<T> object(
        ObjectTable<T>& table,
        transmute::GuestMemory& memory, std::uint64_t address, std::size_t size, bool writable = true) {
        // A known object was accessible when it was created. Checking again on
        // every lock and unlock cost a VirtualQuery each under alchemy-fx, which
        // was most of a busy SwiftShader thread's time. Only a new address is checked.
        {
            std::lock_guard lock(metadata);
            if (const auto found = table.find(address); found != table.end()) return found->second;
        }
        if (!accessible(memory, address, size, writable)) return {};
        std::lock_guard lock(metadata);
        if (const auto found = table.find(address); found != table.end()) return found->second;
        auto value = std::make_shared<T>();
        if constexpr (std::is_same_v<T, Rwlock>) {
            const auto signature = memory.read64(address);
            if (signature == rwlock_initializer) memory.write64(address, rwlock_signature);
            else if (signature != rwlock_signature || memory.read32(address + 8) == pshared_rwlock_magic) return {};
        } else if constexpr (std::is_same_v<T, Mutex>) {
            // A mutex first seen here was set up statically: PTHREAD_ERRORCHECK_MUTEX_INITIALIZER and
            // PTHREAD_RECURSIVE_MUTEX_INITIALIZER leave their own signatures (libpthread's
            // _PTHREAD_ERRORCHECK_MUTEX_SIG_init, _PTHREAD_RECURSIVE_MUTEX_SIG_init) and no attribute.
            if (size >= 8) {
                const auto signature = memory.read64(address);
                if (signature == 0x32aaaba1) value->type = 1;
                else if (signature == 0x32aaaba2) value->type = 2;
            }
        }
        table.emplace(address, value);
        return value;
    }

    bool stopping() { return closing.load() || process.requested_exit().has_value(); }
    // Called only for a single-threaded dlclose, outside the process lock.
    bool references_image(std::uint64_t begin, std::uint64_t end) {
        if (closing.load() || hook_context().owner || in_fork_handler() ||
            &process.calling_engine() != &process.main_engine()) return true;
        const auto thread = process.current_thread();
        std::unique_lock lock(metadata, std::try_to_lock);
        if (!lock || !workers.empty() || handles.size() != 1 || handles.begin()->first != thread->identity ||
            handles.begin()->second != main_handle || thread->exit_value || thread->exiting_process) return true;
        const auto inside = [=](std::uint64_t value) { return value >= begin && value < end; };
        const auto registered = [&](const ForkHandler& handler) {
            return inside(handler.prepare) || inside(handler.parent) || inside(handler.child);
        };
        if (inside(introspection_hook.load()) || std::ranges::any_of(fork_handlers, registered) ||
            std::ranges::any_of(pending_child_handlers, registered)) return true;

        auto& memory = process.main_engine();
        // A nonempty cleanup chain is guest-owned and can contain arbitrary
        // callback records. Never chase it during image teardown.
        const auto tsd = thread->pthread_storage;
        if (tsd_arrays.size() != 1 || tsd_arrays.begin()->first != thread->identity ||
            tsd_arrays.begin()->second != tsd) return true;
        if (!accessible(memory, main_handle, 16, false) || memory.read64(main_handle + 8) ||
            !accessible(memory, tsd, tsd_slots * 8, false) || memory.read64(tsd) != main_handle) return true;
        for (const auto& [key, destructor] : keys) {
            if (inside(destructor)) return true;
            if (key < tsd_slots) {
                if (inside(memory.read64(tsd + key * 8))) return true;
            } else if (const auto item = thread->key_values.find(key);
                       item != thread->key_values.end() && inside(item->second)) return true;
        }
        // A reloaded bundle must not pick up a completed pthread_once or
        // another synchronization object keyed by its former address.
        const auto owned = [&](const auto& table) {
            for (const auto& entry : table) if (inside(entry.first)) return true;
            return false;
        };
        return owned(once) || owned(guards) || owned(mutexes) || owned(conditions) || owned(address_waits) ||
            owned(rwlocks) || owned(attributes) || owned(thread_attributes) || owned(mutex_shared) ||
            owned(condition_attributes);
    }

    // Called with metadata locked after the FX rendezvous. A host-backed
    // object can be discarded only when its guest bytes describe all of its
    // remaining state. In particular pthread_once completion lives here.
    bool fork_sync_idle() const {
        const auto idle = [](const auto& table, auto check) {
            for (const auto& entry : table) {
                std::unique_lock lock(entry.second->gate, std::try_to_lock);
                if (!lock || !check(*entry.second)) return false;
            }
            return true;
        };
        const auto no_waiters = [](const Condition& c) {
            return !c.waiters && !c.tickets && c.queue.empty();
        };
        return attributes.empty() && thread_attributes.empty() && mutex_shared.empty() &&
            condition_attributes.empty() && once.empty() &&
            idle(mutexes, [](const Mutex& m) { return !m.owner && !m.waiters && !m.depth && !m.type; }) &&
            idle(conditions, no_waiters) && idle(address_waits, no_waiters) &&
            idle(rwlocks, [](const Rwlock& r) { return !r.busy(); }) &&
            idle(guards, [](const Guard& g) { return !g.owner; });
    }

    // Deferred cancellation: whether the calling thread has a request and cancellation enabled.
    bool cancel_due() {
        if (cancel_count.load(std::memory_order_relaxed) == 0) return false;
        const auto thread = process.current_thread();
        std::lock_guard lock(metadata);
        if (!cancel_requests.contains(thread->identity)) return false;
        const auto mode = cancel_modes.find(thread->identity);
        return mode == cancel_modes.end() ? !thread->pthread_exiting : mode->second.first == 1;
    }
    // Acts on it as pthread_exit(PTHREAD_CANCELED) does: the call returns into the exit shim, then the thread's
    // cleanup handlers and key destructors run (cleanup). Cancellation is disabled from here on, as POSIX has it.
    void act_on_cancel(transmute::CpuState& state) {
        const auto identity = process.current_thread()->identity;
        {
            std::lock_guard lock(metadata);
            cancel_requests.erase(identity);
            cancel_count.store(cancel_requests.size());
            cancel_modes.try_emplace(identity, 1U, 2U).first->second.first = 0;
        }
        state.x[0] = 1;   // PTHREAD_CANCELED
        state.x[30] = exit_shim;
    }
    bool cancel_point(transmute::CpuState& state) {
        if (!cancel_due()) return false;
        act_on_cancel(state);
        return true;
    }
    void forget_cancel_locked(std::uint64_t identity) {
        cancel_modes.erase(identity);
        if (cancel_requests.erase(identity)) cancel_count.store(cancel_requests.size());
    }
    // Workers unwind at process exit; the main thread keeps the explicit result.
    void stop_point() { if (guest_worker_must_stop(process)) throw GuestThreadStop{}; }

    std::uint32_t mutex_lock(const std::shared_ptr<Mutex>& value, bool attempt) {
        if (!value) return einval;
        const auto identity = process.current_thread()->identity;
        std::unique_lock lock(value->gate);
        if (value->owner == identity) {
            if (value->type == 2) { ++value->depth; return 0; }
            if (attempt) return ebusy;
            if (value->type == 1) return edeadlk;
            // PTHREAD_MUTEX_NORMAL (type == 0): self-relock blocks until another thread unlocks.
        }
        if (attempt && value->owner != 0) return ebusy;
        ++value->waiters;
        while (value->owner != 0) {
            value->changed.wait_for(lock, poll_period);
            if (stopping()) { --value->waiters; stop_point(); return ecanceled; }
        }
        --value->waiters;
        value->owner = identity;
        value->depth = 1;
        return 0;
    }

    std::uint32_t mutex_unlock(const std::shared_ptr<Mutex>& value) {
        if (!value) return einval;
        const auto identity = process.current_thread()->identity;
        std::lock_guard lock(value->gate);
        if (value->owner == 0) return eperm;
        // PTHREAD_MUTEX_NORMAL (type == 0) permits cross-thread unlock when held;
        // ERRORCHECK (1) and RECURSIVE (2) require the unlocking thread to own the lock.
        if (value->type != 0 && value->owner != identity) return eperm;
        if (--value->depth == 0) {
            value->owner = 0;
            value->changed.notify_one();
        }
        return 0;
    }

    // ---- process-shared objects in MAP_SHARED memory (alchemy/shared_wait.hpp) ----
    // A PTHREAD_PROCESS_SHARED mutex, condition or rwlock initialized inside
    // a shared file mapping keeps its whole state in the guest object, so
    // every process mapping the file uses the same object:
    //   mutex (64 bytes): +0 signature, +8 'ALPS', +12 type, +16 state
    //     (0 free, 1 locked, 2 locked with waiters), +20 owner token, +24 depth;
    //   condition (48 bytes): +0 signature, +8 'ALPC', +16 sequence;
    //   rwlock (200 bytes): +0 signature, +8 'ALPR', +16 64-bit owner/count.
    // Blocking waits are keyed by the shared location of the state word.
    // Shared mappings exist only on alchemy-fx, where a guest address is the
    // host address, so the state words are host atomics.
    static constexpr std::uint64_t mutex_signature = 0x32aaaba7, cond_signature = 0x3cb0b1bb;
    static constexpr std::uint32_t pshared_mutex_magic = 0x53504c41, pshared_cond_magic = 0x43504c41;
    static constexpr std::uint64_t rwlock_signature = 0x52574c4b, rwlock_initializer = 0x2da8b3b4;
    static constexpr std::uint32_t pshared_rwlock_magic = 0x52504c41;
    std::optional<std::string> shared_key(std::uint64_t address) {
        if (!process.shared_location) return std::nullopt;
        const auto location = process.shared_location(address);
        if (!location) return std::nullopt;
        return location->object + ":" + std::to_string(location->offset);
    }
    static std::atomic_ref<std::uint32_t> word(std::uint64_t address) {
        return std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(address));
    }
    bool pshared_object(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t signature, std::uint32_t magic) {
        // Called on every lock and unlock: without shared mappings the location
        // lookup is one atomic load.
        if (!address || address % 8 || !process.shared_location || !process.shared_location(address)) return false;
        return accessible(memory, address, 16, false) && memory.read64(address) == signature && memory.read32(address + 8) == magic;
    }
    bool pshared_mutex(transmute::GuestMemory& memory, std::uint64_t address) {
        return pshared_object(memory, address, mutex_signature, pshared_mutex_magic);
    }
    bool pshared_cond(transmute::GuestMemory& memory, std::uint64_t address) {
        return pshared_object(memory, address, cond_signature, pshared_cond_magic);
    }
    bool pshared_rwlock(transmute::GuestMemory& memory, std::uint64_t address) {
        return pshared_object(memory, address, rwlock_signature, pshared_rwlock_magic);
    }
    std::optional<std::string> shared_rw_key(transmute::GuestMemory& memory, std::uint64_t address) {
        // Establish that the entire object is in one writable host-backed
        // range before ever interpreting a guest address as a host atomic.
        if (!process.shared_location || address % 8 || !accessible(memory, address, rwlock_size)) return std::nullopt;
        const auto first = process.shared_location(address);
        const auto last = process.shared_location(address + rwlock_size - 1);
        if (!first || !last || first->object != last->object || last->offset - first->offset != rwlock_size - 1)
            return std::nullopt;
        return first->object + ":" + std::to_string(first->offset + 16);
    }
    static std::atomic_ref<std::uint64_t> shared_rw_state(std::uint64_t address) {
        static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);
        return std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(address + 16));
    }
    std::uint32_t reset_rwlock(transmute::GuestMemory& memory, std::uint64_t address, bool shared, bool destroy) {
        if (!accessible(memory, address, rwlock_size)) return einval;
        const auto signature = memory.read64(address);
        if (destroy && signature != rwlock_signature && signature != rwlock_initializer) return einval;
        const bool was_shared = pshared_rwlock(memory, address);
        if ((shared || was_shared) && !shared_rw_key(memory, address)) return libsystem::darwin::enotsup;
        if (was_shared && shared_rw_state(address).load()) return ebusy;
        std::lock_guard lock(metadata);
        if (const auto found = rwlocks.find(address); found != rwlocks.end()) {
            const auto value = found->second;
            std::unique_lock gate(value->gate, std::try_to_lock);
            if (!gate || value->busy()) return ebusy;
            rwlocks.erase(found);
        }
        if (shared) shared_rw_state(address).store(0);
        memory.write32(address + 8, shared ? pshared_rwlock_magic : 0);
        memory.write64(address, destroy ? 0 : rwlock_signature);
        return 0;
    }

    // The high half is a live host thread token for an exclusive lock.
    // Otherwise the low half counts all outstanding reads in all processes.
    // No host pointer or process-local wait handle is stored in guest memory.
    std::uint32_t shared_rwlock_op(transmute::GuestMemory& memory, std::uint64_t address,
                                   bool write, bool attempt, bool unlock) {
        auto key = shared_rw_key(memory, address);
        if (!key) return einval;
        const auto reader = std::pair{std::move(*key), process.current_thread()->identity};
        const auto writer = static_cast<std::uint64_t>(shared_wait::owner_token()) << 32;
        if (!writer) return libsystem::darwin::enotsup;
        auto state = shared_rw_state(address);
        if (unlock) {
            auto current = state.load();
            if (current >> 32) {
                if (current != writer || !state.compare_exchange_strong(current, 0)) return eperm;
            } else {
                std::lock_guard lock(metadata);
                const auto found = shared_rw_readers.find(reader);
                if (!current || found == shared_rw_readers.end()) return eperm;
                if (!--found->second) shared_rw_readers.erase(found);
                if (state.fetch_sub(1) != 1) return 0;
            }
            shared_wait::wake(reader.first, true);
            return 0;
        }
        if (write) {
            std::lock_guard lock(metadata);
            if (shared_rw_readers.contains(reader)) return attempt ? ebusy : edeadlk;
        }
        for (;;) {
            auto current = state.load();
            if (current == writer) return attempt ? ebusy : edeadlk;
            if (write && !current) {
                if (state.compare_exchange_strong(current, writer)) return 0;
                continue;
            }
            if (!write && !(current >> 32)) {
                if (current == UINT32_MAX) return eagain;
                // Reserve bookkeeping before publishing the read. A failed
                // allocation must never leave the shared count incremented.
                std::lock_guard lock(metadata);
                const auto [found, inserted] = shared_rw_readers.try_emplace(reader, 0);
                if (state.compare_exchange_strong(current, current + 1)) { ++found->second; return 0; }
                if (inserted) shared_rw_readers.erase(found);
                continue;
            }
            if (attempt) return ebusy;
            const auto result = shared_wait::wait(reader.first, [&] {
                const auto held = state.load();
                return write ? held != 0 : (held >> 32) != 0;
            }, std::chrono::steady_clock::now() + poll_period, [this] { return stopping(); });
            if (result == shared_wait::Result::stopped) { stop_point(); return ecanceled; }
            // Guest callbacks may unwind. Invoke them after unregistering
            // the wait slot, then resume waiting without returning EINTR.
            if (process.poll_wait_signals) process.poll_wait_signals();
        }
    }

    std::uint32_t private_rwlock(const std::shared_ptr<Rwlock>& value, bool write, bool attempt) {
        const auto identity = process.current_thread()->identity;
        Rwlock::Waiter request{0, write};
        {
            std::lock_guard lock(metadata);
            const auto handle = handles.find(identity);
            if (handle != handles.end()) {
                const auto schedule = schedules.find(handle->second);
                if (schedule != schedules.end() && schedule->second.policy != pthread_sched::other)
                    request.rank = 1U + 2U * static_cast<unsigned>(schedule->second.param) + (write ? 1U : 0U);
            }
        }
        std::unique_lock lock(value->gate);
        if (value->writer == identity || (write && value->readers.contains(identity))) return attempt ? ebusy : edeadlk;
        const auto ready = [&] {
            if (value->writer || (write && !value->readers.empty())) return false;
            if (!write && value->readers.contains(identity)) return true;
            // FIFO within a rank. Readers can enter as a group until the
            // first writer. At equal FIFO/RR priorities writers take precedence.
            for (const auto* other : value->waiters) {
                if (other == &request || other->rank < request.rank) break;
                if (write || other->write) return false;
            }
            return true;
        };
        if (!ready()) {
            if (attempt) return ebusy;
            auto& queue = value->waiters;
            const auto before = std::find_if(queue.begin(), queue.end(),
                [&](const auto* other) { return other->rank < request.rank; });
            queue.insert(before, &request);
            try {
                while (!ready()) {
                    value->changed.wait_for(lock, poll_period);
                    lock.unlock();
                    if (process.poll_wait_signals) process.poll_wait_signals();
                    lock.lock();
                    if (stopping()) { stop_point(); break; }
                }
            } catch (...) {
                if (!lock.owns_lock()) lock.lock();
                std::erase(queue, &request);
                value->changed.notify_all();
                throw;
            }
            std::erase(queue, &request);
            if (stopping()) { value->changed.notify_all(); return ecanceled; }
        }
        if (write) value->writer = identity;
        else ++value->readers[identity];
        return 0;
    }
    std::uint32_t pshared_lock(transmute::GuestMemory& memory, std::uint64_t address, bool attempt) {
        auto state = word(address + 16), owner = word(address + 20), depth = word(address + 24);
        const auto type = memory.read32(address + 12);
        const auto me = shared_wait::owner_token();
        if (state.load() != 0 && owner.load() == me) {
            if (type == 2) { depth.fetch_add(1); return 0; }
            return attempt ? ebusy : edeadlk;
        }
        std::uint32_t current = 0;
        if (!state.compare_exchange_strong(current, 1)) {
            if (attempt) return ebusy;
            const auto key = shared_key(address + 16);
            if (!key) return einval;
            if (current != 2) current = state.exchange(2);
            while (current != 0) {
                const auto result = shared_wait::wait(*key, [&] { return state.load() == 2; },
                    std::chrono::steady_clock::time_point::max(), [this] { return stopping(); });
                if (result == shared_wait::Result::stopped) { stop_point(); return ecanceled; }
                current = state.exchange(2);
            }
        }
        owner.store(me);
        depth.store(1);
        return 0;
    }
    std::uint32_t pshared_unlock(transmute::GuestMemory& memory, std::uint64_t address) {
        auto state = word(address + 16), owner = word(address + 20), depth = word(address + 24);
        if (state.load() == 0 || owner.load() != shared_wait::owner_token()) return eperm;
        if (memory.read32(address + 12) == 2 && depth.load() > 1) { depth.fetch_sub(1); return 0; }
        owner.store(0);
        depth.store(0);
        if (state.exchange(0) == 2) {
            if (const auto key = shared_key(address + 16)) shared_wait::wake(*key, false);
        }
        return 0;
    }
    // Either kind of mutex (a condition variable may pair with both).
    std::uint32_t lock_any(transmute::GuestMemory& memory, std::uint64_t address) {
        if (pshared_mutex(memory, address)) return pshared_lock(memory, address, false);
        return mutex_lock(object(mutexes, memory, address, mutex_size), false);
    }
    std::uint32_t unlock_any(transmute::GuestMemory& memory, std::uint64_t address) {
        if (pshared_mutex(memory, address)) return pshared_unlock(memory, address);
        return mutex_unlock(object(mutexes, memory, address, mutex_size));
    }
    // pthread_cond_[timed]wait on a process-shared condition variable.
    std::uint32_t pshared_cond_wait(transmute::GuestMemory& memory, std::uint64_t condition, std::uint64_t mutex,
                                    std::chrono::system_clock::time_point deadline) {
        auto sequence = word(condition + 16);
        const auto key = shared_key(condition + 16);
        if (!key) return einval;
        const auto start = sequence.load();
        const auto released = unlock_any(memory, mutex);
        if (released != 0) return released;
        const auto remaining = deadline - std::chrono::system_clock::now();
        const auto steady = deadline == std::chrono::system_clock::time_point::max() ||
                remaining > std::chrono::hours(24 * 365 * 100)
            ? std::chrono::steady_clock::time_point::max()
            : std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(remaining);
        const auto result = shared_wait::wait(*key, [&] { return sequence.load() == start; }, steady,
                                              [this] { return stopping(); });
        if (result == shared_wait::Result::stopped) stop_point();
        const auto acquired = lock_any(memory, mutex);
        if (acquired != 0) return acquired;
        return result == shared_wait::Result::timed_out ? etimedout : 0;
    }

    void cleanup(ThreadContext& thread, Worker* worker = nullptr) {
        thread.pthread_exiting = true;
        std::uint64_t handle = 0;
        {
            std::lock_guard lock(metadata);
            // Darwin disables cancellation and restores deferred mode before
            // running either the cleanup chain or thread-specific destructors.
            if (const auto mode = cancel_modes.find(thread.identity); mode != cancel_modes.end())
                mode->second = {0U, 2U};
            const auto found = handles.find(thread.identity);
            if (found != handles.end()) handle = found->second;
        }
        // Darwin's public pthread handle exposes the cleanup-chain pointer at
        // offset eight. Guest records are {routine, argument, next}, all LP64.
        std::unordered_set<std::uint64_t> visited;
        while (handle != 0 && thread.engine->read64(handle + 8) != 0) {
            const auto record = thread.engine->read64(handle + 8);
            if (!accessible(*thread.engine, record, 24, false) || !visited.insert(record).second)
                throw std::runtime_error("invalid Darwin pthread cleanup chain");
            const auto function = thread.engine->read64(record);
            const auto argument = thread.engine->read64(record + 8);
            const auto next = thread.engine->read64(record + 16);
            if (function == 0) throw std::runtime_error("null Darwin pthread cleanup routine");
            thread.engine->write64(handle + 8, next);
            const std::array<std::uint64_t, 1> arguments{argument};
            static_cast<void>(EngineAdapter(*thread.engine).call(function, arguments));
        }
        while (!thread.finalizers.empty()) {
            const auto [function, argument] = thread.finalizers.back();
            thread.finalizers.pop_back();
            const std::array<std::uint64_t, 1> arguments{argument};
            static_cast<void>(EngineAdapter(*thread.engine).call(function, arguments));
        }
        // POSIX permits four destructor passes when callbacks repopulate keys.
        auto& memory = process.main_engine();
        for (unsigned pass = 0; pass < 4; ++pass) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> pending;
            {
                std::lock_guard lock(metadata);
                const auto tsd = tsd_arrays.find(thread.identity);
                for (const auto& [key, destructor] : keys) {
                    if (!destructor) continue;
                    if (key < tsd_slots) {
                        if (tsd == tsd_arrays.end()) continue;
                        const auto slot = tsd->second + key * 8;
                        if (const auto value = memory.read64(slot)) { pending.emplace_back(destructor, value); memory.write64(slot, 0); }
                    } else if (const auto value = thread.key_values.find(key); value != thread.key_values.end() && value->second) {
                        pending.emplace_back(destructor, value->second);
                        value->second = 0;
                    }
                }
            }
            if (pending.empty()) break;
            for (const auto& [function, argument] : pending) {
                const std::array<std::uint64_t, 1> arguments{argument};
                static_cast<void>(EngineAdapter(*thread.engine).call(function, arguments));
            }
        }
        if (thread.engine != &process.main_engine()) {
            std::uint64_t ending = 0;
            {
                std::lock_guard handles_lock(metadata);
                if (const auto entry = handles.find(thread.identity); entry != handles.end()) ending = entry->second;
            }
            const auto [stack_low, stack_high] = thread.engine->stack_bounds();
            if (worker) worker->ended_stack = {stack_low, stack_high};
            if (ending) introspect(*thread.engine, 3, ending, stack_low, stack_high - stack_low);
            // A detached worker may be the last one created. Deliver DESTROY
            // while its guest context is still valid, without waiting for a
            // future create/join call to reap its host thread.
            if (worker && ending) {
                bool detached;
                {
                    std::lock_guard lock(worker->mutex);
                    worker->terminated = true;
                    detached = worker->detached;
                }
                if (detached)
                    introspect(*thread.engine, 4, ending, ending, thread_object_size, worker);
            }
        }
        // A thread that ends drains its autorelease pools here; exit() drains them only after the atexit
        // handlers and static destructors (ThreadContext::exiting_process).
        if (process.cleanup_objects && !thread.exiting_process) process.cleanup_objects(thread);
        {
            std::lock_guard lock(metadata);
            forget_cancel_locked(thread.identity);
        }
        // A thread's TSD array goes with it, but the main thread's lasts as long as the process: image
        // terminators and atexit handlers run after this and still read it (mimalloc's process detach).
        if (thread.engine != &process.main_engine()) {
            set_engine_thread_readonly_pointer(*thread.engine, 0);
            {
                std::lock_guard lock(metadata);
                tsd_arrays.erase(thread.identity);
            }
            // The TSD is part of the handle, released after join or reap.
            thread.pthread_storage = 0;
            if (auto& cache = tsd_cache(); cache.owner == serial && cache.identity == thread.identity) cache = {};
        }
        // So do the main thread's thread-local variables, as Darwin's: a static destructor or atexit handler that
        // reads one (LibreOffice's strncmp after its last document) would otherwise fault on a released block.
        if (thread.engine == &process.main_engine()) return;
        for (const auto& [module, address] : thread.tls_blocks) {
            static_cast<void>(module);
            process.release_guest(address);
        }
        thread.tls_blocks.clear();
        thread.tlv_addresses.clear();
        if (thread.tlv_table) process.main_engine().fill_bytes(thread.tlv_table, 0, tlv_table_entries * 8);
    }

    // The host join releases an OS thread. It must not consume the guest's
    // pthread_join claim, even when shutdown or a creator gets here first.
    static void collect_host(Worker& worker) {
        std::unique_lock lock(worker.mutex);
        worker.changed.wait(lock, [&] { return !worker.collecting; });
        if (!worker.host.joinable()) return;
        worker.collecting = true;
        lock.unlock();
        try {
            worker.host.join();
        } catch (...) {
            lock.lock();
            worker.collecting = false;
            worker.changed.notify_all();
            throw;
        }
        lock.lock();
        worker.collecting = false;
        worker.changed.notify_all();
    }

    void forget_worker_locked(const Worker& worker) {
        workers.erase(worker.handle);
        handles.erase(worker.identity);
        schedules.erase(worker.handle);
        thread_qos.erase(worker.identity);
        names.erase(worker.identity);
        tsd_arrays.erase(worker.identity);
        // A late request may have raced with the end of cleanup.
        forget_cancel_locked(worker.identity);
        ++worker_generation;
    }

    // Drop execution resources as soon as the host has returned. A joinable
    // record retains its result, exception, identity and guest object until
    // its actual joiner (or a late detach) releases the pthread_t.
    void retire_completed(const std::shared_ptr<Worker>& worker, bool guest_join = false) {
        std::shared_ptr<transmute::ReferenceEngine> engine;
        std::shared_ptr<ThreadContext> context;
        bool notify;
        {
            std::lock_guard gate(worker->mutex);
            if (!worker->finished || worker->collecting || worker->host.joinable()) return;
            std::lock_guard lock(metadata);
            const auto entry = workers.find(worker->handle);
            if (entry == workers.end() || entry->second != worker) return;
            if (worker->engine) {
                engine = std::move(worker->engine);
                context = std::move(worker->context);
                --resident_workers;
                ++worker_generation;
            }
            if (worker->notifying || !(guest_join ? worker->joined : worker->detached)) return;
            forget_worker_locked(*worker);
            notify = !worker->mach_only && (!worker->detached || !worker->terminated);
        }
        // No lifecycle or registry lock may be held across a guest hook.
        try {
            if (notify)
                introspect(process.calling_engine(), 4, worker->handle, worker->handle, thread_object_size, worker.get());
        } catch (...) {
            process.release_guest(worker->handle);
            throw;
        }
        process.release_guest(worker->handle);
    }

    // Publish once, after all guest work. This list requires no allocation
    // on the exiting host thread and avoids rescanning every deferred join.
    void enqueue_finished(const std::shared_ptr<Worker>& worker) {
        std::lock_guard lock(metadata);
        worker->next_finished = std::move(finished_head);
        finished_head = worker;
    }

    std::shared_ptr<Worker> pop_finished_locked() {
        auto worker = std::move(finished_head);
        if (worker) finished_head = std::move(worker->next_finished);
        return worker;
    }

    void reap() {
        for (std::size_t count = 0; count < max_resident; ++count) {
            std::shared_ptr<Worker> worker;
            {
                std::lock_guard lock(metadata);
                worker = pop_finished_locked();
            }
            if (!worker) break;
            try {
                collect_host(*worker);
            } catch (...) {
                enqueue_finished(worker);
                throw;
            }
            retire_completed(worker);
        }
    }

    // Darwin arm_thread_state64_t is 29 general registers, FP, LR, SP, PC,
    // CPSR and padding. The ordinary guest worker entry contract takes a
    // function, x0 and a borrowed stack. Decline other register images rather
    // than silently dropping a caller's continuation or initial conditions.
    static std::uint32_t mach_start(const transmute::CpuState& state, transmute::GuestMemory& memory,
                                    ThreadAttribute& attribute, std::uint64_t& routine, std::uint64_t& argument) {
        constexpr std::uint32_t arm_thread_state64 = 6, word_count = 68;
        constexpr std::uint32_t invalid_address = 1, invalid_argument = 4, not_supported = 46;
        if (static_cast<std::uint32_t>(state.x[0]) != libsystem::headless_task_port ||
            static_cast<std::uint32_t>(state.x[1]) != arm_thread_state64 ||
            static_cast<std::uint32_t>(state.x[3]) != word_count) return invalid_argument;
        const auto registers = state.x[2];
        if (!accessible(memory, registers, word_count * 4, false) || !accessible(memory, state.x[4], 4))
            return invalid_address;
        const auto sp = memory.read64(registers + 31 * 8);
        const auto pc = memory.read64(registers + 32 * 8);
        if (!pc || (pc & 3) || !sp || (sp & 15)) return invalid_argument;
        const auto code = memory.query_region(pc);
        if (!code || !code->mapped || !code->executable || !code->readable || code->size < 4 ||
            pc - code->base > code->size - 4) return invalid_address;
        // A Mach stack need not satisfy PTHREAD_STACK_MIN. Only expose the
        // portion below SP in this writable guest mapping, never a host stack
        // or an uncommitted reservation reported as a potential heap range.
        const auto stack = memory.query_region(sp - 1);
        if (!stack || !stack->mapped || !stack->readable || !stack->writable || sp <= stack->base ||
            sp - stack->base < 16 || sp - stack->base > stack->size) return invalid_address;
        for (unsigned index = 1; index <= 30; ++index)
            if (memory.read64(registers + index * 8)) return not_supported;
        if (memory.read32(registers + 33 * 8)) return not_supported;
        attribute.stack_top = sp;
        attribute.stack_size = std::min(sp - stack->base, EngineAdapter::maximum_stack_size);
        attribute.detached = true;
        routine = pc;
        argument = memory.read64(registers);
        return 0;
    }

    enum class Creation { regular, suspended, from_mach, mach };
    void create(transmute::CpuState& state, transmute::GuestMemory& memory, Creation kind) {
        const bool mach = kind == Creation::mach;
        const auto resource_error = mach ? 6U : eagain;   // KERN_RESOURCE_SHORTAGE
        if (stopping()) { state.x[0] = resource_error; return; }
        auto routine = state.x[2], argument = state.x[3];
        const auto output = mach ? state.x[4] : state.x[0];
        ThreadAttribute attribute;
        if (mach) {
            if (auto error = mach_start(state, memory, attribute, routine, argument)) { state.x[0] = error; return; }
        } else if (!accessible(memory, output, 8) || !routine) {
            state.x[0] = einval;
            return;
        }
        reap();
        pthread_sched::Scheduling schedule;
        std::uint32_t attr_qos = 0;
        std::int32_t attr_relative = 0;
        if (!mach && state.x[1] != 0) {
            std::lock_guard lock(metadata);
            const auto found = thread_attributes.find(state.x[1]);
            if (found == thread_attributes.end()) { state.x[0] = einval; return; }
            attribute = found->second;
            const auto attr = state.x[1];
            if (!accessible(memory, attr, 64, false) || memory.read64(attr) != pthread_sched::attr_magic) {
                state.x[0] = einval; return;
            }
            // libpthread copies the attributes into the new thread even
            // when inheritsched is PTHREAD_INHERIT_SCHED. Explicit scheduling
            // parameters take precedence over a previously requested QoS.
            schedule.policy = memory.read32(attr + pthread_sched::attr_policy);
            if (!pthread_sched::valid_policy(schedule.policy)) { state.x[0] = einval; return; }
            schedule.param = memory.read64(attr + pthread_sched::attr_param);
            if (!memory.read32(attr + pthread_sched::attr_schedset)) {
                attr_qos = memory.read32(attr + pthread_sched::attr_qos);
                attr_relative = static_cast<std::int32_t>(memory.read32(attr + pthread_sched::attr_relative));
                if (attr_qos && !valid_qos(attr_qos, attr_relative)) { state.x[0] = einval; return; }
            }
        }
        auto worker = std::make_shared<Worker>();
        worker->detached = attribute.detached;
        worker->borrowed_stack = attribute.stack_top != 0;
        worker->suspend_count = kind == Creation::suspended ? 1U : 0U;
        // The extra 12 KiB belong to libpthread's own allocation. A client
        // supplies exactly the usable range and remains responsible for it.
        worker->stack_size = attribute.size() + (attribute.stack_top ? 0 : pthread_t_offset);
        if (attribute.stack_top && (attribute.stack_top <= worker->stack_size ||
            !accessible(memory, attribute.stack_top - worker->stack_size, worker->stack_size))) {
            state.x[0] = mach ? 1U : einval;
            return;
        }
        if (worker->stack_size > EngineAdapter::maximum_stack_size) { state.x[0] = resource_error; return; }
        worker->start_routine = routine;
        const auto entry = !mach && introspection_hook.load() ? start_trampoline : routine;
#ifdef ALCHEMY_WITH_GUI
        DeferredFrameworks::complete(process, "providers: first worker");
#endif
        worker->engine = EngineAdapter(process.calling_engine()).create_worker(entry, argument, worker->stack_size,
                                                                               attribute.stack_top);
        worker->engine->set_instruction_limit(process.instruction_limit);
        worker->engine->set_jit_profiling(process.jit_stats);
        worker->context = process.thread(*worker->engine);
        worker->context->mach_only = mach;
        worker->mach_only = mach;
        worker->identity = worker->context->identity;
        // A raw Mach worker needs a unique registry key for shutdown and
        // reaping, but never publishes a pthread handle or joins its list.
        worker->handle = process.allocate_guest(mach ? 8 : thread_object_size);
        if (!mach) memory.write64(worker->handle, 0x544852440001ULL);
        std::unique_lock start_lock(worker->mutex);
        {
            std::lock_guard lock(metadata);
            if (closing.load() || resident_workers >= max_resident || workers.size() >= max_records) {
                process.release_thread(*worker->engine);
                process.release_guest(worker->handle);
                state.x[0] = resource_error;
                return;
            }
            workers.emplace(worker->handle, worker);
            ++resident_workers;
            if (!mach) {
                handles.emplace(worker->context->identity, worker->handle);
                schedules.emplace(worker->handle, schedule);
            }
            if (attr_qos) set_qos_locked(*worker->context, attr_qos, attr_relative);
            ++worker_generation;
        }
        // A failed CREATE hook, signal inheritance or host launch must not
        // strand a slot or leave shutdown waiting for a worker that never ran.
        const auto discard_start = [&](bool destroy) {
            {
                std::lock_guard lock(metadata);
                --resident_workers;
                forget_worker_locked(*worker);
            }
            worker->finished = worker->joined = true;
            worker->changed.notify_all();
            start_lock.unlock();
            std::exception_ptr failure;
            if (destroy && !mach && kind != Creation::from_mach) {
                try {
                    introspect(process.calling_engine(), 4, worker->handle, worker->handle, thread_object_size, worker.get());
                } catch (...) { failure = std::current_exception(); }
            }
            process.release_thread(*worker->engine);
            process.release_guest(worker->handle);
            if (failure) std::rethrow_exception(failure);
        };
        try {
            // pthread_create_from_mach_thread skips CREATE in the caller, which
            // may not have a pthread environment. The new pthread still gets START.
            if (!mach) memory.write64(output, worker->handle);
            if (!mach && kind != Creation::from_mach)
                introspect(process.calling_engine(), 1, worker->handle, worker->handle, thread_object_size, worker.get());
            // The new thread's signal mask is its creator's, its pending set empty (process/process_model.cpp).
            if (const auto inherit = process.resolve("/usr/lib/libSystem.B.dylib", "___alchemy_signal_inherit")) {
                const std::array<std::uint64_t, 1> arguments{worker->identity};
                static_cast<void>(EngineAdapter(process.calling_engine()).call(inherit->address, arguments));
            }
        } catch (...) {
            discard_start(false);
            throw;
        }
        try {
            const auto owned = shared_from_this();
            worker->host = std::thread([owned, worker] {
                std::uint64_t instructions = 0;
                try {
                    const GuestStopScope stoppable;   // caught below
                    {
                        std::unique_lock gate(worker->mutex);
                        while (worker->suspend_count > 0 && !owned->stopping()) {
                            worker->changed.wait_for(gate, poll_period);
                        }
                        if (owned->stopping()) throw GuestThreadStop{};
                    }
                    const auto array = worker->context->mach_only ? 0 : owned->tsd_array(*worker->context, worker->handle);
                    if (!worker->initial_keys.empty()) {
                        std::lock_guard lock(owned->metadata);
                        for (const auto& [key, value] : worker->initial_keys) {
                            if (!owned->keys.contains(key)) continue;
                            if (key < tsd_slots) worker->engine->write64(array + key * 8, value);
                            else worker->context->key_values[key] = value;
                        }
                        worker->initial_keys.clear();
                    }
                    instructions = worker->engine->run().instructions;
                    worker->result = worker->context->exit_value.value_or(worker->engine->state().x[0]);
                    owned->cleanup(*worker->context, worker.get());
                } catch (const GuestThreadStop&) {
                    // Stopped in a libSystem wait at process exit: no guest cleanup runs.
                } catch (const std::exception& error) {
                    std::ostringstream diagnostic;
                    diagnostic << error.what() << " [worker guest pc 0x" << std::hex << worker->engine->state().pc
                        << ", thread " << std::dec << worker->context->identity << ']';
                    worker->error = std::make_exception_ptr(std::runtime_error(diagnostic.str()));
                    // A detached or never-joined thread would otherwise fail silently
                    // (often while holding a guest lock that others then wait on).
                    std::fprintf(stderr, "alchemy: guest thread ended by an error: %s\n", diagnostic.str().c_str());
                } catch (...) { worker->error = std::current_exception(); }
                if (worker->context->objc_guest_initializer && owned->process.abandon_objc_initializer)
                    owned->process.abandon_objc_initializer(*worker->context);
                owned->process.record_worker_execution(instructions, worker->engine->jit_stats());
                owned->process.release_thread(*worker->engine);
                std::lock_guard lock(worker->mutex);
                worker->finished = true;
                owned->enqueue_finished(worker);
                worker->changed.notify_all();
            });
        } catch (const std::system_error&) {
            discard_start(true);
            state.x[0] = resource_error;
            return;
        } catch (...) {
            discard_start(true);
            throw;
        }
        if (mach) memory.write32(output, static_cast<std::uint32_t>(worker->context->identity));
        state.x[0] = 0;
    }

    void join(transmute::CpuState& state, transmute::GuestMemory& memory) {
        if (state.x[1] != 0 && !accessible(memory, state.x[1], 8)) { state.x[0] = einval; return; }
        std::shared_ptr<Worker> worker;
        {
            std::lock_guard lock(metadata);
            const auto found = workers.find(state.x[0]);
            if (found == workers.end()) { state.x[0] = esrch; return; }
            worker = found->second;
        }
        {
            std::lock_guard lock(worker->mutex);
            if (worker->identity == process.current_thread()->identity) { state.x[0] = edeadlk; return; }
            if (worker->detached || worker->joining || worker->joined) { state.x[0] = einval; return; }
            worker->joining = true;
        }
        const auto finish_join = [&worker](bool joined) {
            std::lock_guard lock(worker->mutex);
            worker->joined = joined;
            worker->joining = false;
            worker->changed.notify_all();
        };
        try {
            // A cancelled join leaves the target joinable. Only enter the
            // host join once its guest and cleanup code have finished.
            for (;;) {
                if (cancel_point(state)) { finish_join(false); return; }
                if (stopping()) { stop_point(); state.x[0] = ecanceled; finish_join(false); return; }
                // The target may be the forking pthread. Park only before
                // acquiring its lifecycle lock, never while waiting with it.
                engine_fork_wait_checkpoint(process.calling_engine());
                std::unique_lock lock(worker->mutex);
                if (worker->finished) break;
                worker->changed.wait_for(lock, poll_period);
            }
            collect_host(*worker);
        } catch (...) {
            finish_join(false);
            throw;
        }
        finish_join(true);
        auto failure = worker->error;
        if (!failure && state.x[1] != 0) {
            try { memory.write64(state.x[1], worker->result); }
            catch (...) { failure = std::current_exception(); }
        }
        retire_completed(worker, true);
        if (failure) std::rethrow_exception(failure);
        reap();
        state.x[0] = 0;
    }

    void join_all() {
        const auto main = process.thread(process.main_engine());
        bool graceful = main->exit_value.has_value() && !process.requested_exit();
        for (;;) {
            std::vector<std::shared_ptr<Worker>> values;
            std::uint64_t generation;
            {
                std::lock_guard lock(metadata);
                if (!graceful) closing.store(true);
                generation = worker_generation;
                values.reserve(workers.size());
                for (const auto& entry : workers) values.push_back(entry.second);
            }
            if (graceful) {
                // pthread_exit of the initial thread lets peers keep creating
                // and joining threads. Taking even a finished peer's join
                // claim here could steal a result from a surviving pthread.
                for (const auto& worker : values) {
                    std::unique_lock lock(worker->mutex);
                    while (!worker->finished && !process.requested_exit())
                        worker->changed.wait_for(lock, poll_period);
                    if (process.requested_exit()) break;
                }
                std::lock_guard lock(metadata);
                if (generation != worker_generation && !process.requested_exit()) continue;
                // The whole stable roster finished, or a peer exited the
                // process. No new worker may enter during host collection.
                closing.store(true);
                graceful = false;
            }
            std::exception_ptr failure;
            for (const auto& worker : values) {
                collect_host(*worker);
                if (worker->error && !failure) failure = worker->error;
            }
            std::lock_guard lock(metadata);
            // Unlink iteratively so shutdown never recursively destroys a
            // long chain of completions on a small host stack.
            while (finished_head) pop_finished_locked();
            if (failure) std::rethrow_exception(failure);
            if (generation == worker_generation) break;
        }
    }

    // ---- in-memory os_unfair_lock (engines with TPIDRRO_EL0 / direct host VA) ----
    // The 32-bit guest lock word holds:
    //   0               unlocked
    //   owner_token     locked by owner_token (even, non-zero), no waiters
    //   owner_token | 1 locked by owner_token, waiters present (wake on unlock)
    // Uncontended lock/trylock/unlock run directly in guest ARM64 fast paths
    // (1 fused x64 LOCK CMPXCHG); contention, errors and unset-TSD threads
    // fall through here.
    bool unfair_lock_in_memory(transmute::GuestMemory& memory, std::uint64_t address, bool attempt) {
        if (!address || (address & 3) != 0 || !accessible(memory, address, 4)) {
            if (attempt) return false;
            throw std::runtime_error("os_unfair_lock_lock failed (recursive acquisition or invalid lock)");
        }
        static_cast<void>(own_tsd());
        const auto me = unfair_token(process.current_thread()->identity);
        auto atom = word(address);
        std::uint32_t expected = 0;
        if (atom.compare_exchange_strong(expected, me, std::memory_order_acquire, std::memory_order_relaxed)) return true;
        if ((expected & ~1u) == me) {
            if (attempt) return false;
            throw std::runtime_error("os_unfair_lock_lock failed (recursive acquisition or invalid lock)");
        }
        if (attempt) return false;
        auto& bucket = unfair_bucket(address);
        std::unique_lock lock(bucket.gate);
        for (;;) {
            std::uint32_t current = atom.load(std::memory_order_acquire);
            if (current == 0) {
                if (atom.compare_exchange_strong(current, me | 1u, std::memory_order_acquire, std::memory_order_relaxed))
                    return true;
                continue;
            }
            if ((current & ~1u) == me)
                throw std::runtime_error("os_unfair_lock_lock failed (recursive acquisition or invalid lock)");
            if ((current & 1u) == 0) {
                if (!atom.compare_exchange_strong(current, current | 1u, std::memory_order_relaxed, std::memory_order_relaxed))
                    continue;
            }
            bucket.changed.wait_for(lock, poll_period);
            if (stopping()) {
                lock.unlock();
                stop_point();
                throw std::runtime_error("os_unfair_lock_lock interrupted by process exit");
            }
        }
    }

    void unfair_unlock_in_memory(transmute::GuestMemory& memory, std::uint64_t address) {
        if (!address || (address & 3) != 0 || !accessible(memory, address, 4))
            throw std::runtime_error("os_unfair_lock_unlock of a lock not owned by this thread");
        static_cast<void>(own_tsd());
        const auto me = unfair_token(process.current_thread()->identity);
        auto atom = word(address);
        std::uint32_t current = atom.load(std::memory_order_relaxed);
        if ((current & ~1u) != me)
            throw std::runtime_error("os_unfair_lock_unlock of a lock not owned by this thread");
        if (current == me &&
            atom.compare_exchange_strong(current, 0, std::memory_order_release, std::memory_order_relaxed))
            return;
        auto& bucket = unfair_bucket(address);
        {
            std::lock_guard lock(bucket.gate);
            atom.store(0, std::memory_order_release);
        }
        bucket.changed.notify_all();
    }

    // Guest ARM64 fast paths packed into one read-execute page (zero host transitions):
    //   _pthread_equal, _pthread_self, _pthread_getspecific,
    //   _os_unfair_lock_{trylock,lock,lock_with_options,unlock}.
    std::uint64_t fast_path_page{};
    std::uint64_t fast_path_cursor{};
    std::uint64_t emit_fast_path(std::span<const std::uint32_t> code, std::optional<std::uint64_t> slow_host) {
        auto& memory = process.main_engine();
        if (!fast_path_page) {
            fast_path_page = process.allocate_guest(1024, 16);
            fast_path_cursor = fast_path_page;
        }
        const auto start = (fast_path_cursor + 15) & ~std::uint64_t{15};
        for (std::size_t i = 0; i < code.size(); ++i) memory.write32(start + i * 4, code[i]);
        auto end = start + code.size() * 4;
        if (slow_host) {
            memory.write64(end, *slow_host);
            end += 8;
        }
        fast_path_cursor = end;
        return start;
    }
    void finalize_fast_paths() {
        if (fast_path_page) process.main_engine().set_memory_access(fast_path_page, true, false, true);
    }

    // Guest fast path of __tlv_bootstrap (engines with a thread pointer): the
    // descriptor's module id indexes this thread's table at TPIDR_EL0; an
    // empty table, entry or out-of-range id tail-calls the host handler
    // below, which fills the entry. Like Darwin's tlv_get_addr it clobbers
    // only x0, x16 and x17 (and not the flags):
    //   ldr x16, [x0, #8]; lsr x17, x16, #10; cbnz x17, slow
    //   mrs x17, tpidr_el0; cbz x17, slow; ldr x17, [x17, x16, lsl #3]; cbz x17, slow
    //   ldr x16, [x0, #16]; add x0, x17, x16; ret
    //   slow: ldr x16, =host; br x16
    static constexpr std::uint64_t tlv_table_entries = 1024;
    std::uint64_t tlv_fast_path(std::uint64_t host) {
        static constexpr std::array<std::uint32_t, 12> code{
            0xf9400410, 0xd34afe11, 0xb5000111, 0xd53bd051, 0xb40000d1, 0xf8707a31,
            0xb4000091, 0xf9400810, 0x8b100220, 0xd65f03c0, 0x58000050, 0xd61f0200};
        const auto stub = process.allocate_guest(64, 16);
        auto& memory = process.main_engine();
        for (std::size_t i = 0; i < code.size(); ++i) memory.write32(stub + i * 4, code[i]);
        memory.write64(stub + 48, host);
        memory.set_memory_access(stub, true, false, true);
        return stub;
    }
    // Publishes `base` as this thread's TLS block of `module` to the fast path.
    void publish_tlv(ThreadContext& thread, transmute::GuestMemory& memory, std::uint64_t module, std::uint64_t base) {
        if constexpr (engine_has_thread_pointer<transmute::ReferenceEngine>) {
            // A short-lived fork worker uses the checked descriptor path.
            // It must neither overwrite the caller's table nor leak its own.
            if (ProcessContext::fork_child_guard()) return;
            if (module >= tlv_table_entries) return;
            if (!thread.tlv_table) {
                // Never released: a stale TPIDR_EL0 of an ended thread then
                // still reads zeroed memory (cleanup_thread clears it).
                const auto table = engine_heap_allocate(process.main_engine(), tlv_table_entries * 8, 16);
                thread.tlv_table = table ? *table : process.allocate_guest(tlv_table_entries * 8, 16);
                memory.fill_bytes(thread.tlv_table, 0, tlv_table_entries * 8);
            }
            memory.write64(thread.tlv_table + module * 8, base);
            set_engine_thread_pointer(process.calling_engine(), thread.tlv_table);
        } else {
            static_cast<void>(thread); static_cast<void>(memory); static_cast<void>(module); static_cast<void>(base);
        }
    }

    void tlv(transmute::CpuState& state, transmute::GuestMemory& memory) {
        const auto descriptor = state.x[0];
        auto thread = process.current_thread();
        // Fast path: every thread_local access of compiled code calls here.
        if (const auto cached = thread->tlv_addresses.find(descriptor); cached != thread->tlv_addresses.end()) {
            state.x[0] = cached->second;
            if constexpr (engine_has_thread_pointer<transmute::ReferenceEngine>) {
                const auto module = memory.read64(descriptor + 8);
                if (const auto block = thread->tls_blocks.find(module); block != thread->tls_blocks.end())
                    publish_tlv(*thread, memory, module, block->second);
            }
            return;
        }
        if (!accessible(memory, descriptor, 24, false)) throw std::runtime_error("invalid Darwin TLV descriptor");
        const auto module = memory.read64(descriptor + 8);
        const auto offset = memory.read64(descriptor + 16);
        for (const auto& image : process.images()) for (const auto& tls : image.tls) {
            if (tls.module_id != module || std::find(tls.descriptors.begin(), tls.descriptors.end(), descriptor) == tls.descriptors.end()) continue;
            if (tls.zero_fill_size > UINT64_MAX - tls.initial_data.size()) throw std::runtime_error("Darwin TLV size overflow");
            const auto size = tls.initial_data.size() + tls.zero_fill_size;
            if (offset >= size) throw std::runtime_error("Darwin TLV offset outside template");
            auto found = thread->tls_blocks.find(module);
            if (found == thread->tls_blocks.end()) {
                const auto base = process.allocate_guest(size, tls.alignment);
                memory.write_bytes(base, tls.initial_data);
                found = thread->tls_blocks.emplace(module, base).first;
                for (const auto initializer : tls.initializers) {
                    const std::array<std::uint64_t, 1> arguments{base};
                    static_cast<void>(EngineAdapter(process.calling_engine()).call(initializer, arguments));
                    if (thread->exit_value) EngineAdapter::require("thread exit from a nested guest callback");
                }
            }
            state.x[0] = found->second + offset;
            thread->tlv_addresses.emplace(descriptor, state.x[0]);
            publish_tlv(*thread, memory, module, found->second);
            return;
        }
        throw std::runtime_error("Darwin TLV descriptor references unpublished module");
    }

    void install() {
        const auto owned = shared_from_this();
        const auto add = [&](std::string name, auto operation) {
            static_cast<void>(process.install_function(std::move(name), [owned, operation](auto& state, auto& memory) {
                operation(*owned, state, memory);
            }));
        };
        // Hang dumps map pthread handles (a waiting _pthread_join's x0) to guest threads.
        process.at_hang_dump([weak = std::weak_ptr<Impl>(owned)]() -> std::string {
            const auto self = weak.lock();
            if (!self) return {};
            std::ostringstream text;
            text << "pthread handles (a _pthread_join waits on its x0):\n";
            std::lock_guard lock(self->metadata);
            for (const auto& [handle, worker] : self->workers) {
                text << "  0x" << std::hex << handle << " thread 0x" << worker->identity << std::dec;
                std::unique_lock state(worker->mutex, std::try_to_lock);
                if (!state) text << " (busy)";
                else text << (worker->finished ? " finished" : " running") << (worker->detached ? ", detached" : "")
                          << (worker->joining ? ", being joined" : "");
                text << '\n';
            }
            return text.str();
        });
        add("_pthread_create", [](auto& self, auto& s, auto& m) { self.create(s, m, Creation::regular); });
        add("_pthread_create_suspended_np", [](auto& self, auto& s, auto& m) { self.create(s, m, Creation::suspended); });
        add("_pthread_create_from_mach_thread", [](auto& self, auto& s, auto& m) { self.create(s, m, Creation::from_mach); });
        add("_thread_create_running", [](auto& self, auto& s, auto& m) { self.create(s, m, Creation::mach); });
        add("_thread_terminate", [](auto& self, auto& s, auto&) {
            const auto thread = self.process.current_thread();
            if (!thread->mach_only || static_cast<std::uint32_t>(s.x[0]) != thread->identity) {
                s.x[0] = 46;   // KERN_NOT_SUPPORTED: no asynchronous termination
                return;
            }
            s.x[0] = 0;
            s.x[30] = self.exit_shim;
        });
        // Release a thread created with pthread_create_suspended_np, including in the headless runtime.
        add("_thread_resume", [](auto& self, auto& s, auto&) {
            const auto port = static_cast<std::uint32_t>(s.x[0]);
            std::shared_ptr<Worker> worker;
            {
                std::lock_guard lock(self.metadata);
                for (const auto& [identity, handle] : self.handles) {
                    if (static_cast<std::uint32_t>(identity) == port) {
                        if (const auto found = self.workers.find(handle); found != self.workers.end()) worker = found->second;
                        break;
                    }
                }
            }
            if (!worker) { s.x[0] = 4; return; }   // KERN_INVALID_ARGUMENT
            std::lock_guard lock(worker->mutex);
            if (worker->suspend_count == 0) { s.x[0] = 5; return; }   // KERN_FAILURE (not suspended)
            if (--worker->suspend_count == 0) worker->changed.notify_all();
            s.x[0] = 0;   // KERN_SUCCESS
        });
        process.install_export("/usr/lib/libSystem.B.dylib", "___alchemy_thread_resume",
                               *process.resolve("/usr/lib/libSystem.B.dylib", "_thread_resume"));
        // pthread_introspection_hook_t pthread_introspection_hook_install(hook): the previous hook.
        add("_pthread_introspection_hook_install", [](auto& self, auto& s, auto&) { s.x[0] = self.introspection_hook.exchange(s.x[0]); });
        add("_pthread_introspection_setspecific_np", [](auto& self, auto& s, auto&) {
            const auto context = hook_context();
            if (context.owner != &self || context.event != 1 || !context.worker || context.worker->handle != s.x[0]) {
                s.x[0] = einval; return;
            }
            std::lock_guard lock(self.metadata);
            if (!self.keys.contains(s.x[1])) { s.x[0] = einval; return; }
            context.worker->initial_keys[s.x[1]] = s.x[2];
            s.x[0] = 0;
        });
        add("_pthread_introspection_getspecific_np", [](auto& self, auto& s, auto&) {
            const auto context = hook_context();
            if (context.owner != &self || context.event != 4 || !context.worker || context.worker->handle != s.x[0]) {
                s.x[0] = 0; return;
            }
            const auto& initial = context.worker->initial_keys;
            const auto found = initial.find(s.x[1]);
            s.x[0] = found == initial.end() ? 0 : found->second;
        });
        add("___alchemy_pthread_started", [](auto& self, auto& s, auto&) {
            const auto identity = self.process.current_thread()->identity;
            std::shared_ptr<Worker> worker;
            {
                std::lock_guard lock(self.metadata);
                if (const auto handle = self.handles.find(identity); handle != self.handles.end())
                    if (const auto found = self.workers.find(handle->second); found != self.workers.end()) worker = found->second;
            }
            if (!worker) throw std::runtime_error("Alchemy pthread start trampoline outside a pthread_create thread");
            const auto [low, high] = self.process.calling_engine().stack_bounds();
            self.introspect(self.process.calling_engine(), 2, worker->handle, low, high - low);
            s.x[0] = worker->start_routine;
        });
        // A cancellation point on entry; a join already waiting is not interrupted.
        add("_pthread_join", [](auto& self, auto& s, auto& m) { if (!self.cancel_point(s)) self.join(s, m); });
        if constexpr (engine_has_thread_readonly_pointer<transmute::ReferenceEngine>) {
            if (process.fast_path_allowed("_pthread_self")) {
                const auto host = process.install_function("__alchemy_pthread_self_slow",
                    [owned](auto& s, auto&) { static_cast<void>(owned->own_tsd()); s.x[0] = owned->self(); }, "alchemy.internal");
                // mrs x0, tpidrro_el0; cbz x0, slow; ldr x0, [x0]; ret; slow: ldr x16, =host; br x16
                static constexpr std::array<std::uint32_t, 6> code{
                    0xd53bd060u, 0xb4000060u, 0xf9400000u, 0xd65f03c0u, 0x58000050u, 0xd61f0200u};
                process.install_export("/usr/lib/libSystem.B.dylib", "_pthread_self", {emit_fast_path(code, host)});
            } else {
                add("_pthread_self", [](auto& self, auto& s, auto&) { s.x[0] = self.self(); });
            }
        } else {
            add("_pthread_self", [](auto& self, auto& s, auto&) { s.x[0] = self.self(); });
        }
        if (process.fast_path_allowed("_pthread_equal")) {
            // cmp x0, x1; cset x0, eq; ret
            static constexpr std::array<std::uint32_t, 3> code{0xeb01001fu, 0x9a9f17e0u, 0xd65f03c0u};
            process.install_export("/usr/lib/libSystem.B.dylib", "_pthread_equal", {emit_fast_path(code, std::nullopt)});
        } else {
            add("_pthread_equal", [](auto&, auto& s, auto&) { s.x[0] = s.x[0] == s.x[1] ? 1 : 0; });
        }
        add("_pthread_attr_init", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 64)) { s.x[0] = einval; return; }
            std::lock_guard lock(self.metadata); self.thread_attributes[s.x[0]] = {};
            const pthread_sched::Scheduling defaults;
            m.fill_bytes(s.x[0], 0, 64);
            m.write64(s.x[0], pthread_sched::attr_magic);
            m.write64(s.x[0] + pthread_sched::attr_param, defaults.param);
            m.write32(s.x[0] + pthread_sched::attr_policy, defaults.policy);
            m.write32(s.x[0] + pthread_sched::attr_inherit, 1); // PTHREAD_INHERIT_SCHED
            s.x[0] = 0;
        });
        add("_pthread_attr_destroy", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            if (!accessible(m, s.x[0], 8) || !self.thread_attributes.erase(s.x[0])) { s.x[0] = einval; return; }
            // Guard size and QoS accessors validate the in-memory attribute signature.
            m.write64(s.x[0], 0);
            s.x[0] = 0;
        });
        add("_pthread_attr_setscope", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            if (!self.thread_attributes.contains(s.x[0])) s.x[0] = einval;
            else s.x[0] = s.x[1] == 1 ? 0 : (s.x[1] == 2 ? 45 : einval);
        });
        add("_pthread_attr_getscope", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            if (!self.thread_attributes.contains(s.x[0]) || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            m.write32(s.x[1], 1); s.x[0] = 0;
        });
        add("_pthread_attr_setstacksize", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !valid_stack_size(s.x[1]) ||
                (found->second.stack_top && found->second.stack_top <= s.x[1])) { s.x[0] = einval; return; }
            found->second.stack_size = s.x[1]; s.x[0] = 0;
        });
        add("_pthread_attr_getstacksize", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata); const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !accessible(m, s.x[1], 8)) { s.x[0] = einval; return; }
            m.write64(s.x[1], found->second.size()); s.x[0] = 0;
        });
        // POSIX setstack takes the low address, while Darwin's legacy
        // setstackaddr takes the initial SP, even if setstacksize follows it.
        add("_pthread_attr_setstack", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !s.x[1] || s.x[1] % 16384 ||
                !valid_stack_size(s.x[2]) || s.x[1] > UINT64_MAX - s.x[2]) { s.x[0] = einval; return; }
            found->second.stack_top = s.x[1] + s.x[2];
            found->second.stack_size = s.x[2];
            s.x[0] = 0;
        });
        add("_pthread_attr_setstackaddr", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || s.x[1] % 16384 ||
                (s.x[1] && s.x[1] <= found->second.size())) { s.x[0] = einval; return; }
            found->second.stack_top = s.x[1];
            s.x[0] = 0;
        });
        add("_pthread_attr_getstack", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !accessible(m, s.x[1], 8) ||
                !accessible(m, s.x[2], 8)) { s.x[0] = einval; return; }
            const auto& attr = found->second;
            m.write64(s.x[1], attr.stack_top ? attr.stack_top - attr.size() : 0);
            m.write64(s.x[2], attr.size());
            s.x[0] = 0;
        });
        add("_pthread_attr_getstackaddr", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !accessible(m, s.x[1], 8)) { s.x[0] = einval; return; }
            m.write64(s.x[1], found->second.stack_top);
            s.x[0] = 0;
        });
        add("_pthread_attr_setdetachstate", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || (s.x[1] != 1 && s.x[1] != 2)) { s.x[0] = einval; return; }
            found->second.detached = s.x[1] == 2; s.x[0] = 0;
        });
        add("_pthread_attr_getdetachstate", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata); const auto found = self.thread_attributes.find(s.x[0]);
            if (found == self.thread_attributes.end() || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            m.write32(s.x[1], found->second.detached ? 2 : 1); s.x[0] = 0;
        });
        add("_pthread_cpu_number_np", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 8)) { self.process.set_errno(einval); s.x[0] = einval; return; }
            const auto cpu = host::system::current_processor();
            if (!cpu) {
                const auto error = libsystem::darwin_errno(cpu.error());
                self.process.set_errno(error);
                s.x[0] = error;
                return;
            }
            m.write64(s.x[0], *cpu);
            s.x[0] = 0;
        });
        add("___thread_selfid", [](auto& self, auto& s, auto&) {
            s.x[0] = ThreadContext::darwin_id(self.process.current_thread()->identity);
        });
        add("_pthread_self_is_exiting_np", [](auto& self, auto& s, auto&) {
            s.x[0] = self.process.current_thread()->pthread_exiting;
        });
        add("_pthread_threadid_np", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[1], 8)) { s.x[0] = einval; return; }
            if (!s.x[0] || ProcessContext::fork_child_guard()) {
                if (s.x[0] && s.x[0] != self.self()) { s.x[0] = esrch; return; }
                m.write64(s.x[1], ThreadContext::darwin_id(self.process.current_thread()->identity));
                s.x[0] = 0;
                return;
            }
            std::lock_guard lock(self.metadata);
            for (const auto& [identity, handle] : self.handles) if (handle == s.x[0]) {
                m.write64(s.x[1], ThreadContext::darwin_id(identity)); s.x[0] = 0; return;
            }
            s.x[0] = esrch;
        });
        // The size the thread asked for (the engine may round its stack up): the attribute's
        // size plus PTHREAD_T_OFFSET for a pthread_create thread, LC_MAIN's for the main thread.
        add("_pthread_get_stacksize_np", [](auto& self, auto& s, auto&) {
            const auto reported = [](std::pair<std::uint64_t, std::uint64_t> bounds, std::uint64_t requested) {
                const auto size = bounds.second - bounds.first;
                return requested && requested <= size ? requested : size;
            };
            if (s.x[0] == self.main_handle) {
                s.x[0] = reported(self.process.main_engine().stack_bounds(), self.process.main_stack_size);
                return;
            }
            const auto own = self.self();
            std::lock_guard lock(self.metadata); const auto found = self.workers.find(s.x[0]);
            if (found != self.workers.end()) { s.x[0] = reported(found->second->stack_bounds(), found->second->stack_size); return; }
            s.x[0] = s.x[0] == own ? reported(self.process.calling_engine().stack_bounds(), self.process.main_stack_size) : 0;
        });
        add("_pthread_get_stackaddr_np", [](auto& self, auto& s, auto&) {
            if (s.x[0] == self.main_handle) { s.x[0] = self.process.main_engine().stack_bounds().second; return; }
            const auto own = self.self();
            if (s.x[0] == own) { s.x[0] = self.process.calling_engine().stack_bounds().second; return; }
            std::lock_guard lock(self.metadata); const auto found = self.workers.find(s.x[0]);
            s.x[0] = found == self.workers.end() ? 0 : found->second->stack_bounds().second;
        });
        add("_pthread_sigmask", [](auto& self, auto& s, auto&) {
            const auto function = self.process.resolve("/usr/lib/libSystem.B.dylib", "_sigprocmask");
            if (!function) { s.x[0] = 78; return; }
            const std::array<std::uint64_t, 3> arguments{s.x[0], s.x[1], s.x[2]};
            const auto result = EngineAdapter(self.process.calling_engine()).call(function->address, arguments);
            s.x[0] = result == UINT64_MAX ? self.process.calling_engine().read32(self.process.current_thread()->errno_address) : 0;
        });
        // pthread_kill(thread, signal): to this thread as raise; to another thread of this process, a signal that
        // stays pending for it until it unblocks it or waits for signals (process/process_model.cpp).
        add("_pthread_kill", [](auto& self, auto& s, auto&) {
            if (s.x[1] > 31) { s.x[0] = einval; return; }
            const auto own = self.self();
            std::uint64_t identity{};
            {
                std::lock_guard lock(self.metadata);
                if (s.x[0] != own && !self.workers.contains(s.x[0])) { s.x[0] = esrch; return; }
                if (s.x[0] != own) for (const auto& [thread, handle] : self.handles) if (handle == s.x[0]) identity = thread;
            }
            if (!s.x[1]) { s.x[0] = 0; return; }
            const auto signal = s.x[1];
            const auto function = self.process.resolve("/usr/lib/libSystem.B.dylib", s.x[0] == own ? "_raise" : "___alchemy_signal_thread");
            if (!function) { s.x[0] = 78; return; }
            const auto result = s.x[0] == own
                ? EngineAdapter(self.process.calling_engine()).call(function->address, std::array<std::uint64_t, 1>{signal})
                : EngineAdapter(self.process.calling_engine()).call(function->address, std::array<std::uint64_t, 2>{identity, signal});
            s.x[0] = result == UINT64_MAX ? self.process.calling_engine().read32(self.process.current_thread()->errno_address) : 0;
        });
        add("_sched_yield", [](auto&, auto& s, auto&) { std::this_thread::yield(); s.x[0] = 0; });
        add("_pthread_atfork", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            if (self.fork_handlers.size() >= max_fork_handlers) { s.x[0] = 12; return; }
            try { self.fork_handlers.push_back({s.x[0], s.x[1], s.x[2]}); }
            catch (const std::bad_alloc&) { s.x[0] = 12; return; }
            s.x[0] = 0;
        });
        add("_pthread_setname_np", [](auto& self, auto& s, auto& m) {
            if (!s.x[0] || !accessible(m, s.x[0], 1, false)) { s.x[0] = 14; return; }
            bool terminated{};
            const auto bytes = m.read_string(s.x[0], 1, 64, &terminated);
            if (!terminated) { s.x[0] = 63; return; } // ENAMETOOLONG beyond MAXTHREADNAMESIZE - 1.
            const auto identity = self.process.current_thread()->identity;
            std::lock_guard lock(self.metadata); self.names[identity].assign(bytes.begin(), bytes.end()); s.x[0] = 0;
        });
        add("_pthread_getname_np", [](auto& self, auto& s, auto& m) {
            if (!s.x[2] || !accessible(m, s.x[1], s.x[2])) { s.x[0] = einval; return; }
            const auto own = self.self();
            const auto current = self.process.current_thread()->identity;
            std::lock_guard lock(self.metadata);
            std::optional<std::uint64_t> identity;
            if (s.x[0] == own) identity = current;
            else for (const auto& [thread, handle] : self.handles) if (handle == s.x[0]) identity = thread;
            if (!identity) { s.x[0] = esrch; return; }
            const auto found = self.names.find(*identity);
            const std::string name = found == self.names.end() ? std::string{} : found->second;
            const auto count = std::min<std::uint64_t>(name.size(), s.x[2] - 1);
            m.write_bytes(s.x[1], {reinterpret_cast<const std::uint8_t*>(name.data()), static_cast<std::size_t>(count)});
            m.write8(s.x[1] + count, 0); s.x[0] = 0;
        });
        add("_pthread_set_qos_class_self_np", [](auto& self, auto& s, auto&) {
            const auto qos = static_cast<std::uint32_t>(s.x[0]);
            const auto relative = static_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[1]));
            if (!valid_qos(qos, relative)) { s.x[0] = einval; return; }
            const auto thread = self.process.current_thread();
            std::lock_guard lock(self.metadata);
            self.set_qos_locked(*thread, qos, relative);
            s.x[0] = 0;
        });
        add("_qos_class_self", [](auto& self, auto& s, auto&) {
            s.x[0] = self.process.current_thread()->requested_qos;
        });
        add("_pthread_get_qos_class_np", [](auto& self, auto& s, auto& m) {
            if ((s.x[1] && !accessible(m, s.x[1], 4)) || (s.x[2] && !accessible(m, s.x[2], 4))) { s.x[0] = einval; return; }
            const auto own = self.self();
            const auto current = self.process.current_thread()->identity;
            std::lock_guard lock(self.metadata);
            std::optional<std::uint64_t> identity;
            if (s.x[0] == own) identity = current;
            else for (const auto& [thread, handle] : self.handles) if (handle == s.x[0]) { identity = thread; break; }
            if (!identity) { s.x[0] = esrch; return; }
            const auto [qos, relative] = self.qos_locked(*identity);
            if (s.x[1]) m.write32(s.x[1], qos);
            if (s.x[2]) m.write32(s.x[2], static_cast<std::uint32_t>(relative));
            s.x[0] = 0;
        });
        // int pthread_cancel(pthread_t): a request the thread acts on at its next cancellation point with
        // cancellation enabled: pthread_testcancel, pthread_cond_wait/timedwait (also while waiting, after taking
        // the mutex back), pthread_join and the cancellable sleep functions.
        add("_pthread_cancel", [](auto& self, auto& s, auto&) {
            const auto own = self.self();
            const auto identity = self.process.current_thread()->identity;
            std::lock_guard lock(self.metadata);
            std::uint64_t target = identity;
            if (s.x[0] != own) {
                const auto found = self.workers.find(s.x[0]);
                if (found == self.workers.end()) { s.x[0] = esrch; return; }
                target = found->second->identity;
            }
            self.cancel_requests.insert(target);
            self.cancel_count.store(self.cancel_requests.size());
            s.x[0] = 0;
        });
        for (const auto& [name, type] : std::array<std::pair<const char*, bool>, 2>{{{"_pthread_setcancelstate", false}, {"_pthread_setcanceltype", true}}}) {
            add(name, [type](auto& self, auto& s, auto& m) {
                // State 1/0 is enable/disable, type 2/0 deferred/asynchronous. Asynchronous cancellation acts at
                // the same points as deferred.
                const auto value = static_cast<std::uint32_t>(s.x[0]);
                if (type ? value != 0 && value != 2 : value > 1) { s.x[0] = einval; return; }
                if (s.x[1] && !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
                const auto thread = self.process.current_thread();
                std::lock_guard lock(self.metadata);
                const auto def = std::pair{thread->pthread_exiting ? 0U : 1U, 2U};
                auto it = self.cancel_modes.try_emplace(thread->identity, def.first, def.second).first;
                auto& slot = type ? it->second.second : it->second.first;
                if (s.x[1]) m.write32(s.x[1], slot);
                slot = value;
                if (it->second == def) self.cancel_modes.erase(it);
                s.x[0] = 0;
            });
        }
        add("_pthread_testcancel", [](auto& self, auto& s, auto&) { if (!self.cancel_point(s)) s.x[0] = 0; });
        add("_pthread_yield_np", [](auto&, auto& s, auto&) { std::this_thread::yield(); s.x[0] = 0; });
        // Darwin's bounds queries ignore the policy and leave errno alone.
        add("_sched_get_priority_min", [](auto&, auto& s, auto&) { s.x[0] = pthread_sched::default_priority - 16; });
        add("_sched_get_priority_max", [](auto&, auto& s, auto&) { s.x[0] = pthread_sched::default_priority + 16; });
        add("_pthread_getschedparam", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            const auto found = self.schedules.find(s.x[0]);
            if (found == self.schedules.end()) { s.x[0] = esrch; return; }
            if ((s.x[1] && !accessible(m, s.x[1], 4)) || (s.x[2] && !accessible(m, s.x[2], 8))) {
                s.x[0] = einval; return;
            }
            if (s.x[1]) m.write32(s.x[1], found->second.policy);
            if (s.x[2]) m.write64(s.x[2], found->second.param);
            s.x[0] = 0;
        });
        add("_pthread_setschedparam", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            const auto found = self.schedules.find(s.x[0]);
            if (found == self.schedules.end()) { s.x[0] = esrch; return; }
            const auto policy = static_cast<std::uint32_t>(s.x[1]);
            if (!pthread_sched::valid_policy(policy) || !accessible(m, s.x[2], 8, false)) { s.x[0] = einval; return; }
            const auto param = m.read64(s.x[2]);
            if (static_cast<std::uint32_t>(param) > pthread_sched::max_kernel_priority) { s.x[0] = einval; return; }
            found->second = {policy, param};
            s.x[0] = 0;
        });
        // Alchemy extension. Change just the priority, keeping the policy
        // and the opaque half of sched_param intact.
        add("_pthread_setschedprio", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            const auto found = self.schedules.find(s.x[0]);
            if (found == self.schedules.end()) { s.x[0] = esrch; return; }
            const auto priority = static_cast<std::uint32_t>(s.x[1]);
            if (priority > pthread_sched::max_kernel_priority) { s.x[0] = einval; return; }
            found->second.param = (found->second.param & 0xffffffff00000000ULL) | priority;
            s.x[0] = 0;
        });
        add("___alchemy_pthread_cleanup_push", [](auto& self, auto& s, auto& m) {
            const auto handle = self.self();
            if (!handle || !accessible(m, s.x[0], 24) || !s.x[1]) throw std::runtime_error("invalid Alchemy pthread cleanup record");
            m.write64(s.x[0], s.x[1]); m.write64(s.x[0] + 8, s.x[2]);
            m.write64(s.x[0] + 16, m.read64(handle + 8)); m.write64(handle + 8, s.x[0]); s.x[0] = 0;
        });
        add("___alchemy_pthread_cleanup_pop", [](auto& self, auto& s, auto& m) {
            const auto handle = self.self();
            if (!handle || !accessible(m, s.x[0], 24, false) || m.read64(handle + 8) != s.x[0]) throw std::runtime_error("unbalanced Alchemy pthread cleanup pop");
            const auto function = m.read64(s.x[0]), argument = m.read64(s.x[0] + 8);
            m.write64(handle + 8, m.read64(s.x[0] + 16));
            if (s.x[1] != 0) {
                const std::array<std::uint64_t, 1> arguments{argument};
                static_cast<void>(EngineAdapter(self.process.calling_engine()).call(function, arguments));
                if (self.process.current_thread()->exit_value) EngineAdapter::require("thread exit from a nested guest callback");
            }
            s.x[0] = 0;
        });
        add("_pthread_mach_thread_np", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            for (const auto& [identity, handle] : self.handles) {
                if (handle == s.x[0]) { s.x[0] = static_cast<std::uint32_t>(identity); return; }
            }
            s.x[0] = 0;
        });
        // pthread_from_mach_thread_np: the inverse of pthread_mach_thread_np
        // (NULL for a port that names no thread of this process).
        add("_pthread_from_mach_thread_np", [](auto& self, auto& s, auto&) {
            const auto port = static_cast<std::uint32_t>(s.x[0]);
            if (port == static_cast<std::uint32_t>(self.process.current_thread()->identity)) { s.x[0] = self.self(); return; }
            std::lock_guard lock(self.metadata);
            for (const auto& [identity, handle] : self.handles) {
                if (static_cast<std::uint32_t>(identity) == port) { s.x[0] = handle; return; }
            }
            s.x[0] = 0;
        });
        add("_pthread_detach", [](auto& self, auto& s, auto&) {
            std::shared_ptr<Worker> worker;
            { std::lock_guard lock(self.metadata); const auto found = self.workers.find(s.x[0]);
              if (found == self.workers.end()) { s.x[0] = esrch; return; } worker = found->second; }
            bool notify;
            {
                std::lock_guard lock(worker->mutex);
                if (worker->detached || worker->joining || worker->joined) { s.x[0] = einval; return; }
                worker->detached = true;
                // Before termination, the worker will deliver DESTROY.
                // Otherwise pin the handle while the detacher does so.
                notify = worker->terminated && self.introspection_hook.load();
                worker->notifying = notify;
            }
            std::exception_ptr failure;
            if (notify) {
                try {
                    self.introspect(self.process.calling_engine(), 4, worker->handle, worker->handle, thread_object_size, worker.get());
                } catch (...) { failure = std::current_exception(); }
                std::lock_guard lock(worker->mutex);
                worker->notifying = false;
            }
            // A creator may already have collected the host, including
            // during the hook above. No second completion will be queued.
            self.retire_completed(worker);
            if (failure) std::rethrow_exception(failure);
            s.x[0] = 0;
        });
        for (const auto& [name, attempt] : std::array<std::pair<const char*, bool>, 2>{{{"_pthread_mutex_lock", false}, {"_pthread_mutex_trylock", true}}}) {
            add(name, [attempt](auto& self, auto& s, auto& m) {
                if (self.pshared_mutex(m, s.x[0])) { s.x[0] = self.pshared_lock(m, s.x[0], attempt); return; }
                s.x[0] = self.mutex_lock(self.object(self.mutexes, m, s.x[0], mutex_size), attempt);
            });
        }
        add("_pthread_mutex_unlock", [](auto& self, auto& s, auto& m) { s.x[0] = self.unlock_any(m, s.x[0]); });
        add("_pthread_mutex_init", [](auto& self, auto& s, auto& m) {
            unsigned type = 0;
            bool process_shared = false;
            if (s.x[1] != 0) { std::lock_guard lock(self.metadata); const auto found = self.attributes.find(s.x[1]);
                if (found == self.attributes.end()) { s.x[0] = einval; return; } type = found->second;
                const auto scope = self.mutex_shared.find(s.x[1]);
                process_shared = scope != self.mutex_shared.end() && scope->second == 1; }
            // PTHREAD_PROCESS_SHARED inside a shared file mapping: the state lives in the object.
            if (process_shared && s.x[0] % 8 == 0 && accessible(m, s.x[0], mutex_size) && self.shared_key(s.x[0])) {
                if (self.pshared_mutex(m, s.x[0]) && Impl::word(s.x[0] + 16).load() != 0) { s.x[0] = ebusy; return; }
                m.write64(s.x[0] + 8, 0); m.write64(s.x[0] + 16, 0); m.write64(s.x[0] + 24, 0);
                m.write32(s.x[0] + 12, type); m.write32(s.x[0] + 8, Impl::pshared_mutex_magic);
                m.write64(s.x[0], Impl::mutex_signature); s.x[0] = 0; return;
            }
            const auto value = self.object(self.mutexes, m, s.x[0], mutex_size);
            if (!value) { s.x[0] = einval; return; }
            std::lock_guard lock(value->gate);
            if (value->owner != 0 || value->waiters != 0) { s.x[0] = ebusy; return; }
            value->type = type; m.write64(s.x[0], 0x32aaaba7); s.x[0] = 0;
        });
        add("_pthread_mutex_destroy", [](auto& self, auto& s, auto& m) {
            const auto address = s.x[0];
            if (self.pshared_mutex(m, address)) {
                if (Impl::word(address + 16).load() != 0) { s.x[0] = ebusy; return; }
                m.write64(address + 8, 0); m.write64(address, 0); s.x[0] = 0; return;
            }
            const auto value = self.object(self.mutexes, m, address, mutex_size);
            if (!value) { s.x[0] = einval; return; }
            std::lock_guard object_lock(value->gate);
            if (value->owner != 0 || value->waiters != 0) { s.x[0] = ebusy; return; }
            std::lock_guard lock(self.metadata); self.mutexes.erase(address); m.write64(address, 0); s.x[0] = 0;
        });
        add("_pthread_mutexattr_init", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 16)) { s.x[0] = einval; return; }
            std::lock_guard lock(self.metadata); self.attributes[s.x[0]] = 0; m.write64(s.x[0], 0x4d545841); s.x[0] = 0;
        });
        add("_pthread_mutexattr_settype", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); const auto found = self.attributes.find(s.x[0]);
            if (found == self.attributes.end() || s.x[1] > 2) { s.x[0] = einval; return; }
            found->second = static_cast<unsigned>(s.x[1]); s.x[0] = 0;
        });
        add("_pthread_mutexattr_destroy", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); s.x[0] = self.attributes.erase(s.x[0]) != 0 ? 0 : einval;
        });
        add("_pthread_mutexattr_setpshared", [](auto& self, auto& s, auto&) {
            // Without fork every guest thread shares one process, so both scopes behave alike.
            std::lock_guard lock(self.metadata);
            if (!self.attributes.contains(s.x[0]) || (s.x[1] != 1 && s.x[1] != 2)) { s.x[0] = einval; return; }
            self.mutex_shared[s.x[0]] = static_cast<unsigned>(s.x[1]); s.x[0] = 0;
        });
        add("_pthread_mutexattr_getpshared", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            if (!self.attributes.contains(s.x[0]) || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            const auto found = self.mutex_shared.find(s.x[0]);
            m.write32(s.x[1], found == self.mutex_shared.end() ? 2 : found->second); s.x[0] = 0;
        });
        add("_pthread_mutexattr_gettype", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata); const auto found = self.attributes.find(s.x[0]);
            if (found == self.attributes.end() || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            m.write32(s.x[1], found->second); s.x[0] = 0;
        });
        add("_pthread_condattr_init", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 16)) { s.x[0] = einval; return; }
            std::lock_guard lock(self.metadata); self.condition_attributes[s.x[0]] = 2;
            m.write64(s.x[0], 0x434e4441); s.x[0] = 0;
        });
        add("_pthread_condattr_destroy", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); s.x[0] = self.condition_attributes.erase(s.x[0]) != 0 ? 0 : einval;
        });
        add("_pthread_condattr_setpshared", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata); const auto found = self.condition_attributes.find(s.x[0]);
            if (found == self.condition_attributes.end() || (s.x[1] != 1 && s.x[1] != 2)) { s.x[0] = einval; return; }
            found->second = static_cast<unsigned>(s.x[1]); s.x[0] = 0;
        });
        add("_pthread_condattr_getpshared", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata); const auto found = self.condition_attributes.find(s.x[0]);
            if (found == self.condition_attributes.end() || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            m.write32(s.x[1], found->second); s.x[0] = 0;
        });
        add("_pthread_cond_init", [](auto& self, auto& s, auto& m) {
            bool process_shared = false;
            if (s.x[1] != 0) {
                std::lock_guard lock(self.metadata);
                const auto found = self.condition_attributes.find(s.x[1]);
                if (found == self.condition_attributes.end()) { s.x[0] = einval; return; }
                process_shared = found->second == 1;
            }
            // PTHREAD_PROCESS_SHARED inside a shared file mapping: a sequence word in the object.
            if (process_shared && s.x[0] % 8 == 0 && accessible(m, s.x[0], cond_size) && self.shared_key(s.x[0])) {
                m.write64(s.x[0] + 16, 0); m.write32(s.x[0] + 12, 0); m.write32(s.x[0] + 8, Impl::pshared_cond_magic);
                m.write64(s.x[0], Impl::cond_signature); s.x[0] = 0; return;
            }
            const auto value = self.object(self.conditions, m, s.x[0], cond_size);
            if (!value) { s.x[0] = einval; return; } m.write64(s.x[0], 0x3cb0b1bb); s.x[0] = 0;
        });
        for (const auto& [name, broadcast] : std::array<std::pair<const char*, bool>, 2>{{{"_pthread_cond_signal", false}, {"_pthread_cond_broadcast", true}}}) {
            add(name, [broadcast](auto& self, auto& s, auto& m) {
                if (self.pshared_cond(m, s.x[0])) {
                    Impl::word(s.x[0] + 16).fetch_add(1);
                    if (const auto key = self.shared_key(s.x[0] + 16)) shared_wait::wake(*key, broadcast);
                    s.x[0] = 0; return;
                }
                const auto value = self.object(self.conditions, m, s.x[0], cond_size);
                if (!value) { s.x[0] = einval; return; }
                std::lock_guard lock(value->gate);
                if (!value->queue.empty()) {
                    if (broadcast) { for (const auto& woken : value->queue) *woken = true; value->queue.clear(); }
                    else { *value->queue.front() = true; value->queue.pop_front(); }
                    value->changed.notify_all();   // the woken thread re-checks its own flag
                }
                s.x[0] = 0;
            });
        }
        for (const auto& [name, timed] : std::array<std::pair<const char*, bool>, 2>{{{"_pthread_cond_wait", false}, {"_pthread_cond_timedwait", true}}}) {
            add(name, [timed](auto& self, auto& s, auto& m) {
                const bool shared_condition = self.pshared_cond(m, s.x[0]);
                const auto condition = shared_condition ? nullptr : self.object(self.conditions, m, s.x[0], cond_size);
                const bool shared_mutex = self.pshared_mutex(m, s.x[1]);
                const auto mutex = shared_mutex ? nullptr : self.object(self.mutexes, m, s.x[1], mutex_size);
                if ((!shared_condition && !condition) || (!shared_mutex && !mutex)) { s.x[0] = einval; return; }
                auto deadline = std::chrono::system_clock::time_point::max();
                if (timed && s.x[2]) {   // a NULL abstime waits without a deadline, as libpthread's does
                    if (!accessible(m, s.x[2], 16, false)) { s.x[0] = einval; return; }
                    const auto seconds = static_cast<std::int64_t>(m.read64(s.x[2])); const auto nanos = m.read64(s.x[2] + 8);
                    if (nanos >= 1'000'000'000) { s.x[0] = einval; return; }
                    using Clock = std::chrono::system_clock;
                    const auto maximum = Clock::time_point::max().time_since_epoch();
                    const auto minimum = Clock::time_point::min().time_since_epoch();
                    if (seconds > std::chrono::duration_cast<std::chrono::seconds>(maximum).count()) deadline = Clock::time_point::max();
                    else if (seconds < std::chrono::duration_cast<std::chrono::seconds>(minimum).count()) deadline = Clock::time_point::min();
                    else {
                        const auto whole = std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(seconds));
                        const auto fraction = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(nanos));
                        deadline = whole >= Clock::duration::zero() && fraction > maximum - whole ?
                            Clock::time_point::max() : Clock::time_point(whole + fraction);
                    }
                }
                if (self.cancel_point(s)) return;
                if (shared_condition) { s.x[0] = self.pshared_cond_wait(m, s.x[0], s.x[1], deadline); return; }
                std::unique_lock lock(condition->gate);
                const auto released = shared_mutex ? self.pshared_unlock(m, s.x[1]) : self.mutex_unlock(mutex);
                if (released != 0) { s.x[0] = released; return; }
                const auto woken = std::make_shared<bool>(false);
                condition->queue.push_back(woken);
                ++condition->waiters;
                std::uint32_t error = 0;
                bool cancelled = false;
                while (!*woken) {
                    condition->changed.wait_for(lock, poll_period);
                    if (*woken) break;
                    if (timed && std::chrono::system_clock::now() >= deadline) { error = etimedout; break; }
                    if (self.stopping()) { error = ecanceled; break; }
                    if (self.cancel_due()) { cancelled = true; break; }
                }
                // Signalled: the wakeup is this thread's, whatever else happened meanwhile
                // (a cancellation is then acted on at the next cancellation point).
                if (*woken) { if (error != ecanceled) error = 0; cancelled = false; }
                else std::erase(condition->queue, woken);
                --condition->waiters; lock.unlock();
                if (error == ecanceled) self.stop_point();
                const auto acquired = shared_mutex ? self.pshared_lock(m, s.x[1], false) : self.mutex_lock(mutex, false);
                if (cancelled && acquired == 0) { self.act_on_cancel(s); return; }
                s.x[0] = acquired != 0 ? acquired : error;
            });
        }
        add("_pthread_cond_destroy", [](auto& self, auto& s, auto& m) {
            const auto address = s.x[0];
            if (self.pshared_cond(m, address)) { m.write64(address + 8, 0); m.write64(address, 0); s.x[0] = 0; return; }
            const auto value = self.object(self.conditions, m, address, cond_size);
            if (!value) { s.x[0] = einval; return; }
            std::lock_guard object_lock(value->gate);
            if (value->waiters != 0) { s.x[0] = ebusy; return; }
            std::lock_guard lock(self.metadata); self.conditions.erase(address); m.write64(address, 0); s.x[0] = 0;
        });
        // Darwin LP64 pthread_rwlockattr_t has a long signature and an int pshared.
        static constexpr std::uint64_t rwlock_attribute_marker = 0x52574c41;
        add("_pthread_rwlockattr_init", [](auto&, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 16)) { s.x[0] = einval; return; }
            m.write64(s.x[0], rwlock_attribute_marker); m.write32(s.x[0] + 8, 2); s.x[0] = 0;   // PTHREAD_PROCESS_PRIVATE
        });
        add("_pthread_rwlockattr_destroy", [](auto&, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 16) || m.read64(s.x[0]) != rwlock_attribute_marker) { s.x[0] = einval; return; }
            m.write64(s.x[0], 0); s.x[0] = 0;
        });
        add("_pthread_rwlockattr_setpshared", [](auto&, auto& s, auto& m) {
            const auto sharing = static_cast<std::uint32_t>(s.x[1]);
            if (!accessible(m, s.x[0], 16) || m.read64(s.x[0]) != rwlock_attribute_marker || (sharing != 1 && sharing != 2)) { s.x[0] = einval; return; }
            m.write32(s.x[0] + 8, sharing); s.x[0] = 0;
        });
        add("_pthread_rwlockattr_getpshared", [](auto&, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 16, false) || m.read64(s.x[0]) != rwlock_attribute_marker || !accessible(m, s.x[1], 4)) { s.x[0] = einval; return; }
            m.write32(s.x[1], m.read32(s.x[0] + 8)); s.x[0] = 0;
        });
        add("_pthread_rwlock_init", [](auto& self, auto& s, auto& m) {
            if (s.x[1] && (!accessible(m, s.x[1], 16, false) || m.read64(s.x[1]) != rwlock_attribute_marker)) { s.x[0] = einval; return; }
            const auto sharing = s.x[1] ? m.read32(s.x[1] + 8) : 2U;
            if (sharing != 1 && sharing != 2) { s.x[0] = einval; return; }
            s.x[0] = self.reset_rwlock(m, s.x[0], sharing == 1, false);
        });
        for (const auto& [name, write, attempt] : std::array<std::tuple<const char*, bool, bool>, 4>{{
            {"_pthread_rwlock_rdlock", false, false}, {"_pthread_rwlock_wrlock", true, false},
            {"_pthread_rwlock_tryrdlock", false, true}, {"_pthread_rwlock_trywrlock", true, true}}}) {
            add(name, [write, attempt](auto& self, auto& s, auto& m) {
                if (self.pshared_rwlock(m, s.x[0])) {
                    s.x[0] = self.shared_rwlock_op(m, s.x[0], write, attempt, false);
                    return;
                }
                const auto value = self.object(self.rwlocks, m, s.x[0], rwlock_size);
                s.x[0] = value ? self.private_rwlock(value, write, attempt) : einval;
            });
        }
        add("_pthread_rwlock_unlock", [](auto& self, auto& s, auto& m) {
            if (self.pshared_rwlock(m, s.x[0])) {
                s.x[0] = self.shared_rwlock_op(m, s.x[0], false, false, true);
                return;
            }
            const auto value = self.object(self.rwlocks, m, s.x[0], rwlock_size);
            if (!value) { s.x[0] = einval; return; }
            const auto identity = self.process.current_thread()->identity;
            std::lock_guard lock(value->gate);
            if (value->writer == identity) value->writer = 0;
            else { const auto found = value->readers.find(identity);
                if (found == value->readers.end()) { s.x[0] = eperm; return; }
                if (--found->second == 0) value->readers.erase(found); }
            value->changed.notify_all(); s.x[0] = 0;
        });
        add("_pthread_rwlock_destroy", [](auto& self, auto& s, auto& m) {
            s.x[0] = self.reset_rwlock(m, s.x[0], false, true);
        });
        add("_pthread_once", [](auto& self, auto& s, auto& m) {
            const auto value = self.object(self.once, m, s.x[0], 16);
            if (!value || s.x[1] == 0) { s.x[0] = einval; return; }
            const auto identity = self.process.current_thread()->identity;
            std::unique_lock lock(value->gate);
            while (value->owner != 0 && !value->complete) {
                if (value->owner == identity) { s.x[0] = edeadlk; return; }
                value->changed.wait_for(lock, poll_period);
                if (self.stopping()) { self.stop_point(); s.x[0] = ecanceled; return; }
            }
            if (!value->complete) {
                value->owner = identity; lock.unlock();
                try {
                    static_cast<void>(EngineAdapter(self.process.calling_engine()).call(s.x[1]));
                    if (self.process.current_thread()->exit_value) EngineAdapter::require("thread exit from a nested guest callback");
                }
                catch (...) { lock.lock(); value->owner = 0; value->changed.notify_all(); throw; }
                lock.lock(); value->complete = true; value->owner = 0; value->changed.notify_all();
            }
            s.x[0] = 0;
        });
        add("_dispatch_once_f", [](auto& self, auto& s, auto& m) {
            const auto predicate = s.x[0], function = s.x[2], argument = s.x[1];
            const auto value = self.object(self.once, m, predicate, 8);
            if (!value || !function) throw std::runtime_error("invalid Darwin dispatch_once_f arguments");
            const auto identity = self.process.current_thread()->identity;
            std::unique_lock lock(value->gate);
            while (value->owner && !value->complete) {
                if (value->owner == identity) throw std::runtime_error("recursive Darwin dispatch_once_f initialization");
                value->changed.wait_for(lock, poll_period);
                if (self.stopping()) { self.stop_point(); EngineAdapter::require("cooperative guest stop during dispatch_once_f"); }
            }
            if (!value->complete) {
                value->owner = identity; lock.unlock();
                try { const std::array<std::uint64_t, 1> arguments{argument};
                    static_cast<void>(EngineAdapter(self.process.calling_engine()).call(function, arguments));
                    if (self.process.current_thread()->exit_value) EngineAdapter::require("thread exit from a nested guest callback");
                } catch (...) { lock.lock(); value->owner = 0; value->changed.notify_all(); throw; }
                lock.lock(); value->complete = true; value->owner = 0; m.write64(predicate, UINT64_MAX); value->changed.notify_all();
            }
            s.x[0] = 0;
        });
        // The Swift runtime's __PTK_FRAMEWORK_SWIFT_KEY0-9 (100-109) are reserved, as on Darwin: usable with
        // get/setspecific without pthread_key_init_np (which only attaches a destructor), never handed out by
        // pthread_key_create. _Concurrency keeps its current task and executor in them.
        {
            std::lock_guard lock(metadata);
            for (std::uint64_t key = 100; key < 110; ++key) keys.try_emplace(key, 0);
        }
        add("_pthread_key_create", [](auto& self, auto& s, auto& m) {
            if (!accessible(m, s.x[0], 8)) { s.x[0] = einval; return; }
            std::lock_guard lock(self.metadata);
            // As libpthread: 512 keys for the program (PTHREAD_KEYS_MAX), numbered from 256; the
            // framework-reserved keys below 256 (pthread_key_init_np) are not among them.
            if (std::distance(self.keys.lower_bound(first_dynamic_key), self.keys.end()) >= 512) { s.x[0] = eagain; return; }
            while (self.keys.contains(self.next_key)) ++self.next_key; // Skip framework-reserved keys.
            const auto key = self.next_key++; self.keys.emplace(key, s.x[1]); m.write64(s.x[0], key); s.x[0] = 0;
        });
        // pthread_key_init_np: a framework-reserved key (the Swift runtime's
        // __PTK_FRAMEWORK_SWIFT_KEY*), usable with get/setspecific.
        add("_pthread_key_init_np", [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            const auto key = static_cast<std::uint64_t>(static_cast<std::uint32_t>(s.x[0]));
            if (key == 0 || key >= first_dynamic_key) { s.x[0] = einval; return; }
            self.keys[key] = s.x[1]; s.x[0] = 0;
        });
        // os_unfair_lock: a 32-bit lock word, zero-initialized, owned by one
        // thread; contended waits block like pthread mutexes.
        if constexpr (engine_has_thread_readonly_pointer<transmute::ReferenceEngine>) {
            std::uint64_t unfair_lock_stub = 0;
            const auto install_unfair_lock = [&](std::string name) {
                if (process.fast_path_allowed(name)) {
                    if (!unfair_lock_stub) {
                        const auto host = process.install_function("__alchemy_os_unfair_lock_lock_slow",
                            [owned](auto& s, auto& m) { static_cast<void>(owned->unfair_lock_in_memory(m, s.x[0], false)); },
                            "alchemy.internal");
                        // cbz x0, slow; tst x0, #3; b.ne slow; mrs x2, tpidrro_el0; cbz x2, slow;
                        // ldr w3, [x2, #6144]; ldaxr w4, [x0]; cbnz w4, +3; stlxr w5, w3, [x0]; cbnz w5, -3;
                        // cbnz w4, slow_clrex; ret; slow_clrex: clrex; nop; slow: ldr x16, =host; br x16
                        static constexpr std::array<std::uint32_t, 16> code{
                            0xb40001c0u, 0xf240041fu, 0x54000181u, 0xd53bd062u, 0xb4000142u, 0xb9580043u,
                            0x885ffc04u, 0x35000064u, 0x8805fc03u, 0x35ffffa5u, 0x35000044u, 0xd65f03c0u,
                            0xd5033f5fu, 0xd503201fu, 0x58000050u, 0xd61f0200u};
                        unfair_lock_stub = emit_fast_path(code, host);
                    }
                    process.install_export("/usr/lib/libSystem.B.dylib", std::move(name), {unfair_lock_stub});
                } else {
                    add(std::move(name), [](auto& self, auto& s, auto& m) {
                        static_cast<void>(self.unfair_lock_in_memory(m, s.x[0], false));
                    });
                }
            };
            install_unfair_lock("_os_unfair_lock_lock");
            install_unfair_lock("_os_unfair_lock_lock_with_options");
            if (process.fast_path_allowed("_os_unfair_lock_trylock")) {
                const auto host = process.install_function("__alchemy_os_unfair_lock_trylock_slow",
                    [owned](auto& s, auto& m) { s.x[0] = owned->unfair_lock_in_memory(m, s.x[0], true) ? 1 : 0; },
                    "alchemy.internal");
                // cbz x0, slow; tst x0, #3; b.ne slow; mrs x2, tpidrro_el0; cbz x2, slow;
                // ldr w3, [x2, #6144]; ldaxr w4, [x0]; cbnz w4, +3; stlxr w5, w3, [x0]; cbnz w5, -3;
                // cbnz w4, busy; mov w0, #1; ret; busy: clrex; mov w0, #0; ret; slow: ldr x16, =host; br x16
                static constexpr std::array<std::uint32_t, 18> code{
                    0xb4000200u, 0xf240041fu, 0x540001c1u, 0xd53bd062u, 0xb4000182u, 0xb9580043u,
                    0x885ffc04u, 0x35000064u, 0x8805fc03u, 0x35ffffa5u, 0x35000064u, 0x52800020u,
                    0xd65f03c0u, 0xd5033f5fu, 0x52800000u, 0xd65f03c0u, 0x58000050u, 0xd61f0200u};
                process.install_export("/usr/lib/libSystem.B.dylib", "_os_unfair_lock_trylock", {emit_fast_path(code, host)});
            } else {
                add("_os_unfair_lock_trylock", [](auto& self, auto& s, auto& m) {
                    s.x[0] = self.unfair_lock_in_memory(m, s.x[0], true) ? 1 : 0;
                });
            }
            if (process.fast_path_allowed("_os_unfair_lock_unlock")) {
                const auto host = process.install_function("__alchemy_os_unfair_lock_unlock_slow",
                    [owned](auto& s, auto& m) { owned->unfair_unlock_in_memory(m, s.x[0]); },
                    "alchemy.internal");
                // cbz x0, slow; tst x0, #3; b.ne slow; mrs x2, tpidrro_el0; cbz x2, slow;
                // ldr w3, [x2, #6144]; ldaxr w4, [x0]; cmp w4, w3; b.ne +3; stlxr w5, wzr, [x0]; cbnz w5, -4;
                // cmp w4, w3; b.ne slow_clrex; ret; slow_clrex: clrex; nop; slow: ldr x16, =host; br x16
                static constexpr std::array<std::uint32_t, 18> code{
                    0xb4000200u, 0xf240041fu, 0x540001c1u, 0xd53bd062u, 0xb4000182u, 0xb9580043u,
                    0x885ffc04u, 0x6b03009fu, 0x54000061u, 0x8805fc1fu, 0x35ffff85u, 0x6b03009fu,
                    0x54000041u, 0xd65f03c0u, 0xd5033f5fu, 0xd503201fu, 0x58000050u, 0xd61f0200u};
                process.install_export("/usr/lib/libSystem.B.dylib", "_os_unfair_lock_unlock", {emit_fast_path(code, host)});
            } else {
                add("_os_unfair_lock_unlock", [](auto& self, auto& s, auto& m) {
                    self.unfair_unlock_in_memory(m, s.x[0]);
                });
            }
            const auto recursive_owner = [](auto& self, auto& m, std::uint64_t address) {
                if (!address || (address & 3) != 0 || !accessible(m, address, 8))
                    throw std::runtime_error("os_unfair_recursive_lock on an invalid lock");
                const auto me = Impl::unfair_token(self.process.current_thread()->identity);
                return (Impl::word(address).load(std::memory_order_acquire) & ~1u) == me;
            };
            add("_os_unfair_recursive_lock_lock_with_options", [recursive_owner](auto& self, auto& s, auto& m) {
                if (recursive_owner(self, m, s.x[0])) { m.write32(s.x[0] + 4, m.read32(s.x[0] + 4) + 1); return; }
                static_cast<void>(self.unfair_lock_in_memory(m, s.x[0], false));
            });
            add("_os_unfair_recursive_lock_trylock", [recursive_owner](auto& self, auto& s, auto& m) {
                const auto address = s.x[0];
                if (recursive_owner(self, m, address)) { m.write32(address + 4, m.read32(address + 4) + 1); s.x[0] = 1; return; }
                s.x[0] = self.unfair_lock_in_memory(m, address, true) ? 1 : 0;
            });
            add("_os_unfair_recursive_lock_unlock", [recursive_owner](auto& self, auto& s, auto& m) {
                if (!recursive_owner(self, m, s.x[0]))
                    throw std::runtime_error("os_unfair_recursive_lock_unlock of a lock not owned by this thread");
                if (const auto count = m.read32(s.x[0] + 4)) { m.write32(s.x[0] + 4, count - 1); return; }
                self.unfair_unlock_in_memory(m, s.x[0]);
            });
            for (const auto must_own : {true, false}) add(must_own ? "_os_unfair_lock_assert_owner" : "_os_unfair_lock_assert_not_owner",
                [must_own](auto& self, auto& s, auto& m) {
                    if (!s.x[0] || (s.x[0] & 3) != 0 || !accessible(m, s.x[0], 4, false))
                        throw std::runtime_error("os_unfair_lock assertion on an invalid lock");
                    const auto me = Impl::unfair_token(self.process.current_thread()->identity);
                    const bool owned = (Impl::word(s.x[0]).load(std::memory_order_acquire) & ~1u) == me;
                    if (owned != must_own)
                        throw std::runtime_error(must_own ? "os_unfair_lock is not owned by the current thread" : "os_unfair_lock is owned by the current thread");
                });
        } else {
            add("_os_unfair_lock_lock", [](auto& self, auto& s, auto& m) {
                const auto result = self.mutex_lock(self.object(self.mutexes, m, s.x[0], 4), false);
                if (result) throw std::runtime_error("os_unfair_lock_lock failed (recursive acquisition or invalid lock)");
            });
            add("_os_unfair_lock_lock_with_options", [](auto& self, auto& s, auto& m) {
                const auto result = self.mutex_lock(self.object(self.mutexes, m, s.x[0], 4), false);
                if (result) throw std::runtime_error("os_unfair_lock_lock failed (recursive acquisition or invalid lock)");
            });
            add("_os_unfair_lock_trylock", [](auto& self, auto& s, auto& m) {
                s.x[0] = self.mutex_lock(self.object(self.mutexes, m, s.x[0], 4), true) == 0;
            });
            add("_os_unfair_lock_unlock", [](auto& self, auto& s, auto& m) {
                if (self.mutex_unlock(self.object(self.mutexes, m, s.x[0], 4)))
                    throw std::runtime_error("os_unfair_lock_unlock of a lock not owned by this thread");
            });
            // os_unfair_recursive_lock {os_unfair_lock ourl_lock; uint32_t ourl_count}: the owner taking it again
            // counts in ourl_count; unlock counts down before it releases the lock. The options are hints.
            const auto recursive_owner = [](auto& self, auto& m, std::uint64_t address) {
                const auto value = self.object(self.mutexes, m, address, 4);
                if (!value || !accessible(m, address, 8)) throw std::runtime_error("os_unfair_recursive_lock on an invalid lock");
                std::lock_guard lock(value->gate);
                return std::pair{value, value->owner == self.process.current_thread()->identity};
            };
            add("_os_unfair_recursive_lock_lock_with_options", [recursive_owner](auto& self, auto& s, auto& m) {
                const auto [value, owned] = recursive_owner(self, m, s.x[0]);
                if (owned) { m.write32(s.x[0] + 4, m.read32(s.x[0] + 4) + 1); return; }
                if (self.mutex_lock(value, false)) throw std::runtime_error("os_unfair_recursive_lock_lock failed");
            });
            add("_os_unfair_recursive_lock_trylock", [recursive_owner](auto& self, auto& s, auto& m) {
                const auto address = s.x[0];
                const auto [value, owned] = recursive_owner(self, m, address);
                if (owned) { m.write32(address + 4, m.read32(address + 4) + 1); s.x[0] = 1; return; }
                s.x[0] = self.mutex_lock(value, true) == 0;
            });
            add("_os_unfair_recursive_lock_unlock", [recursive_owner](auto& self, auto& s, auto& m) {
                const auto [value, owned] = recursive_owner(self, m, s.x[0]);
                if (!owned) throw std::runtime_error("os_unfair_recursive_lock_unlock of a lock not owned by this thread");
                if (const auto count = m.read32(s.x[0] + 4)) { m.write32(s.x[0] + 4, count - 1); return; }
                if (self.mutex_unlock(value)) throw std::runtime_error("os_unfair_recursive_lock_unlock failed");
            });
            for (const auto must_own : {true, false}) add(must_own ? "_os_unfair_lock_assert_owner" : "_os_unfair_lock_assert_not_owner",
                [must_own](auto& self, auto& s, auto& m) {
                    const auto value = self.object(self.mutexes, m, s.x[0], 4, false);
                    if (!value) throw std::runtime_error("os_unfair_lock assertion on an invalid lock");
                    const auto identity = self.process.current_thread()->identity;
                    std::lock_guard lock(value->gate);
                    if ((value->owner == identity) != must_own)
                        throw std::runtime_error(must_own ? "os_unfair_lock is not owned by the current thread" : "os_unfair_lock is owned by the current thread");
                });
        }
        // The values live in each thread's TSD array (keys below 768), as libpthread's: a deleted key's slot
        // is cleared in every thread.
        add("_pthread_key_delete", [](auto& self, auto& s, auto& m) {
            std::lock_guard lock(self.metadata);
            const auto key = s.x[0];
            if (!self.keys.erase(key)) { s.x[0] = einval; return; }
            if (key < Impl::tsd_slots) for (const auto& [identity, array] : self.tsd_arrays) { static_cast<void>(identity); m.write64(array + key * 8, 0); }
            s.x[0] = 0;
        });
        add("_pthread_setspecific", [](auto& self, auto& s, auto& m) {
            const auto key = s.x[0];
            const auto thread = self.process.current_thread();
            if (thread->mach_only) { s.x[0] = einval; return; }
            const auto tsd = key < Impl::tsd_slots ? self.own_tsd() : 0;
            std::lock_guard lock(self.metadata);
            if (!self.keys.contains(key)) { s.x[0] = einval; return; }
            if (tsd) m.write64(tsd + key * 8, s.x[1]); else thread->key_values[key] = s.x[1];
            s.x[0] = 0;
        });
        const auto getspecific_slow = [](Impl& self, transmute::CpuState& s, transmute::GuestMemory& m) {
            const auto key = s.x[0];
            if (key < Impl::tsd_slots) {
                const auto tsd = self.own_tsd();
                s.x[0] = tsd ? m.read64(tsd + key * 8) : 0;
                return;
            }
            const auto thread = self.process.current_thread(); std::lock_guard lock(self.metadata);
            const auto value = thread->key_values.find(key);
            s.x[0] = self.keys.contains(key) && value != thread->key_values.end() ? value->second : 0;
        };
        if constexpr (engine_has_thread_readonly_pointer<transmute::ReferenceEngine>) {
            if (process.fast_path_allowed("_pthread_getspecific")) {
                const auto host = process.install_function("__alchemy_pthread_getspecific_slow",
                    [owned, getspecific_slow](auto& s, auto& m) { getspecific_slow(*owned, s, m); }, "alchemy.internal");
                // cmp x0, #768; b.hs slow; mrs x1, tpidrro_el0; cbz x1, slow;
                // ldr x0, [x1, x0, lsl #3]; ret; slow: ldr x16, =host; br x16
                static constexpr std::array<std::uint32_t, 8> code{
                    0xf10c001fu, 0x540000a2u, 0xd53bd061u, 0xb4000061u,
                    0xf8607820u, 0xd65f03c0u, 0x58000050u, 0xd61f0200u};
                process.install_export("/usr/lib/libSystem.B.dylib", "_pthread_getspecific", {emit_fast_path(code, host)});
            } else {
                add("_pthread_getspecific", getspecific_slow);
            }
        } else {
            add("_pthread_getspecific", getspecific_slow);
        }
        add("___ulock_wait", [](auto& self, auto& s, auto& m) {
            const auto operation = static_cast<std::uint32_t>(s.x[0]);
            const auto address = s.x[1];
            const auto expected = s.x[2];
            const auto timeout = static_cast<std::uint32_t>(s.x[3]);
            const auto kind = operation & 255;
            if ((kind != 1 && kind != 5) || (operation & ~0x010000ffU) != 0)
                throw std::runtime_error("unsupported Darwin ulock wait operation");
            const auto fail = [&](std::uint32_t error) {
                if (operation & 0x01000000U) s.x[0] = static_cast<std::uint64_t>(-static_cast<std::int64_t>(error));
                else { self.process.set_errno(error); s.x[0] = UINT64_MAX; }
            };
            if (address % (kind == 5 ? 8 : 4) != 0) { fail(einval); return; }
            const auto deadline = timeout == 0 ? std::chrono::steady_clock::time_point::max() :
                std::chrono::steady_clock::now() + std::chrono::microseconds(timeout);
            // Shared file memory: woken from any process (alchemy/shared_wait.hpp).
            if (const auto key = self.shared_key(address)) {
                const auto result = shared_wait::wait(*key, [&] {
                    return kind == 5 ? m.read64(address) == expected : m.read32(address) == static_cast<std::uint32_t>(expected);
                }, deadline, [&self] { return self.stopping(); });
                if (result == shared_wait::Result::stopped) { self.stop_point(); fail(ecanceled); return; }
                if (result == shared_wait::Result::timed_out) { fail(etimedout); return; }
                s.x[0] = 0; return;
            }
            const auto value = self.object(self.address_waits, m, address, kind == 5 ? 8 : 4, false);
            if (!value) { fail(14); return; }
            std::unique_lock lock(value->gate);
            if (value->waiters != 0 && value->operation != kind) { fail(33); return; }
            value->operation = kind;
            const auto matches = [&] { return kind == 5 ? m.read64(address) == expected :
                m.read32(address) == static_cast<std::uint32_t>(expected); };
            if (!matches()) { s.x[0] = 0; return; }
            const auto generation = value->generation;
            ++value->waiters;
            std::uint32_t error = 0;
            try {
                while (generation == value->generation && value->tickets == 0 &&
                    matches()) {
                    value->changed.wait_for(lock, poll_period);
                    if (std::chrono::steady_clock::now() >= deadline) { error = etimedout; break; }
                    if (self.stopping()) { error = ecanceled; break; }
                }
            } catch (...) { --value->waiters; throw; }
            if (generation == value->generation && value->tickets != 0) --value->tickets;
            --value->waiters;
            if (value->waiters == 0) value->tickets = 0;
            if (error == ecanceled) { lock.unlock(); self.stop_point(); }
            if (error) fail(error);
            else s.x[0] = value->waiters;
        });
        add("___ulock_wake", [](auto& self, auto& s, auto& m) {
            const auto operation = static_cast<std::uint32_t>(s.x[0]);
            const auto kind = operation & 255;
            if ((kind != 1 && kind != 5) || (operation & ~0x010001ffU) != 0 || s.x[2] != 0)
                throw std::runtime_error("unsupported Darwin ulock wake operation");
            const auto fail = [&](std::uint32_t error) {
                if (operation & 0x01000000U) s.x[0] = static_cast<std::uint64_t>(-static_cast<std::int64_t>(error));
                else { self.process.set_errno(error); s.x[0] = UINT64_MAX; }
            };
            if (s.x[1] % (kind == 5 ? 8 : 4) != 0) { fail(einval); return; }
            if (const auto key = self.shared_key(s.x[1])) {
                if (!shared_wait::wake(*key, (operation & 0x100) != 0)) fail(2);
                else s.x[0] = 0;
                return;
            }
            const auto value = self.object(self.address_waits, m, s.x[1], kind == 5 ? 8 : 4, false);
            if (!value) { fail(14); return; }
            std::lock_guard lock(value->gate);
            if (value->waiters == 0) { fail(2); return; }
            if (value->operation != kind) { fail(33); return; }
            if (operation & 0x100) { ++value->generation; value->tickets = 0; value->changed.notify_all(); }
            else if (value->tickets < value->waiters) { ++value->tickets; value->changed.notify_one(); }
            s.x[0] = 0;
        });
        if constexpr (engine_has_thread_pointer<transmute::ReferenceEngine>) {
            // Descriptors point at the guest fast path; the host handler, under
            // an internal name, is its slow path.
            const auto host = process.install_function("__alchemy_tlv_bootstrap_slow_path",
                [owned](auto& state, auto& memory) { owned->tlv(state, memory); }, "alchemy.internal");
            process.install_export("/usr/lib/libSystem.B.dylib", "__tlv_bootstrap", {tlv_fast_path(host)});
        } else {
            add("__tlv_bootstrap", [](auto& self, auto& s, auto& m) { self.tlv(s, m); });
        }
        for (const auto name : {"___cxa_thread_atexit", "___cxa_thread_atexit_impl", "__tlv_atexit"}) {
            add(name, [](auto& self, auto& s, auto&) {
                if (s.x[0] == 0) { s.x[0] = einval; return; }
                self.process.current_thread()->finalizers.emplace_back(s.x[0], s.x[1]); s.x[0] = 0;
            });
        }
        add("___cxa_guard_acquire", [](auto& self, auto& s, auto& m) {
            const auto value = self.object(self.guards, m, s.x[0], 8);
            if (!value) throw std::runtime_error("invalid C++ guard address");
            const auto identity = self.process.current_thread()->identity;
            std::unique_lock lock(value->gate);
            if (m.read8(s.x[0]) != 0) value->complete = true;
            while (value->owner != 0 && !value->complete) {
                if (value->owner == identity) throw std::runtime_error("recursive C++ local static initialization");
                value->changed.wait_for(lock, poll_period);
                if (self.stopping()) { self.stop_point(); EngineAdapter::require("cooperative guest thread stop during C++ guard wait"); }
            }
            if (value->complete) s.x[0] = 0;
            else { value->owner = identity; s.x[0] = 1; }
        });
        for (const auto& [name, complete] : std::array<std::pair<const char*, bool>, 2>{{{"___cxa_guard_release", true}, {"___cxa_guard_abort", false}}}) {
            add(name, [complete](auto& self, auto& s, auto& m) {
                const auto value = self.object(self.guards, m, s.x[0], 8);
                if (!value) throw std::runtime_error("invalid C++ guard address");
                std::lock_guard lock(value->gate);
                if (value->owner != self.process.current_thread()->identity) throw std::runtime_error("C++ guard released by wrong thread");
                value->complete = complete; value->owner = 0;
                if (complete) m.write8(s.x[0], 1);
                value->changed.notify_all(); s.x[0] = 0;
            });
        }

        // Private replacement code terminates the current engine through its
        // existing supervisor-call outcome. This is not a Darwin syscall.
        start_trampoline = process.allocate_guest(32);
        if (const auto started = process.resolve("/usr/lib/libSystem.B.dylib", "___alchemy_pthread_started")) {
            auto& engine = process.main_engine();
            static constexpr std::array<std::uint32_t, 6> code{
                0xa9bf7be0,   // stp x0, x30, [sp, #-16]!
                0x580000b0,   // ldr x16, the literal at +24
                0xd63f0200,   // blr x16
                0xaa0003f0,   // mov x16, x0
                0xa8c17be0,   // ldp x0, x30, [sp], #16
                0xd61f0200};  // br x16
            for (std::size_t at = 0; at < code.size(); ++at) engine.write32(start_trampoline + at * 4, code[at]);
            engine.write64(start_trampoline + 24, started->address);
            engine.set_memory_access(start_trampoline, true, false, true);
        }
        exit_shim = process.allocate_guest(16);
        process.main_engine().write32(exit_shim, 0xd4001421); // svc #0xa1
        process.main_engine().write32(exit_shim + 4, 0xd4200000); // brk if handler incorrectly resumes
        process.main_engine().set_memory_access(exit_shim, true, false, true);
        process.install_export("/usr/lib/libSystem.B.dylib", "_pthread_exit", {exit_shim, ExportKind::function});
        process.syscall_extension = [owned](const auto& call, auto& state, auto&) -> std::optional<std::uint32_t> {
            if (call.immediate != 0xa1) return std::nullopt;
            owned->process.current_thread()->exit_value = state.x[0];
            return 0;
        };
        process.join_workers = [owned] { owned->join_all(); };
        process.cleanup_thread = [owned](auto& thread) { owned->cleanup(thread); };
        process.pthread_cancel_point = [owned](auto& state) { return owned->cancel_point(state); };
        finalize_fast_paths();
        // The main thread has its TSD array from the start, as on Darwin, where libpthread sets it up before
        // any image's initializers run: mimalloc (Python 3.14) reads tsd[0] through TPIDRRO_EL0 in one.
        main_handle = self();
        static_cast<void>(own_tsd());
    }
};

namespace {
thread_local bool stop_handled = false;
thread_local bool invoking_fork_handler = false;
} // namespace

bool guest_stop_handled() noexcept { return stop_handled; }
GuestStopScope::GuestStopScope() noexcept : previous(stop_handled) { stop_handled = true; }
GuestStopScope::~GuestStopScope() { stop_handled = previous; }

bool guest_worker_must_stop(ProcessContext& context) {
    auto& engine = context.calling_engine();
    return (context.requested_exit().has_value() || engine_stop_requested(engine)) && &engine != &context.main_engine();
}

DarwinThreads::DarwinThreads(ProcessContext& context) : impl_(std::make_shared<Impl>(context)) {
    impl_->install();
    add_darwin_image_check(context, [weak = std::weak_ptr{impl_}](std::uint64_t begin, std::uint64_t end) {
        const auto threads = weak.lock();
        try { return !threads || threads->references_image(begin, end); }
        catch (const std::exception&) { return true; } // unreadable guest pthread or TSD
    });
}
DarwinThreads::~DarwinThreads() {
    try { impl_->join_all(); } catch (...) { /* Explicit joins report guest failures. */ }
    // Engine registrations can keep Impl alive after a graceful join.
    impl_->closing.store(true);
    impl_->process.join_workers = {};
    impl_->process.cleanup_thread = {};
    impl_->process.pthread_cancel_point = {};
    impl_->process.syscall_extension = {};
}
void DarwinThreads::join_workers() { impl_->join_all(); }
void DarwinThreads::cleanup_thread(ThreadContext& thread) { impl_->cleanup(thread); }

namespace {
// The reference engine has no cooperative safe points.
struct NoWorkerPause {
    explicit operator bool() const noexcept { return false; }
    bool release() const noexcept { return false; }
};

template<class Engine>
auto pause_workers(Engine& engine, std::span<Engine* const> peers) {
    // One deadline for the whole roster. A worker blocked in a host provider
    // must not stall fork indefinitely or be suspended with a host lock held.
    constexpr auto timeout = std::chrono::milliseconds(250);
    if constexpr (requires { engine.try_pause_for_fork(peers, timeout); })
        return engine.try_pause_for_fork(peers, timeout);
    else return NoWorkerPause{};
}

template<class Engine>
std::pair<std::uint64_t, std::uint64_t> peer_stack(const Engine& engine) {
    if constexpr (requires { engine.materialized_stack_bounds(); }) return engine.materialized_stack_bounds();
    else return {};
}
} // namespace

struct DarwinThreads::ForkPeers::State {
    using Engine = transmute::ReferenceEngine;
    using Pause = decltype(pause_workers(std::declval<Engine&>(), std::span<Engine* const>{}));
    struct Peer {
        std::shared_ptr<Impl::Worker> worker;
        bool suspended{};
        // A suspended pthread periodically wakes to check for shutdown.
        // Give that brief lock holder time to finish, with a single bounded
        // budget per pass and without holding the registry mutex.
        std::unique_lock<std::mutex> pin(std::chrono::steady_clock::time_point deadline) const {
            std::unique_lock lock(worker->mutex, std::defer_lock);
            while (!lock.try_lock()) {
                if (std::chrono::steady_clock::now() >= deadline) return {};
                std::this_thread::yield();
            }
            if (worker->collecting || worker->joining || worker->joined || worker->notifying || worker->terminated ||
                worker->finished || !worker->host.joinable()) return {};
            return lock;
        }
    };
    std::shared_ptr<Impl> owner;
    std::vector<Peer> peers;
    std::vector<std::shared_ptr<Engine>> pinned_engines;
    // The calling worker runs the capture. Its joiner may be the main
    // guest, parked in pthread_join with the worker's mutex released.
    std::shared_ptr<Impl::Worker> caller_worker;
    std::shared_ptr<ThreadContext> main_peer;
    std::vector<std::uint64_t> identities;
    std::uint64_t generation{}, seen{};
    std::vector<ForkRange> ranges;
    // In reverse destruction order, unlock the workers and release FX before
    // dropping the references that keep the engines alive.
    Pause pause;
    std::vector<std::unique_lock<std::mutex>> locks;

    bool unchanged() const {
        if (!pause || owner->stopping() || owner->process.thread_identities() != identities ||
            owner->process.threads_seen() != seen) return false;
        std::unique_lock lock(owner->metadata, std::try_to_lock);
        return lock && generation == owner->worker_generation &&
            owner->workers.size() == peers.size() + (caller_worker ? 1U : 0U);
    }

    bool collect_ranges() {
        std::vector<ImageRuntimeInfo> images;
        auto& memory = owner->process.main_engine();
        const auto append = [&](std::uint64_t address, std::uint64_t size, bool stack = false) {
            if (!size || !accessible(memory, address, size)) return false;
            ranges.push_back({address, size, stack});
            return true;
        };
        const auto collect = [&](const ThreadContext& thread, std::uint64_t handle, bool suspended) {
            // A parked guest-only +initialize owns a single empty pool.
            // ObjcRuntime additionally checks the IMP, thread, priority
            // scope, pool token and saved frame before exporting any state.
            if (thread.in_guest_initializer()) {
                if (suspended || thread.autorelease_pools.size() != 1 ||
                    !thread.autorelease_pools.front().objects.empty()) return false;
            } else if (thread.priority_scope || thread.objc_initializing_depth || thread.objc_guest_initializer ||
                       thread.autorelease_storage || !thread.autorelease_pools.empty()) return false;
            if (thread.exiting_process || thread.exit_value || thread.dispatch_qos ||
                !thread.objc_exception_handlers.empty() || !thread.unpooled_autoreleases.empty() ||
                thread.dlerror_address || thread.mach_only) return false;
            if (!append(handle, thread_object_size) || memory.read64(handle + 8) ||
                !append(thread.errno_address, 8)) return false;
            if (suspended) {
                if (thread.pthread_storage || thread.tlv_table || !thread.tls_blocks.empty()) return false;
            } else if (thread.pthread_storage != handle + ThreadContext::pthread_tsd_offset ||
                       memory.read64(thread.pthread_storage) != handle) return false;
            if (thread.tlv_table && !append(thread.tlv_table, Impl::tlv_table_entries * 8)) return false;
            if (!thread.tls_blocks.empty() && images.empty()) images = owner->process.images();
            for (const auto& [module, base] : thread.tls_blocks) {
                std::uint64_t size = 0;
                for (const auto& image : images) for (const auto& tls : image.tls) {
                    if (tls.module_id != module) continue;
                    if (size || tls.zero_fill_size > UINT64_MAX - tls.initial_data.size()) return false;
                    size = tls.initial_data.size() + tls.zero_fill_size;
                }
                if (!append(base, size)) return false;
            }
            // A stack query can materialize even a never-started stack.
            const auto [low, high] = peer_stack(*thread.engine);
            if (suspended && !low && !high) return true;
            return high > low && high - low <= EngineAdapter::maximum_stack_size && append(low, high - low, true);
        };
        if (main_peer && !collect(*main_peer, owner->main_handle, false)) return false;
        for (const auto& [worker, suspended] : peers)
            if (!worker->initial_keys.empty() || !collect(*worker->context, worker->handle, suspended)) return false;
        return true;
    }
};

DarwinThreads::ForkPeers::ForkPeers() noexcept = default;
DarwinThreads::ForkPeers::~ForkPeers() = default;
DarwinThreads::ForkPeers::ForkPeers(ForkPeers&&) noexcept = default;
DarwinThreads::ForkPeers& DarwinThreads::ForkPeers::operator=(ForkPeers&&) noexcept = default;
DarwinThreads::ForkPeers::operator bool() const noexcept { return state_ && state_->pause; }
std::span<const DarwinThreads::ForkRange> DarwinThreads::ForkPeers::ranges() const noexcept {
    if (!state_) return {};
    return state_->ranges;
}

bool DarwinThreads::ForkPeers::release() {
    auto hold = std::move(state_);
    if (!hold) return false;
    const bool unchanged = hold->unchanged();
    hold->locks.clear();
    if (!hold->pause.release() || !unchanged) return false;
    error_ = 0;
    reason_ = "";
    return true;
}

DarwinThreads::ForkPeers DarwinThreads::park_for_fork() {
    const auto refuse = [](const char* reason, std::uint32_t error = libsystem::darwin::enotsup) {
        ForkPeers failed;
        failed.reason_ = reason;
        failed.error_ = error;
        return failed;
    };
    auto& process = impl_->process;
    if (in_fork_handler() || Impl::hook_context().owner)
        return refuse("process fork inside pthread callbacks");
    const auto caller = process.current_thread();
    if (caller->mach_only) return refuse("process fork from a Mach-only thread");
    auto state = std::make_unique<ForkPeers::State>();
    state->owner = impl_;
    state->seen = process.threads_seen();
    state->identities.push_back(caller->identity);
    if (caller->engine != &process.main_engine()) {
        state->main_peer = process.thread(process.main_engine());
        state->identities.push_back(state->main_peer->identity);
    }
    {
        std::unique_lock lock(impl_->metadata, std::defer_lock);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (!lock.try_lock()) {
            if (std::chrono::steady_clock::now() >= deadline)
                return refuse("busy pthread registry at fork", eagain);
            std::this_thread::yield();
        }
        state->generation = impl_->worker_generation;
        for (const auto& [handle, worker] : impl_->workers) {
            if (worker->borrowed_stack) return refuse("borrowed pthread stack at fork");
            if (!worker->context || !worker->engine) return refuse("unjoined pthread result at fork");
            if (worker->handle != handle || worker->context->engine != worker->engine.get())
                return refuse("inconsistent pthread registry at fork");
            if (worker->context == caller) {
                state->caller_worker = worker;
                continue;
            }
            state->peers.push_back({worker});
            state->identities.push_back(worker->context->identity);
        }
    }
    std::vector<transmute::ReferenceEngine*> active;
    if (state->main_peer) {
        if (!state->caller_worker) return refuse("fork outside a registered pthread");
        active.push_back(&process.main_engine());
    }
    auto deadline = std::chrono::steady_clock::now() + poll_period;
    for (auto& peer : state->peers) {
        auto gate = peer.pin(deadline);
        if (!gate) return refuse("pthread lifecycle transition at fork", eagain);
        peer.suspended = peer.worker->suspend_count != 0;
        if (!peer.suspended) {
            // The worker can finish and be collected before the second
            // lifecycle check. Keep its FX engine alive across the pause.
            state->pinned_engines.push_back(peer.worker->engine);
            active.push_back(state->pinned_engines.back().get());
        }
    }
    std::sort(state->identities.begin(), state->identities.end());
    if (state->identities.size() < 2 || process.thread_identities() != state->identities)
        return refuse("guest thread without a stable pthread at fork");

    // Nothing is locked while waiting for FX. A worker can still resume a
    // suspended sibling, create another thread or exit during this interval.
    state->pause = pause_workers(*caller->engine, std::span<transmute::ReferenceEngine* const>{active});
    if (!state->pause) return refuse("could not park every guest pthread outside host callbacks");
    if (!state->unchanged()) return refuse("guest thread roster changed while parking", eagain);
    deadline = std::chrono::steady_clock::now() + poll_period;
    for (const auto& peer : state->peers) {
        const auto& gate = state->locks.emplace_back(peer.pin(deadline));
        if (!gate || peer.suspended != (peer.worker->suspend_count != 0))
            return refuse("pthread changed while parking", eagain);
    }
    const auto caller_handle = state->caller_worker ? state->caller_worker->handle : impl_->main_handle;
    {
        std::unique_lock lock(impl_->metadata, std::try_to_lock);
        if (!lock || state->generation != impl_->worker_generation)
            return refuse("pthread registry changed while parking", eagain);
        if (impl_->introspection_hook.load() || !impl_->cancel_requests.empty() ||
            impl_->cancel_modes.contains(caller->identity) || impl_->names.contains(caller->identity) ||
            impl_->thread_qos.contains(caller->identity) || caller->dispatch_qos ||
            (caller->priority_scope && !caller->in_guest_initializer()) ||
            caller->dlerror_address || !caller->dlerror.empty() || caller->exit_value)
            return refuse("unsupported pthread hook, cancellation or caller state at fork");
        if (!impl_->fork_sync_idle()) return refuse("live host-backed pthread synchronization state at fork");
        const auto bound = [&](const ThreadContext& thread, std::uint64_t handle) {
            const auto entry = impl_->handles.find(thread.identity);
            const auto tsd = impl_->tsd_arrays.find(thread.identity);
            return entry != impl_->handles.end() && entry->second == handle &&
                (tsd != impl_->tsd_arrays.end() ? tsd->second == thread.pthread_storage : !thread.pthread_storage);
        };
        if (impl_->handles.size() != state->identities.size() || !bound(*caller, caller_handle) ||
            (state->main_peer && !bound(*state->main_peer, impl_->main_handle)))
            return refuse("unexpected pthread identity at fork");
        for (const auto& peer : state->peers)
            if (!bound(*peer.worker->context, peer.worker->handle))
                return refuse("pthread binding changed while parking", eagain);
    }
    auto& memory = process.main_engine();
    if (!accessible(memory, caller->pthread_storage, ThreadContext::pthread_storage_size) ||
        memory.read64(caller->pthread_storage) != caller_handle)
        return refuse("inconsistent calling pthread handle at fork");
    if (!accessible(memory, caller_handle, thread_object_size) ||
        memory.read64(caller_handle + 8) || !state->collect_ranges())
        return refuse("unsupported pthread cleanup or private storage at fork");
    ForkPeers result;
    result.state_ = std::move(state);
    result.error_ = eagain;
    result.reason_ = "guest thread roster changed during fork capture";
    return result;
}

std::vector<DarwinThreads::ForkHandler> DarwinThreads::fork_handlers() const {
    std::lock_guard lock(impl_->metadata);
    return impl_->fork_handlers;
}

bool DarwinThreads::in_fork_handler() noexcept { return invoking_fork_handler; }

void DarwinThreads::run_fork_handlers(transmute::ReferenceEngine& engine, std::span<const ForkHandler> handlers,
                                      ForkPhase phase) {
    if (handlers.empty()) return;
    // The span belongs to this fork. Hold no registration lock over guest
    // code, which is allowed to add handlers for a subsequent fork.
    struct Dispatch {
        bool previous = std::exchange(invoking_fork_handler, true);
        ~Dispatch() { invoking_fork_handler = previous; }
    } dispatch;
    const auto thread = impl_->process.thread(engine);
    const auto saved_errno = engine.read32(thread->errno_address);
    for (std::size_t i = 0; i < handlers.size(); ++i) {
        const auto entry = phase == ForkPhase::prepare ? handlers[handlers.size() - i - 1].prepare :
                           phase == ForkPhase::parent ? handlers[i].parent : handlers[i].child;
        if (!entry) continue;
        const auto code = engine.query_region(entry);
        if ((entry & 3) || !code || !code->mapped || !code->executable ||
            code->size < 4 || entry - code->base > code->size - 4)
            throw std::runtime_error("pthread_atfork callback is no longer executable");
        static_cast<void>(EngineAdapter(engine).call(entry));
        if (impl_->process.requested_exit() || thread->exit_value) {
            if (phase == ForkPhase::child) return;
            if (thread->exit_value) EngineAdapter::require("thread exit from a nested guest callback");
            EngineAdapter::stop_thread(engine, "pthread_atfork");
        }
    }
    engine.write32(thread->errno_address, saved_errno);
}

void DarwinThreads::resume_fork_child() {
    std::vector<ForkHandler> pending;
    {
        std::lock_guard lock(impl_->metadata);
        pending.swap(impl_->pending_child_handlers);
    }
    run_fork_handlers(impl_->process.main_engine(), pending, ForkPhase::child);
}

DarwinThreads::ForkKeys DarwinThreads::fork_keys() const {
    const auto id = impl_->process.current_thread()->identity;
    std::lock_guard lock(impl_->metadata);
    const auto schedule = impl_->schedules.at(impl_->handles.at(id));
    return {impl_->next_key, impl_->keys, impl_->fork_handlers, schedule.policy, schedule.param};
}

std::uint64_t DarwinThreads::fork_caller_stack_size() const {
    if (&impl_->process.calling_engine() == &impl_->process.main_engine()) return impl_->process.main_stack_size;
    const auto id = impl_->process.current_thread()->identity;
    std::lock_guard lock(impl_->metadata);
    return impl_->workers.at(impl_->handles.at(id))->stack_size;
}

void DarwinThreads::restore_fork_caller(std::uint64_t handle) {
    // Restoration is single-threaded, before any child atfork callbacks.
    // The bootstrap pthread storage belongs to a vanished peer. Switch all
    // lookups, including Darwin's direct TPIDRRO_EL0 path, to the survivor.
    auto& process = impl_->process;
    const auto thread = process.thread(process.main_engine());
    {
        std::lock_guard lock(impl_->metadata);
        impl_->schedules.erase(impl_->main_handle);
        impl_->schedules.try_emplace(handle);
        impl_->handles.at(thread->identity) = impl_->main_handle = handle;
        impl_->tsd_arrays.erase(thread->identity);
    }
    process.main_engine().write64(handle, 0x544852440001ULL);
    thread->pthread_storage = 0;
    Impl::tsd_cache() = {};
    static_cast<void>(impl_->own_tsd());
}

void DarwinThreads::restore_fork_keys(ForkKeys keys, std::size_t active) {
    std::lock_guard lock(impl_->metadata);
    impl_->next_key = keys.next;
    impl_->keys = std::move(keys.destructors);
    impl_->fork_handlers = std::move(keys.handlers);
    impl_->schedules.at(impl_->main_handle) = {keys.scheduling_policy, keys.scheduling_param};
    impl_->pending_child_handlers.assign(impl_->fork_handlers.begin(), impl_->fork_handlers.begin() + active);
}

} // namespace alchemy
