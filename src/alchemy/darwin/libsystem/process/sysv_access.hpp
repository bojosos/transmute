#pragma once

#include "alchemy/darwin/kit/export_fill/export_fill.hpp"

#include <algorithm>
#include <cstdint>

namespace alchemy::export_fill::sysv {

// Resolve guest credentials before taking an IPC lock. Resolving a
// provider can enter guest code and the host's account may be different.
struct Credentials { std::uint32_t uid, gid; };
inline Credentials credentials(const Provider& p) {
    return {static_cast<std::uint32_t>(p.call(libsystem_library, "_geteuid", {})),
            static_cast<std::uint32_t>(p.call(libsystem_library, "_getegid", {}))};
}

template<class Record>
void check_access(const Record& record, Credentials caller, std::uint32_t requested) {
    if (!caller.uid) return;
    const bool owner = caller.uid == record.uid || caller.uid == record.cuid;
    if (requested == 010000) { // IPC_M
        if (!owner) throw Errno{eperm};
        return;
    }
    // DarwinServices exposes group 1000 as the sole supplementary group.
    const bool group = caller.gid == record.gid || caller.gid == record.cgid || record.gid == 1000 || record.cgid == 1000;
    const auto granted = record.mode << (owner ? 0 : (group ? 3 : 6));
    if ((granted & requested) != requested) throw Errno{eacces};
}

inline void validate_buffer(const GuestMemory& m, std::uint64_t address, std::uint64_t size, bool output) {
    if (size > UINT64_MAX - address) throw Errno{efault};
    while (size) {
        const auto region = m.query_region(address);
        if (!address || !region || address < region->base || address - region->base >= region->size ||
            !(output ? region->writable : region->readable)) throw Errno{efault};
        const auto count = std::min(size, region->size - (address - region->base));
        address += count;
        size -= count;
    }
}

} // namespace alchemy::export_fill::sysv
