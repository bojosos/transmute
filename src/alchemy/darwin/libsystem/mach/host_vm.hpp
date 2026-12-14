#pragma once

#include "alchemy/darwin_services.hpp"
#include "alchemy/host/system.hpp"

#include <algorithm>
#include <cstdint>

namespace alchemy {

// The guest VM model accounts for unallocated and in-use pages. The host
// does not provide a Darwin breakdown into inactive, wired and cached pages.
struct DarwinVmPages { std::uint32_t free{}, active{}; };

inline DarwinVmPages darwin_vm_pages() {
    const auto memory = host::system::memory();
    if (!memory) return {};
    const auto pages = [](std::uint64_t bytes) {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes / darwin_arm64_page_size, UINT32_MAX));
    };
    const auto available = std::min(memory->physical, memory->available);
    return {pages(available), pages(memory->physical - available)};
}

} // namespace alchemy
