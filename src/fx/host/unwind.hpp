#pragma once

// Host area "unwind": telling the host's unwinder how to walk through
// generated code (docs/FX_HOST_SEAMS.md, "unwind").
//
// The code arena describes its frames with Win64 unwind data: UNWIND_INFO
// blocks inside the arena and RUNTIME_FUNCTION-shaped UnwindEntry records,
// which are part of the Win64 calling convention of generated code
// (stubs.cpp, the translator's frames). The Windows backend installs a
// growable lookup callback directly; the Linux backend translates those
// UNWIND_INFO blocks into DWARF CFI (.eh_frame CIE + FDE records) and
// registers them with __register_frame.

#include "fx/host/host.hpp"

#include <cstddef>
#include <cstdint>

namespace transmute::fx::host {

// Win64 RUNTIME_FUNCTION: [begin, end) and the unwind data, all relative to
// the registered base.
struct UnwindEntry {
    std::uint32_t begin;
    std::uint32_t end;
    std::uint32_t unwind;
};
static_assert(sizeof(UnwindEntry) == 12);

// Returns the entry covering host pc `pc`, or nullptr.
using UnwindLookup = UnwindEntry* (*)(std::uint64_t pc);

// The host unwinder asks `lookup` for every pc in [base, base + size)
// (RtlInstallFunctionTableCallback). False if it could not be registered.
bool register_unwind_lookup(std::uint64_t base, std::uint32_t size, UnwindLookup lookup) noexcept;

// Registers unwind information for code in [base, base + size).
// `precise` lists non-overlapping Win64 UnwindEntry records (offsets relative
// to `base`) whose UNWIND_INFO blocks live in [base, base + size). When
// `generic_unwind` is non-zero, every address in [0, size) not covered by
// `precise` unwinds with the UNWIND_INFO block at `base + generic_unwind`.
//
// On Windows, installs `lookup` with RtlInstallFunctionTableCallback (so
// dynamic ABI frames are also resolved on demand). On Linux, translates the
// Win64 UNWIND_INFO blocks into DWARF .eh_frame CIE + FDE records covering
// `precise` and any gaps (when `generic_unwind` != 0) and registers them with
// __register_frame.
bool register_unwind_table(std::uint64_t base, std::uint32_t size, const UnwindEntry* precise,
                           std::size_t precise_count, std::uint32_t generic_unwind, UnwindLookup lookup) noexcept;

// Removes a table previously registered with register_unwind_table(base, ...).
// False if `base` was not registered or could not be removed.
bool unregister_unwind_table(std::uint64_t base) noexcept;

} // namespace transmute::fx::host
