// Darwin System V shared memory. The registry and data pages are separate
// login-session sections, pinned by each Alchemy process using this root.
// Thus the last shmdt does not discard an unremoved segment, and no guest
// view contains the host registry. The last process closes both sections.
#include "alchemy/darwin/libsystem/services_impl.hpp"

namespace alchemy {
namespace sysv_shm {

constexpr std::uint32_t ipc_create = 01000, ipc_exclusive = 02000, shm_readonly = 010000, shm_round = 020000;
constexpr std::uint32_t ipc_remove = 0, ipc_set = 1, ipc_stat = 2;
constexpr std::uint32_t allocated = 0x0800, removed = 0x0400;
constexpr std::uint64_t max_size = ipc_limits::shmmax, pool_size = ipc_limits::shmall * darwin_arm64_page_size;
constexpr std::size_t max_segments = ipc_limits::shmmni, per_process = ipc_limits::shmseg, max_attachments = 2048;
constexpr std::string_view shm_prefix = "alchemy.sysv.shm.v1.";

std::uint64_t shm_now() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

struct Segment {
    std::uint64_t size, offset, atime, dtime, ctime;
    std::uint32_t key, sequence, mode, uid, gid, cuid, cgid, creator, last;

    void check(const std::array<std::uint32_t, 4>& ids, std::uint32_t rights) const {
        if (!ids[1]) return;
        const bool owner = ids[1] == uid || ids[1] == cuid;
        if (!rights) {
            if (!owner) throw ServiceError{eperm};
            return;
        }
        const bool group = ids[3] == gid || ids[3] == cgid || gid == 1000 || cgid == 1000;
        if (!owner) rights >>= group ? 3 : 6;
        if ((mode & rights) != rights) throw ServiceError{eacces};
    }
};

struct Attachment {
    std::uint64_t start;
    std::uint32_t pid, id;
};

struct Registry {
    std::array<Segment, max_segments> segments;
    std::array<Attachment, max_attachments> attachments;

    std::uint32_t id(const Segment& seg) const {
        return (seg.sequence << 16) | static_cast<std::uint32_t>(&seg - segments.data());
    }
    Segment& lookup(std::uint32_t value, bool inherited = false) {
        const auto index = value & 0xffff;
        if (index >= segments.size()) throw ServiceError{einval};
        auto& seg = segments[index];
        if (!(seg.mode & allocated) || (!inherited && (seg.mode & removed)) || id(seg) != value)
            throw ServiceError{einval};
        return seg;
    }
    std::uint16_t count(std::uint32_t value) const {
        return static_cast<std::uint16_t>(std::count_if(attachments.begin(), attachments.end(),
            [value](const Attachment& item) { return item.pid && item.id == value; }));
    }
    void detach(Attachment& item) {
        const auto value = item.id;
        item.pid = 0;
        auto& seg = lookup(value, true);
        seg.dtime = shm_now();
        if ((seg.mode & removed) && !count(value)) seg.mode = 0;
    }
    // _exit, fatal signals and host termination can skip C++ destruction.
    // Reap only positively dead or reused host process identities.
    void sweep(std::uint64_t birth) {
        const auto self = host::process::current_pid();
        for (auto& item : attachments) {
            if (!item.pid) continue;
            if (item.pid == self) {
                if (item.start != birth) detach(item);
                continue;
            }
            const auto start = host::process::start_id(item.pid);
            if (start ? *start != item.start : start.error() == host::Error::not_found) {
                detach(item);
            } else {
                const auto running = host::process::is_running(item.pid);
                if (running ? !*running : running.error() == host::Error::not_found) detach(item);
            }
        }
    }
    Attachment& reserve() {
        const auto self = host::process::current_pid();
        Attachment* available = nullptr;
        std::size_t used = 0;
        for (auto& item : attachments) {
            if (item.pid == self && ++used >= per_process) throw ServiceError{emfile};
            if (!item.pid && !available) available = &item;
        }
        if (!available) throw ServiceError{enospc};
        return *available;
    }
    // Map one contiguous extent so aliases and fork can use the normal
    // engine section API. Removed, still-attached segments keep their pages.
    std::uint64_t extent(std::uint64_t bytes) const {
        std::uint64_t offset = 0;
        while (offset <= pool_size - bytes) {
            const auto previous = offset;
            for (const auto& seg : segments) {
                if (!(seg.mode & allocated)) continue;
                const auto end = seg.offset + page_round(seg.size);
                if (offset < end && offset + bytes > seg.offset) offset = end;
            }
            if (offset == previous) return offset;
        }
        throw ServiceError{enomem};
    }
};

} // namespace sysv_shm
using namespace sysv_shm;

struct DarwinServices::Impl::SysVSession {
    std::string name;
    host::OwnedHandle gate, records, pages;
    Registry* table{};
    std::uint64_t start{};
    bool replaced{};
    std::mutex publication;

    struct Guard {
        host::Handle mutex;
        explicit Guard(const SysVSession& session) : mutex(session.gate.get()) {
            const std::array handles{mutex};
            if (!host::sync::wait_any(handles, std::nullopt)) throw ServiceError{eio};
        }
        ~Guard() { static_cast<void>(host::sync::unlock_mutex(mutex)); }
    };

    SysVSession() {
        name = std::string(shm_prefix) + std::to_string(dirent_hash(guest_root_mapping().host_generic));
        const auto birth = host::process::start_id();
        const auto lock = host::sync::create_mutex(name + ".lock");
        if (!lock) throw ServiceError{enosys};
        gate.reset(*lock);
        if (!birth) throw ServiceError{enosys};
        start = *birth;
        Guard guard(*this);
        const auto metadata = host::sections::open_named(name + ".registry", sizeof(Registry));
        if (!metadata) throw ServiceError{enosys};
        records.reset(metadata->handle);
        const auto data = host::sections::open_named(name + ".pages", pool_size);
        if (!data) throw ServiceError{enosys};
        pages.reset(data->handle);
        const auto view = host::sections::map(records.get(), 0, sizeof(Registry), true);
        if (!view) throw ServiceError{enosys};
        table = reinterpret_cast<Registry*>(*view);
        if (data->created) std::memset(table, 0, sizeof(Registry));
    }
    ~SysVSession() {
        if (table) static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(table)));
    }
    Registry& active() {
        table->sweep(start);
        return *table;
    }
    void zero(std::uint64_t offset, std::uint64_t bytes) const {
        // The guest page size can be less than the host view granularity.
        const auto view = host::sections::map(pages.get(), 0, static_cast<std::size_t>(offset + bytes), true);
        if (!view) throw ServiceError{enomem};
        std::memset(reinterpret_cast<void*>(*view + offset), 0, static_cast<std::size_t>(bytes));
        static_cast<void>(host::sections::unmap(*view));
    }
};

struct DarwinServices::Impl::SysVAttachment {
    std::shared_ptr<SysVSession> session;
    std::uint64_t base{};
    Attachment* entry{};

    void commit(const std::shared_ptr<SysVSession>& owner, Attachment& slot, std::uint32_t id, std::uint64_t address) {
        session = owner;
        base = address;
        entry = &slot;
        slot.start = owner->start;
        slot.id = id;
        slot.pid = host::process::current_pid();
    }
    ~SysVAttachment() {
        if (!entry) return;
        try {
            SysVSession::Guard guard(*session);
            session->table->detach(*entry);
        } catch (const ServiceError&) {
            // If the host lock is unavailable, process-exit sweeping remains.
        }
    }
};

void DarwinServices::Impl::install_sysv_shm() {
    try { sysv_session = std::make_shared<SysVSession>(); }
    catch (const ServiceError&) { /* A host without shared sections reports ENOSYS at the call. */ }

    // Acquire publication before the services mutex, as shmat does. Only
    // publication remains locked during the actual Mach alias operation.
    // A detach can remove a view but cannot turn another range into SysV.
    if (sysv_session) context.guard_section_alias = [this](std::uint64_t base, std::uint64_t size) {
        std::unique_lock publishing(sysv_session->publication);
        if (!section_mappings.load(std::memory_order_relaxed)) return publishing;
        std::lock_guard lock(mutex);
        auto it = mappings.lower_bound(base);
        if (it != mappings.begin()) --it;
        for (; it != mappings.end() && it->first < base + size; ++it) {
            if (it->first + it->second.size > base && it->second.object.starts_with(shm_prefix)) {
                publishing.unlock();
                break;
            }
        }
        return publishing;
    };

    install("_shmget", [this](auto& s, auto&) -> std::uint64_t {
        const auto key = static_cast<std::uint32_t>(s.x[0]), flags = static_cast<std::uint32_t>(s.x[2]);
        const auto size = s.x[1];
        const auto mode = flags & 0777U;
        if (!sysv_session) throw ServiceError{enosys};
        SysVSession::Guard guard(*sysv_session);
        auto& table = sysv_session->active();
        if (key) {
            for (const auto& seg : table.segments) {
                if (!(seg.mode & allocated) || (seg.mode & removed) || seg.key != key) continue;
                // XNU compares the requested low nine bits directly here.
                if ((seg.mode & mode) != mode) throw ServiceError{eacces};
                if (size > seg.size) throw ServiceError{einval};
                if ((flags & ipc_create) && (flags & ipc_exclusive)) throw ServiceError{eexist};
                return table.id(seg);
            }
            if (!(flags & ipc_create)) throw ServiceError{enoent};
        }
        if (size < ipc_limits::shmmin || size > max_size) throw ServiceError{einval};
        const auto slot = std::find_if(table.segments.begin(), table.segments.end(),
            [](const Segment& seg) { return !(seg.mode & allocated); });
        if (slot == table.segments.end()) throw ServiceError{enospc};
        const auto bytes = page_round(size), offset = table.extent(bytes);
        sysv_session->zero(offset, bytes);
        const auto ids = current_credentials();
        const auto sequence = (slot->sequence + 1U) & 0x7fffU;
        *slot = {};
        slot->sequence = sequence;
        slot->key = key;
        slot->uid = slot->cuid = ids[1];
        slot->gid = slot->cgid = ids[3];
        slot->creator = process_id();
        slot->size = size;
        slot->offset = offset;
        slot->ctime = shm_now();
        slot->mode = mode | allocated;
        return table.id(*slot);
    });

    install("_shmctl", [this](auto& s, auto& m) -> std::uint64_t {
        const auto id = static_cast<std::uint32_t>(s.x[0]), command = static_cast<std::uint32_t>(s.x[1]);
        const auto buffer = s.x[2];
        if (!sysv_session) throw ServiceError{enosys};
        SysVSession::Guard guard(*sysv_session);
        auto& table = sysv_session->active();
        auto& seg = table.lookup(id);
        switch (command) {
        case ipc_stat:
            seg.check(current_credentials(), 0400);
            // LP64 shmid_ds: ipc_perm is 24 bytes, time_t is aligned to
            // four bytes and the reserved pointer at offset 68 stays null.
            validate(m, buffer, 76, true);
            m.fill_bytes(buffer, 0, 76);
            m.write32(buffer, seg.uid); m.write32(buffer + 4, seg.gid);
            m.write32(buffer + 8, seg.cuid); m.write32(buffer + 12, seg.cgid);
            m.write32(buffer + 16, seg.mode | (seg.sequence << 16));
            m.write32(buffer + 20, seg.key);
            m.write64(buffer + 24, seg.size);
            m.write32(buffer + 32, seg.last); m.write32(buffer + 36, seg.creator);
            m.write32(buffer + 40, table.count(id)); // ushort followed by two padding bytes
            m.write64(buffer + 44, seg.atime); m.write64(buffer + 52, seg.dtime); m.write64(buffer + 60, seg.ctime);
            break;
        case ipc_set:
            seg.check(current_credentials(), 0);
            validate(m, buffer, 76, false);
            seg.uid = m.read32(buffer); seg.gid = m.read32(buffer + 4);
            seg.mode = (seg.mode & ~0777U) | (m.read32(buffer + 16) & 0777U);
            seg.ctime = shm_now();
            break;
        case ipc_remove:
            seg.check(current_credentials(), 0);
            seg.key = 0;
            seg.mode = table.count(id) ? seg.mode | removed : 0;
            break;
        default: throw ServiceError{einval};
        }
        return 0;
    });

    install("_shmat", [this](auto& s, auto&) -> std::uint64_t {
        if (fork_child_handles_exit()) {
            notice("shmat requires a separate address space. Use ALCHEMY_FORK_MODE=process");
            throw ServiceError{45}; // ENOTSUP
        }
        if (!sysv_session) throw ServiceError{enosys};
        const auto id = static_cast<std::uint32_t>(s.x[0]), flags = static_cast<std::uint32_t>(s.x[2]);
        const bool writable = !(flags & shm_readonly);
        auto address = s.x[1];
        std::lock_guard publishing(sysv_session->publication);
        std::lock_guard lock(mutex);
        if (sysv_session->replaced) throw ServiceError{enosys};
        SysVSession::Guard guard(*sysv_session);
        auto& table = sysv_session->active();
        auto& seg = table.lookup(id);
        seg.check(current_credentials(), writable ? 0600 : 0400);
        auto& slot = table.reserve();
        const auto bytes = page_round(seg.size);
        if (address) {
            if (flags & shm_round) address &= ~(darwin_arm64_page_size - 1);
            if (address % darwin_arm64_page_size) throw ServiceError{einval};
            if (address < 0x100000000ULL || address > UINT64_MAX - bytes) throw ServiceError{enomem};
        }
        const auto attachment = std::make_shared<SysVAttachment>();
        Mapping view{bytes, false, true, writable, sysv_session->name + "." + std::to_string(id),
                     seg.offset, bytes, attachment};
        std::optional<std::uint64_t> mapped;
        try {
            mapped = engine_map_section(context.main_engine(), address, bytes,
                reinterpret_cast<void*>(sysv_session->pages.get().value), seg.offset, bytes, writable, true, writable);
        } catch (const std::exception&) { throw ServiceError{enomem}; }
        if (!mapped) throw ServiceError{enosys};
        try {
            if ((address && *mapped != address) || !mappings.emplace(*mapped, std::move(view)).second)
                throw ServiceError{enomem};
        } catch (...) {
            context.main_engine().unmap_memory(*mapped);
            throw;
        }
        attachment->commit(sysv_session, slot, id, *mapped);
        section_mappings.fetch_add(1);
        seg.last = process_id();
        seg.atime = shm_now();
        return *mapped;
    });

    install("_shmdt", [this](auto& s, auto&) -> std::uint64_t {
        if (fork_child_handles_exit()) {
            notice("shmdt requires a separate address space. Use ALCHEMY_FORK_MODE=process");
            throw ServiceError{45};
        }
        std::lock_guard lock(mutex);
        const auto first = std::find_if(mappings.begin(), mappings.end(), [&](const auto& pair) {
            return pair.second.sysv && pair.second.sysv->base == s.x[0];
        });
        if (first == mappings.end()) throw ServiceError{einval};
        const auto attachment = first->second.sysv;
        for (auto it = first; it != mappings.end();) {
            if (it->second.sysv != attachment) { ++it; continue; }
            context.main_engine().unmap_memory(it->first);
            it = mappings.erase(it);
            section_mappings.fetch_sub(1);
        }
        return 0;
    });
}

// The fork stream already carries each mapping's section, name and offset.
// Inherit a logical attachment once, even if munmap split the parent's view.
// This also applies after IPC_RMID. Fork is not a new shmat and does not
// change the last attach time, last PID or access rights.
void DarwinServices::Impl::restore_sysv_attachment(host::Handle section, std::uint64_t address, Mapping& mapping) {
    if (!mapping.object.starts_with(shm_prefix)) return;
    try {
        if (!sysv_session || !host::sections::same(section, sysv_session->pages.get())) throw ServiceError{einval};
        const auto prefix = sysv_session->name + ".";
        if (!mapping.object.starts_with(prefix)) throw ServiceError{einval};
        std::uint32_t id{};
        const auto* end = mapping.object.data() + mapping.object.size();
        const auto parsed = std::from_chars(mapping.object.data() + prefix.size(), end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end) throw ServiceError{einval};
        SysVSession::Guard guard(*sysv_session);
        auto& table = sysv_session->active();
        const auto& seg = table.lookup(id, true);
        const auto delta = mapping.file_offset - seg.offset;
        const auto bytes = page_round(seg.size);
        if (delta >= bytes || address < delta || mapping.size > bytes - delta || mapping.view != mapping.size)
            throw ServiceError{einval};
        const auto base = address - delta;
        for (const auto& item : mappings) {
            const auto& other = item.second.sysv;
            if (other && other->base == base && other->entry->id == id) {
                mapping.sysv = other;
                return;
            }
        }
        auto& slot = table.reserve();
        mapping.sysv = std::make_shared<SysVAttachment>();
        mapping.sysv->commit(sysv_session, slot, id, base);
    } catch (const ServiceError&) {
        throw std::runtime_error("fork child could not restore a System V shared memory attachment");
    }
}

void DarwinServices::Impl::detach_sysv_for_exec() {
    if (!sysv_session) return;
    std::lock_guard lock(mutex);
    sysv_session->replaced = true;
    for (auto& item : mappings) item.second.sysv.reset();
}

} // namespace alchemy
