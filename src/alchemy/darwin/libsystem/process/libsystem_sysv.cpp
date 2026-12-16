#include "alchemy/darwin/kit/export_fill/export_fill.hpp"
#include "alchemy/darwin/libsystem/process/ipc_limits.hpp"
#include "alchemy/darwin/libsystem/process/sysv_access.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <string>
#include <thread>

// System V semaphores (semget, semctl, semop) shared by all Alchemy
// processes of the session. A versioned host mapping holds a fixed table
// of sets, guarded by a named mutex, so semop's all-or-nothing
// operation arrays are atomic across processes. Blocking operations wait by
// re-checking every few milliseconds (no lost wake-ups; latency instead of a
// kernel wait queue) and return EINTR on caught parent signals or exit.
// SEM_UNDO adjustments are applied when this process exits normally.
//
// Divergences from Darwin: at most 128 sets of at most 64 semaphores; the
// table disappears with the last Alchemy process using it (Darwin keeps sets
// until IPC_RMID or reboot). Access checks use the virtual Darwin identity.
namespace alchemy::export_fill {
namespace {

// <sys/ipc.h>, <sys/sem.h>, <sys/errno.h> (Darwin)
constexpr std::uint32_t ipc_creat = 0x200, ipc_excl = 0x400, ipc_nowait = 0x800, sem_undo = 0x1000;
constexpr std::uint32_t ipc_read = 0400, ipc_write = 0200, ipc_modify = 010000, sem_alloc = 01000;
constexpr std::uint32_t ipc_rmid = 0, ipc_set = 1, ipc_stat = 2, getncnt = 3, getpid = 4, getval = 5, getall = 6, getzcnt = 7,
    setval = 8, setall = 9;
constexpr std::uint32_t enoent_value = 2, eexist_value = 17, enospc = 28, erange_value = 34, e2big = 7, efbig = 27, eidrm = 90;
constexpr std::int32_t sem_value_limit = ipc_limits::semaphore_value;
constexpr std::size_t max_sets = ipc_limits::semmni, max_semaphores = ipc_limits::semmsl, max_operations = 32;

struct Semaphore {
    std::int32_t value, pid, ncnt, zcnt;
    std::uint32_t undo_generation;
};
struct Set {
    std::int32_t used, key, sequence, nsems;
    std::uint32_t mode, uid, gid, cuid, cgid;
    std::int64_t otime, ctime;
    Semaphore semaphores[max_semaphores];
};
struct Table { std::uint32_t magic; std::uint32_t pad; Set sets[max_sets]; };
constexpr std::uint32_t table_magic = 0x53595332;   // "SYS2"

std::int64_t now() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

class SharedTable {
public:
    SharedTable() {
        // Named objects of the login session, shared by every Alchemy process.
        if (const auto mutex = host::sync::create_mutex("alchemy.sysv.sem.v2.lock")) mutex_ = *mutex;
        if (const auto mapping = host::sections::open_named("alchemy.sysv.sem.v2", sizeof(Table))) {
            mapping_ = mapping->handle;
            if (const auto view = host::sections::map(mapping_, 0, sizeof(Table), true)) table_ = reinterpret_cast<Table*>(*view);
        }
        if (!mutex_ || !table_) {
            release();
            throw std::runtime_error("Alchemy System V semaphores: the shared table could not be created");
        }
        try {
            Guard guard(*this);
            if (table_->magic != table_magic) { std::memset(table_, 0, sizeof(Table)); table_->magic = table_magic; }
        } catch (...) {
            release();
            throw;
        }
    }
    ~SharedTable() { release(); }
    struct Guard {
        explicit Guard(SharedTable& owner) : owner_(owner) {
            // An abandoned lock (a process died holding it) is still acquired.
            const std::array mutexes{owner_.mutex_};
            if (!host::sync::wait_any(mutexes, std::nullopt)) throw std::runtime_error("Alchemy System V semaphores: lock failed");
        }
        ~Guard() { static_cast<void>(host::sync::unlock_mutex(owner_.mutex_)); }
        SharedTable& owner_;
    };
    Table& table() { return *table_; }

private:
    void release() noexcept {
        if (table_) static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(table_)));
        if (mapping_) host::close(mapping_);
        if (mutex_) host::close(mutex_);
        table_ = nullptr; mapping_ = {}; mutex_ = {};
    }
    host::Handle mutex_, mapping_;
    Table* table_{};
};

std::int32_t identifier(std::size_t index, const Set& set) {
    return (set.sequence << 16) | static_cast<std::int32_t>(index);
}

std::size_t slot(std::int32_t semid) { return static_cast<std::size_t>(semid & 0xffff); }

// The live set named by a semid, or nullptr.
Set* lookup(Table& table, std::int32_t semid) {
    const auto index = slot(semid);
    if (semid < 0 || index >= max_sets) return nullptr;
    auto& set = table.sets[index];
    return set.used && identifier(index, set) == semid ? &set : nullptr;
}

using sysv::credentials;
using sysv::check_access;
using sysv::validate_buffer;

struct State {
    SharedTable shared;
    // Accessed under SharedTable::Guard. An explicit SETVAL/SETALL by
    // any process supersedes earlier SEM_UNDO adjustments for that cell.
    struct Undo { std::uint32_t generation{}; std::int64_t adjustment{}; };
    struct UndoSet {
        std::int32_t id{};
        std::array<Undo, max_semaphores> entries{};
    };
    std::array<std::unique_ptr<UndoSet>, max_sets> undo;

    // At most one record per slot, even if a different process repeatedly
    // removes and recreates the set. Call only after validating the ID.
    UndoSet* prepare_undo(std::int32_t id) {
        auto& current = undo[slot(id)];
        if (!current || current->id != id) {
            current.reset(new (std::nothrow) UndoSet{});
            if (!current) throw Errno{enomem};
            current->id = id;
        }
        return current.get();
    }

    ~State() {
        try {
            SharedTable::Guard guard(shared);
            for (const auto& record : undo) {
                if (!record) continue;
                auto* set = lookup(shared.table(), record->id);
                if (!set) continue;
                for (std::size_t i = 0; i < static_cast<std::size_t>(set->nsems); ++i) {
                    auto& cell = set->semaphores[i];
                    const auto& entry = record->entries[i];
                    if (entry.generation != cell.undo_generation) continue;
                    const auto value = static_cast<std::int64_t>(cell.value) + entry.adjustment;
                    cell.value = static_cast<std::int32_t>(std::clamp<std::int64_t>(value, 0, sem_value_limit));
                }
            }
        } catch (...) {
        }
    }
};

struct WaitCount {
    SharedTable& shared;
    std::int32_t id;
    std::uint16_t number{};
    std::int32_t Semaphore::*counter{};

    void clear(Set& set) noexcept {
        if (counter) --(set.semaphores[number].*counter);
        counter = nullptr;
    }
    ~WaitCount() {
        if (!counter) return;
        // A signal handler can throw, remove the set, or reuse its slot
        // while the caller is outside the lock. Only touch the original ID.
        try {
            SharedTable::Guard guard(shared);
            if (auto* set = lookup(shared.table(), id)) clear(*set);
        } catch (...) {
        }
    }
};

} // namespace

void install_libsystem_sysv(Provider& p) {
    auto& process = p.process();
    std::shared_ptr<State> state;
    try { state = std::make_shared<State>(); }
    catch (const std::exception&) {
        // No shared table: the calls are unavailable (ENOSYS), reported once each.
        auto reported = std::make_shared<std::pair<std::mutex, std::set<std::string>>>();
        for (const auto* name : {"_semget", "_semctl", "_semop"}) {
            p.libsystem(name, [&process, reported, name](CpuState&, GuestMemory&) -> std::uint64_t {
                bool first;
                { std::lock_guard lock(reported->first); first = reported->second.insert(name).second; }
                if (first) {
                    const std::string message = std::string("Alchemy: ") + (name + 1) +
                        " is unsupported (no System V shared memory between Alchemy processes)\n";
                    static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(message.data()), message.size())));
                }
                throw Errno{enosys};
            });
        }
        return;
    }

    // int semget(key_t, int nsems, int semflg)
    p.libsystem("_semget", [p, state](CpuState& s, GuestMemory&) -> std::uint64_t {
        const auto key = static_cast<std::int32_t>(s.x[0]);
        const auto nsems = static_cast<std::int32_t>(s.x[1]);
        const auto flags = static_cast<std::uint32_t>(s.x[2]);
        const auto caller = credentials(p);
        SharedTable::Guard guard(state->shared);
        auto& table = state->shared.table();
        if (key != 0) {
            for (std::size_t index = 0; index < max_sets; ++index) {
                auto& set = table.sets[index];
                if (!set.used || set.key != key) continue;
                check_access(set, caller, flags & 0700);
                if (nsems > set.nsems || nsems < 0) throw Errno{einval};
                if ((flags & ipc_creat) && (flags & ipc_excl)) throw Errno{eexist_value};
                return static_cast<std::uint64_t>(identifier(index, set));
            }
            if (!(flags & ipc_creat)) throw Errno{enoent_value};
        }
        if (nsems <= 0 || nsems > static_cast<std::int32_t>(max_semaphores)) throw Errno{einval};
        for (std::size_t index = 0; index < max_sets; ++index) {
            auto& set = table.sets[index];
            if (set.used) continue;
            const auto sequence = (set.sequence + 1) & 0x7fff;
            std::memset(&set, 0, sizeof(Set));
            set.key = key;
            set.sequence = sequence;
            set.nsems = nsems;
            set.mode = flags & 0777;
            set.uid = set.cuid = caller.uid;
            set.gid = set.cgid = caller.gid;
            set.ctime = now();
            set.used = 1;
            return static_cast<std::uint64_t>(identifier(index, set));
        }
        throw Errno{enospc};
    });

    // int semop(int semid, struct sembuf* sops, size_t nsops)
    // struct sembuf { unsigned short sem_num; short sem_op; short sem_flg; }
    p.libsystem("_semop", [p, state](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto semid = static_cast<std::int32_t>(s.x[0]);
        const auto count = s.x[2];
        const auto caller = credentials(p);
        const auto pid = static_cast<std::int32_t>(p.call(libsystem_library, "_getpid", {}));
        struct Operation { std::uint16_t number; std::int16_t op, flags; };
        std::array<Operation, max_operations> storage{};
        std::span<Operation> operations;
        auto delay = std::chrono::milliseconds(1);
        WaitCount waiting{state->shared, semid};
        for (;;) {
            {
                SharedTable::Guard guard(state->shared);
                auto* set = lookup(state->shared.table(), semid);
                if (!set) throw Errno{waiting.counter ? eidrm : einval};
                if (waiting.counter) {
                    waiting.clear(*set);
                } else {
                    check_access(*set, caller, ipc_write);
                    if (count > max_operations) throw Errno{e2big};
                    validate_buffer(m, s.x[1], count * 6, false);
                    operations = std::span(storage).first(static_cast<std::size_t>(count));
                    for (std::size_t i = 0; i < operations.size(); ++i) {
                        const auto at = s.x[1] + i * 6;
                        operations[i] = {static_cast<std::uint16_t>(m.read8(at) | (m.read8(at + 1) << 8)),
                                         static_cast<std::int16_t>(m.read8(at + 2) | (m.read8(at + 3) << 8)),
                                         static_cast<std::int16_t>(m.read8(at + 4) | (m.read8(at + 5) << 8))};
                    }
                }

                // Later entries see earlier entries in this vector. Stage
                // the whole operation before publishing any value or undo.
                std::array<std::int32_t, max_semaphores> changes{};
                const Operation* blocking = nullptr;
                bool needs_undo = false;
                for (const auto& op : operations) {
                    if (op.number >= set->nsems) throw Errno{efbig};
                    const auto value = set->semaphores[op.number].value + changes[op.number];
                    if ((op.op < 0 && value < -op.op) || (!op.op && value != 0)) {
                        blocking = &op;
                        break;
                    }
                    if (value + op.op > sem_value_limit) throw Errno{erange_value};
                    changes[op.number] += op.op;
                    if ((op.flags & sem_undo) && op.op) needs_undo = true;
                }
                if (!blocking) {
                    // Reserve the one potentially allocating record before
                    // committing any part of the operation.
                    auto* undo = needs_undo ? state->prepare_undo(semid) : nullptr;
                    for (const auto& op : operations) {
                        auto& cell = set->semaphores[op.number];
                        cell.value += op.op;
                        cell.pid = pid;
                        if ((op.flags & sem_undo) && op.op) {
                            auto& entry = undo->entries[op.number];
                            if (entry.generation != cell.undo_generation) entry = {cell.undo_generation, 0};
                            entry.adjustment -= op.op;
                        }
                    }
                    set->otime = now();
                    return 0;
                }
                if (blocking->flags & ipc_nowait) throw Errno{eagain};
                waiting.number = blocking->number;
                waiting.counter = blocking->op < 0 ? &Semaphore::ncnt : &Semaphore::zcnt;
                ++(set->semaphores[waiting.number].*waiting.counter);
            }
            std::this_thread::sleep_for(delay);
            const bool signaled = p.process().poll_wait_signals ? p.process().poll_wait_signals() : p.process().poll_parent_signals();
            if (process_exiting(p.process()) || signaled) throw Errno{eintr};
            delay = std::min(delay * 2, std::chrono::milliseconds(10));
        }
    });

    // int semctl(int semid, int semnum, int cmd, ...): the union semun
    // argument arrives in a variadic stack slot.
    p.libsystem("_semctl", [p, state](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto semid = static_cast<std::int32_t>(s.x[0]);
        const auto number = static_cast<std::int32_t>(s.x[1]);
        const auto command = static_cast<std::uint32_t>(s.x[2]);
        const auto caller = credentials(p);
        const auto pid = command == setval || command == setall
            ? static_cast<std::int32_t>(p.call(libsystem_library, "_getpid", {})) : 0;
        SharedTable::Guard guard(state->shared);
        auto* set = lookup(state->shared.table(), semid);
        if (!set) throw Errno{einval};
        if (command == ipc_rmid || command == ipc_set) check_access(*set, caller, ipc_modify);
        else if (command == setval || command == setall) check_access(*set, caller, ipc_write);
        else if (command >= ipc_stat && command <= getzcnt) check_access(*set, caller, ipc_read);

        // GETVAL, GETPID, GETNCNT, GETZCNT and IPC_RMID have no fourth
        // argument. Their caller need not reserve a stack slot.
        const auto argument = [&] {
            validate_buffer(m, s.sp, 8, false);
            return variadic(s, m, 0);
        };
        const auto semaphore = [&]() -> Semaphore& {
            if (number < 0 || number >= set->nsems) throw Errno{einval};
            return set->semaphores[number];
        };
        const auto assign = [pid](Semaphore& cell, std::int32_t value) {
            cell.value = value;
            cell.pid = pid;
            ++cell.undo_generation;
        };
        constexpr std::size_t semid_ds_size = 72;
        switch (command) {
        case ipc_rmid: {
            std::memset(set->semaphores, 0, sizeof(set->semaphores));
            set->used = 0;
            state->undo[slot(semid)].reset();
            return 0;
        }
        case getval: return static_cast<std::uint64_t>(semaphore().value);
        case getpid: return static_cast<std::uint64_t>(semaphore().pid);
        case getncnt: return static_cast<std::uint64_t>(semaphore().ncnt);
        case getzcnt: return static_cast<std::uint64_t>(semaphore().zcnt);
        case setval: {
            auto& cell = semaphore();
            const auto value = static_cast<std::int32_t>(argument());
            if (value < 0 || value > sem_value_limit) throw Errno{erange_value};
            assign(cell, value);
            return 0;
        }
        case getall: {
            const auto address = argument();
            validate_buffer(m, address, static_cast<std::uint64_t>(set->nsems) * 2, true);
            for (std::int32_t i = 0; i < set->nsems; ++i)
                write16(m, address + static_cast<std::uint64_t>(i) * 2, static_cast<std::uint16_t>(set->semaphores[i].value));
            return 0;
        }
        case setall: {
            const auto address = argument();
            const auto count = static_cast<std::size_t>(set->nsems);
            validate_buffer(m, address, count * 2, false);
            std::array<std::int32_t, max_semaphores> values{};
            for (std::size_t i = 0; i < count; ++i) {
                values[i] = m.read8(address + i * 2) | (m.read8(address + i * 2 + 1) << 8);
                if (values[i] > sem_value_limit) throw Errno{erange_value};
            }
            for (std::size_t i = 0; i < count; ++i) assign(set->semaphores[i], values[i]);
            state->undo[slot(semid)].reset();
            return 0;
        }
        case ipc_stat: {
            // struct semid_ds (Darwin, 4-byte packing): ipc_perm {uid, gid, cuid,
            // cgid, mode u16, seq u16, key}, sem_base, sem_nsems u16, sem_otime,
            // pad, sem_ctime, pad[5].
            const auto address = argument();
            validate_buffer(m, address, semid_ds_size, true);
            std::array<std::uint8_t, semid_ds_size> bytes{};
            const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(bytes.data() + at, &v, 4); };
            const auto put64 = [&](std::size_t at, std::int64_t v) { std::memcpy(bytes.data() + at, &v, 8); };
            put32(0, set->uid); put32(4, set->gid); put32(8, set->cuid); put32(12, set->cgid);
            put32(16, set->mode | sem_alloc | (static_cast<std::uint32_t>(set->sequence) << 16));
            put32(20, static_cast<std::uint32_t>(set->key));
            put32(28, static_cast<std::uint32_t>(set->nsems));
            put64(32, set->otime);
            put64(44, set->ctime);
            m.write_bytes(address, bytes);
            return 0;
        }
        case ipc_set: {
            const auto address = argument();
            validate_buffer(m, address, semid_ds_size, false);
            const auto uid = m.read32(address), gid = m.read32(address + 4);
            const auto mode = m.read32(address + 16) & 0777U;
            set->uid = uid;
            set->gid = gid;
            set->mode = mode;
            set->ctime = now();
            return 0;
        }
        default: throw Errno{einval};
        }
    });
}

} // namespace alchemy::export_fill
