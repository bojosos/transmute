#pragma once

#include "transmute/a64.hpp"

namespace alchemy::signal_frame {

// Darwin arm64. Both trap delivery and a cooperative signal expose this
// layout to handlers. The 56-byte ucontext header is padded for NEON.
inline constexpr std::uint64_t kUcontext = 64, kMcontext = 816, kSiginfo = 104;
inline constexpr std::uint64_t kFrame = (kUcontext + kMcontext + kSiginfo + 15) & ~15ULL;

// Cooperative handlers set active for the lifetime of a nested guest call.
// Fault handlers resume directly on their signal frame, and may leave via
// siglongjmp. Consult the current SP so neither exit path leaves stale state.
inline bool on_alternate_stack(const auto& stack, std::uint64_t sp) {
    return !stack.disabled && (stack.active || (sp > stack.base && sp - stack.base <= stack.size));
}

inline void write(transmute::GuestMemory& m, std::uint64_t frame, const transmute::CpuState& s,
                  std::uint32_t mask, const auto& alternate, bool on_stack) {
    const auto machine = frame + kUcontext;
    m.fill_bytes(frame, 0, kFrame);
    m.write32(frame, on_stack ? 1 : 0); m.write32(frame + 4, mask);
    m.write64(frame + 8, alternate.base); m.write64(frame + 16, alternate.size);
    m.write32(frame + 24, (on_stack ? 1U : 0U) | (alternate.disabled ? 4U : 0U));
    m.write64(frame + 40, kMcontext); m.write64(frame + 48, machine);
    // The exception state at offset 0 stays zero for software signals.
    for (unsigned index = 0; index < 31; ++index) m.write64(machine + 16 + index * 8, s.x[index]);
    m.write64(machine + 264, s.sp); m.write64(machine + 272, s.pc); m.write32(machine + 280, s.nzcv);
    for (unsigned index = 0; index < 32; ++index) {
        m.write64(machine + 288 + index * 16, s.v[index][0]); m.write64(machine + 296 + index * 16, s.v[index][1]);
    }
    m.write32(machine + 800, s.fpsr); m.write32(machine + 804, s.fpcr);
}

} // namespace alchemy::signal_frame
