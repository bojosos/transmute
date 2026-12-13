#include "alchemy/fx/fx_engine.hpp"
#include "fx/host/vm.hpp"

#include <cstdio>
#include <stdexcept>

namespace {
namespace vm = transmute::fx::host::vm;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void replace_last_mapping(transmute::FxEngine& engine) {
    constexpr std::uint64_t granule = 0x10000, size = 2 * granule;
    const auto base = engine.reserve_anywhere(granule + size, 0x4000, false, false);
    const auto start = base + granule;
    // Trim one granule so a release and reacquisition of the rest changes
    // allocation_base. No competing host allocation or timing loop needed.
    engine.unmap_range(base, granule);
    const auto held = [&] {
        vm::RegionInfo info;
        return vm::query(reinterpret_cast<void*>(start), info) && info.allocation_base == base;
    };
    require(held(), "partial munmap dropped the surviving reservation");
    engine.replace_range(start, size, true, true, false);
    require(held(), "MAP_FIXED released the host reservation before replacing its last mapping");
    transmute::GuestMemory& memory = engine;
    memory.write8(start, 0x55);
    memory.write8(start + size - 1, 0xaa);
    engine.replace_range(start, size, true, false, false);
    require(held(), "read-only replacement lost the host reservation");
    require(!memory.read8(start) && !memory.read8(start + size - 1), "replacement retained old bytes");
    const auto mapping = engine.query_region(start);
    require(mapping && mapping->readable && !mapping->writable, "replacement kept old permissions");
    engine.unmap_range(start, size);
    require(engine.is_shared_range_available(base, granule + size), "final munmap retained an empty reservation");
}
} // namespace

int main() {
    try {
        transmute::FxEngine engine(transmute::ExecutionStart{0});
        replace_last_mapping(engine);
        std::puts("Alchemy fx VM ranges passed");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
