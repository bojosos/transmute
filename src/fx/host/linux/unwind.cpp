// linux backend of fx/host/unwind.hpp.
//
// Generated code keeps the Win64 calling convention (FX_GENERATED_ABI / ms_abi
// on the C++ boundary) and describes its frames with Win64 UNWIND_INFO blocks
// inside the code arena (stubs.cpp: enter, host_call_bridge, and the generic
// enter-frame descriptor used for all translated code and other stubs). On
// Linux there is no PE ABI thunk generator (pe_absent.cpp: abi_code_frame is
// always false), so Mach-O guests are covered statically by precise stub
// entries plus the generic entry across the rest of the arena.
//
// register_unwind_table translates those Win64 UNWIND_INFO blocks into a
// null-terminated DWARF .eh_frame section (one CIE with DW_EH_PE_absptr 64-bit
// absolute address ranges so .eh_frame may live anywhere in memory relative to
// the 1 GiB arena, plus one FDE per precise entry and per gap when
// generic_unwind != 0) and registers it with libgcc_s via __register_frame.

#include "fx/host/unwind.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

extern "C" {
void __register_frame(const void* begin);
void __deregister_frame(const void* begin);
}

namespace transmute::fx::host {
namespace {

// Win64 UNWIND_OP_CODES (Microsoft x64 exception handling specification).
enum : std::uint8_t {
    kUwopPushNonvol = 0,
    kUwopAllocLarge = 1,
    kUwopAllocSmall = 2,
    kUwopSetFpreg = 3,
    kUwopSaveNonvol = 4,
    kUwopSaveNonvolFar = 5,
    kUwopEpilog = 6,
    kUwopSpareCode = 7,
    kUwopSaveXmm128 = 8,
    kUwopSaveXmm128Far = 9,
};

constexpr std::uint8_t kUnwFlagChainInfo = 0x04;

// DWARF Call Frame Instructions and pointer encodings (AMD64 SysV ABI / LSB).
constexpr std::uint8_t kDwCfaNop = 0x00;
constexpr std::uint8_t kDwCfaAdvanceLoc1 = 0x02;
constexpr std::uint8_t kDwCfaAdvanceLoc2 = 0x03;
constexpr std::uint8_t kDwCfaAdvanceLoc4 = 0x04;
constexpr std::uint8_t kDwCfaOffsetExtended = 0x05;
constexpr std::uint8_t kDwCfaDefCfa = 0x0c;
constexpr std::uint8_t kDwCfaDefCfaOffset = 0x0e;
constexpr std::uint8_t kDwCfaOffsetExtendedSf = 0x11;
constexpr std::uint8_t kDwCfaAdvanceLocBase = 0x40;
constexpr std::uint8_t kDwCfaOffsetBase = 0x80;
constexpr std::uint8_t kDwEhPeAbsPtr = 0x00;

constexpr std::uint8_t kDwarfRsp = 7;
constexpr std::uint8_t kDwarfRip = 16;
constexpr std::uint8_t kDwarfXmm0 = 17;

// Win64 UNWIND_CODE / x86-64 hardware GPR id -> x86-64 DWARF register number:
// x64:   0=rax, 1=rcx, 2=rdx, 3=rbx, 4=rsp, 5=rbp, 6=rsi, 7=rdi, 8..15=r8..r15
// DWARF: 0=rax, 1=rdx, 2=rcx, 3=rbx, 4=rsi, 5=rdi, 6=rbp, 7=rsp, 8..15=r8..r15
constexpr std::uint8_t kWin64ToDwarfGpr[16] = {
    0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15,
};

struct ByteWriter {
    std::vector<std::uint8_t> bytes;

    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) {
        u8(static_cast<std::uint8_t>(v));
        u8(static_cast<std::uint8_t>(v >> 8));
    }
    void u32(std::uint32_t v) {
        for (unsigned i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u64(std::uint64_t v) {
        for (unsigned i = 0; i < 8; ++i) u8(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void patch_u32(std::size_t at, std::uint32_t v) {
        for (unsigned i = 0; i < 4; ++i) bytes[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
    void uleb128(std::uint64_t v) {
        do {
            std::uint8_t b = static_cast<std::uint8_t>(v & 0x7fu);
            v >>= 7;
            if (v != 0) b |= 0x80u;
            u8(b);
        } while (v != 0);
    }
    void sleb128(std::int64_t v) {
        bool more = true;
        while (more) {
            std::uint8_t b = static_cast<std::uint8_t>(v & 0x7f);
            v >>= 7;
            const bool sign = (b & 0x40u) != 0;
            if ((v == 0 && !sign) || (v == -1 && sign)) more = false;
            else b |= 0x80u;
            u8(b);
        }
    }
};

struct ParsedOp {
    std::uint8_t offset;
    std::uint8_t op;
    std::uint8_t info;
    std::uint32_t extra;
};

void emit_advance_loc(ByteWriter& w, std::uint32_t delta) {
    if (delta == 0) return;
    if (delta <= 63) {
        w.u8(static_cast<std::uint8_t>(kDwCfaAdvanceLocBase | delta));
    } else if (delta <= 0xffu) {
        w.u8(kDwCfaAdvanceLoc1);
        w.u8(static_cast<std::uint8_t>(delta));
    } else if (delta <= 0xffffu) {
        w.u8(kDwCfaAdvanceLoc2);
        w.u16(static_cast<std::uint16_t>(delta));
    } else {
        w.u8(kDwCfaAdvanceLoc4);
        w.u32(delta);
    }
}

bool emit_cfi_offset(ByteWriter& w, std::uint8_t dwarf_reg, std::int64_t cfa_signed_offset) {
    if (cfa_signed_offset % 8 != 0) return false;
    if (cfa_signed_offset <= 0) {
        const auto factored = static_cast<std::uint64_t>((-cfa_signed_offset) / 8);
        if (dwarf_reg < 64) {
            w.u8(static_cast<std::uint8_t>(kDwCfaOffsetBase | dwarf_reg));
            w.uleb128(factored);
        } else {
            w.u8(kDwCfaOffsetExtended);
            w.uleb128(dwarf_reg);
            w.uleb128(factored);
        }
    } else {
        // Data alignment factor is -8, so positive CFA offsets have negative factored values.
        const auto factored = -(cfa_signed_offset / 8);
        w.u8(kDwCfaOffsetExtendedSf);
        w.uleb128(dwarf_reg);
        w.sleb128(factored);
    }
    return true;
}

void emit_cie(ByteWriter& w) {
    const std::size_t start = w.bytes.size();
    w.u32(0);                                        // length placeholder
    w.u32(0);                                        // CIE_id = 0 in .eh_frame
    w.u8(1);                                         // version 1
    w.u8('z');
    w.u8('R');
    w.u8(0);                                         // augmentation "zR"
    w.uleb128(1);                                    // code alignment factor = 1
    w.sleb128(-8);                                   // data alignment factor = -8
    w.u8(kDwarfRip);                                 // return address column = rip (16)
    w.uleb128(1);                                    // augmentation data length = 1
    w.u8(kDwEhPeAbsPtr);                             // FDE encoding: 64-bit absolute pc_begin & pc_range
    // Initial state at function entry: CFA = rsp + 8, rip saved at CFA - 8.
    w.u8(kDwCfaDefCfa);
    w.uleb128(kDwarfRsp);
    w.uleb128(8);
    w.u8(static_cast<std::uint8_t>(kDwCfaOffsetBase | kDwarfRip));
    w.uleb128(1);
    while ((w.bytes.size() - start) % 8 != 0) w.u8(kDwCfaNop);
    w.patch_u32(start, static_cast<std::uint32_t>((w.bytes.size() - start) - 4));
}

bool emit_fde(ByteWriter& w, std::size_t cie_offset, std::uint64_t base, std::uint32_t size,
              std::uint32_t range_begin, std::uint32_t range_end, std::uint32_t unwind_rva) {
    if (range_begin >= range_end || range_end > size) return false;
    if (unwind_rva > size || size - unwind_rva < 4) return false;

    const auto* info = reinterpret_cast<const std::uint8_t*>(base + unwind_rva);
    const std::uint8_t version = info[0] & 0x07u;
    const std::uint8_t flags = info[0] >> 3;
    if ((version != 1 && version != 2) || (flags & kUnwFlagChainInfo) != 0) return false;

    const std::uint8_t code_count = info[2];
    const std::size_t needed = 4 + 2 * std::size_t{code_count};
    if (size - unwind_rva < needed) return false;

    const std::uint8_t frame_reg = info[3] & 0x0fu;
    const std::uint32_t frame_off = static_cast<std::uint32_t>(info[3] >> 4) * 16u;

    const auto slot = [&](std::size_t index) -> std::uint16_t {
        return static_cast<std::uint16_t>(info[4 + 2 * index]) |
               static_cast<std::uint16_t>(static_cast<std::uint16_t>(info[4 + 2 * index + 1]) << 8);
    };

    std::vector<ParsedOp> ops;
    ops.reserve(code_count);
    for (std::size_t i = 0; i < code_count;) {
        const std::uint16_t word = slot(i);
        const std::uint8_t off = static_cast<std::uint8_t>(word & 0xffu);
        const std::uint8_t op = static_cast<std::uint8_t>((word >> 8) & 0x0fu);
        const std::uint8_t op_info = static_cast<std::uint8_t>((word >> 12) & 0x0fu);
        std::uint32_t extra = 0;
        std::size_t step = 1;
        switch (op) {
        case kUwopPushNonvol:
        case kUwopAllocSmall:
        case kUwopSetFpreg:
        case kUwopEpilog:
            step = 1;
            break;
        case kUwopAllocLarge:
            if (op_info == 0) {
                if (i + 1 >= code_count) return false;
                extra = static_cast<std::uint32_t>(slot(i + 1)) * 8u;
                step = 2;
            } else if (op_info == 1) {
                if (i + 2 >= code_count) return false;
                extra = static_cast<std::uint32_t>(slot(i + 1)) |
                        (static_cast<std::uint32_t>(slot(i + 2)) << 16);
                step = 3;
            } else {
                return false;
            }
            break;
        case kUwopSaveNonvol:
            if (i + 1 >= code_count) return false;
            extra = static_cast<std::uint32_t>(slot(i + 1)) * 8u;
            step = 2;
            break;
        case kUwopSaveNonvolFar:
            if (i + 2 >= code_count) return false;
            extra = static_cast<std::uint32_t>(slot(i + 1)) |
                    (static_cast<std::uint32_t>(slot(i + 2)) << 16);
            step = 3;
            break;
        case kUwopSpareCode:
            if (i + 1 >= code_count) return false;
            step = 2;
            break;
        case kUwopSaveXmm128:
            if (i + 1 >= code_count) return false;
            extra = static_cast<std::uint32_t>(slot(i + 1)) * 16u;
            step = 2;
            break;
        case kUwopSaveXmm128Far:
            if (i + 2 >= code_count) return false;
            extra = static_cast<std::uint32_t>(slot(i + 1)) |
                    (static_cast<std::uint32_t>(slot(i + 2)) << 16);
            step = 3;
            break;
        default:
            return false;
        }
        ops.push_back({off, op, op_info, extra});
        i += step;
    }

    const std::size_t fde_start = w.bytes.size();
    w.u32(0);                                                       // length placeholder
    const std::size_t cie_ptr_pos = w.bytes.size();
    w.u32(static_cast<std::uint32_t>(cie_ptr_pos - cie_offset));    // .eh_frame backward CIE pointer
    w.u64(base + range_begin);
    w.u64(static_cast<std::uint64_t>(range_end - range_begin));
    w.uleb128(0);                                                   // augmentation data length = 0

    // Win64 stores UNWIND_CODEs in reverse prolog order; walk backwards to emit
    // DWARF CFI in chronological prolog execution order.
    std::uint64_t cfa_offset = 8;
    std::uint32_t cur_loc = 0;
    bool cfa_dirty = false;
    bool fp_active = false;
    std::uint64_t fp_base_cfa_offset = 0;

    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        if (it->offset < cur_loc) return false;
        if (it->offset > cur_loc) {
            if (cfa_dirty) {
                w.u8(kDwCfaDefCfaOffset);
                w.uleb128(cfa_offset);
                cfa_dirty = false;
            }
            emit_advance_loc(w, it->offset - cur_loc);
            cur_loc = it->offset;
        }
        switch (it->op) {
        case kUwopPushNonvol:
            cfa_offset += 8;
            if (!fp_active) cfa_dirty = true;
            if (!emit_cfi_offset(w, kWin64ToDwarfGpr[it->info & 15u], -static_cast<std::int64_t>(cfa_offset)))
                return false;
            break;
        case kUwopAllocSmall:
            cfa_offset += (static_cast<std::uint64_t>(it->info) + 1u) * 8u;
            if (!fp_active) cfa_dirty = true;
            break;
        case kUwopAllocLarge:
            cfa_offset += it->extra;
            if (!fp_active) cfa_dirty = true;
            break;
        case kUwopSetFpreg:
            if (frame_reg == 0 || frame_reg >= 16 || cfa_offset < frame_off) return false;
            fp_active = true;
            fp_base_cfa_offset = cfa_offset - frame_off;
            cfa_dirty = false;
            w.u8(kDwCfaDefCfa);
            w.uleb128(kWin64ToDwarfGpr[frame_reg]);
            w.uleb128(fp_base_cfa_offset);
            break;
        case kUwopSaveNonvol:
        case kUwopSaveNonvolFar: {
            const std::uint64_t base_off = fp_active ? (fp_base_cfa_offset + frame_off) : cfa_offset;
            const std::int64_t signed_off = static_cast<std::int64_t>(it->extra) - static_cast<std::int64_t>(base_off);
            if (!emit_cfi_offset(w, kWin64ToDwarfGpr[it->info & 15u], signed_off)) return false;
            break;
        }
        case kUwopSaveXmm128:
        case kUwopSaveXmm128Far: {
            const std::uint64_t base_off = fp_active ? (fp_base_cfa_offset + frame_off) : cfa_offset;
            const std::int64_t signed_off = static_cast<std::int64_t>(it->extra) - static_cast<std::int64_t>(base_off);
            if (!emit_cfi_offset(w, static_cast<std::uint8_t>(kDwarfXmm0 + (it->info & 15u)), signed_off)) return false;
            break;
        }
        case kUwopEpilog:
        case kUwopSpareCode:
            break;
        default:
            return false;
        }
    }

    if (cfa_dirty) {
        w.u8(kDwCfaDefCfaOffset);
        w.uleb128(cfa_offset);
    }

    while ((w.bytes.size() - fde_start) % 8 != 0) w.u8(kDwCfaNop);
    w.patch_u32(fde_start, static_cast<std::uint32_t>((w.bytes.size() - fde_start) - 4));
    return true;
}

struct RegisteredTable {
    std::uint64_t base;
    std::vector<std::uint8_t> eh_frame;
};

struct Registry {
    std::mutex lock;
    std::vector<std::unique_ptr<RegisteredTable>> tables;
};

// Never destroyed at process exit so global destructors can still unwind through
// registered code frames.
Registry& registry() {
    static auto* instance = new Registry;
    return *instance;
}

} // namespace

bool register_unwind_lookup(std::uint64_t, std::uint32_t, UnwindLookup) noexcept {
    // Dynamic lookup callbacks are a Win64 RtlInstallFunctionTableCallback seam;
    // Linux unwind registration uses register_unwind_table with static .eh_frame FDEs.
    return true;
}

bool register_unwind_table(std::uint64_t base, std::uint32_t size, const UnwindEntry* precise,
                           std::size_t precise_count, std::uint32_t generic_unwind, UnwindLookup) noexcept {
    if (base == 0 || size == 0 || base > UINT64_MAX - size) return false;
    if (precise_count > 0 && precise == nullptr) return false;
    if (precise_count == 0 && generic_unwind == 0) return false;

    try {
        std::vector<UnwindEntry> sorted(precise, precise + precise_count);
        std::sort(sorted.begin(), sorted.end(),
                  [](const UnwindEntry& a, const UnwindEntry& b) { return a.begin < b.begin; });

        for (std::size_t i = 0; i < sorted.size(); ++i) {
            if (sorted[i].begin >= sorted[i].end || sorted[i].end > size) return false;
            if (i > 0 && sorted[i].begin < sorted[i - 1].end) return false;
        }

        ByteWriter writer;
        emit_cie(writer);

        std::uint32_t cursor = 0;
        for (const auto& entry : sorted) {
            if (generic_unwind != 0 && cursor < entry.begin) {
                if (!emit_fde(writer, 0, base, size, cursor, entry.begin, generic_unwind)) return false;
            }
            if (!emit_fde(writer, 0, base, size, entry.begin, entry.end, entry.unwind)) return false;
            cursor = entry.end;
        }
        if (generic_unwind != 0 && cursor < size) {
            if (!emit_fde(writer, 0, base, size, cursor, size, generic_unwind)) return false;
        }
        writer.u32(0); // .eh_frame null terminator

        auto table = std::make_unique<RegisteredTable>(RegisteredTable{base, std::move(writer.bytes)});
        auto& r = registry();
        std::lock_guard guard(r.lock);
        for (const auto& existing : r.tables) {
            if (existing->base == base) return false;
        }
        const void* frame_begin = table->eh_frame.data();
        r.tables.push_back(std::move(table));
        __register_frame(frame_begin);
        return true;
    } catch (...) {
        return false;
    }
}

bool unregister_unwind_table(std::uint64_t base) noexcept {
    auto& r = registry();
    std::lock_guard guard(r.lock);
    for (auto it = r.tables.begin(); it != r.tables.end(); ++it) {
        if ((*it)->base != base) continue;
        __deregister_frame((*it)->eh_frame.data());
        r.tables.erase(it);
        return true;
    }
    return false;
}

} // namespace transmute::fx::host
