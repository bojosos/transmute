#include "alchemy/process_tree.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

namespace alchemy::process_tree {
namespace {

// The shared record. `sequence` is odd while a writer updates it.
struct Shared {
    static constexpr std::uint64_t expected_magic = 0x31656572'74636c61ULL;   // "alctree1"
    std::uint64_t magic;
    std::atomic<std::uint32_t> sequence;
    std::uint32_t pid, ppid, pgid, sid, uid, gid, pidversion, host_pid;
    std::uint64_t start_seconds, start_microseconds;
    char path[1024];
    char name[256];
    char cwd[1024];
    // Independent of the record sequence: parent and child both update it.
    std::atomic<std::uint32_t> job;
    std::atomic<std::uint32_t> child_signals;
};
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
constexpr std::uint32_t accepts_signals = 1U << 31;  // lower bits are Darwin signals 1..31

// Low byte = current stop signal, SIGCONT, or zero when running. The
// parent may request a stop but only a guest thread can acknowledge it.
constexpr std::uint32_t request_stop = 0x100, reported = 0x200, sigstop = 17, sigcont = 19;

void copy_text(char (&target)[1024], std::string_view value) { const auto n = std::min(value.size(), sizeof target - 1); std::memcpy(target, value.data(), n); target[n] = 0; }
void copy_text(char (&target)[256], std::string_view value) { const auto n = std::min(value.size(), sizeof target - 1); std::memcpy(target, value.data(), n); target[n] = 0; }

std::string last_component(std::string_view path) {
    const auto slash = path.find_last_of('/');
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

// splitmix64 finaliser: a well-spread 31-bit generation from a creation time.
std::uint32_t generation_of(std::uint64_t created) {
    std::uint64_t z = created + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z ^= z >> 31;
    const auto value = static_cast<std::uint32_t>(z & 0x7fffffffU);
    return value ? value : 1U;
}

std::mutex self_mutex;
std::optional<Record> self_record;

// The session-wide named section of a published record.
std::string object_name(std::uint32_t pid) { return "alchemy-process-v4-" + std::to_string(pid); }

Shared* self_view{};

// Keep the publisher live through guest shutdown. At normal host exit,
// release the mapping before its handle so a named section can be retired
// immediately, without waiting for the host to recycle this PID.
struct Publication {
    host::OwnedHandle object;
    void reset() {
        if (self_view) {
            static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(self_view)));
            self_view = nullptr;
        }
        object.reset();
    }
    ~Publication() { reset(); }
};

// Whether the host process `pid` is running.
bool host_running(std::uint32_t pid) {
    const auto running = host::process::is_running(pid);
    return running && *running;
}

std::optional<Record> read_shared(const Shared& shared) {
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const auto before = shared.sequence.load(std::memory_order_acquire);
        if (before & 1) { std::this_thread::yield(); continue; }
        Record record;
        record.pid = shared.pid; record.ppid = shared.ppid; record.pgid = shared.pgid; record.sid = shared.sid;
        record.uid = shared.uid; record.gid = shared.gid;
        record.pidversion = shared.pidversion; record.host_pid = shared.host_pid;
        record.start_seconds = shared.start_seconds; record.start_microseconds = shared.start_microseconds;
        char path[sizeof shared.path], name[sizeof shared.name], cwd[sizeof shared.cwd];
        std::memcpy(path, shared.path, sizeof path); std::memcpy(name, shared.name, sizeof name);
        std::memcpy(cwd, shared.cwd, sizeof cwd);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (shared.sequence.load(std::memory_order_relaxed) != before) continue;
        if (shared.magic != Shared::expected_magic || !record.pid) return std::nullopt;
        path[sizeof path - 1] = 0; name[sizeof name - 1] = 0;
        cwd[sizeof cwd - 1] = 0;
        record.path = path; record.name = name; record.cwd = cwd;
        return record;
    }
    return std::nullopt;
}

template<class Action>
bool with_record(std::uint32_t pid, Action action) {
    const auto object = host::sections::open_existing(object_name(pid), true);
    if (!object) return false;
    const host::OwnedHandle owner(*object);
    const auto view = host::sections::map(owner.get(), 0, sizeof(Shared), true);
    if (!view) return false;
    struct Unmap {
        std::uintptr_t base;
        ~Unmap() { static_cast<void>(host::sections::unmap(base)); }
    } unmap{*view};
    auto& shared = *reinterpret_cast<Shared*>(*view);
    const auto record = read_shared(shared);
    return record && record->pid == pid && action(*record, shared);
}

template<class Action>
bool with_child_job(std::uint32_t pid, std::uint32_t parent, Action action) {
    return with_record(pid, [&](const Record& record, Shared& shared) {
        if (record.ppid != parent) return false;
        action(shared.job);
        return true;
    });
}

} // namespace

void accept_child_signals() {
    std::lock_guard lock(self_mutex);
    if (self_view) self_view->child_signals.fetch_or(accepts_signals);
}

bool signal_parent(std::uint32_t parent_generation, std::uint32_t signal) {
    // Never use a caller-supplied PID or send a host signal. The recorded
    // parent must still be the same guest image the shell saw at startup.
    const auto child = self();
    if (!child || child->ppid <= 1 || !parent_generation || signal > 31) return false;
    const auto parent = lookup(child->ppid);
    if (!parent || parent->pidversion != parent_generation || parent->start_seconds > child->start_seconds ||
        (parent->start_seconds == child->start_seconds && parent->start_microseconds > child->start_microseconds))
        return false;
    return with_record(child->ppid, [&](const Record& record, Shared& shared) {
        if (record.pidversion != parent_generation || record.host_pid != parent->host_pid) return false;
        if (!signal) return true;  // A probe never needs a receiving handler.
        auto bits = shared.child_signals.load();
        while (bits & accepts_signals) {
            if (shared.child_signals.compare_exchange_weak(bits, bits | (1U << (signal - 1)))) return true;
        }
        return false;
    });
}

std::uint32_t take_child_signals() {
    std::lock_guard lock(self_mutex);
    return self_view ? self_view->child_signals.fetch_and(accepts_signals) & ~accepts_signals : 0U;
}

void child_checkpoint() {
    // The image publishes its record before guest execution and keeps its
    // view until exit. Never hold a process or descriptor lock while parked.
    if (!self_view) return;
    auto& job = self_view->job;
    for (;;) {
        auto state = job.load(std::memory_order_acquire);
        if (!state || state == sigcont) return;
        if (state == request_stop) {
            job.compare_exchange_strong(state, sigstop);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

bool stop_self(std::uint32_t signal) {
    {
        std::lock_guard lock(self_mutex);
        if (!self_view || !self_record || self_record->ppid <= 1) return false;
        self_view->job.store(signal, std::memory_order_release);
    }
    child_checkpoint();
    return true;
}

bool control_child(std::uint32_t pid, std::uint32_t parent, bool resume) {
    return with_child_job(pid, parent, [resume](auto& job) {
        auto state = job.load();
        for (;;) {
            const bool running = !state || state == sigcont;
            if (resume == running) return;
            // SIGCONT before the child actually stops cancels the request.
            const auto next = resume ? (state == request_stop ? 0U : sigcont) : request_stop;
            if (job.compare_exchange_weak(state, next)) return;
        }
    });
}

std::uint32_t child_change(std::uint32_t pid, std::uint32_t parent, bool stops, bool continues, bool consume) {
    std::uint32_t result = 0;
    with_child_job(pid, parent, [&](auto& job) {
        auto state = job.load();
        while (state && !(state & (reported | request_stop))) {
            if (!(state == sigcont ? continues : stops)) return;
            const auto next = state == sigcont ? 0U : (state | reported);
            if (!consume || job.compare_exchange_weak(state, next)) {
                result = state;
                return;
            }
        }
    });
    return result;
}

Record publish(Record record) {
    std::lock_guard lock(self_mutex);
    static Publication publication;
    if (!record.host_pid) record.host_pid = host::process::current_pid();
    if (!record.pid) record.pid = record.host_pid;
    const auto started = host::process::start_time().value_or(0);   // Unix nanoseconds
    if (!record.pidversion) record.pidversion = generation_of(started ^ (static_cast<std::uint64_t>(record.host_pid) << 40));
    if (!self_view || (self_record && self_record->pid != record.pid)) {
        publication.reset();
        const auto named = host::sections::open_named(object_name(record.pid), sizeof(Shared));
        const bool existed = named && !named->created;
        if (named) {
            publication.object.reset(named->handle);
            if (const auto view = host::sections::map(publication.object.get(), 0, sizeof(Shared), true))
                self_view = reinterpret_cast<Shared*>(*view);
        }
        // exec in place: the new image keeps the start time of the pid.
        if (self_view) {
            const auto previous = existed ? read_shared(*self_view) : std::nullopt;
            self_view->child_signals.store(0);
            if (!previous || previous->pid != record.pid || previous->host_pid == record.host_pid)
                self_view->job.store(0);
            if (previous && !record.start_seconds) {
                record.start_seconds = previous->start_seconds; record.start_microseconds = previous->start_microseconds;
            }
        }
    }
    if (!record.start_seconds) {
        record.start_seconds = started / 1'000'000'000ULL;
        record.start_microseconds = (started % 1'000'000'000ULL) / 1000ULL;
    }
    if (record.name.empty()) record.name = last_component(record.path);
    if (self_view) {
        auto& shared = *self_view;
        shared.sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        shared.magic = Shared::expected_magic;
        shared.pid = record.pid; shared.ppid = record.ppid; shared.pgid = record.pgid; shared.sid = record.sid;
        shared.uid = record.uid; shared.gid = record.gid;
        shared.pidversion = record.pidversion; shared.host_pid = record.host_pid;
        shared.start_seconds = record.start_seconds; shared.start_microseconds = record.start_microseconds;
        copy_text(shared.path, record.path); copy_text(shared.name, record.name);
        if (record.cwd.size() < sizeof shared.cwd) copy_text(shared.cwd, record.cwd);
        else shared.cwd[0] = 0;
        shared.sequence.fetch_add(1, std::memory_order_release);
    }
    self_record = record;
    return record;
}

void set_cwd(std::string cwd) {
    std::lock_guard lock(self_mutex);
    if (!self_record) return;
    self_record->cwd = std::move(cwd);
    if (!self_view) return;
    self_view->sequence.fetch_add(1, std::memory_order_acq_rel);
    if (self_record->cwd.size() < sizeof self_view->cwd) copy_text(self_view->cwd, self_record->cwd);
    else self_view->cwd[0] = 0;
    self_view->sequence.fetch_add(1, std::memory_order_release);
}

std::optional<Record> self() {
    std::lock_guard lock(self_mutex);
    return self_record;
}

namespace {

struct Lookup {
    std::optional<Record> record;
    bool exited{};
};

Lookup inspect(std::uint32_t pid) {
    if (!pid) return {std::nullopt, true};
    if (auto own = self(); own && own->pid == pid) return {std::move(own)};
    // Holding the process handle keeps the pid from being reused while the
    // record is read; the record exists only while its publisher runs.
    const auto process = host::process::open(pid);
    if (!process) return {std::nullopt, process.error() == host::Error::not_found};
    const host::OwnedHandle owner(*process);
    const std::array processes{owner.get()};
    const auto ended = host::sync::wait_any(processes, 0);
    if (ended) return {std::nullopt, true};
    if (ended.error() != host::Error::timed_out) return {};
    // A process that has exited is gone, though its handle is signalled only once the host
    // has torn it down (over a minute for a large address space on a loaded machine): a
    // Chrome launch would otherwise take a dying browser for the live owner of its profile.
    // Confirm an early exit on the pinned handle before treating a failed
    // liveness probe as evidence that the session is gone.
    if (!host_running(pid)) return {std::nullopt, static_cast<bool>(host::process::exit_code(owner.get()))};
    const auto object = host::sections::open_existing(object_name(pid), false);
    if (!object) return {};
    const host::OwnedHandle section(*object);
    const auto view = host::sections::map(section.get(), 0, sizeof(Shared), false);
    if (!view) return {};
    auto result = read_shared(*reinterpret_cast<const Shared*>(*view));
    static_cast<void>(host::sections::unmap(*view));
    if (!result || result->pid != pid) return {};
    // An exec'd image is a different host process: it must run too.
    if (result->host_pid != pid && !host_running(result->host_pid)) return {};
    return {std::move(result)};
}

} // namespace

std::optional<Record> lookup(std::uint32_t pid) {
    return inspect(pid).record;
}

std::uint32_t pidversion(std::uint32_t pid) {
    const auto record = lookup(pid);
    return record ? record->pidversion : 0;
}

std::optional<std::uint32_t> terminal_session_generation(std::uint32_t sid) {
    const auto [leader, exited] = inspect(sid);
    // Busy publishers, inaccessible sections and failed host probes cannot
    // prove the leader is gone. A confirmed exit or absent PID can.
    if (exited) return 0;
    if (!leader) return std::nullopt;
    if (leader->sid != sid) return 0;
    // The guest's start time follows it into replacement host processes.
    // Without a timestamp, keep the stricter image lifetime check.
    const auto start = leader->start_seconds * 1'000'000ULL + leader->start_microseconds;
    return start ? generation_of(start ^ (static_cast<std::uint64_t>(sid) << 32)) : leader->pidversion;
}

bool alive(std::uint32_t pid, std::uint32_t version) {
    const auto record = lookup(pid);
    return record && (!version || record->pidversion == version);
}

namespace {

struct Watch {
    std::uint64_t token{};
    std::uint32_t pid{};
    host::Handle process, wait;
    std::function<void(std::uint32_t)> on_exit;
    std::atomic<int> state{0};   // 0 armed, 1 fired, 2 cancelled
    std::uint64_t firing_thread{};
    std::mutex done_mutex;
    std::condition_variable done_signal;
    bool done{};
};

std::mutex watches_mutex;
std::map<std::uint64_t, std::shared_ptr<Watch>> watches;
std::uint64_t next_token{};

void process_ended(void* parameter) {
    auto* raw = static_cast<Watch*>(parameter);
    int armed = 0;
    if (!raw->state.compare_exchange_strong(armed, 1)) return;   // cancelled
    raw->firing_thread = host::process::current_thread_id();
    std::shared_ptr<Watch> keep;
    {
        // Taking the lock also waits for the registration to store `wait`.
        std::lock_guard lock(watches_mutex);
        if (const auto found = watches.find(raw->token); found != watches.end()) { keep = found->second; watches.erase(found); }
    }
    if (!keep) return;
    try { keep->on_exit(keep->pid); } catch (...) {}
    host::sync::unwatch(keep->wait, false);   // non-blocking: we are its callback
    host::close(keep->process);
    { std::lock_guard lock(keep->done_mutex); keep->done = true; }
    keep->done_signal.notify_all();
}

} // namespace

std::uint64_t watch_exit(std::uint32_t pid, std::uint32_t version, std::function<void(std::uint32_t pid)> on_exit) {
    const auto opened = host::process::open(pid);
    const auto process = opened ? *opened : host::Handle{};
    // The record is read while `process` pins the pid.
    const auto record = process ? lookup(pid) : std::nullopt;
    if (!process || !record || (version && record->pidversion != version)) {
        if (process) host::close(process);
        on_exit(pid);
        return 0;
    }
    // After exec in place the guest pid's own host process waits for the new
    // image, so it ends with it: waiting on `pid` is enough.
    auto watch = std::make_shared<Watch>();
    watch->pid = pid; watch->process = process; watch->on_exit = std::move(on_exit);
    std::unique_lock lock(watches_mutex);
    watch->token = ++next_token;
    watches[watch->token] = watch;
    const auto registered = host::sync::watch_once(process, process_ended, watch.get());
    if (!registered) {
        watches.erase(watch->token);
        lock.unlock();
        host::close(process);
        watch->on_exit(pid);
        return 0;
    }
    watch->wait = *registered;
    return watch->token;
}

bool unwatch_exit(std::uint64_t token) {
    std::shared_ptr<Watch> watch;
    {
        std::lock_guard lock(watches_mutex);
        const auto found = watches.find(token);
        if (found == watches.end()) return false;
        watch = found->second;
    }
    int armed = 0;
    if (watch->state.compare_exchange_strong(armed, 2)) {
        { std::lock_guard lock(watches_mutex); watches.erase(token); }
        host::sync::unwatch(watch->wait, true);   // waits for a callback that already started
        host::close(watch->process);
        return true;
    }
    // It fired: wait for the callback to finish (unless this is the callback).
    if (watch->firing_thread != host::process::current_thread_id()) {
        std::unique_lock lock(watch->done_mutex);
        watch->done_signal.wait(lock, [&] { return watch->done; });
    }
    return false;
}

} // namespace alchemy::process_tree
