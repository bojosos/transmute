#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/mach_port_events.hpp"
#include "alchemy/objc_runtime.hpp"

#include <algorithm>
#include <cstdio>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>


namespace alchemy {
namespace {
constexpr std::string_view system_library = "/usr/lib/libSystem.B.dylib";
// dispatch_time_t as Darwin encodes it (the Swift concurrency runtime builds such values itself): bit 63 clear, the
// uptime clock (mach_absolute_time: nanoseconds, the timebase is 1/1); bit 63 alone, the continuous clock
// (mach_continuous_time) in the low bits; bits 63 and 62, the wall clock as the negated nanoseconds since the epoch.
// DISPATCH_TIME_NOW 0, DISPATCH_TIME_FOREVER ~0, DISPATCH_WALLTIME_NOW ~1; values reach DISPATCH_TIME_MAX_VALUE.
enum class Clock { uptime, continuous, wall };
constexpr std::uint64_t forever = UINT64_MAX;
constexpr std::uint64_t wall_now = UINT64_MAX - 1;
constexpr std::uint64_t monotonic_bit = 1ULL << 63, wall_bit = 1ULL << 62;
constexpr std::uint64_t maximum_time = wall_bit - 1;   // DISPATCH_TIME_MAX_VALUE
constexpr std::uint64_t queue_marker = 0x414c434851554555ULL;
constexpr std::uint64_t group_marker = 0x414c434847525550ULL;
constexpr std::uint64_t source_marker = 0x414c434853524345ULL;
constexpr std::uint64_t semaphore_marker = 0x414c4348454d5953ULL;
constexpr auto poll_period = std::chrono::milliseconds(10);
// Idle dispatch workers and the timer thread wait this long for new work
// before their guest pthread ends; bursts reuse them instead of starting one
// guest thread per idle-to-busy transition.
constexpr auto idle_period = std::chrono::seconds(1);
constexpr std::uint64_t timer_slice = 50'000'000;   // ns; bounds wall-clock drift and exit latency

std::uint64_t now(Clock clock) {
    if (clock == Clock::wall) return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    const auto value = clock == Clock::continuous ? host::time::continuous_ns() : host::time::monotonic_ns();
    if (value > maximum_time) throw std::runtime_error("dispatch monotonic clock overflow");
    return value;
}
// A clock's time (nanoseconds) as a dispatch_time_t. A wall time stays above 2, clear of FOREVER and WALLTIME_NOW.
std::uint64_t encode(Clock clock, std::uint64_t value) {
    value = std::clamp<std::uint64_t>(value, clock == Clock::wall ? 3 : 1, maximum_time);
    if (clock == Clock::uptime) return value;
    if (clock == Clock::continuous) return value | monotonic_bit;
    return ~value + 1;
}
// The clock and time of a dispatch_time_t (not NOW, FOREVER or WALLTIME_NOW).
std::pair<Clock, std::uint64_t> decode(std::uint64_t when) {
    if (!(when & monotonic_bit)) return {Clock::uptime, when};
    if (when & wall_bit) return {Clock::wall, ~when + 1};
    return {Clock::continuous, when & ~monotonic_bit};
}

std::uint64_t deadline(Clock clock, std::uint64_t base, std::int64_t delta) {
    if (base > maximum_time) return forever;
    std::uint64_t value;
    if (delta >= 0) {
        const auto amount = static_cast<std::uint64_t>(delta);
        if (amount > maximum_time - base) return forever;
        value = base + amount;
    } else {
        const auto amount = static_cast<std::uint64_t>(-(delta + 1)) + 1;
        value = amount >= base ? 1 : base - amount;
    }
    return encode(clock, value);
}

// Nanoseconds until an encoded dispatch_time_t deadline, on its own clock; zero when due.
std::uint64_t remaining(std::uint64_t when) {
    if (when == 0 || when == wall_now) return 0;
    if (when == forever) return forever;
    const auto [clock, at] = decode(when);
    const auto current = now(clock);
    return current >= at ? 0 : at - current;
}

struct Dispatch;
// install_darwin_dispatch's instance per process, for the GUI run loop's
// main-queue service (drain_dispatch_main_queue).
struct Registry {
    std::mutex mutex;
    std::map<const ProcessContext*, std::weak_ptr<Dispatch>> processes;
};
Registry& registry() { static Registry value; return value; }

struct Dispatch : std::enable_shared_from_this<Dispatch> {
    struct Waiter { std::condition_variable changed; bool signaled{}; };
    struct Semaphore {
        std::mutex gate;
        std::deque<std::shared_ptr<Waiter>> waiters;
        std::uint64_t permits{}, references{1}, context{}, target{};
        bool retired{};
    };
    struct Group;
    // dispatch_sync / dispatch_barrier_sync onto a private concurrent queue
    // that must first wait for a barrier: a marker item a drainer grants, after
    // which the caller runs its work inline.
    struct Gate { bool granted{}; };
    struct Completion { bool finished{}; std::exception_ptr error; };
    using Priority = std::pair<std::uint32_t, std::int32_t>; // QoS class then relative priority
    static constexpr Priority default_priority{0x15, 0};
    enum class Autorelease : std::uint8_t { inherit, work_item, never };
    // Guest entry points and the main-queue pump hold Dispatch while they
    // run. Internal work, tasks and timers only run through those owners.
    // They borrow this instance so undrained work cannot retain its own queue.
    // A queued function call. Block work owns one _Block_copy reference.
    struct Work {
        std::uint64_t function{}, context{}, block{};
        std::shared_ptr<Completion> done; // result for a dispatch_sync running on another thread
        std::shared_ptr<Group> group;   // left after the work ran (dispatch_group_async)
        std::function<void()> action;   // host work (source handlers) instead of function/context
        std::shared_ptr<Gate> gate;     // sync marker, see Gate
        bool barrier{};
        Autorelease frequency{Autorelease::inherit};
        Priority priority{};           // filled at dequeue or carried across a queue handoff
    };
    enum class Kind { serial, concurrent, main };
    struct Queue {
        Kind kind{};
        std::uint64_t label{};
        std::deque<Work> items;
        std::size_t queued_barriers{};  // includes synchronous gate markers, excludes a running barrier
        void enqueue(Work&& work) {
            items.push_back(std::move(work));
            if (items.back().barrier) ++queued_barriers;
        }
        Work dequeue() {
            auto work = std::move(items.front());
            items.pop_front();
            if (work.barrier) --queued_barriers;
            return work;
        }
        unsigned active{};        // drainer activations attached to this queue
        unsigned executing{};     // concurrent: drainers running an item
        unsigned running{};       // concurrent: items running (drainers and inline syncs)
        bool barrier_running{};
        std::uint64_t owner{};    // serial: identity of the thread running an item
        std::uint64_t suspended{}, context{};
        std::uint64_t references{1};
        bool immortal{}, released{};
        std::condition_variable changed;
        // dispatch_queue_set_specific: key -> {context, destructor}.
        std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> specifics;
        // dispatch_set_target_queue onto a private queue (retained): this queue's work runs as
        // work items of the target, so the target's serialization applies to it.
        std::uint64_t target{};
        bool inactive{};          // created from an initially-inactive attribute until dispatch_activate
        bool fixed_target{};      // only permits retargeting while inactive
        bool workloop{};
        Autorelease frequency{Autorelease::inherit};
        bool explicit_qos{};      // queue attributes take precedence over a global target
        std::uint32_t qos{};      // the attribute's QoS class (QOS_CLASS_UNSPECIFIED 0)
        std::int32_t relative_priority{};
        unsigned width{};         // concurrent: dispatch_queue_set_width's limit (0: default_width)
    };
    // dispatch_queue_attr_t: the two shared attributes and the variants made from them.
    struct Attribute {
        Kind kind{Kind::serial};
        bool inactive{};
        std::uint32_t qos{};
        Autorelease frequency{Autorelease::inherit};
        std::int32_t relative_priority{};
        bool operator==(const Attribute&) const = default;
    };
    struct Group {
        std::uint64_t address{}, count{}, generation{}, references{1}, context{}, target{};
        std::vector<std::pair<std::uint64_t, Work>> notifications;   // target queue (retained), work
        bool released{};
    };
    enum class SourceType { timer, data_add, data_or, data_replace, mach_recv, mach_send, memory_pressure, vm_pressure, proc, read, write, vnode, signal, unsupported };
    struct Handler { std::uint64_t function{}, block{}; explicit operator bool() const { return function || block; } };
    struct Source {
        std::uint64_t address{}, handle{}, mask{}, queue{}, context{};
        SourceType type{};
        std::string type_name;
        Handler event, cancel, registration;
        std::uint64_t pending{}, data{};
        std::uint64_t suspended{}, references{1};
        std::vector<Handler> retired;    // released when the current delivery finishes
        std::uint64_t interval{}, generation{};
        bool inactive{true}, delivering{}, canceled{}, unregistering{}, cancel_delivered{}, disposed{};
        bool dead_reported{};            // MACH_SEND: DISPATCH_MACH_SEND_DEAD was delivered
        bool watching_process{};         // PROC: a live pid in this guest process tree
    };
    struct TimerTask { std::uint64_t when{}; std::function<void()> fire, drop; };
    struct Task { std::uint64_t id{}; Priority priority{default_priority}; std::function<void()> run; };

    explicit Dispatch(ProcessContext& context) : process(context) {}
    ProcessContext& process;
    // Sample the host scheduling hint once per pool, outside the queue lock.
    const unsigned default_width = std::clamp(std::thread::hardware_concurrency(), 1U, dispatch_max_queue_width);
    std::mutex metadata;
    // Objective-C classes of dispatch objects (set_dispatch_object_classes);
    // zero until a provider registers them (the isa word then holds a marker).
    enum class ObjectClass : unsigned { serial, concurrent, main, global, attribute, group, source, semaphore, count };
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(ObjectClass::count)> classes{};
    // add_dispatch_reference_handler, oldest first; asked newest first.
    struct ObjectProvider {
        DispatchReferenceHandler reference;
        std::function<bool()> has_fork_state;
    };
    std::vector<std::shared_ptr<const ObjectProvider>> object_providers;
    void retain_or_release(std::uint64_t address, bool retain) {
        std::vector<std::shared_ptr<const ObjectProvider>> providers;
        { std::lock_guard lock(metadata); providers = object_providers; }
        for (auto it = providers.rbegin(); it != providers.rend(); ++it)
            if ((*it)->reference(address, retain)) return;
        reference(address, retain);
    }
    // Schedule guest callbacks outside metadata, before dropping target references.
    struct Cleanup { std::uint64_t target, context, function; };
    std::vector<Cleanup> pending_destructors;
    std::vector<std::uint64_t> pending_target_releases;   // targets of retired queues, released outside `metadata`
    std::map<std::uint64_t, std::shared_ptr<Semaphore>> semaphores;
    std::map<std::uint64_t, std::shared_ptr<Queue>> queues;
    std::map<std::uint64_t, std::shared_ptr<Group>> groups;
    std::map<std::uint64_t, std::shared_ptr<Source>> sources;
    std::map<std::uint64_t, std::pair<SourceType, std::string>> source_types;
    std::condition_variable group_changed;
    std::map<std::uint64_t, std::uint64_t> draining; // thread identity -> queue being drained
    std::map<std::uint64_t, Attribute> attributes;     // dispatch_queue_attr_t -> what it describes
    std::map<std::uint64_t, std::uint64_t> finalizers; // dispatch_set_finalizer_f: object -> function
    // dispatch_set_context of the other providers' objects (I/O channels, data), until
    // dispatch_object_disposed.
    std::map<std::uint64_t, std::uint64_t> object_contexts;
    // dispatch_block_create's blocks (the block object -> its state).
    struct BlockState {
        std::uint64_t original{}, flags{};
        bool invoked{}, finished{}, cancelled{};
        std::condition_variable changed;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> notifications;   // queue (retained), block (copied)
    };
    std::map<std::uint64_t, std::shared_ptr<BlockState>> dispatch_blocks;
    std::uint64_t block_invoke{}, block_dispose{}, block_descriptor{};
    std::array<std::uint64_t, 5> global{}, overcommit{};
    std::uint64_t main_queue{}, concurrent_attribute{}, serial_attribute{};
    std::uint64_t worker_entry{}, timer_entry{};
    // Worker pool: idle guest workers take host tasks (queue drains, apply
    // helpers); a new guest pthread starts only when no idle worker can.
    std::deque<Task> tasks;
    unsigned waiting_workers{};
    unsigned live_workers{};
    std::uint64_t next_task{1};
    std::condition_variable pool_changed;
    // One timer guest thread serves dispatch_after and timer sources.
    std::map<std::uint64_t, TimerTask> timers;
    std::uint64_t next_timer{1};
    std::thread::id timer_starter{};
    std::uint64_t timer_running{};   // launch id of the accepted service
    bool mach_watching{};            // the Mach source watcher task runs
    bool polling{};                  // the memory-pressure / process poll timer is armed
    std::int64_t kqueue{-1};         // READ/WRITE/VNODE sources: their kqueue (udata = source)
    bool kqueue_watching{};          // the kqueue watcher task runs
    std::uint64_t pressure_level{};  // the last DISPATCH_MEMORYPRESSURE_* level seen (0: not sampled)
    std::condition_variable timer_changed;

    std::uint64_t symbol(std::string_view name) const {
        const auto value = process.resolve(system_library, name);
        if (!value) throw std::runtime_error("Alchemy dispatch requires " + std::string(name));
        return value->address;
    }
    std::uint64_t call(std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        return EngineAdapter(process.calling_engine()).call(symbol(name), std::span(arguments.begin(), arguments.size()));
    }
    std::uint64_t call_address(std::uint64_t address, std::initializer_list<std::uint64_t> arguments) {
        return EngineAdapter(process.calling_engine()).call(address, std::span(arguments.begin(), arguments.size()));
    }
    std::uint64_t identity() { return process.current_thread()->identity; }
    bool exiting() const { return process.requested_exit().has_value(); }
    // Blocked dispatch waits end when the process exits: workers unwind, the
    // main thread reports the missing engine stop.
    [[noreturn]] void stop(std::string_view operation) {
        if (guest_worker_must_stop(process)) throw GuestThreadStop{};
        EngineAdapter::require("cooperative guest stop during " + std::string(operation));
    }
    std::uint64_t isa(ObjectClass kind, std::uint64_t marker) const {
        const auto value = classes[static_cast<std::size_t>(kind)].load(std::memory_order_acquire);
        return value ? value : marker;
    }
    // The first word is the Objective-C isa once the classes are registered
    // (dispatch objects are OS_dispatch_* objects under OS_OBJECT_USE_OBJC).
    std::uint64_t marked_object(std::uint64_t marker, ObjectClass kind, std::uint64_t size = 16) {
        const auto address = process.allocate_guest(size);
        try {
            // Guest object storage contains no Windows pointers or runtime objects.
            process.calling_engine().fill_bytes(address, 0, size);
            process.calling_engine().write64(address, isa(kind, marker));
        } catch (...) { process.release_guest(address); throw; }
        return address;
    }
    static ObjectClass queue_class(const Queue& value) {
        if (value.kind == Kind::main) return ObjectClass::main;
        if (value.kind == Kind::serial) return ObjectClass::serial;
        return value.immortal ? ObjectClass::global : ObjectClass::concurrent;
    }
    void set_classes(const DispatchObjectClasses& value) {
        const std::array<std::uint64_t, static_cast<std::size_t>(ObjectClass::count)> list{
            value.serial_queue, value.concurrent_queue, value.main_queue, value.global_queue,
            value.queue_attribute, value.group, value.source, value.semaphore};
        for (std::size_t index = 0; index < list.size(); ++index) classes[index].store(list[index], std::memory_order_release);
        auto& memory = process.calling_engine();
        std::lock_guard lock(metadata);
        for (const auto& [address, queue] : queues) memory.write64(address, isa(queue_class(*queue), queue_marker));
        for (const auto& [address, group] : groups) { static_cast<void>(group); memory.write64(address, isa(ObjectClass::group, group_marker)); }
        for (const auto& [address, source] : sources) { static_cast<void>(source); memory.write64(address, isa(ObjectClass::source, source_marker)); }
        for (const auto& [address, semaphore] : semaphores) { static_cast<void>(semaphore); memory.write64(address, isa(ObjectClass::semaphore, semaphore_marker)); }
        for (const auto attribute : {concurrent_attribute, serial_attribute})
            if (attribute) memory.write64(attribute, isa(ObjectClass::attribute, 0));
    }
    std::optional<DispatchObjectInfo> info(std::uint64_t address) {
        std::lock_guard lock(metadata);
        if (const auto found = queues.find(address); found != queues.end() && !found->second->released) {
            const auto& value = *found->second;
            DispatchObjectInfo result;
            result.kind = value.kind == Kind::main ? "queue-main" : value.kind == Kind::serial ? "queue-serial" :
                          value.immortal ? "queue-global" : "queue-concurrent";
            if (value.label) {
                const auto bytes = process.calling_engine().read_string(value.label, 1, 4096);
                result.label.assign(bytes.begin(), bytes.end());
            }
            result.references = value.references;
            result.immortal = value.immortal;
            return result;
        }
        if (const auto found = groups.find(address); found != groups.end() && !found->second->released)
            return DispatchObjectInfo{"group", {}, found->second->references, false};
        if (const auto found = sources.find(address); found != sources.end())
            return DispatchObjectInfo{"source", found->second->type_name, found->second->references, false};
        if (const auto found = semaphores.find(address); found != semaphores.end())
            return DispatchObjectInfo{"semaphore", {}, found->second->references, false};
        if (address && (address == concurrent_attribute || address == serial_attribute))
            return DispatchObjectInfo{"queue-attr", address == concurrent_attribute ? "concurrent" : "serial", 1, true};
        return std::nullopt;
    }

    // ---- queue-specific data ------------------------------------------------------
    // The queue whose work runs on this thread: the queue being drained or
    // synchronously entered, else the main queue on the main thread.
    std::uint64_t current_queue() {
        const auto self = identity();
        std::lock_guard lock(metadata);
        if (const auto found = draining.find(self); found != draining.end()) return found->second;
        return &process.calling_engine() == &process.main_engine() ? main_queue : 0;
    }
    // Marks `address` as this thread's current queue while synchronous work
    // runs inline (dispatch_sync), restoring the previous one afterwards.
    struct Entered {
        Dispatch& owner;
        std::uint64_t self{}, previous{};
        bool had{};
        Entered(Dispatch& dispatch, std::uint64_t address) : owner(dispatch), self(dispatch.identity()) {
            std::lock_guard lock(owner.metadata);
            if (const auto found = owner.draining.find(self); found != owner.draining.end()) { had = true; previous = found->second; }
            owner.draining[self] = address;
        }
        ~Entered() {
            std::lock_guard lock(owner.metadata);
            if (had) owner.draining[self] = previous; else owner.draining.erase(self);
        }
        Entered(const Entered&) = delete;
        Entered& operator=(const Entered&) = delete;
    };
    void set_specific(std::uint64_t address, std::uint64_t key, std::uint64_t context, std::uint64_t destructor) {
        if (!key) return;   // NULL keys are ignored, as by libdispatch
        std::pair<std::uint64_t, std::uint64_t> previous{};
        {
            std::lock_guard lock(metadata);
            const auto found = queues.find(address);
            if (found == queues.end()) throw std::runtime_error("dispatch_queue_set_specific of an invalid queue");
            auto& table = found->second->specifics;
            if (const auto old = table.find(key); old != table.end()) { previous = old->second; table.erase(old); }
            if (context) table.emplace(key, std::pair{context, destructor});
        }
        if (previous.first && previous.second)
            async(global[1], function_work(previous.first, previous.second, "dispatch_queue_set_specific"));
    }
    std::uint64_t get_specific(std::uint64_t address, std::uint64_t key) {
        if (!key || !address) return 0;
        std::lock_guard lock(metadata);
        const auto found = queues.find(address);
        if (found == queues.end()) return 0;
        const auto value = found->second->specifics.find(key);
        return value == found->second->specifics.end() ? 0 : value->second.first;
    }
    void run_destructors() {
        for (;;) {
            std::vector<Cleanup> pending;
            std::vector<std::uint64_t> targets;
            { std::lock_guard lock(metadata); pending.swap(pending_destructors); targets.swap(pending_target_releases); }
            if (pending.empty() && targets.empty()) return;
            for (const auto& [target, context, destructor] : pending) {
                if (target) async(target, function_work(context, destructor, "dispatch object cleanup"));
                else static_cast<void>(call_address(destructor, {context}));
            }
            for (const auto target : targets) reference(target, false);
        }
    }

    std::shared_ptr<Semaphore> lookup(std::uint64_t address) {
        std::lock_guard lock(metadata);
        const auto found = semaphores.find(address);
        if (found == semaphores.end()) throw std::runtime_error("invalid Alchemy dispatch semaphore handle");
        return found->second;
    }

    std::uint64_t create(std::int64_t count) {
        if (count < 0) return 0;
        auto semaphore = std::make_shared<Semaphore>();
        semaphore->permits = static_cast<std::uint64_t>(count);
        const auto address = marked_object(semaphore_marker, ObjectClass::semaphore);
        try { std::lock_guard lock(metadata); semaphores.emplace(address, std::move(semaphore)); }
        catch (...) { process.release_guest(address); throw; }
        return address;
    }

    void reference(std::uint64_t address, bool retain) {
        bool destroy{};
        std::shared_ptr<Source> disposed;
        {
            std::lock_guard lock(metadata);
            if (const auto queue = queues.find(address); queue != queues.end()) {
                auto& value = *queue->second;
                if (value.immortal) return; // Global and main queues ignore retain/release.
                if (retain) {
                    if (value.references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
                    ++value.references;
                    value.released = false;
                    return;
                }
                if (value.references == 0) throw std::runtime_error("over-released Alchemy dispatch queue");
                if (value.references == 1 && value.suspended) throw std::runtime_error("dispatch queue released while suspended");
                if (--value.references != 0) return;
                value.released = true;
                retire(address, value); // May destroy the last shared_ptr to value.
            } else if (const auto group = groups.find(address); group != groups.end()) {
                auto& value = *group->second;
                if (value.released) throw std::runtime_error("released Alchemy dispatch group handle");
                if (retain) {
                    if (value.references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
                    ++value.references;
                } else if (--value.references == 0) { value.released = true; retire_group(value); }
            } else if (const auto source = sources.find(address); source != sources.end()) {
                auto& value = *source->second;
                if (!value.references) throw std::runtime_error("released Alchemy dispatch source handle");
                if (retain) {
                    if (value.references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
                    ++value.references;
                    return;
                }
                if (value.references == 1 && (value.inactive || value.suspended))
                    throw std::runtime_error("dispatch source released while inactive or suspended");
                if (--value.references) return;
                // An explicit cancellation still owes its callback. Otherwise
                // the last external release silently stops new events.
                if (!value.canceled) {
                    value.canceled = value.cancel_delivered = true;
                    ++value.generation;
                }
                if (value.delivering || !value.cancel_delivered) return;
                disposed = source->second;
                retire_source(value);
            } else {
                const auto found = semaphores.find(address);
                if (found == semaphores.end()) throw std::runtime_error("invalid Alchemy dispatch object handle");
                const auto selected = found->second;
                auto& value = *selected;
                std::lock_guard semaphore_lock(value.gate);
                if (retain) {
                    if (value.references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
                    ++value.references;
                } else {
                    if (value.references == 1 && !value.waiters.empty())
                        throw std::runtime_error("dispatch semaphore released with active waiters");
                    if (--value.references == 0) {
                        dispose_finalizer(address, value.context, value.target);
                        if (value.target) pending_target_releases.push_back(value.target);
                        value.retired = true; semaphores.erase(found); destroy = true;
                    }
                }
            }
        }
        if (disposed) {
            release_handlers(*disposed);
            process.release_guest(address);
        }
        run_destructors();
        if (destroy) process.release_guest(address);
    }

    std::uint64_t signal(std::uint64_t address) {
        const auto value = lookup(address);
        std::shared_ptr<Waiter> selected;
        {
            std::lock_guard lock(value->gate);
            if (value->retired) throw std::runtime_error("released Alchemy dispatch semaphore handle");
            if (!value->waiters.empty()) {
                selected = value->waiters.front();
                value->waiters.pop_front();
                selected->signaled = true;
            } else {
                if (value->permits == static_cast<std::uint64_t>(INT64_MAX))
                    throw std::runtime_error("dispatch semaphore count overflow");
                ++value->permits;
            }
        }
        if (selected) selected->changed.notify_one();
        return selected ? 1 : 0;
    }

    std::uint64_t wait(std::uint64_t address, std::uint64_t timeout) {
        const auto value = lookup(address);
        auto waiter = std::make_shared<Waiter>();
        std::unique_lock lock(value->gate);
        if (value->retired) throw std::runtime_error("released Alchemy dispatch semaphore handle");
        if (value->permits) { --value->permits; return 0; }
        if (timeout == 0) return 1;
        value->waiters.push_back(waiter);
        const auto remove = [&] { std::erase(value->waiters, waiter); };
        try {
            while (!waiter->signaled) {
                if (exiting()) { remove(); stop("dispatch semaphore wait"); }
                std::uint64_t interval = 10'000'000;
                if (timeout != forever) {
                    const auto left = remaining(timeout);
                    if (!left) { remove(); return 1; }
                    interval = std::min(interval, left);
                }
                waiter->changed.wait_for(lock, std::chrono::nanoseconds(interval));
            }
        } catch (...) { remove(); throw; }
        return 0;
    }

    // ---- worker pool ----------------------------------------------------------
    // Starts a detached guest pthread at a private synthetic entry. False when
    // the process is already exiting, which drops the pending work like Darwin.
    bool spawn(std::uint64_t entry, std::uint64_t argument, bool allow_defer = false) {
        const auto cell = process.allocate_guest(8);
        struct Cell { ProcessContext& process; std::uint64_t address; ~Cell() { process.release_guest(address); } } owned{process, cell};
        process.calling_engine().write64(cell, 0);
        const auto result = static_cast<std::uint32_t>(call("_pthread_create", {cell, 0, entry, argument}));
        if (result == 35 && (exiting() || allow_defer)) return false;
        if (result) throw std::runtime_error("dispatch could not start a worker thread (errno " + std::to_string(result) + ")");
        static_cast<void>(call("_pthread_detach", {process.calling_engine().read64(cell)}));
        return true;
    }
    bool withdraw(std::uint64_t id) {
        std::lock_guard lock(metadata);
        const auto found = std::find_if(tasks.begin(), tasks.end(), [id](const Task& task) { return task.id == id; });
        if (found == tasks.end()) return false;
        tasks.erase(found);
        return true;
    }
    // A private target can raise the priority of a queue. Global targets have
    // already been folded into the attributes by set_queue_target_locked().
    Priority queue_priority_locked(const Queue& value) const {
        Priority priority{value.qos, value.relative_priority};
        for (auto target = value.target; target;) {
            const auto& parent = *queues.at(target);
            priority = std::max(priority, Priority{parent.qos, parent.relative_priority});
            target = parent.target;
        }
        return priority.first ? priority : default_priority;
    }
    // Caller holds metadata. The nearest explicit choice wins, even NEVER on
    // a child of a WORK_ITEM queue. A global target has no individual pools.
    Autorelease queue_frequency_locked(const Queue& value) const {
        const auto* current = &value;
        while (current->frequency == Autorelease::inherit) {
            if (!current->target) return Autorelease::never;
            current = queues.at(current->target).get();
        }
        return current->frequency;
    }
    // Only pending activations are prioritized. Items on a queue keep their
    // FIFO and barrier ordering, and equal-priority tasks retain arrival order.
    // False when the task will not run (the process is exiting).
    bool start_task(std::function<void()> run, Priority priority = default_priority) {
        static const unsigned max_pool_workers = std::clamp(std::thread::hardware_concurrency() * 8u, 64u, 256u);
        std::uint64_t id;
        bool spawn_worker;
        {
            std::lock_guard lock(metadata);
            id = next_task++;
            auto pos = tasks.begin();
            while (pos != tasks.end() && pos->priority >= priority) ++pos;
            tasks.insert(pos, Task{id, priority, std::move(run)});
            spawn_worker = tasks.size() > waiting_workers && live_workers < max_pool_workers;
            if (spawn_worker) ++live_workers;
        }
        if (!spawn_worker) { pool_changed.notify_one(); return true; }
        bool started{};
        try { started = spawn(worker_entry, 0, true); }
        catch (...) {
            { std::lock_guard lock(metadata); --live_workers; }
            if (withdraw(id)) throw;
            return true;
        }
        if (!started) {
            bool has_other{};
            {
                std::lock_guard lock(metadata);
                --live_workers;
                has_other = live_workers > 0;
            }
            if (has_other && !exiting()) { pool_changed.notify_one(); return true; }
            if (!exiting() && withdraw(id))
                throw std::runtime_error("dispatch could not start a worker thread (errno 35)");
            return !withdraw(id);
        }
        return true;
    }
    void worker() {
        std::unique_lock lock(metadata);
        struct Leave {
            Dispatch& self;
            std::unique_lock<std::mutex>& lock;
            ~Leave() {
                if (!lock.owns_lock()) lock.lock();
                if (self.live_workers) --self.live_workers;
            }
        } leave{*this, lock};
        for (;;) {
            if (!tasks.empty()) {
                auto task = std::move(tasks.front());
                tasks.pop_front();
                lock.unlock();
                const bool bg = task.priority.first == 0x09U;   // QOS_CLASS_BACKGROUND
                bool lowered{};
                bool degraded{};
                if (bg) lowered = static_cast<bool>(host::process::set_background(false, true));
                struct Restore {
                    bool& lowered;
                    bool& degraded;
                    ~Restore() {
                        if (lowered && !host::process::set_background(false, false)) degraded = true;
                    }
                } restore{lowered, degraded};
                task.run();
                if (lowered) {
                    lowered = false;
                    if (!host::process::set_background(false, false)) degraded = true;
                }
                lock.lock();
                // On unprivileged Linux hosts, setpriority cannot lower nice back to 0;
                // retire this worker instead of reusing it for higher-QoS work.
                if (degraded) return;
                continue;
            }
            if (exiting()) return;
            ++waiting_workers;
            const auto until = std::chrono::steady_clock::now() + idle_period;
            while (tasks.empty() && !exiting() && std::chrono::steady_clock::now() < until)
                pool_changed.wait_for(lock, poll_period);
            --waiting_workers;
            if (tasks.empty()) return;
        }
    }

    // ---- timer thread -----------------------------------------------------------
    // Publish a timer only after its service has started. Concurrent submitters
    // can retry a failed launch without inheriting the rejected timer.
    bool schedule_timer(std::uint64_t when, std::function<void()> fire, std::function<void()> drop,
                        bool* pending = nullptr) {
        std::unique_lock lock(metadata);
        const auto id = next_timer++;
        if (!timer_running) {
            // A pthread introspection hook can itself submit a timer. Let it
            // start the service; the outer launch then exits as a duplicate.
            const auto caller = std::this_thread::get_id();
            timer_changed.wait(lock, [&] { return timer_starter == std::thread::id{} || timer_starter == caller; });
            if (!timer_running) {
                const auto previous = std::exchange(timer_starter, caller);
                lock.unlock();
                bool started{};
                std::exception_ptr error;
                attempt(error, [&] { started = spawn(timer_entry, id); });
                lock.lock();
                timer_starter = previous;
                timer_changed.notify_all();
                if (error) std::rethrow_exception(error);
                if (!started) return false; // Exiting. The caller still owns the work.
                if (!timer_running) timer_running = id;
            }
        }
        if (pending && *pending) return true;
        timers.emplace(id, TimerTask{when, std::move(fire), std::move(drop)});
        if (pending) *pending = true;
        timer_changed.notify_one();
        return true;
    }
    void timer_service(std::uint64_t launch) {
        std::unique_lock lock(metadata);
        // A guest pthread can enter before detach returns, or after it threw.
        timer_changed.wait(lock, [this] { return timer_starter == std::thread::id{}; });
        if (timer_running != launch) return;
        auto idle_since = std::chrono::steady_clock::now();
        for (;;) {
            if (exiting()) return stop_timer_service(lock, {});
            std::vector<TimerTask> due;
            std::uint64_t wait = timer_slice;
            for (auto entry = timers.begin(); entry != timers.end();) {
                const auto left = remaining(entry->second.when);
                if (!left) { due.push_back(std::move(entry->second)); entry = timers.erase(entry); }
                else { wait = std::min(wait, left); ++entry; }
            }
            if (!due.empty()) {
                lock.unlock();
                // Every extracted timer owns a delivery or a cancellation.
                // Failure to start one queue must not orphan the rest.
                std::exception_ptr error;
                for (auto& task : due) {
                    if (!exiting()) attempt(error, std::move(task.fire));
                    else if (task.drop) attempt(error, std::move(task.drop));
                }
                lock.lock();
                if (error) return stop_timer_service(lock, error);
                idle_since = std::chrono::steady_clock::now();
                continue;
            }
            if (!timers.empty()) idle_since = std::chrono::steady_clock::now();
            else if (std::chrono::steady_clock::now() - idle_since >= idle_period) { timer_running = 0; return; }
            timer_changed.wait_for(lock, std::chrono::nanoseconds(wait));
        }
    }
    void stop_timer_service(std::unique_lock<std::mutex>& lock, std::exception_ptr error) {
        auto pending = std::move(timers);
        timers.clear();
        timer_running = 0;
        lock.unlock();
        for (auto& [id, task] : pending) {
            static_cast<void>(id);
            if (task.drop) attempt(error, std::move(task.drop));
        }
        if (error) std::rethrow_exception(error);
    }

    // ---- queues -------------------------------------------------------------
    std::uint64_t new_queue(Kind kind, std::string_view label, bool immortal, const Attribute& attribute,
                            std::optional<std::uint64_t> target = std::nullopt, bool workloop = false) {
        auto queue = std::make_shared<Queue>();
        queue->kind = kind; queue->immortal = immortal;
        queue->workloop = workloop;
        queue->frequency = attribute.frequency;
        queue->qos = attribute.qos;
        queue->explicit_qos = attribute.qos != 0;
        queue->relative_priority = attribute.relative_priority;
        // An initially-inactive queue holds its work until dispatch_activate.
        if (attribute.inactive) { queue->inactive = true; queue->suspended = 1; }
        const auto address = marked_object(queue_marker, queue_class(*queue), 128);
        try {
            transmute::GuestMemory& engine = process.calling_engine();
            queue->label = process.allocate_guest(label.size() + 1);
            engine.write_bytes(queue->label, {reinterpret_cast<const std::uint8_t*>(label.data()), label.size()});
            engine.fill_bytes(queue->label + label.size(), 0, 1);
            std::lock_guard lock(metadata);
            queues.emplace(address, queue);
            try {
                if (target && *target) set_queue_target_locked(address, *queue, *target);
                queue->fixed_target = target.has_value() || attribute.inactive ||
                    attribute.frequency != Autorelease::inherit;
            } catch (...) { queues.erase(address); throw; }
        } catch (...) {
            if (queue->label) process.release_guest(queue->label);
            process.release_guest(address); throw;
        }
        return address;
    }
    // Caller holds metadata.
    std::shared_ptr<Queue> queue_locked(std::uint64_t address) {
        const auto found = queues.find(address);
        if (found == queues.end()) throw std::runtime_error("invalid Alchemy dispatch queue handle");
        return found->second;
    }
    std::shared_ptr<Queue> queue(std::uint64_t address) {
        std::lock_guard lock(metadata);
        return queue_locked(address);
    }
    bool is_queue(std::uint64_t address) {
        std::lock_guard lock(metadata);
        const auto found = queues.find(address);
        return found != queues.end() && !found->second->released;
    }
    // Caller holds metadata. A disposed queue's non-NULL context is passed
    // to the finalizer on its target. Objects without a queue finalize inline.
    void dispose_finalizer(std::uint64_t address, std::uint64_t context, std::uint64_t target = 0) {
        const auto finalizer = finalizers.find(address);
        if (finalizer == finalizers.end()) return;
        if (context) pending_destructors.push_back({target, context, finalizer->second});
        finalizers.erase(finalizer);
    }
    // Caller holds metadata. Frees a released queue once nothing references it.
    void retire(std::uint64_t address, Queue& value) {
        if (!value.released || !value.items.empty() || value.active || value.owner || value.running) return;
        for (const auto& [key, entry] : value.specifics) {
            static_cast<void>(key);
            if (entry.second) pending_destructors.push_back({global[1], entry.first, entry.second});
        }
        value.specifics.clear();
        dispose_finalizer(address, value.context, value.target ? value.target : global_queue(value.qos, 0));
        if (value.target) pending_target_releases.push_back(value.target);
        const auto label = value.label;
        queues.erase(address);
        process.release_guest(label);
        process.release_guest(address);
    }
    Work block_work(std::uint64_t block) {
        if (!block) throw std::runtime_error("dispatch received a null block");
        const auto copy = call("__Block_copy", {block});
        Work work;
        work.function = process.calling_engine().read64(copy + 16);
        work.context = work.block = copy;
        return work;
    }
    static Work function_work(std::uint64_t context, std::uint64_t function, std::string_view operation) {
        if (!function) throw std::runtime_error(std::string(operation) + " received a null function");
        Work work;
        work.function = function; work.context = context;
        return work;
    }
    void discard(const Work& work) { if (work.block) static_cast<void>(call("__Block_release", {work.block})); }
    // The guest work item can nest other dispatch calls or unwind through a
    // guest exception. Never leak its priority into the caller or a reused worker.
    struct ActivePriority {
        std::shared_ptr<ThreadContext> thread;
        Priority previous{};
        ActivePriority(ProcessContext& process, Priority priority) {
            if (!priority.first) return; // inline dispatch_sync retains the caller's context
            thread = process.current_thread();
            previous = {thread->dispatch_qos, thread->dispatch_relative};
            thread->dispatch_qos = priority.first;
            thread->dispatch_relative = priority.second;
        }
        ~ActivePriority() {
            if (!thread) return;
            thread->dispatch_qos = previous.first;
            thread->dispatch_relative = previous.second;
        }
        ActivePriority(const ActivePriority&) = delete;
        ActivePriority& operator=(const ActivePriority&) = delete;
    };
    // Finish independent obligations even when a guest callback or a dispose
    // helper fails. Preserve the first failure for the worker and any waiter.
    template<class Operation>
    static void attempt(std::exception_ptr& error, Operation operation) {
        try { operation(); }
        catch (...) { if (!error) error = std::current_exception(); }
    }
    struct ItemPool { std::uint64_t pop{}, token{}; };
    ItemPool push_item_pool() {
        // libdispatch can also be installed in a pure C process. Resolve the
        // pair together before pushing, outside the queue lock, on the thread
        // that will invoke the item. The ObjC provider owns token semantics.
        if (exiting()) stop("dispatch autorelease pool");
        const auto push = process.resolve(objc_library, "_objc_autoreleasePoolPush");
        const auto pop = process.resolve(objc_library, "_objc_autoreleasePoolPop");
        if (!push && !pop) return {};
        if (!push || !pop || !push->address || !pop->address ||
            push->kind != ExportKind::function || pop->kind != ExportKind::function)
            throw std::runtime_error("incomplete Objective-C autorelease pool provider");
        const auto token = call_address(push->address, {});
        if (exiting()) stop("dispatch autorelease pool");
        return {pop->address, token};
    }
    void pop_item_pool(ItemPool pool, std::exception_ptr& error) {
        if (pool.pop && !exiting()) attempt(error, [&] { static_cast<void>(call_address(pool.pop, {pool.token})); });
    }
    void finish_work(const Work& work, ItemPool pool, std::exception_ptr& error) {
        // A stopped guest must not run further dispose or notification callbacks.
        if (work.block && !exiting()) attempt(error, [&] { discard(work); });
        // The copied block's dispose helpers and the group leave both belong
        // to the item. A deallocator can itself wait for the group to finish.
        if (work.group && !exiting()) attempt(error, [&] { leave(work.group); });
        pop_item_pool(pool, error);
    }
    void execute(const Work& work) {
        const ActivePriority scope(process, work.priority);
        std::exception_ptr error;
        ItemPool pool;
        attempt(error, [&] {
            if (work.frequency == Autorelease::work_item) pool = push_item_pool();
            if (work.action) work.action();
            else static_cast<void>(call_address(work.function, {work.context}));
        });
        finish_work(work, pool, error);
        if (error) std::rethrow_exception(error);
    }

    // Caller holds metadata. The drainer activations `value` needs now; they
    // are counted as active, the caller starts them with activate().
    unsigned wanted(Queue& value) {
        if (value.kind == Kind::main || value.suspended || value.items.empty()) return 0;
        if (value.kind == Kind::serial) {
            if (value.active || value.owner) return 0;
            ++value.active;
            return 1;
        }
        if (value.barrier_running) return 0;
        const auto limit = value.width ? value.width : default_width;
        // An explicit width limits inline syncs too. The default width only
        // limits worker activations, since a sync already has a caller thread.
        const auto inline_count = value.width ? value.running - value.executing : 0;
        if (value.active >= limit || inline_count >= limit - value.active) return 0;
        // Global queues never admit barriers. Even on a private queue we
        // only need to examine the first width items if a barrier is queued.
        auto runnable = std::min<std::size_t>(value.items.size(), limit);
        if (value.queued_barriers) {
            for (std::size_t index = 0; index < runnable; ++index) {
                if (!value.items[index].barrier) continue;
                runnable = index == 0 && value.running == 0 ? 1 : index;
                break;
            }
        }
        const auto idle = value.active - value.executing;
        if (runnable <= idle) return 0;
        const auto count = std::min(static_cast<unsigned>(runnable - idle), limit - value.active - inline_count);
        value.active += count;
        return count;
    }
    bool retain_queue_locked(std::uint64_t address) {
        if (!address) return false;
        const auto found = queues.find(address);
        if (found == queues.end() || found->second->immortal) return false;
        auto& value = *found->second;
        if (value.references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
        ++value.references;
        value.released = false;
        return true;
    }
    struct QueuePin {
        Dispatch& impl;
        std::uint64_t address;
        bool held;
        int uncaught = std::uncaught_exceptions();
        ~QueuePin() noexcept(false) {
            if (!held) return;
            try { impl.reference(address, false); }
            catch (...) { if (std::uncaught_exceptions() == uncaught) throw; }
        }
    };
    void activate(std::uint64_t address, unsigned count) {
        if (!count) return;
        std::uint64_t target{};
        bool target_held{};
        Priority priority = default_priority;
        {
            std::lock_guard lock(metadata);
            if (const auto found = queues.find(address); found != queues.end()) {
                target = found->second->target;
                target_held = retain_queue_locked(target);
                priority = queue_priority_locked(*found->second);
                // A drainer submitted through a private target carries the
                // submitting queue's priority to the shared worker pool.
                if (!found->second->items.empty()) {
                    const auto& next = found->second->items.front();
                    if (!next.done && next.priority.first) priority = next.priority;
                }
            }
        }
        QueuePin pin{*this, target, target_held};
        // wanted() reserved the entire batch. Roll back every unscheduled
        // slot, including later ones, if worker creation fails partway through.
        const auto cancel = [&](unsigned slots) {
            if (!slots) return;
            std::lock_guard lock(metadata);
            if (const auto found = queues.find(address); found != queues.end()) {
                const auto value = found->second;
                value->active -= slots;
                value->changed.notify_all();
                retire(address, *value);
            }
        };
        for (; count && !exiting(); --count) {
            bool submitted{};
            try {
                auto task = [this, address] {
                    drain(address);
                    if (!exiting()) run_destructors();
                };
                if (target) {
                    // A private target owns this activation as soon as its
                    // item is queued, even if its own worker fails to start.
                    Work work;
                    work.priority = priority;
                    // This is a drainer, not a submitted callback. Each child
                    // item determines its own policy from its target chain.
                    work.frequency = Autorelease::never;
                    work.action = std::move(task);
                    async(target, std::move(work), &submitted);
                } else if (!start_task(std::move(task), priority)) break;
            } catch (...) {
                cancel(count - static_cast<unsigned>(submitted));
                throw;
            }
        }
        cancel(count);
    }

    // Caller holds metadata. A copied dispatch block keeps its immutable
    // flags alive until the item is disposed, including delayed submissions.
    bool barrier_locked(const Queue& value, const Work& work) const {
        if (value.kind != Kind::concurrent || value.immortal) return false;
        if (work.barrier || !work.block) return work.barrier;
        const auto found = dispatch_blocks.find(work.block);
        return found != dispatch_blocks.end() && (found->second->flags & 1);
    }
    void async(std::uint64_t address, Work work, bool* submitted = nullptr) {
        std::shared_ptr<Queue> value;
        unsigned start{};
        try {
            std::lock_guard lock(metadata);
            value = queue_locked(address);
            work.barrier = barrier_locked(*value, work);
            value->enqueue(std::move(work));
            if (submitted) *submitted = true;
            start = wanted(*value);
        } catch (...) {
            auto error = std::current_exception();
            finish_work(work, {}, error);
            throw;
        }
        // Global sync runs inline. Only the main queue and private queues
        // can have submitters waiting on this condition variable.
        if (!value->immortal || value->kind == Kind::main) value->changed.notify_all();
        // Main-queue work runs when the main thread drains; a GUI event pump
        // blocked in its wait returns to do so.
        if (value->kind == Kind::main) process.wake_main_thread();
        activate(address, start);
    }

    // Caller holds metadata. Only reserve new activations after a failed
    // worker has also detached: it cannot service the next item.
    static void finish_concurrent(Queue& value, bool barrier, bool worker) {
        --value.running;
        if (worker) --value.executing;
        if (barrier) value.barrier_running = false;
    }

    void restart(std::uint64_t address, unsigned more, std::exception_ptr error) {
        attempt(error, [&] { activate(address, more); });
        if (!exiting()) attempt(error, [&] { run_destructors(); });
        if (error) std::rethrow_exception(error);
    }

    // Worker body: runs queued work until the queue has nothing runnable.
    void drain(std::uint64_t address) {
        const auto self = identity();
        // A queue drained as a work item of its target keeps the target's mark afterwards.
        std::shared_ptr<Queue> value;
        std::optional<std::uint64_t> enclosing;
        {
            std::lock_guard lock(metadata);
            value = queue_locked(address);
            if (const auto found = draining.find(self); found != draining.end()) enclosing = found->second;
        }
        const auto leave = [&] {
            --value->active;
            if (enclosing) draining[self] = *enclosing; else draining.erase(self);
            retire(address, *value);
            if (!value->immortal) value->changed.notify_all();
        };
        const bool concurrent = value->kind == Kind::concurrent;
        for (;;) {
            Work work;
            {
                std::lock_guard lock(metadata);
                if (value->items.empty() || value->suspended || exiting()) { leave(); return; }
                if (concurrent && (value->barrier_running || (value->items.front().barrier && value->running) ||
                                   (value->width && value->running >= value->width))) { leave(); return; }
                work = value->dequeue();
                if (concurrent) {
                    if (work.barrier) value->barrier_running = true;
                    ++value->running;
                    if (work.gate) {
                        // The waiting dispatch_sync runs the work itself.
                        work.gate->granted = true;
                        value->changed.notify_all();
                        continue;
                    }
                    ++value->executing;
                } else {
                    value->owner = self;
                }
                if (!work.priority.first) work.priority = queue_priority_locked(*value);
                if (work.frequency == Autorelease::inherit) work.frequency = queue_frequency_locked(*value);
                draining[self] = address;
            }
            std::exception_ptr error;
            attempt(error, [&] { execute(work); });
            unsigned more{};
            bool yield_target{};
            {
                std::lock_guard lock(metadata);
                if (concurrent) finish_concurrent(*value, work.barrier, true);
                value->owner = 0;
                if (work.done) *work.done = {true, error};
                // A drainer is itself a work item on its target. Re-submit
                // behind a pending parent barrier instead of absorbing every
                // new child submission into the earlier activation.
                for (auto target = value->target; target && !value->items.empty();) {
                    const auto& parent = *queues.at(target);
                    if (parent.queued_barriers || parent.suspended) { yield_target = true; break; }
                    target = parent.target;
                }
                if (error || yield_target) {
                    leave();
                    if (!exiting()) more = wanted(*value);
                } else {
                    if (concurrent) more = wanted(*value);
                    if (!value->immortal) value->changed.notify_all();
                }
            }
            if (error || yield_target) return restart(address, more, error);
            try { activate(address, more); }
            catch (...) { std::lock_guard lock(metadata); leave(); throw; }
        }
    }

    struct SyncTarget {
        std::uint64_t address;
        std::shared_ptr<Queue> queue;
        unsigned more{};
    };
    // A caller can enter a chain of concurrent queues without needing one
    // extra worker per blocked caller. Reserve every queue atomically so a
    // barrier on any ancestor waits for this reader to finish.
    bool try_target_sync(std::uint64_t address, const std::shared_ptr<Queue>& value, const Work& work, bool barrier) {
        std::vector<SyncTarget> targets;
        std::shared_ptr<Gate> gate;
        {
            std::unique_lock lock(metadata);
            for (auto current = address; current;) {
                const auto item = queue_locked(current);
                if (item->kind != Kind::concurrent || item->suspended ||
                    (item->width && item->running >= item->width) || (current == address && barrier && item->running))
                    return false;
                if (item->barrier_running || !item->items.empty()) {
                    // A barrier on the last target already has a drainer or
                    // inline reader to advance it. Queue a grant behind it,
                    // so blocked readers can still run on their own threads.
                    if (current == address || item->target || (!item->barrier_running && !item->queued_barriers) ||
                        (!item->running && !item->active)) return false;
                    gate = std::make_shared<Gate>();
                }
                if (current != address) targets.push_back({current, item});
                current = item->target;
            }
            if (gate) {
                Work marker;
                marker.gate = gate;
                targets.back().queue->enqueue(std::move(marker));
            }
            ++value->running;
            if (barrier) value->barrier_running = true;
            // The marker's drainer counts the final reservation at grant.
            for (const auto& target : targets)
                if (!gate || &target != &targets.back()) ++target.queue->running;
            while (gate && !gate->granted) {
                targets.back().queue->changed.wait_for(lock, poll_period);
                if (exiting()) { lock.unlock(); stop("dispatch_sync onto a target queue"); }
            }
        }
        run_inline(address, *value, work, barrier, targets);
        return true;
    }
    // Caller holds metadata. An activation can fail after enqueue, including
    // on an ancestor queue. Remove just this waiter, preserving other work
    // for a later activation and the exact barrier count.
    template<class Match>
    static std::optional<Work> withdraw_waiter(Queue& queue, Match match) {
        const auto item = std::find_if(queue.items.begin(), queue.items.end(), match);
        if (item == queue.items.end()) return std::nullopt;
        auto removed = std::move(*item);
        if (removed.barrier) --queue.queued_barriers;
        queue.items.erase(item);
        queue.changed.notify_all();
        return removed;
    }
    enum class WaitMode { sync, async_and_wait };
    void sync(std::uint64_t address, Work work, bool barrier = false, WaitMode mode = WaitMode::sync) {
        const auto caller = process.current_thread();
        const auto self = caller->identity;
        std::shared_ptr<Queue> value;
        bool targeted{};
        {
            std::lock_guard lock(metadata);
            value = queue_locked(address);
            barrier = barrier || barrier_locked(*value, work);
            targeted = value->target != 0;
            // Only async-and-wait adopts the queue's attributes. A plain sync
            // that must cross to a target thread carries the caller's QoS.
            if (mode == WaitMode::async_and_wait) work.priority = queue_priority_locked(*value);
            else {
                work.frequency = Autorelease::never;
                if (targeted || value->kind == Kind::main)
                    work.priority = caller->dispatch_qos ? Priority{caller->dispatch_qos, caller->dispatch_relative}
                                                         : Priority{caller->requested_qos, caller->requested_relative};
            }
        }
        if (targeted || value->kind == Kind::main) {
            // Work executed on another thread must wake the submitter even
            // if the callback unwinds that thread's drainer.
            if (targeted && on_queue(address)) throw std::runtime_error("dispatch_sync onto a queue the current thread already runs deadlocks");
            if (value->kind == Kind::main && &process.calling_engine() == &process.main_engine())
                throw std::runtime_error("dispatch_sync onto the main queue from the main thread deadlocks");
            if (targeted && mode == WaitMode::sync && try_target_sync(address, value, work, barrier)) return;
            work.done = std::make_shared<Completion>();
            work.barrier = barrier;
            const auto done = work.done;
            std::exception_ptr activation_error;
            bool submitted{};
            try { async(address, std::move(work), &submitted); }
            catch (...) {
                if (!submitted) throw; // async already disposed of it
                activation_error = std::current_exception();
                std::optional<Work> removed;
                {
                    std::lock_guard lock(metadata);
                    removed = withdraw_waiter(*value, [&](const Work& item) { return item.done == done; });
                    if (removed) retire(address, *value);
                }
                if (removed) {
                    finish_work(*removed, {}, activation_error);
                    return restart(address, 0, activation_error);
                }
                // A drainer already owns the callback. Its context can be
                // borrowed from the submitter (e.g. dispatch I/O delivery).
                // Wait for that callback before the caller can release it.
            }
            std::unique_lock lock(metadata);
            while (!done->finished) {
                value->changed.wait_for(lock, poll_period);
                if (exiting()) { lock.unlock(); stop("dispatch_sync"); }
            }
            if (activation_error || done->error) {
                lock.unlock();
                if (exiting()) stop("dispatch_sync");
                std::rethrow_exception(activation_error ? activation_error : done->error);
            }
            return;
        }
        if (value->kind == Kind::concurrent && value->immortal) { Entered entered(*this, address); execute(work); return; }
        if (value->kind == Kind::concurrent) { concurrent_sync(address, value, std::move(work), barrier); return; }
        {
            std::unique_lock lock(metadata);
            if (value->owner == self) throw std::runtime_error("dispatch_sync onto the current serial queue deadlocks");
            while (value->owner || value->active || !value->items.empty() || value->suspended) {
                value->changed.wait_for(lock, poll_period);
                if (exiting()) { lock.unlock(); stop("dispatch_sync"); }
            }
            value->owner = self;
            if (work.frequency == Autorelease::inherit) work.frequency = queue_frequency_locked(*value);
        }
        run_inline(address, *value, work, false);
    }
    void run_inline(std::uint64_t address, Queue& value, const Work& work, bool barrier, std::span<SyncTarget> targets = {}) {
        std::exception_ptr error;
        attempt(error, [&] { Entered entered(*this, address); execute(work); });
        unsigned more{};
        {
            std::lock_guard lock(metadata);
            if (value.kind == Kind::concurrent) finish_concurrent(value, barrier, false);
            else value.owner = 0;
            if (!exiting()) more = wanted(value);
            retire(address, value);
            value.changed.notify_all();
            for (auto& target : targets) {
                finish_concurrent(*target.queue, false, false);
                if (!exiting()) target.more = wanted(*target.queue);
                retire(target.address, *target.queue);
                target.queue->changed.notify_all();
            }
        }
        for (const auto& target : targets) attempt(error, [&] { activate(target.address, target.more); });
        restart(address, more, error);
    }
    // dispatch_sync / dispatch_barrier_sync onto a private concurrent queue:
    // the work runs inline once earlier barriers (and, for a barrier, every
    // earlier item) finished.
    void concurrent_sync(std::uint64_t address, const std::shared_ptr<Queue>& value, Work work, bool barrier) {
        auto gate = std::make_shared<Gate>();
        unsigned start{};
        {
            std::unique_lock lock(metadata);
            const bool immediate = !value->suspended && !value->barrier_running &&
                (!value->width || (value->running < value->width && value->items.empty())) &&
                (barrier ? value->items.empty() && value->running == 0 : !value->queued_barriers);
            if (immediate) {
                ++value->running;
                if (barrier) value->barrier_running = true;
                gate->granted = true;
            } else {
                Work marker;
                marker.barrier = barrier; marker.gate = gate;
                value->enqueue(std::move(marker));
                start = wanted(*value);
            }
        }
        try { activate(address, start); }
        catch (...) {
            auto error = std::current_exception();
            unsigned more{};
            {
                std::lock_guard lock(metadata);
                if (gate->granted) {
                    // This submitter will not run the inline item after all.
                    finish_concurrent(*value, barrier, false);
                    if (!exiting()) more = wanted(*value);
                    value->changed.notify_all();
                } else {
                    withdraw_waiter(*value, [&](const Work& item) { return item.gate == gate; });
                }
                retire(address, *value);
            }
            finish_work(work, {}, error);
            return restart(address, more, error);
        }
        {
            std::unique_lock lock(metadata);
            while (!gate->granted) {
                value->changed.wait_for(lock, poll_period);
                if (exiting()) { lock.unlock(); stop("dispatch_sync onto a concurrent queue"); }
            }
            if (work.frequency == Autorelease::inherit) work.frequency = queue_frequency_locked(*value);
        }
        run_inline(address, *value, work, barrier);
    }

    // Runs the main queue's pending work on the calling (main) thread, at most
    // `limit` items; returns the number run.
    std::size_t drain_main(std::size_t limit = std::numeric_limits<std::size_t>::max()) {
        if (&process.calling_engine() != &process.main_engine())
            throw std::runtime_error("the dispatch main queue drains only on the main thread");
        const auto value = queue(main_queue);
        std::optional<Entered> entered;
        std::size_t count{};
        while (count < limit) {
            Work work;
            {
                std::lock_guard lock(metadata);
                if (value->items.empty() || value->suspended || exiting()) break;
                work = value->dequeue();
                if (!work.priority.first) work.priority = queue_priority_locked(*value);
                if (work.frequency == Autorelease::inherit) work.frequency = queue_frequency_locked(*value);
            }
            if (!entered) entered.emplace(*this, main_queue);
            std::exception_ptr error;
            attempt(error, [&] { execute(work); });
            ++count;
            {
                std::lock_guard lock(metadata);
                if (work.done) *work.done = {true, error};
                value->changed.notify_all();
            }
            if (error) std::rethrow_exception(error);
        }
        return count;
    }
    std::size_t main_length() {
        std::lock_guard lock(metadata);
        const auto found = queues.find(main_queue);
        return found == queues.end() || found->second->suspended ? 0 : found->second->items.size();
    }

    void after(std::uint64_t when, std::uint64_t address, Work work) {
        if (when == forever) { discard(work); return; } // DISPATCH_TIME_FOREVER never fires.
        bool retained{}, scheduled{};
        std::exception_ptr error;
        attempt(error, [&] {
            static_cast<void>(queue(address));
            reference(address, true); // Pending timers keep their queue.
            retained = true;
            scheduled = schedule_timer(when,
                [this, address, work] { finish_after(address, work, true); },
                [this, address, work] { finish_after(address, work, false); });
        });
        if (!scheduled) {
            attempt(error, [&] { discard(work); });
            if (retained) attempt(error, [&] { reference(address, false); });
        }
        if (error) std::rethrow_exception(error);
    }
    void finish_after(std::uint64_t address, const Work& work, bool submit) {
        std::exception_ptr error;
        // async owns the block even if activating its queue subsequently fails.
        attempt(error, [&] { if (submit) async(address, work); else discard(work); });
        attempt(error, [&] { reference(address, false); });
        if (error) std::rethrow_exception(error);
    }

    // ---- suspension and context -------------------------------------------------
    void suspend(std::uint64_t address) {
        std::lock_guard lock(metadata);
        if (const auto found = queues.find(address); found != queues.end() && !found->second->released) {
            if (found->second->immortal) return; // Global and main queues ignore suspension.
            ++found->second->suspended;
            return;
        }
        if (const auto found = sources.find(address); found != sources.end()) { ++found->second->suspended; return; }
        // Groups, semaphores, I/O channels, data: libdispatch's dispatch_suspend ignores them.
    }
    void resume(std::uint64_t address) {
        std::shared_ptr<Source> source;
        unsigned start{};
        {
            std::lock_guard lock(metadata);
            if (const auto found = queues.find(address); found != queues.end() && !found->second->released) {
                auto& value = *found->second;
                if (value.immortal) return;
                if (value.suspended <= static_cast<unsigned>(value.inactive))
                    throw std::runtime_error("dispatch_resume of a queue that is not suspended");
                if (--value.suspended == 0) start = wanted(value);
                value.changed.notify_all();
            } else if (const auto entry = sources.find(address); entry != sources.end()) {
                source = entry->second;
                if (source->suspended) --source->suspended;
                else if (source->inactive) source->inactive = false;
                else throw std::runtime_error("dispatch_resume of a source that is not suspended");
            } else return;   // not a queue or source: ignored, as libdispatch's dispatch_resume does
        }
        if (source) { source_ready(source); return; }
        activate(address, start);
    }
    void activate_object(std::uint64_t address) {
        std::shared_ptr<Source> source;
        unsigned start{};
        std::uint64_t queue_address{};
        {
            std::lock_guard lock(metadata);
            if (const auto entry = sources.find(address); entry != sources.end()) {
                source = entry->second;
                if (!source->inactive) return;
                source->inactive = false;
            } else if (const auto queue_entry = queues.find(address); queue_entry != queues.end()) {
                auto& value = *queue_entry->second;
                if (!value.inactive) return;
                value.inactive = false;
                --value.suspended;
                start = wanted(value);
                queue_address = address;
            } else return;   // Other dispatch object types are already active.
        }
        if (queue_address) { activate(queue_address, start); return; }
        source_ready(source);
    }
    // Caller holds metadata. Every dispatch object has a context, NULL until set, except
    // the global and main queues (libdispatch's NO_CONTEXT types): nullptr for those.
    // Other providers' objects keep theirs in object_contexts (made when `create`).
    std::uint64_t* context_slot(std::uint64_t address, bool create) {
        if (!address) throw std::runtime_error("dispatch context of a NULL object");
        if (const auto found = queues.find(address); found != queues.end())
            return found->second->immortal ? nullptr : &found->second->context;
        if (const auto found = sources.find(address); found != sources.end()) return &found->second->context;
        if (const auto found = groups.find(address); found != groups.end()) return &found->second->context;
        if (const auto found = semaphores.find(address); found != semaphores.end()) return &found->second->context;
        if (create) return &object_contexts[address];
        const auto found = object_contexts.find(address);
        return found == object_contexts.end() ? nullptr : &found->second;
    }
    // Caller holds metadata. A global target sets a scheduling hint. A private
    // target (or the main queue) drains this queue's work as its own items.
    void set_queue_target_locked(std::uint64_t address, Queue& value, std::uint64_t target) {
        if (value.immortal) return;
        if (value.fixed_target && !value.inactive) throw std::runtime_error("dispatch queue target already fixed");
        const auto target_queue = queues.find(target);
        std::uint64_t selected{};
        if (target && (target_queue == queues.end() || target_queue->second->released))
            throw std::runtime_error("invalid dispatch target queue");
        if (target && (!target_queue->second->immortal || target == main_queue)) {
            for (auto current = target; current;) {
                if (current == address) throw std::runtime_error("dispatch_set_target_queue would make a cycle of queues");
                const auto next = queues.find(current);
                current = next == queues.end() ? 0 : next->second->target;
            }
            selected = target;
            if (!target_queue->second->immortal) ++target_queue->second->references;
        }
        if (!value.explicit_qos) value.qos = selected ? 0 : (target ? target_queue->second->qos : 0x15);
        const auto previous = std::exchange(value.target, selected);
        if (previous) pending_target_releases.push_back(previous);
    }
    // Sources deliver handlers here. Groups and semaphores use this queue for
    // finalizers. Drop the old target outside metadata, after queuing cleanups.
    void set_object_target_locked(std::uint64_t& current, std::uint64_t target) {
        const auto selected = queues.find(target ? target : global[1]);
        if (selected == queues.end() || selected->second->released) throw std::runtime_error("invalid dispatch target queue");
        if (current == selected->first) return;
        if (!selected->second->immortal) {
            if (selected->second->references == UINT64_MAX) throw std::runtime_error("dispatch reference count overflow");
            ++selected->second->references;
        }
        if (current) pending_target_releases.push_back(current);
        current = selected->first;
    }
    void set_target(std::uint64_t address, std::uint64_t target) {
        std::lock_guard lock(metadata);
        if (const auto found = sources.find(address); found != sources.end()) {
            set_object_target_locked(found->second->queue, target);
            return;
        }
        if (const auto found = groups.find(address); found != groups.end() && !found->second->released) {
            set_object_target_locked(found->second->target, target);
            return;
        }
        if (const auto found = semaphores.find(address); found != semaphores.end()) {
            set_object_target_locked(found->second->target, target);
            return;
        }
        if (const auto found = queues.find(address); found != queues.end() && !found->second->released) {
            set_queue_target_locked(address, *found->second, target);
            return;
        }
        throw std::runtime_error("dispatch_set_target_queue of an object without a target");
    }

    // ---- groups -----------------------------------------------------------------
    std::uint64_t new_group() {
        auto group = std::make_shared<Group>();
        group->address = marked_object(group_marker, ObjectClass::group);
        try { std::lock_guard lock(metadata); groups.emplace(group->address, group); }
        catch (...) { process.release_guest(group->address); throw; }
        return group->address;
    }
    std::shared_ptr<Group> group(std::uint64_t address, bool completing = false) {
        std::lock_guard lock(metadata);
        const auto found = groups.find(address);
        // The outstanding enter holds an internal reference until its matching
        // leave, even after the client has released its last external reference.
        if (found == groups.end() || (found->second->released && !completing))
            throw std::runtime_error("invalid Alchemy dispatch group handle");
        return found->second;
    }
    // Caller holds metadata. A released group keeps its storage while work or
    // notifications still refer to it.
    void retire_group(Group& value) {
        if (!value.released || value.count || !value.notifications.empty()) return;
        const auto address = value.address;
        dispose_finalizer(address, value.context, value.target);
        if (value.target) pending_target_releases.push_back(value.target);
        groups.erase(address);
        process.release_guest(address);
    }
    void enter(const std::shared_ptr<Group>& value) {
        std::lock_guard lock(metadata);
        if (value->count == UINT64_MAX) throw std::runtime_error("dispatch group count overflow");
        ++value->count;
    }
    void leave(const std::shared_ptr<Group>& value) {
        std::vector<std::pair<std::uint64_t, Work>> ready;
        {
            std::lock_guard lock(metadata);
            if (value->count == 0) throw std::runtime_error("unbalanced dispatch_group_leave");
            if (--value->count != 0) return;
            ++value->generation;
            ready.swap(value->notifications);
            retire_group(*value);
        }
        group_changed.notify_all();
        std::exception_ptr error;
        for (auto& [target, work] : ready) {
            if (exiting()) break;
            attempt(error, [&] { async(target, std::move(work)); });
            attempt(error, [&] { reference(target, false); });
        }
        if (!exiting()) attempt(error, [&] { run_destructors(); });   // a released group's finalizer
        if (error) std::rethrow_exception(error);
    }
    std::uint64_t group_wait(const std::shared_ptr<Group>& value, std::uint64_t timeout) {
        std::unique_lock lock(metadata);
        // A new enter can race the waking waiter. It belongs to the next batch.
        const auto generation = value->generation;
        while (value->count && value->generation == generation) {
            if (exiting()) { lock.unlock(); stop("dispatch_group_wait"); }
            std::uint64_t interval = 10'000'000;
            if (timeout != forever) {
                const auto left = remaining(timeout);
                if (!left) return 1;
                interval = std::min(interval, left);
            }
            group_changed.wait_for(lock, std::chrono::nanoseconds(interval));
        }
        return 0;
    }
    void group_notify(const std::shared_ptr<Group>& value, std::uint64_t target, Work work) {
        static_cast<void>(queue(target));
        reference(target, true);
        {
            std::lock_guard lock(metadata);
            if (value->count) { value->notifications.emplace_back(target, std::move(work)); return; }
        }
        async(target, std::move(work));
        reference(target, false);
    }
    void group_async(const std::shared_ptr<Group>& value, std::uint64_t target, Work work) {
        enter(value);
        work.group = value;
        // async owns both the copy and the group enter once it accepts work.
        async(target, std::move(work));
    }

    // ---- dispatch_apply ---------------------------------------------------------
    void apply(std::uint64_t iterations, std::uint64_t address, std::uint64_t function, std::uint64_t context,
               std::uint64_t block) {
        if (!iterations) return;
        if (!function && !block) throw std::runtime_error("dispatch_apply received a null function");
        if (!address) {
            // DISPATCH_APPLY_AUTO selects a global queue. In particular it must
            // not inherit a serial caller's queue-specific data or exclusion.
            const auto caller = process.current_thread();
            address = global_queue(caller->dispatch_qos ? caller->dispatch_qos : caller->requested_qos, 0);
        }
        // Enter through sync so an apply respects suspension, earlier barriers
        // and serial work on the queue or any of its targets. Hold this slot
        // until every helper has finished with the caller's block or context.
        Work batch;
        batch.frequency = Autorelease::never; // the work items are the individual iterations
        batch.action = [this, iterations, address, function, context, block] {
            apply_on_queue(iterations, address, function, context, block);
        };
        sync(address, std::move(batch), false, WaitMode::async_and_wait);
    }
    void apply_on_queue(std::uint64_t iterations, std::uint64_t address, std::uint64_t function,
                        std::uint64_t context, std::uint64_t block) {
        // As libdispatch, a nested dispatch_apply shares the threads: it gets the
        // CPUs divided by the iterations of the applies around it (at least the
        // caller, which then runs everything inline). Every helper of a nested
        // apply would otherwise start helpers of its own, and 32^3 nested
        // iterations started over a thousand workers.
        thread_local std::uint64_t enclosing = 1;   // product of the enclosing applies' iterations on this thread
        auto share = std::max<std::uint64_t>(1, default_width / enclosing);
        const auto caller = process.current_thread();
        const Priority priority{caller->dispatch_qos, caller->dispatch_relative};
        bool per_item{};
        {
            std::lock_guard lock(metadata);
            per_item = queue_frequency_locked(*queues.at(address)) == Autorelease::work_item;
            for (auto current = address; current;) {
                const auto& value = *queues.at(current);
                if (value.kind != Kind::concurrent) share = 1;
                else if (value.width) share = std::min<std::uint64_t>(share, value.width);
                current = value.target;
            }
        }
        const auto invoke = [this, function, context, block, per_item](std::uint64_t index) {
            const auto body = [&] {
                if (block) static_cast<void>(call_address(process.calling_engine().read64(block + 16), {block, index}));
                else static_cast<void>(call_address(function, {context, index}));
            };
            if (!per_item) return body();
            const auto pool = push_item_pool();
            std::exception_ptr error;
            attempt(error, body);
            pop_item_pool(pool, error);
            if (error) std::rethrow_exception(error);
        };
        const auto helpers = std::min<std::uint64_t>(share - 1, iterations - 1);
        constexpr auto max_nesting = std::uint64_t{1} << 32;
        const auto nested = iterations > max_nesting / enclosing ? max_nesting : enclosing * iterations;
        struct Nesting {
            std::uint64_t previous;
            explicit Nesting(std::uint64_t value) : previous(enclosing) { enclosing = value; }
            ~Nesting() { enclosing = previous; }
        };
        if (!helpers) {
            const Nesting scope(nested);
            for (std::uint64_t index = 0; index < iterations; ++index) invoke(index);
            return;
        }
        struct Apply {
            std::atomic<std::uint64_t> next{0};
            std::atomic<unsigned> running{0};
            std::uint64_t total{};
            std::mutex gate;
            std::condition_variable done;
            std::exception_ptr error;
        };
        auto state = std::make_shared<Apply>();
        state->total = iterations;
        const auto run = [this, state, invoke, nested, address, priority] {
            const Nesting scope(nested);
            const ActivePriority active(process, priority);
            ++state->running;
            std::optional<Entered> entered;
            for (;;) {
                const auto index = state->next.fetch_add(1);
                if (index >= state->total) break;
                try {
                    // A late helper may find no work after the queue was released.
                    if (!entered) entered.emplace(*this, address);
                    invoke(index);
                }
                catch (...) {
                    std::lock_guard lock(state->gate);
                    if (!state->error) state->error = std::current_exception();
                    state->next = state->total; // No further iterations start.
                }
            }
            entered.reset();
            std::lock_guard lock(state->gate);
            --state->running;
            state->done.notify_all();
        };
        for (std::uint64_t index = 0; index < helpers; ++index) static_cast<void>(start_task(run, priority));
        run();
        std::unique_lock lock(state->gate);
        // Helpers that start after this returns see no iteration left and never
        // touch the guest function.
        while (state->running) {
            state->done.wait_for(lock, poll_period);
            if (exiting()) { lock.unlock(); stop("dispatch_apply"); }
        }
        if (state->error) std::rethrow_exception(state->error);
    }

    // ---- sources ----------------------------------------------------------------
    std::uint64_t new_source(std::uint64_t type, std::uint64_t handle, std::uint64_t mask, std::uint64_t target) {
        SourceType kind;
        std::string name;
        {
            std::lock_guard lock(metadata);
            const auto found = source_types.find(type);
            if (found == source_types.end()) return 0; // Not a DISPATCH_SOURCE_TYPE_*: NULL as on Darwin.
            kind = found->second.first; name = found->second.second;
        }
        const bool mach = kind == SourceType::mach_recv || kind == SourceType::mach_send;
        if (kind == SourceType::unsupported || (mach && !mach_port_events(process)))
            throw std::runtime_error("unsupported dispatch source type DISPATCH_SOURCE_TYPE_" + name);
        bool watching_process = false, already_exited = false;
        if (mach) {
            // A receive right (MACH_RECV, no mask) or a send right watched for
            // DISPATCH_MACH_SEND_DEAD (1); other masks are invalid (NULL).
            if (!handle || handle > UINT32_MAX) return 0;
            if (kind == SourceType::mach_recv ? mask != 0 : (mask & ~1ULL) != 0) return 0;
        } else if (kind == SourceType::memory_pressure) {
            // NORMAL 0x1, WARN 0x2, CRITICAL 0x4; the private process-limit
            // (0x10, 0x20) and MSL bits are accepted and never fire.
            if (handle || (mask & ~(0x7ULL | 0x30ULL | 0xf0000000ULL))) return 0;
        } else if (kind == SourceType::vm_pressure) {
            // DISPATCH_SOURCE_TYPE_VM (deprecated for MEMORYPRESSURE): only DISPATCH_VM_PRESSURE (0x80000000).
            if (handle || mask != 0x80000000ULL) return 0;
        } else if (kind == SourceType::read || kind == SourceType::write || kind == SourceType::vnode) {
            // A descriptor; READ and WRITE take no mask, VNODE the DISPATCH_VNODE_*
            // bits (NOTE_DELETE 0x1 ... NOTE_FUNLOCK 0x100).
            if (handle > INT32_MAX || (kind == SourceType::vnode ? (mask & ~0x1ffULL) != 0 : mask != 0)) return 0;
        } else if (kind == SourceType::proc) {
            // EXIT 0x80000000, FORK 0x40000000, EXEC 0x20000000, SIGNAL 0x08000000.
            if (!handle || handle > INT32_MAX || (mask & ~0xe8000000ULL)) return 0;
            if ((mask & 0x80000000ULL) && process.child_exited) {
                // EVFILT_PROC may report ESRCH for a zombie or a pid already
                // reaped. Darwin libdispatch turns either into one NOTE_EXIT.
                const auto state = process.child_exited(static_cast<std::uint32_t>(handle));
                already_exited = state ? *state : handle != call("_getpid", {});
                watching_process = state && !*state;
            }
        } else if (kind == SourceType::signal) {
            // A signal number; no mask.
            if (!handle || handle >= 32 || mask) return 0;
        } else if (handle) return 0; // Timer and data sources take no handle.
        if (!target) target = global[1];
        static_cast<void>(queue(target));
        auto source = std::make_shared<Source>();
        source->type = kind; source->type_name = name; source->handle = handle; source->mask = mask; source->queue = target;
        source->address = marked_object(source_marker, ObjectClass::source);
        source->watching_process = watching_process;
        if (already_exited) source->pending = 0x80000000ULL;
        reference(target, true);
        try { std::lock_guard lock(metadata); sources.emplace(source->address, source); }
        catch (...) { reference(target, false); process.release_guest(source->address); throw; }
        if (mach) watch_mach();
        if (kind == SourceType::memory_pressure || kind == SourceType::vm_pressure || watching_process) {
            std::exception_ptr error;
            bool started{};
            attempt(error, [&] { started = start_polling(); });
            if (!started) {
                { std::lock_guard lock(metadata); retire_source(*source); }
                process.release_guest(source->address);
                attempt(error, [&] { run_destructors(); });
                if (error) std::rethrow_exception(error);
                return 0;
            }
        }
        if (kind == SourceType::read || kind == SourceType::write || kind == SourceType::vnode) {
            // The kernel refuses the descriptor: the source is cancelled (libdispatch).
            if (!kevent_change(*source, 1 | (kind == SourceType::vnode ? 0x20 : 0x80))) {
                std::lock_guard lock(metadata);
                source->canceled = true;
            } else watch_kqueue();
        }
        return source->address;
    }
    std::shared_ptr<Source> source(std::uint64_t address) {
        std::lock_guard lock(metadata);
        const auto found = sources.find(address);
        if (found == sources.end()) throw std::runtime_error("invalid Alchemy dispatch source handle");
        return found->second;
    }
    Handler make_handler(std::uint64_t function, std::uint64_t block) {
        if (block) return {0, call("__Block_copy", {block})};
        return {function, 0};
    }
    // Caller holds metadata. Keep the queue alive until its finalizer is
    // submitted, including when a source is released from its own callback.
    void retire_source(Source& value) {
        value.disposed = true;
        dispose_finalizer(value.address, value.context, value.queue);
        pending_target_releases.push_back(value.queue);
        sources.erase(value.address);
    }
    // Replaced and cancelled handler blocks are released once no handler of
    // the source is running (a handler may replace or outlive itself).
    void flush_retired(Source& value, bool finishing_handler = false) {
        std::vector<Handler> retired;
        {
            std::lock_guard lock(metadata);
            if (value.delivering && !finishing_handler) return;
            retired.swap(value.retired);
        }
        std::exception_ptr error;
        for (const auto& handler : retired)
            if (handler.block && !exiting()) attempt(error, [&] { static_cast<void>(call("__Block_release", {handler.block})); });
        if (error) std::rethrow_exception(error);
    }
    void release_handlers(Source& value) {
        {
            std::lock_guard lock(metadata);
            for (auto* slot : {&value.event, &value.cancel, &value.registration})
                if (*slot) value.retired.push_back(std::exchange(*slot, {}));
        }
        flush_retired(value);
    }
    void set_handler(std::uint64_t address, Handler Source::*slot, std::uint64_t function, std::uint64_t block) {
        const auto value = source(address);
        auto handler = make_handler(function, block);
        {
            std::lock_guard lock(metadata);
            std::swap(value.get()->*slot, handler);
            if (handler) value->retired.push_back(handler);
        }
        flush_retired(*value);
        if (slot != &Source::cancel) source_ready(value);
    }
    // Registration, events and cancellation for a single source never overlap,
    // even if its target queue is concurrent. Pending data can still coalesce.
    void source_ready(const std::shared_ptr<Source>& value) {
        std::uint64_t target{};
        bool target_held{};
        {
            std::lock_guard lock(metadata);
            if (value->inactive || value->suspended || value->disposed || value->delivering ||
                value->unregistering || value->cancel_delivered) return;
            if (!value->registration && !value->canceled && !(value->pending && value->event)) return;
            target = value->queue;
            target_held = retain_queue_locked(target);
            value->delivering = true;
        }
        QueuePin pin{*this, target, target_held};
        bool submitted{};
        try {
            Work work;
            // Hold the source's delivery slot through pool cleanup, including
            // deallocators that cancel, release, or merge another event.
            work.frequency = Autorelease::never;
            work.action = [this, value, target] { deliver_source(value, target); };
            async(target, std::move(work), &submitted);
        } catch (...) {
            // A failed activation still owns the item once it is enqueued.
            auto error = std::current_exception();
            if (!submitted) finish_delivery(value, error);
            throw;
        }
    }
    bool finish_delivery(const std::shared_ptr<Source>& value, std::exception_ptr& error) {
        bool dispose{};
        {
            std::lock_guard lock(metadata);
            value->delivering = false;
            dispose = !value->references && value->cancel_delivered;
            if (dispose) retire_source(*value);
        }
        if (dispose) {
            attempt(error, [&] { release_handlers(*value); });
            attempt(error, [&] { process.release_guest(value->address); });
            if (!exiting()) attempt(error, [&] { run_destructors(); });
        } else {
            attempt(error, [&] { flush_retired(*value); });
        }
        return !dispose;
    }
    void deliver_source(const std::shared_ptr<Source>& value, std::uint64_t target) {
        Handler handler;
        std::uint64_t context{};
        bool event{}, cancellation{}, per_item{};
        {
            std::lock_guard lock(metadata);
            // Recheck at delivery. The source may have been suspended or the
            // pending DATA_REPLACE value withdrawn while the target was busy.
            if (!value->suspended && !value->unregistering && !value->cancel_delivered) {
                per_item = queue_frequency_locked(*queues.at(target)) == Autorelease::work_item;
                context = value->context;
                if (value->registration) {
                    value->retired.push_back(value->registration);
                    handler = std::exchange(value->registration, {});
                } else if (value->canceled) {
                    cancellation = value->cancel_delivered = true;
                    handler = value->cancel;
                } else if (value->pending && value->event) {
                    event = true;
                    value->data = std::exchange(value->pending, 0);
                    if (value->type == SourceType::mach_recv) value->data = 0;   // MACH_RECV has no data
                    handler = value->event;
                }
            }
        }
        std::exception_ptr error;
        ItemPool pool;
        attempt(error, [&] {
            if (per_item && (handler || cancellation)) pool = push_item_pool();
            if (handler.block) static_cast<void>(call_address(process.calling_engine().read64(handler.block + 16), {handler.block}));
            else if (handler.function) static_cast<void>(call_address(handler.function, {context}));
        });
        if (cancellation) attempt(error, [&] { release_handlers(*value); });
        attempt(error, [&] { flush_retired(*value, true); });
        pop_item_pool(pool, error);
        // READ/WRITE are registered with EV_DISPATCH: re-enabled after the handler.
        if (event && !exiting() && (value->type == SourceType::read || value->type == SourceType::write)) {
            bool live;
            { std::lock_guard lock(metadata); live = !value->canceled; }
            if (live) attempt(error, [&] { static_cast<void>(kevent_change(*value, 0x4)); });   // EV_ENABLE
        }
        if (finish_delivery(value, error) && !exiting()) {
            // A receive right with messages left stays pending.
            if (event && value->type == SourceType::mach_recv)
                attempt(error, [&] { check_mach(value, mach_port_events(process)); });
            attempt(error, [&] { source_ready(value); }); // Events merged while the handler ran.
        }
        if (error) std::rethrow_exception(error);
    }
    // ---- Mach sources -------------------------------------------------------------
    // MACH_RECV is pending while a message is queued on its receive right (or
    // a member of its port set); MACH_SEND fires DISPATCH_MACH_SEND_DEAD once
    // its name becomes a dead name. A watcher task on the worker pool checks
    // them whenever the Mach IPC space changes (mach_port_events.hpp) and
    // ends when no Mach source is left.
    void check_mach(const std::shared_ptr<Source>& value, const std::shared_ptr<MachPortEvents>& events) {
        if (!events) return;
        const auto name = static_cast<std::uint32_t>(value->handle);
        const bool ready = value->type == SourceType::mach_recv
            ? events->poll(process.calling_engine(), name, 0, 0, 0).has_value()
            : (value->mask & 1) && events->dead_name(name);
        if (!ready) return;
        {
            std::lock_guard lock(metadata);
            if (value->canceled || value->disposed || value->delivering || value->pending) return;
            if (value->type == SourceType::mach_send) {
                if (value->dead_reported) return;
                value->dead_reported = true;
            }
            value->pending = 1;   // DISPATCH_MACH_SEND_DEAD for MACH_SEND
        }
        source_ready(value);
    }
    // ---- memory pressure and process sources ---------------------------------------
    // DISPATCH_SOURCE_TYPE_MEMORYPRESSURE: the host's memory state as Windows
    // memory resource notifications report it: the low-memory notification is
    // CRITICAL, the high-memory one NORMAL, neither WARN. A source fires when
    // the level changes to one in its mask; its data is the new level.
    // ALCHEMY_MEMORY_PRESSURE=normal|warn|critical overrides the host state
    // (diagnostics and tests).
    // DISPATCH_SOURCE_TYPE_PROC observes exit of other guest processes.
    // Fork, exec and signal events of another process are not observable here.
    static std::uint64_t memory_pressure_level() {
        const auto forced = host::process::environment("ALCHEMY_MEMORY_PRESSURE").value_or(std::string());
        {
            const std::string_view level(forced);
            if (level == "critical") return 4;
            if (level == "warn") return 2;
            if (level == "normal") return 1;
        }
        // DISPATCH_MEMORYPRESSURE_NORMAL 1, _WARN 2, _CRITICAL 4.
        const auto pressure = host::system::memory_pressure();
        if (!pressure) return 1;
        return *pressure == host::system::Pressure::critical ? 4 : *pressure == host::system::Pressure::warning ? 2 : 1;
    }
    bool start_polling() {
        {
            std::lock_guard lock(metadata);
            if (!pressure_level) pressure_level = memory_pressure_level();   // the baseline: no event for it
        }
        return arm_poll(true);
    }
    bool arm_poll(bool initial = false) {
        return schedule_timer(deadline(Clock::uptime, now(Clock::uptime), 250'000'000), [this] { poll_sources(); },
                              [this] { std::lock_guard lock(metadata); polling = false; }, initial ? &polling : nullptr);
    }
    void poll_sources() {
        const auto level = memory_pressure_level();
        std::vector<std::shared_ptr<Source>> ready;
        bool any = false;
        std::vector<std::shared_ptr<Source>> processes;
        {
            std::lock_guard lock(metadata);
            const bool changed = level != pressure_level;
            pressure_level = level;
            for (const auto& [address, value] : sources) {
                static_cast<void>(address);
                if (value->canceled || value->disposed) continue;
                if (value->type == SourceType::memory_pressure) {
                    any = true;
                    if (changed && (value->mask & level)) { value->pending = level; ready.push_back(value); }
                } else if (value->type == SourceType::vm_pressure) {
                    // DISPATCH_VM_PRESSURE when the pressure rises to warn or critical.
                    any = true;
                    if (changed && (level & 0x6)) { value->pending = 0x80000000ULL; ready.push_back(value); }
                } else if (value->watching_process) {
                    any = true;
                    processes.push_back(value);
                }
            }
            if (!any || exiting()) { polling = false; return; }
        }
        for (const auto& value : processes) {
            const auto state = process.child_exited ? process.child_exited(static_cast<std::uint32_t>(value->handle)) : std::nullopt;
            if (state && !*state) continue;
            {
                std::lock_guard lock(metadata);
                if (!value->watching_process || value->canceled || value->disposed) continue;
                value->watching_process = false;
                value->pending = 0x80000000ULL;   // DISPATCH_PROC_EXIT
            }
            ready.push_back(value);
        }
        for (const auto& value : ready) source_ready(value);
        arm_poll();
    }
    void watch_mach() {
        {
            std::lock_guard lock(metadata);
            if (mach_watching) return;
            mach_watching = true;
        }
        bool started{};
        try { started = start_task([this] { mach_watcher(); }); }
        catch (...) { std::lock_guard lock(metadata); mach_watching = false; throw; }
        if (!started) { std::lock_guard lock(metadata); mach_watching = false; }
    }
    void mach_watcher() {
        const auto events = mach_port_events(process);
        for (;;) {
            const auto epoch = events ? events->epoch() : 0;
            std::vector<std::shared_ptr<Source>> watched;
            {
                std::lock_guard lock(metadata);
                for (const auto& [address, value] : sources) {
                    static_cast<void>(address);
                    if ((value->type == SourceType::mach_recv || value->type == SourceType::mach_send) && !value->canceled && !value->disposed)
                        watched.push_back(value);
                }
                if (watched.empty() || exiting() || !events) { mach_watching = false; return; }
            }
            for (const auto& value : watched) check_mach(value, events);
            events->wait(epoch, std::chrono::milliseconds(50));
        }
    }
    void cancel(std::uint64_t address) {
        const auto value = source(address);
        const bool descriptor = value->type == SourceType::read || value->type == SourceType::write || value->type == SourceType::vnode;
        {
            std::lock_guard lock(metadata);
            if (value->canceled) return;
            value->canceled = true;
            value->unregistering = descriptor;
            ++value->generation;
        }
        if (descriptor) {
            static_cast<void>(kevent_change(*value, 0x2));   // EV_DELETE
            std::lock_guard lock(metadata);
            value->unregistering = false;
        }
        source_ready(value);
    }
    // ---- descriptor sources: READ, WRITE, VNODE over kqueue ------------------------------
    // Each source is a knote of one private kqueue (udata = the source):
    // READ/WRITE with EV_DISPATCH (level-triggered, re-enabled after each
    // handler; data is the bytes readable or the write space hint), VNODE
    // with EV_CLEAR (the DISPATCH_VNODE_* bits accumulate as data). A worker
    // task waits in kevent64 and merges the events.
    bool kevent_change(const Source& value, std::uint16_t flags) {
        {
            std::lock_guard lock(metadata);
            if (kqueue < 0) {
                const auto created = static_cast<std::int64_t>(static_cast<std::int32_t>(call("_kqueue", {})));
                if (created < 0) return false;
                kqueue = created;
            }
        }
        transmute::GuestMemory& memory = process.calling_engine();
        const auto change = process.allocate_guest(96);
        struct Cell { ProcessContext& process; std::uint64_t address; ~Cell() { process.release_guest(address); } } owned{process, change};
        memory.fill_bytes(change, 0, 96);
        memory.write64(change, value.handle);
        const auto filter = static_cast<std::uint16_t>(value.type == SourceType::read ? -1 : value.type == SourceType::write ? -2 : -4);
        memory.write8(change + 8, static_cast<std::uint8_t>(filter));
        memory.write8(change + 9, static_cast<std::uint8_t>(filter >> 8));
        const auto receipt = static_cast<std::uint16_t>(flags | 0x40);   // EV_RECEIPT
        memory.write8(change + 10, static_cast<std::uint8_t>(receipt));
        memory.write8(change + 11, static_cast<std::uint8_t>(receipt >> 8));
        memory.write32(change + 12, value.type == SourceType::vnode ? static_cast<std::uint32_t>(value.mask) : 0);
        memory.write64(change + 24, value.address);
        const auto result = static_cast<std::int32_t>(call("_kevent64", {static_cast<std::uint64_t>(kqueue), change, 1, change + 48, 1, 0, 0}));
        return result == 1 && memory.read64(change + 48 + 16) == 0;
    }
    void watch_kqueue() {
        {
            std::lock_guard lock(metadata);
            if (kqueue_watching) return;
            kqueue_watching = true;
        }
        bool started{};
        try { started = start_task([this] { kqueue_watcher(); }); }
        catch (...) { std::lock_guard lock(metadata); kqueue_watching = false; throw; }
        if (!started) { std::lock_guard lock(metadata); kqueue_watching = false; }
    }
    void kqueue_watcher() {
        constexpr std::uint64_t capacity = 16;
        const auto events = process.allocate_guest(capacity * 48 + 16);
        struct Cell { ProcessContext& process; std::uint64_t address; ~Cell() { process.release_guest(address); } } owned{process, events};
        transmute::GuestMemory& memory = process.calling_engine();
        const auto timeout = events + capacity * 48;
        memory.write64(timeout, 0);
        memory.write64(timeout + 8, 100'000'000);   // 100 ms: notice the last source going away
        for (;;) {
            std::int64_t queue;
            {
                std::lock_guard lock(metadata);
                bool any = false;
                for (const auto& [address, value] : sources) {
                    static_cast<void>(address);
                    if ((value->type == SourceType::read || value->type == SourceType::write || value->type == SourceType::vnode) &&
                        !value->canceled && !value->disposed) { any = true; break; }
                }
                if (!any || exiting()) { kqueue_watching = false; return; }
                queue = kqueue;
            }
            const auto count = static_cast<std::int32_t>(call("_kevent64", {static_cast<std::uint64_t>(queue), 0, 0, events, capacity, 0, timeout}));
            for (std::int32_t index = 0; index < count; ++index) {
                const auto at = events + static_cast<std::uint64_t>(index) * 48;
                const auto address = memory.read64(at + 24);
                const auto data = memory.read64(at + 16);
                const auto fflags = memory.read32(at + 12);
                std::shared_ptr<Source> value;
                {
                    std::lock_guard lock(metadata);
                    const auto found = sources.find(address);
                    if (found == sources.end() || found->second->canceled) continue;
                    value = found->second;
                    if (value->type == SourceType::vnode) value->pending |= fflags;
                    else value->pending = data ? data : 1;   // a ready descriptor always submits
                }
                source_ready(value);
            }
        }
    }
    void merge(std::uint64_t address, std::uint64_t data) {
        const auto value = source(address);
        {
            std::lock_guard lock(metadata);
            switch (value->type) {
            case SourceType::data_add:
                if (!data) return; // Merging zero submits nothing.
                value->pending += data; break;
            case SourceType::data_or:
                if (!data) return;
                value->pending |= data; break;
            case SourceType::data_replace:
                value->pending = data;
                if (!data) return;
                break;
            default: throw std::runtime_error("dispatch_source_merge_data on a source that is not a data source");
            }
        }
        source_ready(value);
    }
    void set_timer(std::uint64_t address, std::uint64_t start, std::uint64_t interval) {
        const auto value = source(address);
        // DISPATCH_TIME_NOW and DISPATCH_WALLTIME_NOW start from the current time.
        if (start == 0) start = deadline(Clock::uptime, now(Clock::uptime), 0);
        else if (start == wall_now) start = deadline(Clock::wall, now(Clock::wall), 0);
        std::uint64_t generation;
        {
            std::lock_guard lock(metadata);
            if (value->type != SourceType::timer) throw std::runtime_error("dispatch_source_set_timer on a source that is not a timer");
            value->interval = interval;
            generation = ++value->generation;
            if (value->canceled || start == forever) return;
        }
        arm(value, start, generation);
    }
    void arm(const std::shared_ptr<Source>& value, std::uint64_t when, std::uint64_t generation) {
        const std::weak_ptr<Source> weak = value;
        schedule_timer(when, [this, weak, when, generation] {
            if (const auto current = weak.lock()) timer_fired(current, when, generation);
        }, {});
    }
    void timer_fired(const std::shared_ptr<Source>& value, std::uint64_t when, std::uint64_t generation) {
        std::uint64_t next = forever;
        {
            std::lock_guard lock(metadata);
            if (generation != value->generation || value->canceled) return;
            ++value->pending;
            // DISPATCH_TIME_FOREVER (and zero) intervals fire once. Missed
            // periods coalesce into the data count, as on Darwin.
            if (value->interval && value->interval != forever) {
                const auto [clock, at] = decode(when);
                next = deadline(clock, at, static_cast<std::int64_t>(std::min(value->interval, maximum_time)));
                const auto current = now(clock);
                if (next != forever && decode(next).second <= current) {
                    const auto next_at = decode(next).second;
                    const auto missed = (current - next_at) / value->interval + 1;
                    value->pending += missed;
                    next = deadline(clock, next_at, static_cast<std::int64_t>(std::min(missed * value->interval, maximum_time)));
                }
            }
        }
        if (next != forever) arm(value, next, generation);
        source_ready(value);
    }

    // Cooperative work (Swift concurrency) uses the CPU-limited queues. Overcommit
    // gets separate workers so blocking tasks cannot starve the ordinary queue.
    std::uint64_t global_queue(std::int64_t identifier, std::uint64_t flags) const {
        if (flags != 0 && flags != 0x2 && flags != 0x4) return 0;
        const auto& roots = flags == 0x2 ? overcommit : global;
        switch (identifier) {
        case 2: case 0x19: return roots[0];
        case 0: case 0x15: return roots[1];
        case -2: case 0x11: return roots[2];
        case INT16_MIN: case 0x09: return roots[3];
        case 0x21: return roots[4];
        default: return 0;
        }
    }
    Attribute attribute_of(std::uint64_t address) {
        if (!address) return {};
        std::lock_guard lock(metadata);
        const auto found = attributes.find(address);
        if (found == attributes.end()) throw std::runtime_error("unsupported Darwin dispatch queue attribute");
        return found->second;
    }
    Kind attribute_kind(std::uint64_t attribute) { return attribute_of(attribute).kind; }
    // The attribute object for `value`: the shared serial or concurrent one when it adds nothing,
    // else one made once per combination (attributes are never released).
    std::uint64_t attribute_for(const Attribute& value) {
        if (!value.inactive && !value.qos && value.frequency == Autorelease::inherit)
            return value.kind == Kind::concurrent ? concurrent_attribute : serial_attribute;
        std::lock_guard lock(metadata);
        for (const auto& [address, existing] : attributes)
            if (existing == value) return address;
        const auto address = process.allocate_guest(64);
        process.calling_engine().fill_bytes(address, 0, 64);
        process.calling_engine().write64(address, isa(ObjectClass::attribute, 0));
        attributes.emplace(address, value);
        return address;
    }
    // The queue and its private targets, nearest first.
    std::vector<std::uint64_t> hierarchy(std::uint64_t address) {
        std::vector<std::uint64_t> chain;
        std::lock_guard lock(metadata);
        while (address && chain.size() < 64) {
            chain.push_back(address);
            const auto found = queues.find(address);
            address = found == queues.end() ? 0 : found->second->target;
        }
        return chain;
    }
    // Whether the calling thread runs work of `address` (or of a queue that targets it).
    bool on_queue(std::uint64_t address) {
        for (auto current = current_queue(); current;) {
            for (const auto queue_address : hierarchy(current)) if (queue_address == address) return true;
            break;
        }
        return false;
    }

    // ---- dispatch blocks (dispatch_block_create) ---------------------------------
    // A dispatch block is a heap block {isa, flags, reserved, invoke, descriptor} whose invoke
    // runs the copied original once per call, then marks the block finished: dispatch_block_wait
    // returns, dispatch_block_notify's blocks are submitted. A cancelled block returns at once
    // when invoked. Its descriptor's dispose releases the original and pending notifications.
    static constexpr std::uint64_t block_flags_mask = 0x3f;   // BARRIER ... ENFORCE_QOS_CLASS
    std::uint64_t create_block(std::uint64_t flags, std::uint64_t block) {
        if (!block || (flags & ~block_flags_mask)) return 0;
        auto state = std::make_shared<BlockState>();
        state->flags = flags;
        // BLOCK_NEEDS_FREE transfers ownership to libSystem's Block_release.
        const auto wrapper = call("_malloc", {32});
        if (!wrapper) return 0;
        try {
            state->original = call("__Block_copy", {block});
            if (!state->original) throw std::runtime_error("dispatch block copy failed");
            auto& memory = process.calling_engine();
            memory.write64(wrapper, symbol("__NSConcreteMallocBlock"));
            memory.write32(wrapper + 8, (1U << 24) | (1U << 25) | 2);   // needs free, copy/dispose, one reference
            memory.write32(wrapper + 12, 0);
            memory.write64(wrapper + 16, block_invoke);
            memory.write64(wrapper + 24, block_descriptor);
            std::lock_guard lock(metadata);
            dispatch_blocks.emplace(wrapper, state);
        } catch (...) {
            static_cast<void>(call("_free", {wrapper}));
            if (state->original) static_cast<void>(call("__Block_release", {state->original}));
            throw;
        }
        return wrapper;
    }
    std::shared_ptr<BlockState> block_state(std::uint64_t block) {
        std::lock_guard lock(metadata);
        const auto found = dispatch_blocks.find(block);
        if (found == dispatch_blocks.end()) throw std::runtime_error("dispatch block function on a block dispatch_block_create did not make");
        return found->second;
    }
    void invoke_block(std::uint64_t block) {
        const auto state = block_state(block);
        bool cancelled{};
        { std::lock_guard lock(metadata); cancelled = state->cancelled; state->invoked = true; }
        std::exception_ptr error;
        if (!cancelled) attempt(error, [&] {
            static_cast<void>(call_address(process.calling_engine().read64(state->original + 16), {state->original}));
        });
        std::vector<std::pair<std::uint64_t, std::uint64_t>> notifications;
        {
            std::lock_guard lock(metadata);
            state->finished = true;
            notifications.swap(state->notifications);
        }
        state->changed.notify_all();
        for (const auto& [target, notification] : notifications) {
            if (exiting()) break;
            attempt(error, [&] {
                Work work;
                work.function = process.calling_engine().read64(notification + 16);
                work.context = work.block = notification;   // the copy notify made
                async(target, std::move(work));
            });
            attempt(error, [&] { reference(target, false); });
        }
        if (error) std::rethrow_exception(error);
    }
    void dispose_block(std::uint64_t block) {
        std::shared_ptr<BlockState> state;
        {
            std::lock_guard lock(metadata);
            const auto found = dispatch_blocks.find(block);
            if (found == dispatch_blocks.end()) return;
            state = found->second;
            dispatch_blocks.erase(found);
        }
        static_cast<void>(call("__Block_release", {state->original}));
        for (const auto& [target, notification] : state->notifications) {
            static_cast<void>(call("__Block_release", {notification}));
            reference(target, false);
        }
    }
    // 0 when the block finished (or was attempted after cancellation) by `timeout`, else 1.
    std::uint64_t wait_block(std::uint64_t block, std::uint64_t timeout) {
        const auto state = block_state(block);
        std::unique_lock lock(metadata);
        while (!state->finished) {
            const auto left = remaining(timeout);
            if (!left) return 1;
            state->changed.wait_for(lock, std::min<std::chrono::nanoseconds>(std::chrono::nanoseconds(std::min<std::uint64_t>(left, INT64_MAX)), poll_period));
            if (exiting()) { lock.unlock(); stop("dispatch_block_wait"); }
        }
        return 0;
    }
    void notify_block(std::uint64_t block, std::uint64_t target, std::uint64_t notification) {
        const auto state = block_state(block);
        if (!notification) throw std::runtime_error("dispatch_block_notify received a null block");
        static_cast<void>(queue(target));
        const auto copy = call("__Block_copy", {notification});
        reference(target, true);
        {
            std::lock_guard lock(metadata);
            if (!state->finished) { state->notifications.emplace_back(target, copy); return; }
        }
        Work work;
        work.function = process.calling_engine().read64(copy + 16);
        work.context = work.block = copy;
        async(target, std::move(work));
        reference(target, false);
    }

    template<class Function> void install(std::string name, Function function) {
        const auto self = shared_from_this();
        static_cast<void>(process.install_function(std::move(name), [self, function](auto& state, auto& memory) {
            state.x[0] = function(*self, state, memory);
        }));
    }
    void install_queues();
    void install_groups_and_sources();
};

void Dispatch::install_queues() {
    main_queue = new_queue(Kind::main, "com.apple.main-thread", true, Attribute{Kind::main, false, 0x21});
    const std::array<const char*, 5> names{
        "com.apple.root.user-initiated-qos", "com.apple.root.default-qos",
        "com.apple.root.utility-qos", "com.apple.root.background-qos", "com.apple.root.user-interactive-qos"};
    constexpr std::array<std::uint32_t, 5> qos_classes{0x19, 0x15, 0x11, 0x09, 0x21};
    for (std::size_t index = 0; index < global.size(); ++index) {
        const Attribute attribute{Kind::concurrent, false, qos_classes[index]};
        global[index] = new_queue(Kind::concurrent, names[index], true, attribute);
        overcommit[index] = new_queue(Kind::concurrent, std::string(names[index]) + ".overcommit", true, attribute);
        // Allow more blocked work than logical CPUs, within the private queue width limit.
        queue(overcommit[index])->width = dispatch_max_queue_width;
    }
    concurrent_attribute = process.allocate_guest(64);
    serial_attribute = process.allocate_guest(64);
    for (const auto attribute : {concurrent_attribute, serial_attribute}) {
        process.calling_engine().fill_bytes(attribute, 0, 64);
        process.calling_engine().write64(attribute, isa(ObjectClass::attribute, 0));
    }
    attributes[concurrent_attribute] = Attribute{Kind::concurrent};
    attributes[serial_attribute] = Attribute{Kind::serial};
    process.install_export(std::string(system_library), "__dispatch_main_q", {main_queue, ExportKind::data});
    process.install_export(std::string(system_library), "__dispatch_queue_attr_concurrent", {concurrent_attribute, ExportKind::data});
    const auto owned = shared_from_this();
    worker_entry = process.install_function("__alchemy_dispatch_worker", [owned](auto& state, auto&) {
        owned->worker(); state.x[0] = 0;
    }, "alchemy.internal");
    timer_entry = process.install_function("__alchemy_dispatch_timer", [owned](auto& state, auto&) {
        owned->timer_service(state.x[0]); state.x[0] = 0;
    }, "alchemy.internal");
    // void dispatch_queue_set_width(dispatch_queue_t, long width) (SPI): how many items a private concurrent queue
    // runs at once: a count, or DISPATCH_QUEUE_WIDTH_ACTIVE_CPUS (-1), _MAX_PHYSICAL_CPUS (-2) or
    // _MAX_LOGICAL_CPUS (-3), all default_width here. Serial, main and global queues keep theirs.
    install("_dispatch_queue_set_width", [](auto& self, auto& s, auto&) {
        const auto width = std::bit_cast<std::int64_t>(s.x[1]);
        const auto value = self.queue(s.x[0]);
        std::lock_guard lock(self.metadata);
        if (value->kind != Kind::concurrent || value->immortal || width == 0 || width < -3) return std::uint64_t{0};
        value->width = width < 0 ? self.default_width : static_cast<unsigned>(std::min<std::int64_t>(width, dispatch_max_queue_width));
        return std::uint64_t{0};
    });
    install("_dispatch_get_global_queue", [](auto& self, auto& s, auto&) {
        return self.global_queue(std::bit_cast<std::int64_t>(s.x[0]), s.x[1]);
    });
    const auto create_queue = [](auto& self, auto& s, auto& m, std::optional<std::uint64_t> target) {
        std::string label;
        if (s.x[0]) { const auto bytes = m.read_string(s.x[0], 1, 4096); label.assign(bytes.begin(), bytes.end()); }
        const auto attribute = self.attribute_of(s.x[1]);
        return self.new_queue(attribute.kind, label, false, attribute, target);
    };
    install("_dispatch_queue_create", [create_queue](auto& self, auto& s, auto& m) {
        return create_queue(self, s, m, std::nullopt);
    });
    for (const auto name : {"_dispatch_queue_create_with_target", "_dispatch_queue_create_with_target$V2"})
        install(name, [create_queue](auto& self, auto& s, auto& m) { return create_queue(self, s, m, s.x[2]); });
    // QoS orders pending guest tasks without changing the host thread scheduler.
    // An initially-inactive queue holds its work until dispatch_activate.
    install("_dispatch_queue_attr_make_with_qos_class", [](auto& self, auto& s, auto&) {
        auto attribute = self.attribute_of(s.x[0]);
        attribute.qos = static_cast<std::uint32_t>(s.x[1]);
        attribute.relative_priority = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[2]));
        if (attribute.relative_priority < -15 || attribute.relative_priority > 0) return std::uint64_t{0};
        switch (attribute.qos) {
        case 0x09: case 0x11: case 0x15: case 0x19: case 0x21: break;
        default: return std::uint64_t{0};
        }
        return self.attribute_for(attribute);
    });
    install("_dispatch_queue_attr_make_initially_inactive", [](auto& self, auto& s, auto&) {
        auto attribute = self.attribute_of(s.x[0]);
        attribute.inactive = true;
        return self.attribute_for(attribute);
    });
    install("_dispatch_queue_attr_make_with_autorelease_frequency", [](auto& self, auto& s, auto&) {
        auto attribute = self.attribute_of(s.x[0]);
        if (s.x[1] > 2) return std::uint64_t{0};   // INHERIT 0, WORK_ITEM 1, NEVER 2
        attribute.frequency = static_cast<Autorelease>(s.x[1]);
        return self.attribute_for(attribute);
    });
    // dispatch_queue_t dispatch_get_current_queue(void) (deprecated): the queue whose work runs
    // here, else the default-priority global queue.
    install("_dispatch_get_current_queue", [](auto& self, auto&, auto&) {
        const auto current = self.current_queue();
        return current ? current : self.global[1];
    });
    // dispatch_qos_class_t dispatch_queue_get_qos_class(queue, int* relative_priority)
    install("_dispatch_queue_get_qos_class", [](auto& self, auto& s, auto& m) {
        const auto value = self.queue(s.x[0]);
        std::lock_guard lock(self.metadata);
        // A queue can inherit scheduling from a target without acquiring a
        // declared attribute. Global queues and the main queue are explicit.
        if (s.x[1]) m.write32(s.x[1], value->explicit_qos ? static_cast<std::uint32_t>(value->relative_priority) : 0U);
        return value->explicit_qos ? value->qos : 0U;
    });
    // QoS floors and overrides are scheduling hints: accepted for queues and sources.
    for (const auto name : {"_dispatch_set_qos_class_floor", "_dispatch_set_qos_class", "_dispatch_set_qos_class_fallback"})
        install(name, [](auto& self, auto& s, auto&) {
            std::lock_guard lock(self.metadata);
            if (!self.queues.contains(s.x[0]) && !self.sources.contains(s.x[0])) throw std::runtime_error("dispatch QoS of an object without one");
            return std::uint64_t{0};
        });
    // Workloops run their work one item at a time, in submission order (QoS is not modelled):
    // a serial queue.
    const auto create_workloop = [](auto& self, auto& s, auto& m, bool inactive) {
        std::string label;
        if (s.x[0]) { const auto bytes = m.read_string(s.x[0], 1, 4096); label.assign(bytes.begin(), bytes.end()); }
        Attribute attribute;
        attribute.inactive = inactive;
        attribute.frequency = Autorelease::work_item;
        return self.new_queue(Kind::serial, label, false, attribute, std::nullopt, true);
    };
    install("_dispatch_workloop_create", [create_workloop](auto& self, auto& s, auto& m) {
        return create_workloop(self, s, m, false);
    });
    install("_dispatch_workloop_create_inactive", [create_workloop](auto& self, auto& s, auto& m) {
        return create_workloop(self, s, m, true);
    });
    install("_dispatch_workloop_set_autorelease_frequency", [](auto& self, auto& s, auto&) {
        std::lock_guard lock(self.metadata);
        const auto value = self.queue_locked(s.x[0]);
        if (!value->workloop || !value->inactive || s.x[1] > 2)
            throw std::runtime_error("invalid dispatch workloop autorelease configuration");
        value->frequency = s.x[1] == 1 ? Autorelease::work_item : Autorelease::never;
        return std::uint64_t{0};
    });
    install("_dispatch_workloop_set_os_workgroup", [](auto& self, auto& s, auto&) {
        static_cast<void>(self.queue(s.x[0]));
        return std::uint64_t{0};
    });
    // dispatch_assert_queue / _barrier / _not (and the $V2 entry points): a failed assertion
    // stops, as libdispatch crashes.
    const auto assertion = [](auto& self, std::uint64_t address, std::string_view what) {
        const auto value = self.queue(address);
        const auto label = self.process.calling_engine().read_string(value->label, 1, 256);
        throw std::runtime_error("BUG IN CLIENT OF LIBDISPATCH: " + std::string(what) + " [" + std::string(label.begin(), label.end()) + "]");
    };
    for (const auto name : {"_dispatch_assert_queue", "_dispatch_assert_queue$V2"})
        install(name, [assertion](auto& self, auto& s, auto&) {
            if (!self.on_queue(s.x[0])) assertion(self, s.x[0], "Block was expected to execute on queue");
            return std::uint64_t{0};
        });
    install("_dispatch_assert_queue_barrier", [assertion](auto& self, auto& s, auto&) {
        if (!self.on_queue(s.x[0])) assertion(self, s.x[0], "Block was expected to execute on queue");
        const auto value = self.queue(s.x[0]);
        bool exclusive{};
        { std::lock_guard lock(self.metadata); exclusive = value->kind != Kind::concurrent || value->barrier_running || value->width == 1; }
        if (!exclusive) assertion(self, s.x[0], "Block was expected to act as a barrier on queue");
        return std::uint64_t{0};
    });
    for (const auto name : {"_dispatch_assert_queue_not", "_dispatch_assert_queue_not$V2"})
        install(name, [assertion](auto& self, auto& s, auto&) {
            if (self.on_queue(s.x[0])) assertion(self, s.x[0], "Block was expected not to execute on queue");
            return std::uint64_t{0};
        });
    install("_dispatch_queue_get_label", [](auto& self, auto& s, auto&) {
        auto address = s.x[0];
        if (!address) {
            std::lock_guard lock(self.metadata);
            const auto found = self.draining.find(self.identity());
            address = found != self.draining.end() ? found->second :
                &self.process.calling_engine() == &self.process.main_engine() ? self.main_queue : 0;
            if (!address) return std::uint64_t{0};
        }
        return self.queue(address)->label;
    });
    install("_dispatch_async", [](auto& self, auto& s, auto&) {
        self.async(s.x[0], self.block_work(s.x[1])); return std::uint64_t{0};
    });
    install("_dispatch_async_f", [](auto& self, auto& s, auto&) {
        self.async(s.x[0], function_work(s.x[1], s.x[2], "dispatch_async_f")); return std::uint64_t{0};
    });
    install("_dispatch_sync", [](auto& self, auto& s, auto&) { self.sync(s.x[0], self.block_work(s.x[1])); return std::uint64_t{0}; });
    install("_dispatch_sync_f", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], function_work(s.x[1], s.x[2], "dispatch_sync_f")); return std::uint64_t{0};
    });
    install("_dispatch_barrier_async", [](auto& self, auto& s, auto&) {
        auto work = self.block_work(s.x[1]); work.barrier = true; self.async(s.x[0], std::move(work)); return std::uint64_t{0};
    });
    install("_dispatch_barrier_async_f", [](auto& self, auto& s, auto&) {
        auto work = function_work(s.x[1], s.x[2], "dispatch_barrier_async_f"); work.barrier = true;
        self.async(s.x[0], std::move(work)); return std::uint64_t{0};
    });
    install("_dispatch_barrier_sync", [](auto& self, auto& s, auto&) { self.sync(s.x[0], self.block_work(s.x[1]), true); return std::uint64_t{0}; });
    // Async-and-wait observes queue attributes even when the caller can execute inline.
    install("_dispatch_async_and_wait", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], self.block_work(s.x[1]), false, WaitMode::async_and_wait); return std::uint64_t{0};
    });
    install("_dispatch_async_and_wait_f", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], function_work(s.x[1], s.x[2], "dispatch_async_and_wait_f"), false, WaitMode::async_and_wait); return std::uint64_t{0};
    });
    install("_dispatch_barrier_async_and_wait", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], self.block_work(s.x[1]), true, WaitMode::async_and_wait); return std::uint64_t{0};
    });
    install("_dispatch_barrier_async_and_wait_f", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], function_work(s.x[1], s.x[2], "dispatch_barrier_async_and_wait_f"), true, WaitMode::async_and_wait); return std::uint64_t{0};
    });
    install("_dispatch_barrier_sync_f", [](auto& self, auto& s, auto&) {
        self.sync(s.x[0], function_work(s.x[1], s.x[2], "dispatch_barrier_sync_f"), true); return std::uint64_t{0};
    });
    install("_dispatch_after", [](auto& self, auto& s, auto&) { self.after(s.x[0], s.x[1], self.block_work(s.x[2])); return std::uint64_t{0}; });
    install("_dispatch_after_f", [](auto& self, auto& s, auto&) {
        self.after(s.x[0], s.x[1], function_work(s.x[2], s.x[3], "dispatch_after_f")); return std::uint64_t{0};
    });
    install("_dispatch_apply", [](auto& self, auto& s, auto&) { self.apply(s.x[0], s.x[1], 0, 0, s.x[2]); return std::uint64_t{0}; });
    install("_dispatch_apply_f", [](auto& self, auto& s, auto&) { self.apply(s.x[0], s.x[1], s.x[3], s.x[2], 0); return std::uint64_t{0}; });
    install("_dispatch_suspend", [](auto& self, auto& s, auto&) { self.suspend(s.x[0]); return std::uint64_t{0}; });
    install("_dispatch_resume", [](auto& self, auto& s, auto&) { self.resume(s.x[0]); return std::uint64_t{0}; });
    install("_dispatch_activate", [](auto& self, auto& s, auto&) { self.activate_object(s.x[0]); return std::uint64_t{0}; });
    install("_dispatch_set_context", [](auto& self, auto& s, auto&) {
        std::lock_guard lock(self.metadata);
        if (const auto slot = self.context_slot(s.x[0], true)) *slot = s.x[1];
        return std::uint64_t{0};
    });
    install("_dispatch_get_context", [](auto& self, auto& s, auto&) {
        std::lock_guard lock(self.metadata);
        const auto slot = self.context_slot(s.x[0], false);
        return slot ? *slot : std::uint64_t{0};
    });
    // dispatch_set_finalizer_f(object, finalizer): called with the object's context once the
    // object's last reference is released, if that context is non-NULL. The global and main
    // queues ignore it (they have no context).
    install("_dispatch_set_finalizer_f", [](auto& self, auto& s, auto&) {
        std::lock_guard lock(self.metadata);
        if (!self.context_slot(s.x[0], false) && self.queues.contains(s.x[0])) return std::uint64_t{0};
        if (s.x[1]) self.finalizers[s.x[0]] = s.x[1]; else self.finalizers.erase(s.x[0]);
        return std::uint64_t{0};
    });
    install("_dispatch_queue_set_specific", [](auto& self, auto& s, auto&) {
        self.set_specific(s.x[0], s.x[1], s.x[2], s.x[3]); return std::uint64_t{0};
    });
    install("_dispatch_queue_get_specific", [](auto& self, auto& s, auto&) { return self.get_specific(s.x[0], s.x[1]); });
    // dispatch_get_specific: the current queue's value, else its targets', nearest first.
    install("_dispatch_get_specific", [](auto& self, auto& s, auto&) {
        for (const auto address : self.hierarchy(self.current_queue()))
            if (const auto value = self.get_specific(address, s.x[0])) return value;
        return std::uint64_t{0};
    });
    install("_dispatch_set_target_queue", [](auto& self, auto& s, auto&) { self.set_target(s.x[0], s.x[1]); self.run_destructors(); return std::uint64_t{0}; });
    // CoreFoundation's run loop drains the main queue through this SPI.
    install("__dispatch_main_queue_callback_4CF", [](auto& self, auto&, auto&) { static_cast<void>(self.drain_main()); return std::uint64_t{0}; });
    static_cast<void>(process.install_function("_dispatch_main", [owned](auto& state, auto&) {
        const auto value = owned->queue(owned->main_queue);
        for (;;) {
            static_cast<void>(owned->drain_main());
            if (const auto status = owned->process.requested_exit()) {
                // dispatch_main never returns: leave through _exit with the requested status.
                state.x[0] = *status; state.x[30] = owned->symbol("__exit"); return;
            }
            std::unique_lock lock(owned->metadata);
            if (value->items.empty()) value->changed.wait_for(lock, poll_period);
        }
    }));
    block_invoke = process.install_function("__alchemy_dispatch_block_invoke", [owned](auto& state, auto&) {
        owned->invoke_block(state.x[0]); state.x[0] = 0;
    }, "alchemy.internal");
    const auto block_copy_helper = process.install_function("__alchemy_dispatch_block_copy", [](auto&, auto&) {}, "alchemy.internal");
    const auto block_dispose_helper = process.install_function("__alchemy_dispatch_block_dispose", [owned](auto& state, auto&) {
        owned->dispose_block(state.x[0]);
    }, "alchemy.internal");
    block_descriptor = process.allocate_guest(32);
    process.calling_engine().write64(block_descriptor, 0);
    process.calling_engine().write64(block_descriptor + 8, 32);
    process.calling_engine().write64(block_descriptor + 16, block_copy_helper);
    process.calling_engine().write64(block_descriptor + 24, block_dispose_helper);
    // dispatch_block_t dispatch_block_create(flags, block) and _with_qos_class(flags, qos,
    // relative_priority, block): QoS is a scheduling hint; DISPATCH_BLOCK_BARRIER makes
    // dispatch_async of the block a barrier.
    install("_dispatch_block_create", [](auto& self, auto& s, auto&) { return self.create_block(s.x[0], s.x[1]); });
    install("_dispatch_block_create_with_qos_class", [](auto& self, auto& s, auto&) { return self.create_block(s.x[0], s.x[3]); });
    // void dispatch_block_perform(flags, block): runs the block now, as a block made with flags.
    install("_dispatch_block_perform", [](auto& self, auto& s, auto&) {
        if (!s.x[1]) throw std::runtime_error("dispatch_block_perform received a null block");
        static_cast<void>(self.call_address(self.process.calling_engine().read64(s.x[1] + 16), {s.x[1]}));
        return std::uint64_t{0};
    });
    install("_dispatch_block_wait", [](auto& self, auto& s, auto&) { return self.wait_block(s.x[0], s.x[1]); });
    install("_dispatch_block_notify", [](auto& self, auto& s, auto&) { self.notify_block(s.x[0], s.x[1], s.x[2]); return std::uint64_t{0}; });
    install("_dispatch_block_cancel", [](auto& self, auto& s, auto&) {
        const auto state = self.block_state(s.x[0]); std::lock_guard lock(self.metadata); state->cancelled = true; return std::uint64_t{0};
    });
    install("_dispatch_block_testcancel", [](auto& self, auto& s, auto&) {
        const auto state = self.block_state(s.x[0]); std::lock_guard lock(self.metadata); return std::uint64_t{state->cancelled ? 1U : 0U};
    });
    install_groups_and_sources();
}

void Dispatch::install_groups_and_sources() {
    install("_dispatch_group_create", [](auto& self, auto&, auto&) { return self.new_group(); });
    install("_dispatch_group_enter", [](auto& self, auto& s, auto&) { self.enter(self.group(s.x[0])); return std::uint64_t{0}; });
    install("_dispatch_group_leave", [](auto& self, auto& s, auto&) { self.leave(self.group(s.x[0], true)); return std::uint64_t{0}; });
    install("_dispatch_group_wait", [](auto& self, auto& s, auto&) { return self.group_wait(self.group(s.x[0]), s.x[1]); });
    install("_dispatch_group_notify", [](auto& self, auto& s, auto&) {
        const auto value = self.group(s.x[0]);
        self.group_notify(value, s.x[1], self.block_work(s.x[2])); return std::uint64_t{0};
    });
    install("_dispatch_group_notify_f", [](auto& self, auto& s, auto&) {
        const auto value = self.group(s.x[0]);
        self.group_notify(value, s.x[1], function_work(s.x[2], s.x[3], "dispatch_group_notify_f")); return std::uint64_t{0};
    });
    install("_dispatch_group_async", [](auto& self, auto& s, auto&) {
        const auto value = self.group(s.x[0]);
        self.group_async(value, s.x[1], self.block_work(s.x[2])); return std::uint64_t{0};
    });
    install("_dispatch_group_async_f", [](auto& self, auto& s, auto&) {
        const auto value = self.group(s.x[0]);
        self.group_async(value, s.x[1], function_work(s.x[2], s.x[3], "dispatch_group_async_f")); return std::uint64_t{0};
    });
    // DISPATCH_SOURCE_TYPE_* are addresses of libdispatch data symbols.
    const std::array<std::pair<const char*, SourceType>, 13> types{{
        {"timer", SourceType::timer}, {"data_add", SourceType::data_add}, {"data_or", SourceType::data_or},
        {"data_replace", SourceType::data_replace}, {"read", SourceType::read}, {"write", SourceType::write},
        {"proc", SourceType::proc}, {"signal", SourceType::signal}, {"vnode", SourceType::vnode},
        {"mach_send", SourceType::mach_send}, {"mach_recv", SourceType::mach_recv},
        {"memorypressure", SourceType::memory_pressure}, {"vm", SourceType::vm_pressure}}};
    for (const auto& [name, kind] : types) {
        // DISPATCH_SOURCE_TYPE_* are type descriptors, not objects.
        const auto address = process.allocate_guest(16);
        process.calling_engine().fill_bytes(address, 0, 16);
        process.calling_engine().write64(address, source_marker);
        std::string upper(name);
        std::transform(upper.begin(), upper.end(), upper.begin(), [](char c) { return static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c); });
        source_types.emplace(address, std::pair{kind, upper});
        process.install_export(std::string(system_library), "__dispatch_source_type_" + std::string(name), {address, ExportKind::data});
    }
    install("_dispatch_source_create", [](auto& self, auto& s, auto&) { return self.new_source(s.x[0], s.x[1], s.x[2], s.x[3]); });
    // dispatch_debug(object, format, ...) / dispatch_debugv(object, format, va_list): the object and the
    // formatted message, on standard error (where this build's logging goes; libdispatch uses os_log).
    const auto debug = [](auto& self, std::uint64_t object, std::uint64_t format, std::uint64_t arguments) {
        const auto buffer = self.process.allocate_guest(2048);
        static_cast<void>(self.call("_vsnprintf", {buffer, 2048, format, arguments}));
        const auto bytes = self.process.calling_engine().read_string(buffer, 1, 2048);
        self.process.release_guest(buffer);
        std::fprintf(stderr, "dispatch_debug: object 0x%llx: %.*s\n", static_cast<unsigned long long>(object),
                     static_cast<int>(bytes.size()), reinterpret_cast<const char*>(bytes.data()));
        return std::uint64_t{0};
    };
    install("_dispatch_debug", [debug](auto& self, auto& s, auto&) { return debug(self, s.x[0], s.x[1], s.sp); });
    install("_dispatch_debugv", [debug](auto& self, auto& s, auto&) { return debug(self, s.x[0], s.x[1], s.x[2]); });
    // DISPATCH_SOURCE_TYPE_SIGNAL: each delivery of the signal adds one to the source's data,
    // as on Darwin also when the signal's action is SIG_IGN.
    process.signal_observed = [weak = std::weak_ptr<Dispatch>(shared_from_this())](int signal) {
        const auto self = weak.lock();
        if (!self) return;
        std::vector<std::shared_ptr<Source>> ready;
        {
            std::lock_guard lock(self->metadata);
            for (const auto& [address, value] : self->sources) {
                static_cast<void>(address);
                if (value->type != SourceType::signal || value->handle != static_cast<std::uint64_t>(signal) || value->canceled) continue;
                ++value->pending;
                ready.push_back(value);
            }
        }
        for (const auto& value : ready) self->source_ready(value);
    };
    install("_dispatch_source_set_event_handler", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::event, 0, s.x[1]); return std::uint64_t{0}; });
    install("_dispatch_source_set_event_handler_f", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::event, s.x[1], 0); return std::uint64_t{0}; });
    install("_dispatch_source_set_cancel_handler", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::cancel, 0, s.x[1]); return std::uint64_t{0}; });
    install("_dispatch_source_set_cancel_handler_f", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::cancel, s.x[1], 0); return std::uint64_t{0}; });
    install("_dispatch_source_set_registration_handler", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::registration, 0, s.x[1]); return std::uint64_t{0}; });
    install("_dispatch_source_set_registration_handler_f", [](auto& self, auto& s, auto&) { self.set_handler(s.x[0], &Source::registration, s.x[1], 0); return std::uint64_t{0}; });
    install("_dispatch_source_cancel", [](auto& self, auto& s, auto&) { self.cancel(s.x[0]); return std::uint64_t{0}; });
    install("_dispatch_source_testcancel", [](auto& self, auto& s, auto&) {
        const auto value = self.source(s.x[0]); std::lock_guard lock(self.metadata); return std::uint64_t{value->canceled};
    });
    install("_dispatch_source_get_data", [](auto& self, auto& s, auto&) {
        const auto value = self.source(s.x[0]); std::lock_guard lock(self.metadata); return value->data;
    });
    // size_t dispatch_source_get_extended_data(source, dispatch_source_extended_data_t, size_t):
    // {data, status} (status is 0: no source type here reports one), up to size bytes.
    install("_dispatch_source_get_extended_data", [](auto& self, auto& s, auto& m) {
        std::uint64_t data;
        { const auto value = self.source(s.x[0]); std::lock_guard lock(self.metadata); data = value->data; }
        const auto size = std::min<std::uint64_t>(s.x[2], 16);
        const std::array<std::uint64_t, 2> fields{data, 0};
        for (std::uint64_t at = 0; at < size; ++at) m.write8(s.x[1] + at, static_cast<std::uint8_t>(fields[at / 8] >> (8 * (at % 8))));
        return size;
    });
    install("_dispatch_source_get_handle", [](auto& self, auto& s, auto&) { return self.source(s.x[0])->handle; });
    install("_dispatch_source_get_mask", [](auto& self, auto& s, auto&) { return self.source(s.x[0])->mask; });
    install("_dispatch_source_merge_data", [](auto& self, auto& s, auto&) { self.merge(s.x[0], s.x[1]); return std::uint64_t{0}; });
    install("_dispatch_source_set_timer", [](auto& self, auto& s, auto&) { self.set_timer(s.x[0], s.x[1], s.x[2]); return std::uint64_t{0}; });
}
} // namespace

void install_darwin_dispatch(ProcessContext& context) {
    auto implementation = std::make_shared<Dispatch>(context);
    implementation->install("_dispatch_semaphore_create", [](auto& self, auto& state, auto&) {
        return self.create(std::bit_cast<std::int64_t>(state.x[0]));
    });
    implementation->install("_dispatch_semaphore_wait", [](auto& self, auto& state, auto&) {
        return self.wait(state.x[0], state.x[1]);
    });
    implementation->install("_dispatch_semaphore_signal", [](auto& self, auto& state, auto&) {
        return self.signal(state.x[0]);
    });
    implementation->install("_dispatch_retain", [](auto& self, auto& state, auto&) {
        self.retain_or_release(state.x[0], true); return std::uint64_t{0};
    });
    implementation->install("_dispatch_release", [](auto& self, auto& state, auto&) {
        self.retain_or_release(state.x[0], false); return std::uint64_t{0};
    });
    implementation->install("_dispatch_time", [](auto&, auto& state, auto&) {
        const auto when = state.x[0];
        const auto delta = std::bit_cast<std::int64_t>(state.x[1]);
        if (when == forever) return forever;
        if (when == 0) return deadline(Clock::uptime, now(Clock::uptime), delta);
        if (when == wall_now) return deadline(Clock::wall, now(Clock::wall), delta);
        const auto [clock, base] = decode(when);
        return deadline(clock, base, delta);
    });
    implementation->install("_dispatch_walltime", [](auto&, auto& state, auto& memory) {
        auto base = now(Clock::wall);
        if (state.x[0]) {
            const auto address = state.x[0];
            if (address > UINT64_MAX - 15) throw std::runtime_error("dispatch_walltime address overflow");
            const auto seconds = std::bit_cast<std::int64_t>(memory.read64(address));
            const auto nanos = std::bit_cast<std::int64_t>(memory.read64(address + 8));
            if (nanos < 0 || nanos >= 1'000'000'000) throw std::runtime_error("invalid Darwin dispatch_walltime timespec");
            if (seconds < 0) throw std::runtime_error("dispatch_walltime before the Unix epoch is unsupported");
            const auto count = static_cast<std::uint64_t>(seconds);
            if (count > (maximum_time - static_cast<std::uint64_t>(nanos)) / 1'000'000'000) return forever;
            base = count * 1'000'000'000 + static_cast<std::uint64_t>(nanos);
        }
        return deadline(Clock::wall, base, std::bit_cast<std::int64_t>(state.x[1]));
    });
    implementation->install_queues();
    context.at_teardown([key = &context] {
        std::lock_guard lock(registry().mutex);
        registry().processes.erase(key);
    });
    std::lock_guard lock(registry().mutex);
    registry().processes.insert_or_assign(&context, implementation);
}

namespace {
std::shared_ptr<Dispatch> dispatch_of(ProcessContext& context) {
    std::lock_guard lock(registry().mutex);
    const auto found = registry().processes.find(&context);
    return found == registry().processes.end() ? nullptr : found->second.lock();
}
} // namespace

bool dispatch_has_fork_state(ProcessContext& context) {
    const auto dispatch = dispatch_of(context);
    if (!dispatch) return false;
    std::unique_lock lock(dispatch->metadata);
    // Installation recreates the main/global queues and the two public
    // attributes. Their labels alone need no snapshot, unlike guest state
    // added to those queues or custom attributes interned at runtime.
    for (const auto& entry : dispatch->queues) {
        const auto& queue = *entry.second;
        if (!queue.immortal || !queue.items.empty() || !queue.specifics.empty() ||
            queue.active || queue.running || queue.owner) return true;
    }
    for (const auto& entry : dispatch->attributes)
        if (entry.first != dispatch->serial_attribute && entry.first != dispatch->concurrent_attribute) return true;
    if (!dispatch->semaphores.empty() || !dispatch->groups.empty() || !dispatch->sources.empty() ||
        !dispatch->dispatch_blocks.empty() || !dispatch->object_contexts.empty() || !dispatch->finalizers.empty() ||
        !dispatch->pending_destructors.empty() || !dispatch->pending_target_releases.empty() ||
        !dispatch->draining.empty() || !dispatch->tasks.empty() || !dispatch->timers.empty() ||
        dispatch->timer_starter != std::thread::id{} || dispatch->timer_running || dispatch->mach_watching ||
        dispatch->kqueue_watching || dispatch->polling) return true;
    // Other providers hold their own locks while calling into dispatch.
    const auto providers = dispatch->object_providers;
    lock.unlock();
    for (const auto& provider : providers) if (provider->has_fork_state()) return true;
    return false;
}

std::size_t drain_dispatch_main_queue(ProcessContext& context, std::size_t limit) {
    const auto dispatch = dispatch_of(context);
    return dispatch ? dispatch->drain_main(limit) : 0;
}

std::size_t dispatch_main_queue_length(ProcessContext& context) {
    const auto dispatch = dispatch_of(context);
    return dispatch ? dispatch->main_length() : 0;
}

void set_dispatch_object_classes(ProcessContext& context, const DispatchObjectClasses& classes) {
    const auto dispatch = dispatch_of(context);
    if (!dispatch) throw std::runtime_error("dispatch object classes need the dispatch provider");
    dispatch->set_classes(classes);
}

std::optional<DispatchObjectInfo> dispatch_object_info(ProcessContext& context, std::uint64_t object) {
    const auto dispatch = dispatch_of(context);
    return dispatch ? dispatch->info(object) : std::nullopt;
}

void dispatch_object_disposed(ProcessContext& context, std::uint64_t object) {
    const auto dispatch = dispatch_of(context);
    if (!dispatch) return;
    {
        std::lock_guard lock(dispatch->metadata);
        std::uint64_t value{};
        if (const auto found = dispatch->object_contexts.find(object); found != dispatch->object_contexts.end()) {
            value = found->second;
            dispatch->object_contexts.erase(found);
        }
        dispatch->dispose_finalizer(object, value);
    }
    dispatch->run_destructors();
}

void add_dispatch_reference_handler(ProcessContext& context, DispatchReferenceHandler handler,
                                    std::function<bool()> has_fork_state) {
    const auto dispatch = dispatch_of(context);
    if (!dispatch) throw std::runtime_error("dispatch reference handlers need the dispatch provider");
    auto provider = std::make_shared<const Dispatch::ObjectProvider>(
        Dispatch::ObjectProvider{std::move(handler), std::move(has_fork_state)});
    std::lock_guard lock(dispatch->metadata);
    dispatch->object_providers.push_back(std::move(provider));
}
} // namespace alchemy
