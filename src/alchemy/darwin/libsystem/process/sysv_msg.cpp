#include "alchemy/darwin/libsystem/process/sysv_access.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>

namespace alchemy::export_fill {
namespace {

// Darwin's default System V queue limits. The shared table has no host
// pointers. Queue IDs combine a 15-bit incarnation with the slot index.
constexpr std::uint32_t ipc_create = 01000, ipc_exclusive = 02000, ipc_nowait = 04000, msg_noerror = 010000;
constexpr std::uint32_t ipc_remove = 0, ipc_set = 1, ipc_stat = 2;
constexpr std::uint32_t queue_bytes = 2048, segment_bytes = 8, total_segments = 2048;
constexpr std::uint32_t too_big = 7, removed = 90, no_message = 91;
constexpr std::uint64_t control_size = 116;

struct Queue {
    std::uint32_t id, key, mode, uid, gid, cuid, cgid;
    std::uint32_t limit, sender, receiver;
    std::uint64_t sent, received, changed;
};

struct Message {
    std::uint32_t queue, size;
    std::uint64_t order, type;
    std::array<std::uint8_t, queue_bytes> data;
};

struct Table {
    std::array<Queue, 40> queues;
    std::array<Message, 40> messages;
    std::uint64_t order;
    std::uint32_t sequence;

    Queue* lookup(std::uint32_t id) {
        const auto index = id & 0xffffU;
        return id && index < queues.size() && queues[index].id == id ? &queues[index] : nullptr;
    }

    Queue& require(std::uint32_t id, bool waited = false) {
        if (auto* queue = lookup(id)) return *queue;
        throw Errno{waited ? removed : einval};
    }

    // A sender publishes the ID only after copying the entire payload.
    // Derive occupancy from those IDs so even an abandoned lock cannot
    // leave a partial message or a leaked space reservation.
    struct Usage {
        std::uint32_t bytes{}, count{}, segments{};
        Message* free{};
    };
    Usage usage(std::uint32_t id) {
        Usage result;
        for (auto& message : messages) {
            if (!lookup(message.queue)) {
                message.queue = 0;
                if (!result.free) result.free = &message;
                continue;
            }
            if (message.size > queue_bytes) throw Errno{eio};
            result.segments += (message.size + segment_bytes - 1) / segment_bytes;
            if (message.queue == id) {
                result.bytes += message.size;
                ++result.count;
            }
        }
        return result;
    }

    Message* select(std::uint32_t id, std::int64_t type) {
        Message* first{};
        for (auto& message : messages) {
            if (message.queue != id) continue;
            // XNU scans in queue order, taking the first eligible entry
            // for a negative upper bound. Unsigned subtraction handles LONG_MIN.
            if (type > 0 && message.type != static_cast<std::uint64_t>(type)) continue;
            if (type < 0 && message.type > 0ULL - static_cast<std::uint64_t>(type)) continue;
            if (!first || message.order < first->order) first = &message;
        }
        return first;
    }
};

static_assert(sizeof(Queue) == 64 && sizeof(Message) == 2072 && std::atomic_ref<std::uint32_t>::is_always_lock_free);

struct Session {
    host::OwnedHandle mutex, mapping;
    Table* table{};
    std::uint32_t unavailable{enosys};

    Session() {
        const auto lock = host::sync::create_mutex("alchemy.sysv.msg.v1.lock");
        if (!lock) { unavailable = libsystem::darwin_errno(lock.error()); return; }
        mutex.reset(*lock);
        const auto shared = host::sections::open_named("alchemy.sysv.msg.v1.table", sizeof(Table));
        if (!shared) { unavailable = libsystem::darwin_errno(shared.error()); return; }
        mapping.reset(shared->handle);
        const auto view = host::sections::map(mapping.get(), 0, sizeof(Table), true);
        if (!view) { unavailable = libsystem::darwin_errno(view.error()); return; }
        table = reinterpret_cast<Table*>(*view);
    }
    ~Session() {
        if (table) static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(table)));
    }

    struct Guard {
        host::Handle lock;
        explicit Guard(const Session& session) : lock(session.mutex.get()) {
            if (!session.table) throw Errno{session.unavailable};
            const std::array locks{lock};
            const auto result = host::sync::wait_any(locks, std::nullopt);
            if (!result) throw Errno{libsystem::darwin_errno(result.error())};
        }
        ~Guard() { static_cast<void>(host::sync::unlock_mutex(lock)); }
    };
};

std::uint64_t timestamp() {
    const auto elapsed = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
}

void status(GuestMemory& m, std::uint64_t address, const Queue& q, const Table::Usage& usage) {
    // LP64 msqid_ds is packed to four bytes. Reserved words and the
    // kernel-only links are zero, including the padding between timestamps.
    sysv::validate_buffer(m, address, control_size, true);
    m.fill_bytes(address, 0, control_size);
    m.write32(address, q.uid);
    m.write32(address + 4, q.gid);
    m.write32(address + 8, q.cuid);
    m.write32(address + 12, q.cgid);
    m.write32(address + 16, q.mode | (q.id & 0xffff0000U));
    m.write32(address + 20, q.key);
    m.write64(address + 32, usage.bytes);
    m.write64(address + 40, usage.count);
    m.write64(address + 48, q.limit);
    m.write32(address + 56, q.sender);
    m.write32(address + 60, q.receiver);
    m.write64(address + 64, q.sent);
    m.write64(address + 76, q.received);
    m.write64(address + 88, q.changed);
}

// The provider has no locks when it enters a signal handler. Recheck
// queue identity on every wake, including after removal and slot reuse.
void wait_slice(ProcessContext& process) {
    const bool signaled = process.poll_wait_signals ? process.poll_wait_signals() : process.poll_parent_signals();
    if (process_exiting(process) || signaled) throw Errno{eintr};
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

} // namespace

void install_libsystem_messages(Provider& p) {
    auto session = std::make_shared<Session>();
    p.libsystem("_msgget", [p, session](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto key = static_cast<std::uint32_t>(s.x[0]);
        const auto flags = static_cast<std::uint32_t>(s.x[1]);
        const auto caller = sysv::credentials(p);
        Session::Guard guard(*session);
        auto& table = *session->table;
        if (key) {
            for (const auto& queue : table.queues) {
                if (!queue.id || queue.key != key) continue;
                sysv::check_access(queue, caller, flags & 0700);
                if ((flags & ipc_create) && (flags & ipc_exclusive)) throw Errno{eexist};
                return queue.id;
            }
            if (!(flags & ipc_create)) throw Errno{enoent};
        }
        for (std::uint32_t index = 0; index < table.queues.size(); ++index) {
            auto& queue = table.queues[index];
            if (queue.id) continue;
            // Reclaim messages if a process died in the middle of removal.
            for (auto& message : table.messages) {
                if ((message.queue & 0xffffU) == index) message.queue = 0;
            }
            table.sequence = table.sequence % 0x7fffU + 1;
            const auto id = (table.sequence << 16) | index;
            queue = {};
            queue.key = key;
            queue.mode = flags & 0777U;
            queue.uid = queue.cuid = caller.uid;
            queue.gid = queue.cgid = caller.gid;
            queue.limit = queue_bytes;
            queue.changed = timestamp();
            std::atomic_ref(queue.id).store(id, std::memory_order_release);
            return id;
        }
        throw Errno{libsystem::darwin::enospc};
    });

    p.libsystem("_msgctl", [p, session](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto id = static_cast<std::uint32_t>(s.x[0]);
        const auto caller = sysv::credentials(p);
        Session::Guard guard(*session);
        auto& table = *session->table;
        auto& queue = table.require(id);
        const auto address = s.x[2];
        switch (static_cast<std::uint32_t>(s.x[1])) {
        case ipc_remove:
            sysv::check_access(queue, caller, 010000);
            std::atomic_ref(queue.id).store(0, std::memory_order_release);
            for (auto& message : table.messages)
                if (message.queue == id) message.queue = 0;
            return 0;
        case ipc_set: {
            sysv::check_access(queue, caller, 010000);
            sysv::validate_buffer(m, address, control_size, false);
            const auto limit = m.read64(address + 48);
            if (limit > queue.limit && caller.uid) throw Errno{eperm};
            if (!limit) throw Errno{einval};
            const auto uid = m.read32(address), gid = m.read32(address + 4), mode = m.read32(address + 16);
            queue.uid = uid;
            queue.gid = gid;
            queue.mode = mode & 0777U;
            queue.limit = static_cast<std::uint32_t>(std::min<std::uint64_t>(limit, queue_bytes));
            queue.changed = timestamp();
            return 0;
        }
        case ipc_stat:
            sysv::check_access(queue, caller, 0400);
            status(m, address, queue, table.usage(id));
            return 0;
        default: throw Errno{einval};
        }
    });

    p.libsystem("_msgsnd", [p, session](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto id = static_cast<std::uint32_t>(s.x[0]);
        const auto size = s.x[2];
        const auto caller = sysv::credentials(p);
        const auto pid = static_cast<std::uint32_t>(p.call(libsystem_library, "_getpid", {}));
        for (bool waited = false;; waited = true) {
            {
                Session::Guard guard(*session);
                auto& table = *session->table;
                auto& queue = table.require(id, waited);
                sysv::check_access(queue, caller, 0200);
                if (size > queue.limit || size > queue_bytes) throw Errno{einval};
                const auto usage = table.usage(id);
                if (usage.free && usage.bytes + size <= queue.limit &&
                    usage.segments + (size + segment_bytes - 1) / segment_bytes <= total_segments) {
                    sysv::validate_buffer(m, s.x[1], 8 + size, false);
                    const auto type = m.read64(s.x[1]);
                    if (!type || type > INT64_MAX) throw Errno{einval};
                    if (table.order == UINT64_MAX) throw Errno{eoverflow};
                    auto& message = *usage.free;
                    if (size) m.read_bytes(s.x[1] + 8, std::span(message.data).first(static_cast<std::size_t>(size)));
                    message.size = static_cast<std::uint32_t>(size);
                    message.type = type;
                    message.order = ++table.order;
                    std::atomic_ref(message.queue).store(id, std::memory_order_release);
                    queue.sender = pid;
                    queue.sent = timestamp();
                    return 0;
                }
                if (s.x[3] & ipc_nowait) throw Errno{eagain};
            }
            wait_slice(p.process());
        }
    });

    p.libsystem("_msgrcv", [p, session](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto id = static_cast<std::uint32_t>(s.x[0]);
        const auto type = static_cast<std::int64_t>(s.x[3]);
        const auto caller = sysv::credentials(p);
        const auto pid = static_cast<std::uint32_t>(p.call(libsystem_library, "_getpid", {}));
        for (bool waited = false;; waited = true) {
            {
                Session::Guard guard(*session);
                auto& table = *session->table;
                auto& queue = table.require(id, waited);
                sysv::check_access(queue, caller, 0400);
                if (auto* message = table.select(id, type)) {
                    if (message->size > queue_bytes) throw Errno{eio};
                    if (message->size > s.x[2] && !(s.x[4] & msg_noerror)) throw Errno{too_big};
                    const auto size = std::min<std::uint64_t>(message->size, s.x[2]);
                    sysv::validate_buffer(m, s.x[1], 8 + size, true);
                    m.write64(s.x[1], message->type);
                    if (size) m.write_bytes(s.x[1] + 8, std::span(message->data).first(static_cast<std::size_t>(size)));
                    std::atomic_ref(message->queue).store(0, std::memory_order_release);
                    queue.receiver = pid;
                    queue.received = timestamp();
                    return size;
                }
                if (s.x[4] & ipc_nowait) throw Errno{no_message};
            }
            wait_slice(p.process());
        }
    });
}

} // namespace alchemy::export_fill
