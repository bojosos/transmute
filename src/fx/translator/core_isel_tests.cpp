// Instruction-selection tests (owner: translator core): address folding
// (ADD/SUB + LDR/STR/LDP/STP), zero/sign-extension facts, MOVK constants and
// cached three-operand sources (core_isel.hpp), differential against the
// reference interpreter, plus exact guest state at faults of folded accesses.
#include "fx/common/cpu_features.hpp"
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_isel.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/translator.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

DiffRunner& runner() {
    static DiffRunner r;
    return r;
}

std::string hex_words(const std::vector<std::uint32_t>& words) {
    std::string s;
    char buf[16];
    for (const auto w : words) {
        std::snprintf(buf, sizeof buf, " %08x", w);
        s += buf;
    }
    return s;
}

constexpr unsigned kTemp[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};

// Index register setups: x13 with known (or deliberately unknown) extension.
enum class Index { ctx14, movz, movn, sxtb, garbage_upper, ldrb };

struct FoldProgram {
    std::vector<std::uint32_t> words;
    unsigned add_at{};      // word index of the producer
    bool expect_fold{};     // knob on: the producer and the access fold
};

// Producer Xd = f(base, index) + adjacent access [Xd, #off], then Xd is
// rewritten by the load itself, overwritten later (dead) or read (live).
FoldProgram make_fold_program(Rng& rng) {
    using namespace a64;
    FoldProgram p;
    auto& w = p.words;
    const unsigned xd = rng.pick(kTemp);
    static constexpr unsigned kBases[] = {16, 17, 31};
    unsigned base = rng.pick(kBases);
    const unsigned producer = rng.below(4);   // 0 add imm, 1 sub imm, 2 add lsl, 3 add ext
    if (producer == 2 && base == 31) base = 16;   // Rn 31 is XZR for shifted ADD
    // Index setup (into x13 unless ctx14).
    auto mode = static_cast<Index>(rng.below(6));
    unsigned index = 13;
    switch (mode) {
    case Index::ctx14: index = 14; break;
    case Index::movz: w.push_back(movw(rng.chance(50), 2, 0, rng.below(256), 13)); break;
    case Index::movn: w.push_back(movw(false, 0, 0, rng.below(128), 13)); break;            // w13 = ~k: negative as SXTW
    case Index::sxtb: w.push_back(bitfield(true, 0, 0, 7, 14, 13)); break;                  // sxtb x13, w14
    case Index::garbage_upper: w.push_back(logic_imm(true, 1, 1, 32, 31, 14, 13)); break;   // orr x13, x14, #0xffffffff00000000
    case Index::ldrb: w.push_back(ldst_uimm(0, 1, rng.below(64), 17, 13)); break;           // ldrb w13, [x17, #o]
    }
    if (rng.chance(30)) w.push_back(add_imm(true, false, false, 2, 3, 1));   // unrelated filler
    // Extension options valid for the index value (the address must stay in the data buffer).
    unsigned option = 3;
    switch (mode) {
    case Index::ctx14:
    case Index::movz:
    case Index::ldrb: { static constexpr unsigned o[] = {2, 3, 6, 7}; option = rng.pick(o); break; }
    case Index::movn: option = 6; break;
    case Index::sxtb: { static constexpr unsigned o[] = {3, 6, 7}; option = rng.pick(o); break; }
    case Index::garbage_upper: { static constexpr unsigned o[] = {2, 6}; option = rng.pick(o); break; }
    }
    const unsigned amount = rng.below(4);
    p.add_at = static_cast<unsigned>(w.size());
    switch (producer) {
    case 0: w.push_back(add_imm(true, false, false, xd, base, rng.below(512))); break;
    case 1: w.push_back(add_imm(true, true, false, xd, base, rng.below(512))); break;
    case 2:
        // LSL needs a 64-bit index value that is small: x14 or a non-negative x13.
        if (mode == Index::movn || mode == Index::garbage_upper || mode == Index::sxtb) index = 14;
        w.push_back(add_shift(true, false, false, 0, index, amount, base, xd));
        break;
    default: w.push_back(add_ext(true, false, false, index, option, amount, base, xd)); break;
    }
    // The access through Xd.
    const unsigned shape = rng.below(3);   // 0 self (load into Xd), 1 dead later, 2 live
    const bool pair = rng.chance(30);
    bool load = shape == 0 || rng.chance(50);
    unsigned rt = shape == 0 ? xd : rng.pick(kTemp);
    if (rt == xd && shape != 0) rt = xd == 0 ? 1 : 0;
    if (!pair) {
        unsigned size = rng.below(4), opc = load ? 1 : 0;
        if (load && size < 3 && rng.chance(40)) opc = size == 2 ? 2 : 2 + rng.below(2);   // LDRSB/H/W
        if (load && size == 2 && opc == 3) opc = 2;
        w.push_back(ldst_uimm(size, opc, rng.below(32), xd, rt));
    } else {
        unsigned opc = rng.chance(50) ? 2u : 0u;
        if (load && rng.chance(20)) opc = 1;   // LDPSW
        unsigned rt2 = rng.pick(kTemp);
        if (shape == 0 && rng.chance(50)) std::swap(rt, rt2);   // Xd as the second destination
        if (rt2 == rt) rt2 = rt == 1 ? 2 : 1;
        if (shape != 0 && rt2 == xd) rt2 = xd == 3 ? 4 : 3;
        w.push_back(ldst_pair(opc, 2, load, static_cast<std::int32_t>(rng.below(16)) - 4, rt2, xd, rt));
    }
    const bool store_uses_xd = !load && (rt == xd);
    p.expect_fold = shape == 0 && load;
    if (shape == 1) {
        // Non-faulting fillers that do not read Xd, then the overwrite.
        const unsigned fillers = rng.below(3);
        const unsigned other = xd == 9 ? 10 : 9;   // a source that is not Xd
        bool faulting_filler = false;
        for (unsigned f = 0; f < fillers; ++f) {
            if (rng.chance(25)) {
                w.push_back(ldst_uimm(3, 1, rng.below(8), 16, xd == 5 ? 6 : 5));   // may fault: Xd stays live
                faulting_filler = true;
            } else {
                w.push_back(add_imm(true, false, false, xd == 7 ? 8 : 7, other, 3));
            }
        }
        if (rng.chance(50)) w.push_back(movw(true, 2, 0, 0x77, xd));
        else w.push_back(add_imm(true, false, false, xd, other, 5));
        p.expect_fold = !faulting_filler && !store_uses_xd;
    } else if (shape == 2) {
        w.push_back(add_imm(true, false, false, 0, xd, 1));   // reads Xd
        p.expect_fold = false;
    }
    if (rng.chance(30)) w.push_back(add_shift(true, false, false, 0, xd, 0, 2, 3));   // add x3, x2, xd
    return p;
}

} // namespace

// Random fold-shaped programs: translated == reference, and the expected
// pairs fold (the folded access's fault site reports the producer's pc).
FX_TEST(isel_address_folding_differential) {
    auto& r = runner();
    Rng rng(4242);
    unsigned folded = 0, expected = 0, failures = 0;
    for (unsigned i = 0; i < 3000 && failures < 8; ++i) {
        const auto p = make_fold_program(rng);
        const auto ctx = r.context(777000 + i);
        if (!r.run(p.words, ctx, "fold" + hex_words(p.words))) {
            ++failures;
            continue;
        }
        const auto add_pc = r.program_base() + 4ull * p.add_at;
        bool fold = false;
        for (const auto& region : r.machine.regions)
            for (const auto& f : region.faults) fold |= f.guest_pc == add_pc;
        expected += p.expect_fold;
        folded += fold;
        if (core::isel_on(core::isel_no_fold) && p.expect_fold && !fold) {
            testing::report_failure(__FILE__, __LINE__, "expected a fold:" + hex_words(p.words));
            ++failures;
        }
        if (!core::isel_on(core::isel_no_fold) && fold) {
            testing::report_failure(__FILE__, __LINE__, "fold with TRANSMUTE_FX_CORE=nofold:" + hex_words(p.words));
            ++failures;
        }
    }
    std::printf("    folded %u of %u programs (%u expected)\n", folded, 3000u, expected);
    if (core::isel_on(core::isel_no_fold)) FX_CHECK(folded >= expected && expected > 500);
}

// Known extensions: UXTW/SXTW register offsets, extended ADD/SUB and
// SMADDL/UMADDL operands after producers with known and unknown upper bits.
FX_TEST(isel_extension_facts_differential) {
    using namespace a64;
    auto& r = runner();
    Rng rng(4343);
    unsigned failures = 0;
    for (unsigned i = 0; i < 2500 && failures < 8; ++i) {
        std::vector<std::uint32_t> w;
        const unsigned src = rng.pick(kTemp);
        const unsigned x = rng.below(64);
        // A producer of Xsrc with known (or unknown) extension.
        switch (rng.below(14)) {
        case 0: w.push_back(movw(rng.chance(50), rng.chance(50) ? 2 : 0, rng.below(2), rng.below(65536), src)); break;
        case 1: w.push_back(add_imm(false, rng.chance(50), false, src, 9, rng.below(4096))); break;   // W add
        case 2: w.push_back(ldst_uimm(2, 1, x, 17, src)); break;          // ldr w
        case 3: w.push_back(ldst_uimm(2, 2, x, 17, src)); break;          // ldrsw
        case 4: w.push_back(ldst_uimm(1, 3, x, 17, src)); break;          // ldrsh w
        case 5: w.push_back(ldst_uimm(0, 2, x, 17, src)); break;          // ldrsb x
        case 6: w.push_back(bitfield(true, 0, 0, 31, 9, src)); break;     // sxtw
        case 7: w.push_back(bitfield(true, 2, 0, 15, 9, src)); break;     // ubfx #0, #16
        case 8: w.push_back(bitfield(true, 2, 40, 63, 9, src)); break;    // lsr #40
        case 9: w.push_back(bitfield(true, 0, 33, 63, 9, src)); break;    // asr #33
        case 10: w.push_back(logic_imm(true, 0, 1, 0, 30, 9, src)); break;   // and x, x9, #0x7fffffff
        case 11: w.push_back(logic_imm(true, 1, 1, 32, 31, 9, src)); break;  // orr: upper garbage
        case 12: w.push_back(ldst_pair(1, 2, true, 0, src == 1 ? 2 : 1, 17, src)); break;   // ldpsw
        default: w.push_back(add_shift(true, false, false, 0, 10, 0, 9, src)); break;      // 64-bit add: unknown
        }
        if (rng.chance(30)) w.push_back(add_imm(true, false, false, src == 2 ? 3 : 2, 4, 1));   // filler
        const unsigned dst = rng.pick(kTemp);
        switch (rng.below(5)) {
        case 0: {   // register-offset access with UXTW/SXTW of Xsrc (masked first: small index)
            w.push_back(logic_imm(false, 0, 0, 0, 7, src, 13));   // and w13, wsrc, #0xff (known zext)
            static constexpr unsigned o[] = {2, 6};
            w.push_back(ldst_reg(3, 1, rng.chance(50) ? 13u : 14u, rng.pick(o), rng.chance(50), 16, dst));
            break;
        }
        case 1:   // ADD/SUB extended (UXTW/SXTW #0..4)
            w.push_back(add_ext(true, rng.chance(50), rng.chance(30), src, rng.chance(50) ? 2 : 6, rng.below(5), 9, dst));
            break;
        case 2:   // SMADDL / UMADDL / SMSUBL / UMSUBL
            w.push_back(dp3(true, rng.chance(50) ? 1 : 5, rng.chance(30), rng.chance(50) ? src : 10u, 11,
                            rng.chance(50) ? src : 9u, dst));
            break;
        case 3:   // with live flags (cmp before, b.cond-free consumer: csel after)
            w.push_back(add_shift(true, true, true, 0, 2, 0, 1, 31));   // cmp x1, x2
            w.push_back(dp3(true, rng.chance(50) ? 1 : 5, false, src, 11, 9, dst));
            w.push_back(csel(true, false, 3, rng.below(14), 0, 4, 5));
            break;
        default:   // extended register offset through a folded ADD
            w.push_back(logic_imm(false, 0, 0, 0, 7, src, 13));
            w.push_back(add_ext(true, false, false, 13, rng.chance(50) ? 2 : 6, rng.below(4), 16, 8));
            w.push_back(ldst_uimm(3, 1, rng.below(16), 8, 8));
            break;
        }
        if (!r.run(w, r.context(888000 + i), "ext" + hex_words(w))) ++failures;
    }
}

// MOVK of a register with a known constant; cached sources of LEA/MOVSX/RORX
// forms (bitfield, extract, add/sub immediate, CSINC) right after a write.
FX_TEST(isel_constants_and_cached_sources_differential) {
    using namespace a64;
    auto& r = runner();
    Rng rng(4444);
    InstGen g(rng);
    unsigned failures = 0;
    for (unsigned i = 0; i < 3000 && failures < 8; ++i) {
        std::vector<std::uint32_t> w;
        const unsigned t = rng.pick(kTemp);
        const bool sf = rng.chance(50);
        if (rng.chance(50)) {
            w.push_back(movw(sf, rng.chance(70) ? 2 : 0, rng.below(sf ? 4 : 2), rng.below(65536), t));
            for (unsigned k = rng.below(3); k > 0; --k) w.push_back(g.data_or_memory());
            if (rng.chance(30)) w.push_back(movw(sf, 3, rng.below(sf ? 4 : 2), rng.below(65536), t));
            w.push_back(movw(sf, 3, rng.below(sf ? 4 : 2), rng.below(65536), t));
            w.push_back(add_shift(true, false, false, 0, t, 0, 1, 2));   // add x2, x1, xt
        } else {
            w.push_back(add_imm(true, false, false, t, 9, rng.below(64)));   // cached, dirty
            const unsigned d = rng.pick(kTemp);
            switch (rng.below(6)) {
            case 0: w.push_back(add_imm(rng.chance(50), rng.chance(50), false, d, t, rng.below(4096))); break;
            case 1: w.push_back(g.bitfield() & ~(31u << 5) | (t << 5)); break;
            case 2: w.push_back(extr(sf, t, rng.below(sf ? 64 : 32), t, d)); break;
            case 3: w.push_back(csel(sf, false, t, rng.below(14), 1, rng.chance(50) ? t : 10u, d)); break;
            case 4: w.push_back(add_shift(sf, false, false, 0, t, rng.below(4), rng.chance(50) ? t : 10u, d)); break;
            default: w.push_back(add_shift(sf, rng.chance(50), false, rng.below(3), t, rng.below(sf ? 64 : 32), 10, d)); break;
            }
            if (rng.chance(50)) w.push_back(add_shift(true, true, true, 0, 2, 0, d, 31));   // cmp xd, x2: flags live across
        }
        if (!r.run(w, r.context(999000 + i), "src" + hex_words(w))) ++failures;
    }
}

// ---- exact guest state at faults of folded accesses ----------------------------

namespace {
struct FoldFault {
    const TranslatedRegion* region{};
    std::uintptr_t host{};
    bool hit{};
    std::uint64_t guest_pc{};
    FlagsLocation flags{};
    std::uint64_t values[32]{};
    std::uint32_t in_host{};
    const void* resume{};
} g_ff;

LONG CALLBACK fold_fault_handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_ff.region) return EXCEPTION_CONTINUE_SEARCH;
    const auto rip = static_cast<std::uintptr_t>(info->ContextRecord->Rip);
    if (rip < g_ff.host || rip >= g_ff.host + g_ff.region->code.size()) return EXCEPTION_CONTINUE_SEARCH;
    const auto off = static_cast<std::uint32_t>(rip - g_ff.host);
    const DWORD64* regs = &info->ContextRecord->Rax;
    for (const auto& f : g_ff.region->faults) {
        if (off < f.host_begin || off >= f.host_end) continue;
        g_ff.hit = true;
        g_ff.guest_pc = f.guest_pc;
        g_ff.flags = f.flags;
        for_each_fault_register(g_ff.region->pins, f, g_ff.region->fault_maps, g_ff.region->fault_map_regs,
                                [&](unsigned guest, unsigned host, bool vector) {
                                    if (vector) return;
                                    g_ff.values[guest & 31] = regs[host & 15];
                                    g_ff.in_host |= 1u << (guest & 31);
                                });
    }
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(g_ff.resume);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Runs `prog` with x9 pointing at a PAGE_NOACCESS page: the access faults.
// Checks the reported pc and that the reconstructed guest state, resumed at
// that pc with the page made readable, finishes exactly like the reference
// interpreter run from the start.
void check_fold_fault(const std::vector<std::uint32_t>& prog, unsigned fault_word, const char* label,
                      bool folded = true, unsigned x9_offset = 0, unsigned protect_from = 0, unsigned prior_visits = 0) {
    auto& r = runner();
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FX_REQUIRE(page);
    for (unsigned k = 0; k < 8192; ++k) page[k] = static_cast<std::uint8_t>(k * 37 + 11);
    DWORD old = 0;
    VirtualProtect(page + protect_from, 8192 - protect_from, PAGE_NOACCESS, &old);
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    program[prog.size()] = a64::brk(0xdead);
    const BufferCode code(r.code_base(), r.program_base() + (prog.size() + 1) * 4);
    auto ctx = r.context(55000 + fault_word);
    ctx.x[9] = reinterpret_cast<std::uint64_t>(page) + x9_offset;
    ctx.x[10] = 3;
    ctx.x[11] = 0xfffffffeu;   // SXTW: -2
    const auto initial = ctx;

    r.machine.reset();
    r.machine.prepare(ctx);
    const auto* host = r.machine.entry_for(r.program_base(), code);
    FX_REQUIRE(host != nullptr);
    g_ff = {};
    g_ff.region = &r.machine.regions.back();
    g_ff.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
    g_ff.resume = ctx.stub_dispatch_exit;
    auto* handler = AddVectoredExceptionHandler(1, fold_fault_handler);
    ctx.pc = r.program_base();
    r.machine.enter(ctx, host);
    RemoveVectoredExceptionHandler(handler);
    FX_REQUIRE(g_ff.hit);
    const bool fold = folded && core::isel_on(core::isel_no_fold);
    const auto want_pc = r.program_base() + 4ull * (fold ? fault_word : fault_word + 1);
    FX_CHECK_EQ(g_ff.guest_pc, want_pc);

    // Guest state at the fault: context, then host registers (pins, fault map).
    auto state = ctx;
    for (unsigned g = 0; g < 32; ++g)
        if ((g_ff.in_host >> g) & 1u) state.x[g] = g_ff.values[g];
    if (g_ff.flags == FlagsLocation::context) state.nzcv = ctx.nzcv;
    else FX_CHECK(false);   // these programs keep NZCV in the context at the access
    state.pc = g_ff.guest_pc;
    // Every register except the folded producer's destination equals the
    // reference state before the faulting guest instruction.
    auto before = initial;
    before.pc = r.program_base();
    while (before.pc != g_ff.guest_pc || prior_visits != 0) {
        if (before.pc == g_ff.guest_pc) --prior_visits;
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(before.pc));
        FX_REQUIRE(testing::oracle_step(before, word));
    }
    for (unsigned g = 0; g < 32; ++g) FX_CHECK_EQ(state.x[g], before.x[g]);

    // Resume at the reported pc with the page readable: same result as the
    // reference from the start.
    VirtualProtect(page + protect_from, 8192 - protect_from, PAGE_READWRITE, &old);
    auto expect = initial;
    expect.pc = r.program_base();
    const auto stop = r.program_base() + prog.size() * 4;
    for (unsigned steps = 0; expect.pc != stop && steps < 1000; ++steps) {
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
        FX_REQUIRE(testing::oracle_step(expect, word));
    }
    std::vector<std::uint8_t> expect_page(page, page + 8192);
    for (unsigned k = 0; k < 8192; ++k) page[k] = static_cast<std::uint8_t>(k * 37 + 11);
    r.machine.reset();
    const auto res = r.machine.run(state, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    expect.pc = state.pc;
    testing::compare_contexts(expect, state, label);
    FX_CHECK(std::memcmp(expect_page.data(), page, 8192) == 0);
    VirtualFree(page, 0, MEM_RELEASE);
}
} // namespace

FX_TEST(isel_folded_access_faults_are_exact) {
    using namespace a64;
    // x9 = inaccessible page, x10 = 3, x11 = -2 (as W).
    struct Case {
        const char* label;
        std::vector<std::uint32_t> prog;
        unsigned fault_word;   // index of the producer (folded) / the access is the next word
    };
    const std::vector<Case> cases = {
        {"add lsl + ldr self",
         {add_imm(true, false, false, 19, 19, 5), add_shift(true, false, false, 0, 10, 3, 9, 8), ldst_uimm(3, 1, 2, 8, 8),
          add_imm(true, false, false, 0, 8, 1)},
         1},
        {"add imm + ldrb, dead later",
         {add_imm(true, false, false, 20, 20, 7), add_imm(true, false, false, 8, 9, 0x40), ldst_uimm(0, 1, 3, 8, 0),
          add_imm(true, false, false, 2, 3, 1), movw(true, 2, 0, 9, 8)},
         1},
        {"sub imm + str",
         {add_imm(true, true, false, 8, 9, 0x10), ldst_uimm(3, 0, 6, 8, 1), movw(true, 2, 0, 5, 8)},
         0},
        {"add sxtw + ldr w self",
         {add_ext(true, false, false, 11, 6, 2, 9, 8), ldst_uimm(2, 1, 4, 8, 8)},
         0},
        {"add uxtw + ldp self",
         {movw(false, 2, 0, 3, 12), add_ext(true, false, false, 12, 2, 3, 9, 8), ldst_pair(2, 2, true, 2, 8, 8, 1)},
         1},
        {"add + stp, dead",
         {add_shift(true, false, false, 0, 10, 0, 9, 8), ldst_pair(2, 2, false, 2, 3, 8, 2), add_imm(true, false, false, 8, 3, 1)},
         0},
        {"add lsl + ldrsw, pinned producer dest",
         {add_imm(true, false, false, 21, 21, 1), add_imm(true, false, false, 21, 21, 1), add_imm(true, false, false, 21, 21, 1),
          add_shift(true, false, false, 0, 10, 2, 9, 21), ldst_uimm(2, 2, 1, 21, 21), add_imm(true, false, false, 21, 21, 1),
          add_imm(true, false, false, 21, 21, 1)},
         3},
        {"ubfiz #2,#11 + sub + ldr self (V8 LoadIC)",
         {add_imm(true, false, false, 10, 10, 0x800),   // upper bits masked off by #11
          bitfield(true, 2, 62, 10, 10, 10),           // ubfiz x10, x10, #2, #11
          add_imm(true, true, false, 10, 10, 1),       // sub x10, x10, #1
          ldst_reg(2, 1, 10, 3, false, 9, 10),         // ldr w10, [x9, x10]
          add_imm(true, false, false, 0, 10, 1)},
         1},
        {"ubfiz #2,#8 + add + ldr dead",
         {bitfield(true, 2, 62, 7, 10, 8),             // ubfiz x8, x10, #2, #8 (movzx)
          add_imm(true, false, false, 8, 8, 4),        // add x8, x8, #4
          ldst_reg(2, 1, 8, 3, false, 9, 0),           // ldr w0, [x9, x8]
          movw(true, 2, 0, 9, 8)},
         0},
        {"ubfiz #3,#11 + ldr 2-insn self",
         {bitfield(true, 2, 61, 10, 10, 8),            // ubfiz x8, x10, #3, #11
          ldst_reg(3, 1, 8, 3, false, 9, 8),           // ldr x8, [x9, x8]
          add_imm(true, false, false, 0, 8, 1)},
         0},
        {"movz + str dead (disp8)",
         {add_imm(true, false, false, 20, 20, 3),
          movw(false, 2, 0, 0x1234, 8),                // movz w8, #0x1234
          ldst_uimm(2, 0, 4, 9, 8),                    // str w8, [x9, #16]
          movw(false, 2, 0, 9, 8)},
         1},
        {"movz + movk + str dead (disp8)",
         {movw(false, 2, 0, 0x5678, 8),                // movz w8, #0x5678
          movw(false, 3, 1, 0x1234, 8),                // movk w8, #0x1234, lsl #16
          ldst_uimm(2, 0, 2, 9, 8),                    // str w8, [x9, #8]
          movw(false, 2, 0, 7, 8)},
         0},
    };
    for (const auto& c : cases) check_fold_fault(c.prog, c.fault_word, c.label);
    // LDP with a pinned first and an unpinned second destination loads the
    // second word first: the second word faults (next page), the first does
    // not; no destination may change. fault_word + 1 = the LDP.
    std::vector<std::uint32_t> pinned_first;
    for (unsigned k = 0; k < 6; ++k) pinned_first.push_back(add_imm(true, false, false, 21, 21, 1));   // x21 hot: pinned
    pinned_first.push_back(ldst_pair(2, 2, true, 0, 1, 9, 21));                                       // ldp x21, x1, [x9]
    pinned_first.push_back(add_imm(true, false, false, 21, 21, 1));
    pinned_first.push_back(add_imm(true, false, false, 2, 1, 1));
    check_fold_fault(pinned_first, 5, "ldp pinned first, second faults", false, 4096 - 8, 4096);
    std::vector<std::uint32_t> pinned_first_w = pinned_first;
    pinned_first_w[6] = ldst_pair(0, 2, true, 0, 1, 9, 21);                                           // ldp w21, w1, [x9]
    check_fold_fault(pinned_first_w, 5, "ldp w pinned first, second faults", false, 4096 - 4, 4096);
    std::vector<std::uint32_t> pinned_first_b = pinned_first;
    check_fold_fault(pinned_first_b, 5, "ldp pinned first, first faults", false, 4096, 4096);
}

// ---- flags at call and return exits ---------------------------------------------

namespace {
bool contains(const TranslatedRegion& region, const std::vector<std::uint8_t>& bytes) {
    return std::search(region.code.begin(), region.code.end(), bytes.begin(), bytes.end()) != region.code.end();
}
std::vector<std::uint8_t> with_disp32(std::vector<std::uint8_t> bytes, std::int32_t disp, std::vector<std::uint8_t> tail = {}) {
    for (unsigned k = 0; k < 4; ++k) bytes.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(disp) >> (8 * k)));
    bytes.insert(bytes.end(), tail.begin(), tail.end());
    return bytes;
}
constexpr std::int32_t kNzcv = ctx_disp(offsetof(GuestContext, nzcv));
// imul eax, eax, 0x10210000: the EFLAGS -> NZCV conversion.
const std::vector<std::uint8_t> kImul = {0x69, 0xc0, 0x00, 0x00, 0x21, 0x10};
// mov word ptr [r15 + nzcv], ax: an exit's raw flags.
const std::vector<std::uint8_t> kRawStore = with_disp32({0x66, 0x41, 0x89, 0x87}, kNzcv);
// cmp byte ptr [r15 + nzcv + 1], 0: an entry's raw-form check.
const std::vector<std::uint8_t> kRawCheck = with_disp32({0x41, 0x80, 0xbf}, kNzcv + 1, {0x00});

// A flags materialization, as the ARM layout or an exit's raw form.
bool materializes_flags(const TranslatedRegion& region) { return contains(region, kImul) || contains(region, kRawStore); }

TranslatedRegion translate_words(const std::vector<std::uint32_t>& words, bool abi_flags) {
    auto& r = runner();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, words.data(), words.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
    TranslateOptions options;
    options.abi_flags = abi_flags;
    return translate_region(r.program_base(), code, options);
}
} // namespace

// TranslateOptions::abi_flags: NZCV is dead at BL/BLR and RET, so flags a
// compare left in EFLAGS are not converted into the context there; strict
// flags (and BR, which keeps them live) still convert them.
FX_TEST(core_abi_flags_not_materialized_at_calls_and_returns) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    struct Case { const char* label; std::vector<std::uint32_t> words; bool live_with_abi; };
    const Case cases[] = {
        {"cmp; bl", {cmp, bl(64)}, false},
        {"cmp; blr", {cmp, blr(9)}, false},
        {"cmp; ret", {cmp, ret()}, false},
        {"cmp; br", {cmp, br(9)}, true},
        {"cmp; b.eq; bl", {cmp, bcond(0, 2), bl(64), ret()}, false},
    };
    core::set_p2_knobs_for_testing(0);   // BR keeps NZCV live by default (brdeadflags: core_br_flags_dead_knob)
    for (const auto& c : cases) {
        if (!materializes_flags(translate_words(c.words, false)))
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": strict flags not materialized");
        if (materializes_flags(translate_words(c.words, true)) != c.live_with_abi)
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": abi flags");
    }
    // TRANSMUTE_FX_CORE=abiflags: the same model without TranslateOptions::abi_flags.
    core::set_p2_knobs_for_testing(core::knob_abi_flags);
    for (const auto& c : cases)
        if (materializes_flags(translate_words(c.words, false)) != c.live_with_abi)
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": abiflags knob");
    core::set_p2_knobs_for_testing(~0u);
}

FX_TEST(core_constant_zero_register_move) {
    core::Plan plan;
    plan.insts.resize(2);
    auto& p = plan.insts[0];
    p.writes = 1u << 17;
    for (bool wide : {false, true}) {
        std::uint64_t value = ~0ull;
        FX_REQUIRE(core::decode(a64::logic_shift(wide, 1, 0, false, 31, 0, 31, 17), 0, p.inst));
        FX_REQUIRE(core::known_constant(plan, 1, 17, value));
        FX_CHECK_EQ(value, 0ull);
        FX_REQUIRE(core::decode(a64::logic_shift(wide, 1, 0, false, 10, 0, 31, 17), 0, p.inst));
        FX_CHECK(!core::known_constant(plan, 1, 17, value));
    }
}

FX_TEST(core_clz_index_walk) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        dp1(false, 4, 19, 17),                          // clz w17, w19
        add_shift(false, false, false, 0, 20, 0, 17, 20),
        add_ext(true, false, false, 20, 2, 2, 9, 0),
        ldst_uimm(2, 1, 32, 0, 0),                     // ldr w0, [x0, #128]
        logic_shift(false, 2, 0, false, 0, 0, 21, 21),
        add_imm(false, false, false, 20, 20, 1),
        dp2(false, 8, 17, 19, 19),                     // lsl w19, w19, w17
        bitfield(false, 2, 31, 30, 19, 19),             // lsl w19, w19, #1
        cbz(false, true, -8, 19), nop(),
    };
    auto from_zero = loop;
    from_zero.insert(from_zero.begin(), {movw(false, 2, 0, 0, 20), nop()});
    auto alternate_entry = from_zero;
    alternate_entry.insert(alternate_entry.begin(), cbz(false, true, 3, 19));
    for (auto mask : {0ull, 1ull, 0x80000000ull, 0xfeed1234ull, 0x55555555ull, ~0ull}) {
        auto ctx = r.context(77013);
        ctx.x[9] = r.data_base();
        ctx.x[19] = mask;
        ctx.x[20] = 0xabcdef0100000007ull;
        FX_CHECK(r.run(from_zero, ctx, "clz walk from zero"));
        FX_CHECK(r.run(alternate_entry, ctx, "clz walk bypassing zero initializer"));
        FX_CHECK(r.run(loop, ctx, "clz index walk"));
    }
    const auto& cpu = cpu_features();
    if (cpu.avx && cpu.gfni && cpu.bmi1 && cpu.bmi2 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {1, 2, 4, 8, 16, 32, 64, 128}));

    for (unsigned bit = 0; bit < 32; ++bit) {
        auto ctx = r.context(77020 + bit);
        ctx.x[9] = r.data_base();
        ctx.x[19] = 0xdeadbeef00000000ull | (1ull << bit);
        FX_REQUIRE(r.run(from_zero, ctx, "clz walk one hot"));
        // The first position wraps to zero in W20, then the low bit
        // (when distinct) must use the distance from that position.
        ctx.x[19] |= 1;
        ctx.x[20] = 0u - (31u - bit);
        FX_REQUIRE(r.run(loop, ctx, "clz walk wrapped start"));
    }

    auto fault = loop;
    fault.insert(fault.begin(), {movw(false, 2, 0, 0, 20), movw(false, 2, 1, 0xc000, 19)});
    check_fold_fault(fault, 4, "clz first load");
    check_fold_fault(fault, 4, "clz second load", true, 4092 - 128, 4096, 1);
    // The Windows compiler schedules the shifts and increment before LDR,
    // then reuses the CLZ destination for the word. The address stays live.
    const std::vector<std::uint32_t> early_shift = {
        movw(false, 2, 0, 0, 20), movw(false, 2, 1, 0xc000, 19),
        loop[0], loop[1], loop[6], loop[2], loop[5], loop[7],
        ldst_uimm(2, 1, 32, 0, 17), logic_shift(true, 2, 0, false, 21, 0, 17, 21),
        loop[8], nop(),
    };
    check_fold_fault(early_shift, 7, "clz scheduled second load", false, 4092 - 128, 4096, 1);
    auto from_offset = early_shift;
    from_offset[0] = movw(false, 2, 0, 7, 20);
    check_fold_fault(from_offset, 7, "clz scheduled nonzero origin", false, 4092 - 128 - 7 * 4, 4096, 1);
    // The address temporary can hold the current bit position while the
    // running index already points at the following bit.
    const auto position = add_shift(false, false, false, 0, 17, 0, 20, 0);
    const auto increment = add_imm(false, false, false, 20, 0, 1);
    const auto address = add_ext(true, false, false, 0, 2, 2, 9, 0);
    for (unsigned order = 0; order < 3; ++order) {
        std::vector<std::uint32_t> split = {fault[0], fault[1], loop[0], position};
        if (order == 0) split.insert(split.end(), {increment, address, loop[3], loop[4], loop[6], loop[7]});
        if (order == 1) split.insert(split.end(), {loop[6], increment, address, loop[7], loop[3], loop[4]});
        if (order == 2) split.insert(split.end(), {increment, address, loop[6], loop[7], loop[3], loop[4]});
        split.insert(split.end(), {loop[8], nop()});
        for (auto bits : {0u, 1u, 0x8021u, 0xffffu}) {
            split[1] = movw(false, 2, 0, bits, 19);
            auto ctx = r.context(77017);
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(split, ctx, "clz split position"));
        }
        if (cpu.avx && cpu.gfni && cpu.bmi1 && cpu.bmi2 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
            FX_CHECK(contains(r.machine.regions.front(), {1, 2, 4, 8, 16, 32, 64, 128}));
        split[1] = movw(false, 2, 1, 0x9801, 19);
        check_fold_fault(split, order == 0 ? 5 : 7, "clz split fourth load", order == 0, 4096 - 128 - 15 * 4, 4096, 3);
        split[0] = from_offset[0];
        check_fold_fault(split, order == 0 ? 5 : 7, "clz split from offset", order == 0, 4096 - 128 - 22 * 4, 4096, 3);
        // The position stays live here, distinct from the address.
        split[3] = add_shift(false, false, false, 0, 17, 0, 20, 1);
        split[order == 1 ? 5 : 4] = add_imm(false, false, false, 20, 1, 1);
        split[order == 1 ? 6 : 5] = add_ext(true, false, false, 1, 2, 2, 9, 0);
        auto ctx = r.context(77018);
        ctx.x[9] = r.data_base();
        FX_REQUIRE(r.run(split, ctx, "clz distinct position and address"));
    }
    // Bits at indices 0, 3, 4 and 15. The last access crosses the page.
    auto scheduled = early_shift;
    for (auto* words : {&fault, &scheduled}) {
        (*words)[1] = movw(false, 2, 1, 0x9801, 19);
        const bool late = words == &fault;
        check_fold_fault(*words, late ? 4 : 7, "clz sparse fourth load", late, 4096 - 128 - 15 * 4, 4096, 3);
        (*words)[1] = movw(false, 0, 0, 0, 19);  // movn w19, #0
        check_fold_fault(*words, late ? 4 : 7, "clz final bit fault", late, 4096 - 128 - 31 * 4, 4096, 31);
        for (auto bits : {0u, 1u, 0x8021u, 0xffffu}) {
            (*words)[1] = movw(false, 2, 0, bits, 19);
            auto ctx = r.context(77014);
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(*words, ctx, "clz walk through bit zero"));
        }
    }
    r.machine.options = saved;
}

FX_TEST(core_byte_compare_loop) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        ldst_imm9(0, 1, 1, 1, 9, 8), ldst_imm9(0, 1, 1, 1, 10, 7),
        add_shift(false, true, true, 0, 7, 0, 8, 31), bcond(1, 3),
        add_imm(true, true, true, 2, 2, 1), bcond(1, -5), nop(),
    };
    for (unsigned n : {1u, 15u, 16u, 17u, 32u, 39u}) {
        auto ctx = r.context(77015);
        ctx.x[9] = ctx.x[10] = r.data_base() + 3;
        ctx.x[2] = n;
        FX_REQUIRE(r.run(loop, ctx, "equal byte buffers"));
        ctx.x[10] += 1;
        FX_REQUIRE(r.run(loop, ctx, "overlapping byte buffers"));
    }
    if (cpu_features().sse41 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {0x0f, 0x74}));   // PCMPEQB
    for (unsigned at = 0; at <= 40; ++at) {
        auto ctx = r.context(77016);
        ctx.x[9] = r.data_base() + 3;
        ctx.x[10] = r.data_base() + 4113;
        ctx.x[2] = 40;
        ctx.x[12] = 0xab;
        std::vector<std::uint32_t> words;
        for (unsigned i = 0; i < 5; ++i)
            for (unsigned base : {9u, 10u}) words.push_back(ldst_uimm(3, 0, i, base, 31));
        words.push_back(ldst_uimm(0, 0, at, 10, 12));
        words.insert(words.end(), loop.begin(), loop.end());
        FX_REQUIRE(r.run(words, ctx, "first unequal byte"));
    }
    for (bool second : {false, true}) {
        auto fault = loop;
        if (second) std::swap(fault[0], fault[1]);
        fault.insert(fault.begin(), {add_imm(true, true, false, 10, 9, 256), movw(true, 2, 0, 48, 2)});
        for (unsigned before : {0u, 3u, 16u, 31u})
            check_fold_fault(fault, 1 + second, "byte comparison page fault", false, 4096 - before, 4096, before);
    }
    r.machine.options = saved;
}

FX_TEST(core_byte_scan_loop) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        ldst_reg(0, 1, 8, 3, false, 9, 7), add_imm(true, false, false, 8, 8, 1), cbz(false, true, -2, 7), nop(),
    };
    for (unsigned at = 0; at <= 48; ++at) {
        auto ctx = r.context(77017);
        ctx.x[9] = r.data_base() + 3;
        ctx.x[8] = 5;
        ctx.x[12] = 0xffffffffffffffffull;
        std::vector<std::uint32_t> words;
        for (unsigned i = 0; i < 7; ++i) words.push_back(ldst_uimm(3, 0, i, 9, 12));
        words.push_back(ldst_uimm(0, 0, 5 + at, 9, 31));
        words.insert(words.end(), loop.begin(), loop.end());
        FX_REQUIRE(r.run(words, ctx, "scan through first zero byte"));
    }
    if (cpu_features().sse41 && cpu_features().bmi1 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {0x0f, 0x74}));
    auto fault = loop;
    fault.insert(fault.begin(), movw(true, 2, 0, 0, 8));
    for (unsigned before : {0u, 3u, 16u, 31u})
        check_fold_fault(fault, 0, "byte scan page fault", false, 4096 - before, 4096, before);
    r.machine.options = saved;
}

FX_TEST(core_byte_mask_after_join) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    for (unsigned first : {0u, 255u, 256u}) {
        std::vector<std::uint32_t> prog = {
            cbz(true, true, 3, 0), movw(false, 2, 0, first, 14), b(2),
            movw(true, 2, 0, 31, 14), add_imm(true, false, false, 9, 9, 8),
            logic_imm(false, 0, 0, 0, 7, 14, 14),
        };
        for (auto path : {0u, 1u}) {
            auto ctx = r.context(77018);
            ctx.x[0] = path;
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(prog, ctx, "byte mask at join"));
            if (!core::codegen_knob_bits() && !(core::codegen_layout_bits() & 16u) && core::isel_on(core::isel_no_zext))
                FX_CHECK_EQ(contains(r.machine.regions.front(), {0x0f, 0xb6}), first > 255);
            auto from_load = prog;
            from_load[3] = ldst_uimm(0, 1, 0, 9, 14);
            FX_REQUIRE(r.run(from_load, ctx, "byte load at join"));
            from_load[3] = ldst_uimm(1, 1, 0, 9, 14);
            FX_REQUIRE(r.run(from_load, ctx, "halfword load at byte mask"));
        }
    }
    r.machine.options = saved;
}

FX_TEST(core_unsigned_lower_edge_flags) {
    using namespace a64;
    auto& r = runner();
    for (bool wide : {false, true}) {
        for (unsigned cond : {2u, 3u}) {   // B.HS / B.LO
            const auto cmp = add_imm(wide, true, true, 31, 1, 2);
            const std::vector<std::uint32_t> prog = {
                cmp, bcond(cond, 3), adc(true, false, false, 4, 3, 9), b(2),
                csel(true, false, 6, 6, 0, 5, 7),
            };
            for (auto v : {0ull, 1ull, 2ull, 3ull, 1ull << 31, 1ull << 63, ~0ull}) {
                auto ctx = r.context(9210 + cond);
                ctx.x[1] = v;
                FX_CHECK(r.run(prog, ctx, "CMP immediate borrow"));
            }
            if (core::codegen_on(core::knob_no_raw_flags)) {
                const auto edge = translate_words({cmp, bcond(cond, 3), ret(), nop(), ret()}, false);
                FX_CHECK(contains(edge, with_disp32({0x66, 0x41, 0xc7, 0x87}, kNzcv, {0, 0x82})));
            }
        }
    }
}

FX_TEST(core_equal_edge_flags) {
    using namespace a64;
    auto& r = runner();
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);
    const auto tst = logic_imm(true, 3, 1, 0, 3, 1, 31);
    const auto adds = add_shift(true, false, true, 0, 2, 0, 1, 31);
    const auto clobber = logic_shift(true, 2, 0, false, 5, 0, 4, 3);
    for (unsigned cond : {0u, 1u}) {
        for (auto producer : {cmp, tst, adds}) {
            // Both paths clobber EFLAGS. At the join, consume V and C as
            // well as checking all four flags against the interpreter.
            const std::vector<std::uint32_t> prog = {
                producer, bcond(cond, 3), clobber, b(2), clobber,
                csel(true, false, 6, 6, 0, 5, 7), adc(true, false, false, 4, 3, 9),
            };
            for (auto v : {0ull, 1ull, 16ull, 1ull << 63, ~0ull}) {
                auto ctx = r.context(9100 + cond);
                ctx.x[1] = v;
                ctx.x[2] = v;
                FX_CHECK(r.run(prog, ctx, "equal edge flags"));
                ctx.x[2] = v + 1;
                FX_CHECK(r.run(prog, ctx, "unequal edge flags"));
            }
            const auto code = translate_words(prog, false);
            const auto store = with_disp32({0x49, 0xc7, 0x87}, kNzcv, {0, 0, 0, 0x60});
            FX_CHECK_EQ(contains(code, store), producer == cmp);
            const auto logic_store = with_disp32({0x49, 0xc7, 0x87}, kNzcv, {0, 0, 0, 0x40});
            FX_CHECK_EQ(contains(code, logic_store), producer == tst);
        }
    }
}

// ---- raw flags at region exits ------------------------------------------------------

// A direct exit with NZCV live stores the raw lahf/seto form (no conversion;
// TRANSMUTE_FX_CORE=norawflags converts), and an entry whose code reads NZCV
// first converts a raw form (cmp byte [nzcv + 1], 0); flags that only pass
// through the region to an exit stay raw. Behaviour: regions cut
// after one to three instructions pass the flags of a CMP through raw exits
// to the B.cond / CSEL reading them.
FX_TEST(core_raw_flags_at_exits) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const std::vector<std::uint32_t> exit_words = {cmp, b(64)};        // b out of the code: a direct exit
    const std::vector<std::uint32_t> reader_words = {bcond(0, 2), nop(), nop()};
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_raw_flags)}) {
        core::set_p2_knobs_for_testing(knob);
        const auto exit = translate_words(exit_words, false);
        FX_CHECK_EQ(contains(exit, kRawStore), knob == 0);
        FX_CHECK_EQ(contains(exit, kImul), knob != 0);
        FX_CHECK_EQ(contains(translate_words(reader_words, false), kRawCheck), knob == 0);
        FX_CHECK(!contains(translate_words({cmp, bcond(0, 2), nop(), nop()}, false), kRawCheck));   // writes first
        // A clobber (EOR) between the CMP and a call that keeps NZCV live (exact
        // flags): only the raw form, as at the exit.
        const auto clobbered = translate_words({cmp, logic_shift(true, 2, 0, false, 5, 0, 4, 3), bl(64)}, false);
        FX_CHECK_EQ(contains(clobbered, kImul), knob != 0);
        // Flags that only pass through to the exit (a leaf like eor; ret): no check.
        FX_CHECK(!contains(translate_words({logic_shift(true, 2, 0, false, 1, 1, 0, 0), ret()}, false), kRawCheck));
    }
    auto& r = runner();
    const auto saved = r.machine.options;
    const std::vector<std::uint32_t> prog = {cmp,
                                             add_imm(true, false, false, 3, 10, 1),
                                             csel(true, false, 6, 0, 0, 5, 7),   // csel x7, x5, x6, eq
                                             bcond(11, 2),                        // b.lt
                                             add_imm(true, false, false, 8, 10, 2),
                                             adc(true, false, false, 4, 3, 9)};   // adc x9, x3, x4
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_raw_flags)}) {
        core::set_p2_knobs_for_testing(knob);
        for (unsigned len = 1; len <= 3; ++len) {
            r.machine.options.max_instructions = len;
            for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(7300 + k), "raw flags " + std::to_string(len));
        }
    }
    r.machine.options = saved;
    core::set_p2_knobs_for_testing(~0u);
}

// Exits into targets that write NZCV before reading it (target_flags_dead:
// such an exit's flags are dead even under exact flags, and the flags the
// target computes are what later code reads). Regions cut after one to three
// instructions turn the B and the BL into exits; the result must match the
// reference with and without TRANSMUTE_FX_CORE=nodeadtargets.
FX_TEST(core_dead_target_exits) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    const std::vector<std::vector<std::uint32_t>> progs = {
        // cmp; b T; nop; T: cmp; csel
        {cmp12, b(2), nop(), cmp34, csel},
        // cmp; bl f; csel; b end; f: cmp; ret
        {cmp12, bl(3), csel, b(3), cmp34, ret()},
        // cmp; b.ne T; csel; T: cmp; csel (the fall-through reads, the target writes first)
        {cmp12, bcond(1, 2), csel, cmp34, csel},
    };
    auto& r = runner();
    const auto saved = r.machine.options;
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_dead_targets)}) {
        core::set_p2_knobs_for_testing(knob);
        for (std::size_t k = 0; k < progs.size(); ++k)
            for (unsigned len = 1; len <= 3; ++len) {
                r.machine.options.max_instructions = len;
                for (unsigned c = 0; c < 3; ++c)
                    r.run(progs[k], r.context(7400 + 16 * k + c), "dead target " + std::to_string(k) + " " + std::to_string(len));
            }
    }
    r.machine.options = saved;
    core::set_p2_knobs_for_testing(~0u);
}

// The scan behind core_dead_target_exits (target_flags_dead): a B or BL out
// of a region cut after two instructions, into image code that writes NZCV
// first, stores no flags, and the region lists the scanned target words in
// guest_ranges (a write there kills it). A target that reads first, or code
// that is not image code (the guest's JIT memory), keeps the raw store.
FX_TEST(core_dead_target_scan_codegen) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    auto& r = runner();
    const auto translate = [&](const std::vector<std::uint32_t>& words, bool image) {
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
        code.image = image;
        TranslateOptions options;
        options.max_instructions = 2;
        return translate_region(r.program_base(), code, options);
    };
    const auto lists = [&](const TranslatedRegion& region, std::uint64_t begin, std::uint64_t end) {
        for (const auto& range : region.guest_ranges)
            if (range.first == begin && range.second == end) return true;
        return false;
    };
    const auto target = r.program_base() + 12;   // word 3
    const bool on = core::codegen_on(core::knob_no_dead_targets);
    for (const auto jump : {b(2), bl(2)}) {
        const auto dead = translate({cmp12, jump, nop(), cmp34, csel}, true);
        FX_CHECK_EQ(contains(dead, kRawStore), !on);
        FX_CHECK_EQ(lists(dead, target, target + 4), on);
        FX_CHECK(contains(translate({cmp12, jump, nop(), csel, cmp34}, true), kRawStore));     // reads first
        FX_CHECK(contains(translate({cmp12, jump, nop(), nop(), csel}, true), kRawStore));     // reads after a nop
        FX_CHECK(contains(translate({cmp12, jump, nop(), cmp34, csel}, false), kRawStore));    // not image code
    }
}

// ---- dirty cache across branches into single-predecessor blocks ------------------

// x1 and x2 are written (dirty in the register cache) before a CBZ/TBNZ whose
// successors each have it as their only predecessor; both successors fault.
// The values cross the branch unstored (dirty_crosses_branch), so the fault
// map must describe them, and resuming at the reported pc must finish like
// the reference. TRANSMUTE_FX_CORE=nobranchdirty stores them first.
FX_TEST(core_dirty_cache_crosses_branches_exact_at_faults) {
    using namespace a64;
    for (const bool taken : {false, true}) {
        for (const bool test_bit : {false, true}) {
            const std::vector<std::uint32_t> prog = {
                add_imm(true, false, false, 1, 1, 5),             // 0 add x1, x1, #5
                add_imm(true, false, false, 2, 1, 7),             // 1 add x2, x1, #7
                movw(true, 2, 0, taken ? 0 : 1, 3),               // 2 movz x3, #(0|1)
                test_bit ? tbz(false, 0, 3, 3) : cbz(true, false, 3, 3),   // 3 tbz x3, #0 / cbz x3 -> 6
                ldst_uimm(3, 1, 0, 9, 4),                         // 4 ldr x4, [x9] (faults)
                b(3),                                             // 5 b 8
                ldst_uimm(3, 1, 1, 9, 5),                         // 6 ldr x5, [x9, #8] (faults)
                add_imm(true, false, false, 6, 5, 1),             // 7 add x6, x5, #1
                add_imm(true, false, false, 7, 2, 3),             // 8 add x7, x2, #3
            };
            const std::string label = std::string(test_bit ? "tbz" : "cbz") + (taken ? " taken" : " not taken");
            check_fold_fault(prog, taken ? 5 : 3, label.c_str(), false);
            if (core::codegen_on(core::knob_no_branch_dirty))
                FX_CHECK((g_ff.in_host & 6u) == 6u);   // x1, x2 still in registers at the fault
        }
    }
}

// TRANSMUTE_FX_CORE=brdeadflags (opt-in): a BR to a register target (tail
// call, veneer, interpreter dispatch) is flag-dead under abi_flags; a BR
// whose block builds its target from an ADR/ADRP (a switch table, a computed
// goto) keeps NZCV live, and strict flags keep every BR live.
FX_TEST(core_br_flags_dead_knob) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const std::vector<std::uint32_t> reg_target = {cmp, br(9)};
    const std::vector<std::uint32_t> computed_goto = {
        adr(false, 16, 10),                     // adr x10, table
        ldst_reg(3, 1, 11, 3, true, 10, 9),     // ldr x9, [x10, x11, lsl #3]
        cmp,
        br(9),
    };
    const std::vector<std::uint32_t> switch_table = {
        add_imm(false, true, true, 31, 14, 3),   // cmp w14, #3
        bcond(8, 6),                            // b.hi default
        adr(false, 20, 9),                      // adr x9, table
        ldst_reg(0, 1, 14, 2, false, 9, 8),     // ldrb w8, [x9, w14, uxtw]
        add_shift(true, false, false, 0, 8, 2, 9, 8),   // add x8, x9, x8, lsl #2
        br(8),
        ret(),                                  // default
        0x00000000u,                            // table
    };
    struct Case { const char* label; const std::vector<std::uint32_t>* words; bool dead_with_knob; };
    const Case cases[] = {
        {"register target", &reg_target, true},
        {"computed goto", &computed_goto, false},
        {"switch table", &switch_table, false},
    };
    for (const auto knob : {0u, static_cast<std::uint32_t>(core::knob_br_flags_dead)}) {
        core::set_p2_knobs_for_testing(knob);
        for (const auto& c : cases) {
            const bool dead = knob != 0 && c.dead_with_knob;
            if (!materializes_flags(translate_words(*c.words, false)))
                testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": strict flags not materialized");
            if (materializes_flags(translate_words(*c.words, true)) == dead)
                testing::report_failure(__FILE__, __LINE__, std::string(c.label) + (knob ? ": knob on" : ": knob off"));
        }
    }
    core::set_p2_knobs_for_testing(~0u);
}

// ---- pins written before they are observed ---------------------------------------

// x5 and x6 are hot in the loop (pinned) and written by MOVZ before anything
// reads them or may fault: the region entry does not load them
// (pins_dead_at_entry; TRANSMUTE_FX_CORE=nodeadpinloads loads every pin). The
// result matches the reference either way; without the loads the code is smaller.
FX_TEST(core_dead_pin_loads_skipped_at_entries) {
    using namespace a64;
    auto& r = runner();
    const std::vector<std::uint32_t> prog = {
        movw(true, 2, 0, 7, 5),                     // 0 movz x5, #7
        movw(true, 2, 0, 100, 6),                   // 1 movz x6, #100
        add_shift(true, false, false, 0, 5, 1, 5, 5),   // 2 L: add x5, x5, x5, lsl #1
        add_imm(true, false, false, 5, 5, 3),       // 3 add x5, x5, #3
        add_imm(true, true, true, 6, 6, 1),         // 4 subs x6, x6, #1
        bcond(1, -3),                               // 5 b.ne L
        add_imm(true, false, false, 7, 5, 1),       // 6 add x7, x5, #1
    };
    std::size_t sizes[2]{};
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_dead_pin_loads)}) {
        core::set_p2_knobs_for_testing(knob);
        sizes[knob ? 1 : 0] = translate_words(prog, true).code.size();
        for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(77000 + k), "dead pin loads " + std::to_string(knob));
    }
    core::set_p2_knobs_for_testing(~0u);
    FX_CHECK(sizes[0] < sizes[1]);
}

// ---- flags kept in EFLAGS around a clobbering instruction --------------------------

// A flags producer, one or two instructions that must clobber EFLAGS but not
// read or write NZCV (EOR/ORR/AND without S, shifts, bitfields, REV, ...),
// then a reader (CSEL family, CCMP, ADC, B.cond): save_flags_around keeps
// the flags in host form across the clobber (lahf/seto ... add al/sahf).
// Differential against the reference, NZCV included, with and without it.
FX_TEST(core_flags_saved_around_clobbers) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0x5a7ef1a9);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_flag_save)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 400 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            switch (rng.below(3)) {   // producer
            case 0: w.push_back(add_shift(rng.chance(60), rng.chance(50), true, rng.below(3), g.src(), rng.below(8), g.src(), g.dest())); break;
            case 1: w.push_back(add_imm(rng.chance(60), rng.chance(50), true, g.dest(), g.src_sp(), rng.below(4096))); break;
            default: w.push_back(logic_shift(rng.chance(60), 3, rng.below(4), false, g.src(), rng.below(8), g.src(), g.dest())); break;
            }
            for (unsigned k = 0, n = 1 + rng.below(2); k < n; ++k) {
                switch (rng.below(5)) {   // clobbers without touching NZCV
                case 0: w.push_back(logic_shift(rng.chance(60), rng.below(3), rng.below(4), rng.chance(30), g.src(), rng.below(16), g.src(), g.dest())); break;
                case 1: { auto x = g.logic_imm(); if (((x >> 29) & 3) == 3) x &= ~(1u << 29); w.push_back(x); break; }   // not ANDS
                case 2: w.push_back(g.bitfield()); break;
                case 3: w.push_back(g.dp1()); break;
                default: w.push_back(g.dp2()); break;
                }
            }
            switch (rng.below(4)) {   // reader
            case 0: w.push_back(g.csel()); break;
            case 1: w.push_back(g.ccmp()); break;
            case 2: w.push_back(g.adc()); break;
            default:
                w.push_back(bcond(rng.below(14), 2));
                w.push_back(add_imm(true, false, false, 3, 3, 1));
                break;
            }
            const auto ctx = r.context(0x4242 + i);
            if (!r.run(w, ctx, "flags saved " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    // subs; eor; csel; ret: the flags stay in EFLAGS (no conversion to ctx->nzcv) unless noflagsave.
    const std::vector<std::uint32_t> fixed = {
        add_shift(true, true, true, 1, 10, 1, 15, 15),        // subs x15, x15, x10, lsr #1
        logic_shift(true, 2, 0, false, 11, 0, 16, 17),        // eor x17, x16, x11
        csel(true, false, 16, 6, 0, 17, 17),                  // csel x17, x17, x16, vs
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    FX_CHECK(!materializes_flags(translate_words(fixed, true)));
    core::set_p2_knobs_for_testing(core::knob_no_flag_save);
    FX_CHECK(materializes_flags(translate_words(fixed, true)));
    core::set_p2_knobs_for_testing(~0u);
}

// ---- CCMP fused with its only reader -----------------------------------------------

// CMP/CMN; CCMP/CCMN (any condition and immediate NZCV); up to two fillers (a
// flag-free ADD, or an EOR that clobbers EFLAGS: the answer is parked); B.cond
// or a CSEL-family reader; then, half of the time, a compare that makes NZCV dead after the
// reader (the fusion's condition). Differential against the reference with
// and without the fusion; the fused form is branchless (smaller code).
FX_TEST(core_ccmp_fused_with_reader) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0xcc3f05e);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_ccmp_fusion)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 600 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            const bool sf = rng.chance(60);
            if (rng.chance(70)) w.push_back(add_shift(sf, true, true, 0, g.src(), 0, g.src(), 31));   // cmp
            else w.push_back(add_imm(sf, rng.chance(50), true, 31, g.src_sp(), rng.below(16)));       // cmp/cmn #imm
            w.push_back(g.ccmp());
            for (unsigned k = 0, n = rng.below(3); k < n; ++k) {   // fillers: flag-free ADD, or EOR (parks the answer)
                if (rng.chance(50)) w.push_back(add_imm(true, false, false, g.dest(), g.src_sp(), rng.below(64)));
                else w.push_back(logic_shift(true, 2, 0, false, g.src(), 0, g.src(), g.dest()));
            }
            if (rng.chance(50)) {
                w.push_back(g.csel());
            } else {
                w.push_back(bcond(rng.below(14), 2));
                w.push_back(add_imm(true, false, false, 3, 3, 1));
            }
            if (rng.chance(50)) w.push_back(add_shift(true, true, true, 0, 2, 0, 1, 31));   // cmp x1, x2: NZCV dead before
            const auto ctx = r.context(0x7777 + i);
            if (!r.run(w, ctx, "ccmp fusion " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    const std::vector<std::uint32_t> fixed = {
        add_imm(true, false, true, 31, 16, 1),                // cmn x16, #1
        ccmp(false, true, true, 2, 4, 12, 1),                 // ccmp w1, #2, #4, gt
        add_imm(true, false, false, 16, 17, 11),              // add x16, x17, #11 (between, flag-free)
        csel(true, false, 16, 1, 0, 17, 16),                  // csel x16, x17, x16, ne
        add_shift(true, true, true, 0, 8, 0, 0, 31),          // cmp x0, x8
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    const auto fused = translate_words(fixed, true).code.size();
    core::set_p2_knobs_for_testing(core::knob_no_ccmp_fusion);
    const auto branchy = translate_words(fixed, true).code.size();
    core::set_p2_knobs_for_testing(~0u);
    FX_CHECK(fused < branchy);
}

// ---- GPR results reuse the destination's cached host ------------------------------

// Random straight-line and diamond code (data processing, loads, compares and
// branches): differential with and without reusable_gpr, and with the
// opt-in mergedirty (dirty values into merge points). A max(x8, 3)
// diamond keeps x8 in one host on both arms, so the merge needs no reload.
FX_TEST(core_gpr_dest_reuse) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0x6e05e);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_gpr_reuse), static_cast<unsigned>(core::knob_no_merge_dirty),
                                static_cast<unsigned>(core::knob_no_merge_dirty | core::knob_no_gpr_reuse)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 300 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            for (unsigned k = 0, n = 3 + rng.below(6); k < n; ++k) {
                switch (rng.below(7)) {
                case 0: w.push_back(g.add_sub_imm()); break;
                case 1: w.push_back(g.logic_shift()); break;
                case 2: w.push_back(g.move_wide()); break;
                case 3: w.push_back(g.csel()); break;
                case 4: w.push_back(g.bitfield()); break;
                case 5: w.push_back(g.load_store()); break;
                default:
                    w.push_back(add_shift(true, true, true, 0, g.src(), 0, g.src(), 31));   // cmp
                    w.push_back(bcond(rng.below(14), 2));
                    w.push_back(g.add_sub_imm());
                    break;
                }
            }
            const auto ctx = r.context(0x9191 + i);
            if (!r.run(w, ctx, "gpr reuse " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    const std::vector<std::uint32_t> diamond = {
        add_imm(true, true, true, 31, 8, 3),        // cmp x8, #3
        bcond(10, 2),                               // b.ge L
        movw(true, 2, 0, 3, 8),                     // mov x8, #3
        add_imm(true, false, false, 8, 8, 1),       // L: add x8, x8, #1
        add_imm(true, false, false, 9, 8, 2),       // add x9, x8, #2
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    const auto reuse = translate_words(diamond, true).code.size();
    core::set_p2_knobs_for_testing(core::knob_no_gpr_reuse);
    const auto fresh = translate_words(diamond, true).code.size();
    core::set_p2_knobs_for_testing(~0u);
    FX_CHECK(reuse <= fresh);
}

// ---- BR/BLR targets already in rcx --------------------------------------------------

// The target of BR/BLR computed into rcx by the register cache (add x9, x10,
// #4) is used in place: no reload of x9 from its context slot after the exit's
// stores (take_value). Behaviour: core_calls_returns_rsb.
FX_TEST(core_indirect_target_not_reloaded) {
    using namespace a64;
    // mov rcx, qword ptr [r15 + x_disp(9)] (disp8 -56): 49 8b 4f c8
    static constexpr std::uint8_t kReload[] = {0x49, 0x8b, 0x4f, 0xc8};
    for (const auto branch : {br(9), blr(9)}) {
        // x1-x4 take r8-r11 (dirty), so x9 lands in rcx, the indirect jump's register.
        const std::vector<std::uint32_t> words = {add_imm(true, false, false, 1, 10, 1), add_imm(true, false, false, 2, 10, 2),
                                                  add_imm(true, false, false, 3, 10, 3), add_imm(true, false, false, 4, 10, 5),
                                                  add_imm(true, false, false, 9, 10, 4), branch};
        const auto region = translate_words(words, true);
        FX_CHECK(std::search(region.code.begin(), region.code.end(), std::begin(kReload), std::end(kReload)) == region.code.end());
    }
    // A target that is a tier-2 copy alias (ldr x2, [x21, x4, lsl #3]; mov x17,
    // x2; br x17: V8's dispatch keeps the handler address in two registers)
    // with no register spare: promoted to its host's entry, not stored and
    // reloaded (galias_promote; fx perf lead's jitless profile). x3-x7 fill
    // the other cache registers.
    // mov rcx, qword ptr [r15 + x_disp(17)] (disp8 8): 49 8b 4f 08
    static constexpr std::uint8_t kReload17[] = {0x49, 0x8b, 0x4f, 0x08};
    core::PlanOverrides o = core::default_plan_overrides();
    o.t2_no_alloc = true;   // x17 a cache entry, not a tier-2 pin
    core::set_overrides_for_testing(&o);
    for (const auto branch : {br(17), blr(17), ret(17)}) {
        const std::vector<std::uint32_t> words = {movw(true, 2, 0, 1, 3), movw(true, 2, 0, 2, 4), movw(true, 2, 0, 3, 5),
                                                  movw(true, 2, 0, 4, 6), movw(true, 2, 0, 5, 7), ldst_reg(3, 1, 4, 3, true, 21, 2),
                                                  logic_shift(true, 1, 0, false, 2, 0, 31, 17), branch};
        for (const unsigned knob : {static_cast<unsigned>(core::knob_no_alias_target), 0u}) {
            core::set_p2_knobs_for_testing(knob);
            const auto region = translate_words(words, true);
            const bool reloads = std::search(region.code.begin(), region.code.end(), std::begin(kReload17), std::end(kReload17)) !=
                                 region.code.end();
            FX_CHECK_EQ(reloads, knob != 0);
        }
    }
    // Behaviour: adr x2, T; mov x17, x2; x3-x7; br/blr x17; T: add x8, x17, #1.
    auto& r = runner();
    for (const auto branch : {br(17), blr(17)}) {
        const std::vector<std::uint32_t> prog = {adr(false, 32, 2), logic_shift(true, 1, 0, false, 2, 0, 31, 17), movw(true, 2, 0, 1, 3),
                                                 movw(true, 2, 0, 2, 4), movw(true, 2, 0, 3, 5), movw(true, 2, 0, 4, 6),
                                                 movw(true, 2, 0, 5, 7), branch, add_imm(true, false, false, 8, 17, 1)};
        for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_alias_target)}) {
            core::set_p2_knobs_for_testing(knob);
            for (unsigned k = 0; k < 3; ++k) r.run(prog, r.context(7100 + k), "alias target " + std::to_string(knob));
        }
    }
    core::set_p2_knobs_for_testing(~0u);
    core::set_overrides_for_testing(nullptr);
}

// Regression (round-4 deep fuzz, seed 40027669 variant 0): a CCMP fused with a
// later reader across an EXTR and an SMULH. park_bool held the scratch it
// parked the answer with; when that was rax or rdx, SMULH's take() threw
// "register in use". Translation must succeed and match the reference, with
// and without the fusion.
FX_TEST(core_ccmp_fusion_parks_without_holding_a_register) {
    auto& r = runner();
    const std::vector<std::uint32_t> prog = {
        0x139d339bu, 0xba5bab6du, 0x94000007u, 0xf10007ffu, 0x8b8e349au, 0x38c407ebu, 0xd3407ec6u, 0xfa4c9221u, 0x1400000au,
        0x31001c82u, 0xb81f263au, 0xb10472ffu, 0xfa59a0eeu, 0x93c389c0u, 0x9b4e7d34u, 0x9ba25560u, 0xda8305c0u, 0xd65f03c0u,
    };
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_ccmp_fusion)}) {
        core::set_p2_knobs_for_testing(knob);
        for (const bool abi : {false, true}) (void)translate_words(prog, abi);
        for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(40027669u + k), "ccmp fusion park " + std::to_string(knob));
    }
    core::set_p2_knobs_for_testing(~0u);
}

// Wave D: in-place RMW ALU reuse (ORR x6, x28, x6), BFI zero32 mask skip,
// in-place RBIT+CLZ pair, and ALU->CBZ/CBNZ zero-flag forwarding.
FX_TEST(core_wave_d_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. In-place RMW ORR x6, x28, x6 & ADD x4/x5, x28, #imm + ORR -> CBZ/CBNZ ZF reuse.
    const std::vector<std::uint32_t> rmw_and_zf = {
        add_imm(true, false, false, 4, 28, 0x2d),            // add x4, x28, #0x2d
        add_imm(true, false, false, 5, 28, 0x11),            // add x5, x28, #0x11
        add_imm(true, false, false, 6, 4, 0x4),              // add x6, x4, #4
        logic_shift(true, 1, 0, false, 6, 0, 28, 6),         // orr x6, x28, x6 (in-place RMW!)
        logic_shift(false, 1, 0, false, 7, 0, 8, 7),         // orr w7, w8, w7 -> sets ZF
        cbz(false, false, 2, 7),                             // cbz w7, +2 (reuses ZF)
        add_imm(true, false, false, 9, 6, 1),                // add x9, x6, #1
        logic_imm(false, 0, 0, 0, 3, 7, 7),                  // and w7, w7, #0xf -> sets ZF
        cbz(false, true, 2, 7),                              // cbnz w7, +2 (reuses ZF)
        add_imm(true, false, false, 10, 5, 3),               // add x10, x5, #3
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xd100 + k);
        if (k % 2 == 0) ctx.x[7] = ctx.x[8] = 0;
        else if (k % 4 == 1) { ctx.x[7] = 0x10; ctx.x[8] = 0; }
        r.run(rmw_and_zf, ctx, "wave d rmw/zf " + std::to_string(k));
    }

    // 2. BFI X9, X8, #32, #32 after W-register write (ext_zero32 skips `and x9, 0xffffffff`).
    // BFI X9, X8, #32, #32: sf=1, opc=01, N=1, immr=32, imms=31 -> 0xb3607d09
    const std::vector<std::uint32_t> bfi_z32 = {
        add_imm(false, false, false, 9, 10, 5),              // add w9, w10, #5 (ext_zero32!)
        0xb3607d09u,                                         // bfi x9, x8, #32, #32
        ret(),
    };
    for (unsigned k = 0; k < 4; ++k) r.run(bfi_z32, r.context(0xd200 + k), "wave d bfi z32 " + std::to_string(k));

    // 3. In-place RBIT X11, X11; CLZ X0, X11 followed by a faulting store (RBIT cannot be elided,
    //    but TZCNT breaks the dependency chain while leaving X11 bit-reversed!).
    // RBIT X11, X11: 0xdac0016b; CLZ X0, X11: 0xdac01160; STR X0, [SP]: 0xf90003e0
    const std::vector<std::uint32_t> rbit_inplace = {
        0xdac0016bu,                                         // rbit x11, x11
        0xdac01160u,                                         // clz  x0, x11
        0xf90003e0u,                                         // str  x0, [sp]
        ret(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xd300 + k);
        if (k == 0) ctx.x[11] = 0;
        else if (k == 1) ctx.x[11] = 1ull << 63;
        else if (k == 2) ctx.x[11] = 1ull << 31;
        r.run(rbit_inplace, ctx, "wave d rbit+clz inplace " + std::to_string(k));
    }
}

// Wave E: direct MUL (pinned/unpinned/in-place/commutative), SBFX SmiUntag
// (movsxd+sar), shift->CBZ/CBNZ ZF forwarding, and single-reader boolean flag
// parking across long ALU chains (ANDS -> 10 ALU ops -> B.EQ / CSEL).
FX_TEST(core_wave_e_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. Direct MUL (32-bit & 64-bit, in-place rn/rm, fresh dst, square x*x)
    //    + SBFX Xd, Xn, #1, #31 (SmiUntag) + LSL/LSR -> CBZ/CBNZ.
    // MUL Wd, Wn, Wm = MADD Wd, Wn, Wm, WZR: 0x1b007c00 | (rm<<16) | (rn<<5) | rd
    // MUL Xd, Xn, Xm = MADD Xd, Xn, Xm, XZR: 0x9b007c00 | (rm<<16) | (rn<<5) | rd
    const auto mul32 = [](unsigned rd, unsigned rn, unsigned rm) { return 0x1b007c00u | (rm << 16) | (rn << 5) | rd; };
    const auto mul64 = [](unsigned rd, unsigned rn, unsigned rm) { return 0x9b007c00u | (rm << 16) | (rn << 5) | rd; };
    const std::vector<std::uint32_t> mul_sbfx_zf = {
        mul32(19, 19, 20),                                   // mul w19, w19, w20 (pinned in-place rn)
        mul32(20, 19, 20),                                   // mul w20, w19, w20 (pinned in-place rm)
        mul32(21, 19, 20),                                   // mul w21, w19, w20 (pinned fresh dst)
        mul32(8, 8, 9),                                      // mul w8, w8, w9 (unpinned in-place rn)
        mul32(9, 8, 9),                                      // mul w9, w8, w9 (unpinned in-place rm)
        mul32(10, 8, 9),                                     // mul w10, w8, w9 (unpinned fresh dst)
        mul64(11, 11, 11),                                   // mul x11, x11, x11 (square)
        bitfield(true, 0, 1, 31, 10, 12),                    // sbfx x12, x10, #1, #31 (SmiUntag -> movsxd + sar)
        cbz(true, false, 2, 12),                             // cbz x12, +2 (reuses sar ZF)
        add_imm(true, false, false, 13, 12, 7),              // add x13, x12, #7
        bitfield(false, 2, 31, 30, 8, 8),                    // lsl w8, w8, #1 (sets ZF)
        cbz(false, true, 2, 8),                              // cbnz w8, +2 (reuses shl ZF)
        add_imm(false, false, false, 14, 9, 3),              // add w14, w9, #3
        bitfield(false, 2, 1, 31, 9, 9),                     // lsr w9, w9, #1 (sets ZF)
        cbz(false, false, 2, 9),                             // cbz w9, +2 (reuses shr ZF)
        add_imm(false, false, false, 15, 10, 5),             // add w15, w10, #5
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0xe100 + k);
        if (k == 0) { ctx.x[8] = 0x80000000u; ctx.x[9] = 1; ctx.x[10] = 0; }
        else if (k == 1) { ctx.x[8] = 0xffffffffu; ctx.x[9] = 0x80000001u; }
        r.run(mul_sbfx_zf, ctx, "wave e mul/sbfx/zf " + std::to_string(k));
    }

    // 2. Single-reader boolean flag parking across 8 clobbering ALU ops (Sobol pattern).
    // ANDS W11, W11, W8 -> 8 EOR/MUL/ADD ops -> B.EQ (NZCV dead after B.EQ).
    const std::vector<std::uint32_t> long_flag_park = {
        logic_shift(false, 3, 0, false, 8, 0, 11, 11),       // ands w11, w11, w8
        mul32(12, 12, 13),                                   // clobbers EFLAGS -> triggers park_single_reader_bool
        logic_shift(false, 2, 0, false, 12, 0, 14, 14),      // eor w14, w14, w12
        add_imm(false, false, false, 14, 14, 0x123),         // add w14, w14, #0x123
        mul32(14, 14, 15),                                   // mul w14, w14, w15
        logic_shift(false, 2, 0, false, 14, 0, 15, 15),      // eor w15, w15, w14
        bitfield(false, 2, 16, 31, 15, 15),                  // lsr w15, w15, #16
        bcond(0, 2),                                         // b.eq +2 (consumes parked bool)
        add_imm(false, false, false, 0, 14, 1),              // add w0, w14, #1
        add_imm(true, true, true, 31, 0, 0),                 // cmp x0, #0 (kills NZCV)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xe200 + k);
        if (k % 2 == 0) { ctx.x[8] = 0; ctx.x[11] = 0x55; }
        else { ctx.x[8] = 0xff; ctx.x[11] = 0x55; }
        r.run(long_flag_park, ctx, "wave e flag park " + std::to_string(k));
    }
}

// Wave F: indexed-register offset folding (ADD+LDR [base, idx] and
// UBFIZ/LSL+ADD+LDR [base, idx]), ORR/AND/EOR -> TST Xd, Xd flag forwarding,
// and dead-temp LDR literal + CMP fusion.
FX_TEST(core_wave_f_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. FixedArray-style indexed offset folding:
    //    - ADD x11, x11, #7; LDR w11, [x16, x11] (2-insn self-load)
    //    - UBFIZ x11, x10, #2, #32; ADD x11, x11, #7; LDR w11, [x16, x11] (3-insn self-load)
    //    - LSL x12, x13, #3; ADD x12, x12, #8; LDR x14, [x16, x12]; MOV x12, #1 (3-insn dead-after)
    //    - UBFIZ x15, x10, #2, #32; ADD x15, x15, #4; STR w8, [x17, x15]; MOV x15, #2 (3-insn store dead-after)
    const std::vector<std::uint32_t> indexed_folds = {
        add_imm(true, false, false, 11, 11, 7),              // add x11, x11, #7
        ldst_reg(2, 1, 11, 3, false, 16, 11),                // ldr w11, [x16, x11]
        bitfield(true, 2, 62, 31, 10, 11),                   // ubfiz x11, x10, #2, #32 (garbage upper 32 of x10!)
        add_imm(true, false, false, 11, 11, 7),              // add x11, x11, #7
        ldst_reg(2, 1, 11, 3, false, 16, 11),                // ldr w11, [x16, x11]
        add_imm(false, false, false, 10, 10, 1),             // add w10, w10, #1 (ext_zero32!)
        bitfield(true, 2, 62, 31, 10, 12),                   // ubfiz x12, x10, #2, #32
        add_imm(true, false, false, 12, 12, 7),              // add x12, x12, #7
        ldst_reg(2, 1, 12, 3, false, 16, 12),                // ldr w12, [x16, x12]
        bitfield(true, 2, 61, 60, 13, 14),                   // lsl x14, x13, #3
        add_imm(true, false, false, 14, 14, 8),              // add x14, x14, #8
        ldst_reg(3, 1, 14, 3, false, 16, 15),                // ldr x15, [x16, x14]
        movw(true, 2, 0, 1, 14),                             // mov x14, #1 (kills x14)
        bitfield(true, 2, 62, 31, 10, 14),                   // ubfiz x14, x10, #2, #32
        add_imm(true, false, false, 14, 14, 4),              // add x14, x14, #4
        ldst_reg(2, 0, 14, 3, false, 17, 8),                 // str w8, [x17, x14]
        movw(true, 2, 0, 2, 14),                             // mov x14, #2 (kills x14)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xf100 + k);
        ctx.x[11] = (k * 4u) & 63u;
        ctx.x[10] = (0xdeadbeefULL << 32) | ((k * 3u) & 31u);   // non-zero upper 32 bits!
        ctx.x[13] = k & 15u;
        r.run(indexed_folds, ctx, "wave f indexed fold " + std::to_string(k));
    }

    // 2. ORR/AND/EOR -> TST Xd, Xd exact NZCV forwarding (N, Z, C=0, V=0).
    const std::vector<std::uint32_t> logic_tst = {
        logic_shift(false, 1, 0, false, 9, 0, 8, 8),         // orr w8, w8, w9
        logic_shift(false, 3, 0, false, 8, 0, 8, 31),        // tst w8, w8 (elided!)
        csel(false, false, 10, 0, 0, 11, 0),                 // csel w0, w11, w10, eq
        csel(false, false, 10, 4, 0, 11, 1),                 // csel w1, w11, w10, mi (tests N!)
        logic_imm(true, 0, 1, 0, 3, 12, 12),                 // and x12, x12, #0xf
        logic_shift(true, 3, 0, false, 12, 0, 12, 31),       // tst x12, x12 (elided!)
        bcond(0, 2),                                         // b.eq +2
        add_imm(true, false, false, 2, 2, 9),                // add x2, x2, #9
        logic_shift(true, 2, 0, false, 13, 0, 14, 14),       // eor x14, x14, x13
        logic_shift(true, 3, 0, false, 14, 0, 14, 31),       // tst x14, x14 (elided!)
        csel(true, false, 10, 4, 0, 11, 3),                  // csel x3, x11, x10, mi
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xf200 + k);
        if (k == 0) { ctx.x[8] = ctx.x[9] = 0; ctx.x[12] = 0; ctx.x[13] = ctx.x[14] = 0; }
        else if (k == 1) { ctx.x[8] = 0x80000000u; ctx.x[9] = 0; ctx.x[13] = 1ull << 63; ctx.x[14] = 0; }
        else if (k == 2) { ctx.x[8] = 0x7fffffffu; ctx.x[9] = 0; ctx.x[12] = 0x10; }
        r.run(logic_tst, ctx, "wave f logic->tst " + std::to_string(k));
    }

    // 3. LDR Wt/Xt, =literal; CMP Wn/Xn, Wt/Xt fusion when Wt/Xt is dead after CMP.
    const std::vector<std::uint32_t> lit_cmp = {
        ldr_literal(0, -10, 16),                             // ldr w16, [pc - 40]
        add_shift(false, true, true, 0, 16, 0, 8, 31),       // cmp w8, w16 (fused!)
        movw(false, 2, 0, 0x42, 16),                         // mov w16, #0x42 (kills w16)
        csel(false, false, 10, 0, 0, 11, 0),                 // csel w0, w11, w10, eq
        ldr_literal(1, -20, 17),                             // ldr x17, [pc - 80]
        add_shift(true, true, true, 0, 17, 0, 9, 31),        // cmp x9, x17 (fused!)
        movw(true, 2, 0, 0x99, 17),                          // mov x17, #0x99 (kills x17)
        csel(true, false, 10, 11, 0, 11, 1),                 // csel x1, x11, x10, lt
        nop(),
    };
    const auto* pool32 = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base() - 40));
    const auto* pool64 = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(r.program_base() + 16 - 80));
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0xf300 + k);
        if (k == 0) { ctx.x[8] = *pool32; ctx.x[9] = *pool64; }
        else if (k == 1) { ctx.x[8] = *pool32 - 1; ctx.x[9] = *pool64 + 1; }
        r.run(lit_cmp, ctx, "wave f ldr+cmp " + std::to_string(k));
    }
}

// Wave H: CSET/CSETM -> CBZ/CBNZ direct flag branch, generalized masked 2/3-insn
// UBFIZ+[ADD/SUB]+LDR/STR folding, commutative shifted logic, TBZ/CBZ gpr_read_soon
// cache load, SUBS/ADDS -> CBZ/CBNZ preserving live flags, and Tier-1 dead-store
// elimination + GPR copy aliases on complete lazy regions.
FX_TEST(core_wave_h_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. CSET / CSETM -> CBZ / CBNZ (32-bit, 64-bit, cross-width, live NZCV after branch).
    // CSINC Wd, WZR, WZR, inv_cond = CSET Wd, cond; CSINV = CSETM.
    const std::vector<std::uint32_t> cset_cbz = {
        add_imm(false, true, true, 31, 8, 2),                // cmp w8, #2
        csel(false, false, 31, 1, 1, 31, 11),                // cset w11, eq (csinc w11, wzr, wzr, ne)
        cbz(false, true, 2, 11),                             // cbnz w11, +2 (branches on eq; NZCV stays live!)
        add_imm(false, false, false, 0, 0, 1),               // add w0, w0, #1
        csel(false, false, 10, 0, 0, 9, 1),                  // csel w1, w9, w10, eq (reads preserved NZCV!)
        add_shift(true, true, true, 0, 13, 0, 12, 31),       // cmp x12, x13
        csel(true, true, 31, 11, 0, 31, 14),                 // csetm x14, ge (csinv x14, xzr, xzr, lt)
        cbz(false, false, 2, 14),                            // cbz w14, +2 (cross-width 64->32!)
        add_imm(true, false, false, 2, 2, 5),                // add x2, x2, #5
        csel(true, false, 10, 10, 0, 9, 3),                  // csel x3, x9, x10, ge (reads preserved NZCV!)
        nop(),
    };
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x10100 + k);
        ctx.x[8] = k % 3;
        ctx.x[12] = static_cast<std::uint64_t>(static_cast<std::int64_t>(k) - 6);
        ctx.x[13] = 0;
        r.run(cset_cbz, ctx, "wave h cset->cbz " + std::to_string(k));
    }

    // 2. Generalized 3-insn masked UBFIZ + ADD/SUB + LDR/STR & 2-insn UBFIZ/LSL + LDR/STR,
    //    including LoadIC self-load (rn == rd), len=8/16 (movzx) and len=11 (and), plus live flags!
    const std::vector<std::uint32_t> ubfiz_folds = {
        bitfield(true, 2, 62, 10, 10, 10),                   // ubfiz x10, x10, #2, #11 (self-load!)
        add_imm(true, true, false, 10, 10, 1),               // sub x10, x10, #1
        ldst_reg(2, 1, 10, 3, false, 16, 10),                // ldr w10, [x16, x10]
        bitfield(true, 2, 62, 7, 11, 12),                    // ubfiz x12, x11, #2, #8 (movzx!)
        add_imm(true, false, false, 12, 12, 4),              // add x12, x12, #4
        ldst_reg(2, 1, 12, 3, false, 16, 12),                // ldr w12, [x16, x12]
        add_imm(true, true, true, 31, 8, 5),                 // cmp x8, #5 (flags live across fold!)
        bitfield(true, 2, 62, 10, 11, 13),                   // ubfiz x13, x11, #2, #11 (must NOT clobber flags!)
        add_imm(true, false, false, 13, 13, 4),              // add x13, x13, #4
        ldst_reg(2, 1, 13, 3, false, 16, 13),                // ldr w13, [x16, x13]
        csel(true, false, 10, 0, 0, 12, 0),                  // csel x0, x12, x10, eq (checks flags intact!)
        bitfield(true, 2, 63, 7, 11, 14),                    // ubfiz x14, x11, #1, #8 (2-insn movzx!)
        ldst_reg(1, 1, 14, 3, false, 16, 14),                // ldrh w14, [x16, x14]
        bitfield(true, 2, 61, 60, 15, 1),                    // lsl x1, x15, #3 (2-insn LSL!)
        ldst_reg(3, 1, 1, 3, false, 16, 1),                  // ldr x1, [x16, x1]
        bitfield(true, 2, 62, 15, 11, 2),                    // ubfiz x2, x11, #2, #16 (movzx 16!)
        add_imm(true, false, false, 2, 2, 8),                // add x2, x2, #8
        ldst_reg(2, 0, 2, 3, false, 17, 10),                 // str w10, [x17, x2]
        movw(true, 2, 0, 7, 2),                              // mov x2, #7 (kills x2)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x10200 + k);
        ctx.x[10] = 0xffff'ffff'ffff'f800ULL | (1u + (k & 7u));   // upper bits must be masked!
        ctx.x[11] = 0xdead'beef'0001'0000ULL | (k & 7u);
        ctx.x[15] = k & 7u;
        ctx.x[8] = (k % 2 == 0) ? 5u : 6u;
        r.run(ubfiz_folds, ctx, "wave h ubfiz fold " + std::to_string(k));
    }

    // 3. Commutative shifted logic (EOR/ORR/AND/ANDS), TBZ/CBZ + LDR, SUBS/ADDS -> CBNZ loop with live NZCV.
    const std::vector<std::uint32_t> logic_br_loop = {
        logic_shift(true, 2, 1, false, 11, 12, 11, 12),      // eor x12, x11, x11, lsr #12 (LoadIC hash!)
        logic_shift(true, 1, 0, false, 12, 3, 11, 12),       // orr x12, x11, x12, lsl #3 (in-place rm == rd!)
        logic_shift(true, 3, 1, false, 11, 4, 12, 13),       // ands x13, x12, x11, lsr #4 (flags + direct dst!)
        csel(true, false, 12, 0, 0, 11, 0),                  // csel x0, x11, x12, eq
        tbz(true, 0, 2, 16),                                 // tbnz w16, #0, +2 (gpr_read_soon on x16!)
        ldst_uimm(2, 1, 0, 16, 1),                           // ldr w1, [x16]
        cbz(true, false, 2, 17),                             // cbz x17, +2 (gpr_read_soon on x17!)
        ldst_uimm(2, 1, 0, 17, 2),                           // ldr w2, [x17]
        movw(false, 2, 0, 6, 14),                            // mov w14, #6
        add_imm(true, false, false, 3, 3, 7),                // loop: add x3, x3, #7
        add_imm(true, true, true, 14, 14, 1),                // subs x14, x14, #1
        cbz(true, true, -2, 14),                             // cbnz x14, loop (reuses ZF, keeps host_sub live!)
        csel(true, false, 3, 0, 0, 1, 4),                    // csel x4, x1, x3, eq (reads NZCV from final SUBS!)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x10300 + k);
        if (k == 0) ctx.x[11] = 0;
        r.run(logic_br_loop, ctx, "wave h logic/br/loop " + std::to_string(k));
    }

    // 4. Tier-1 lazy loop-free region (dead-store elimination + GPR copy aliases).
    const std::vector<std::uint32_t> lazy_loadic = {
        logic_shift(true, 1, 0, false, 2, 0, 31, 9),         // mov x9, x2 (galias)
        add_imm(true, false, false, 10, 9, 13),              // add x10, x9, #13
        logic_shift(true, 2, 1, false, 10, 5, 10, 11),       // eor x11, x10, x10, lsr #5
        add_imm(true, false, false, 12, 11, 7),              // add x12, x11, #7
        add_imm(true, false, false, 13, 12, 3),              // add x13, x12, #3
        add_imm(true, false, false, 14, 13, 1),              // add x14, x13, #1
        movw(true, 2, 0, 1, 9),                              // overwrites x9 (dead before!)
        movw(true, 2, 0, 2, 10),                             // overwrites x10 (dead before!)
        movw(true, 2, 0, 3, 11),                             // overwrites x11 (dead before!)
        movw(true, 2, 0, 4, 12),                             // overwrites x12 (dead before!)
        add_shift(true, false, false, 0, 14, 0, 13, 0),      // add x0, x13, x14
        nop(),
    };
    const bool old_lazy = r.machine.options.lazy;
    r.machine.options.lazy = true;
    for (unsigned k = 0; k < 6; ++k) r.run(lazy_loadic, r.context(0x10400 + k), "wave h lazy t1 " + std::to_string(k));
    r.machine.options.lazy = old_lazy;
}

// Wave I: upgraded target_flags_dead (32-insn budget + unconditional B veneers),
// UBFX lsb==0, known_constant ALU/CMP/LEA folding, dead-temp MOVZ/MOVN[+MOVK]
// fusion with CMP/ADD/SUB/STR, and adjacent non-flag ADD/SUB #imm fusion.
FX_TEST(core_wave_i_target_flags_dead) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    auto& r = runner();
    const auto translate = [&](const std::vector<std::uint32_t>& words, bool image) {
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
        code.image = image;
        TranslateOptions options;
        options.max_instructions = 2;
        return translate_region(r.program_base(), code, options);
    };
    const auto lists = [&](const TranslatedRegion& region, std::uint64_t begin, std::uint64_t end) {
        for (const auto& range : region.guest_ranges)
            if (range.first == begin && range.second == end) return true;
        return false;
    };
    const bool on = core::codegen_on(core::knob_no_dead_targets);

    // 1. Long prologue (> 16 insns, <= 32 insns) before first CMP: flags dead.
    //    (End with csel rather than ret so call inlining does not inline the target.)
    std::vector<std::uint32_t> long_prologue = {cmp12, bl(2), nop()};
    for (unsigned k = 0; k < 22; ++k) long_prologue.push_back(add_imm(true, false, false, 9, 9, 1));
    long_prologue.push_back(cmp34);
    long_prologue.push_back(csel);
    const auto reg_long = translate(long_prologue, true);
    FX_CHECK_EQ(contains(reg_long, kRawStore), !on);
    const auto t_long = r.program_base() + 12;
    FX_CHECK_EQ(lists(reg_long, t_long, t_long + 23 * 4), on);

    // 2. Unconditional B veneer -> B veneer -> CMP: follows up to 2 hops and records all slices.
    // word 0: cmp12; word 1: bl +2 (word 3); word 2: nop;
    // word 3: b +2 (word 5); word 4: nop;
    // word 5: b +2 (word 7); word 6: nop;
    // word 7: nop; word 8: cmp34; word 9: csel.
    const std::vector<std::uint32_t> two_hop = {cmp12, bl(2), nop(), b(2), nop(), b(2), nop(), nop(), cmp34, csel};
    const auto reg_hop = translate(two_hop, true);
    FX_CHECK_EQ(contains(reg_hop, kRawStore), !on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 3 * 4, r.program_base() + 4 * 4), on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 5 * 4, r.program_base() + 6 * 4), on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 7 * 4, r.program_base() + 9 * 4), on);

    // 3. Veneer into a target that reads flags first, a B cycle, or 3 hops: stays live (kRawStore present).
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(2), nop(), csel, cmp34}, true), kRawStore));
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(0)}, true), kRawStore));
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(2), nop(), b(2), nop(), b(2), nop(), cmp34}, true), kRawStore));
    FX_CHECK(contains(translate(two_hop, false), kRawStore));   // non-image code never scanned
}

FX_TEST(core_wave_i_const_and_add_fusions) {
    using namespace a64;
    auto& r = runner();

    // 1. UBFX lsb==0, dead-temp MOVZ/MOVN[+MOVK] + CMP/ADD/SUB/STR,
    //    known_constant ALU/CMP/LEA reuse, and adjacent non-flag ADD/SUB #imm.
    const std::vector<std::uint32_t> prog = {
        // UBFX W8, W9, #0, #5 (lsb == 0: must not emit rorx 0)
        bitfield(false, 2, 0, 4, 9, 8),
        // UBFX X10, X11, #0, #13
        bitfield(true, 2, 0, 12, 11, 10),
        // MOVZ + MOVK + CMP (dead temp w12)
        movw(false, 2, 0, 0xfffd, 12),
        movw(false, 3, 1, 0x0002, 12),
        add_shift(false, true, true, 0, 12, 0, 8, 31),       // cmp w8, w12 (0x2fffd)
        movw(false, 2, 0, 1, 12),                            // kills w12
        csel(false, false, 10, 0, 0, 9, 0),                  // csel w0, w9, w10, eq
        // MOVN + CMP (64-bit negative imm32, dead temp x12)
        movw(true, 0, 0, 0x007c, 12),                        // movn x12, #0x7c (~0x7c = -125)
        add_shift(true, true, true, 0, 12, 0, 11, 31),       // cmp x11, x12
        movw(true, 2, 0, 2, 12),                             // kills x12
        csel(true, false, 10, 11, 0, 9, 1),                  // csel x1, x9, x10, lt
        // MOVZ + ADD (self-overwrite, Cycles pattern) and MOVZ + SUB (dead temp)
        movw(true, 2, 0, 0xc758, 12),                        // movz x12, #0xc758
        add_shift(true, false, false, 0, 12, 0, 10, 12),     // add x12, x10, x12
        movw(true, 2, 0, 0x1234, 13),                        // movz x13, #0x1234
        add_shift(true, true, false, 0, 13, 0, 12, 2),       // sub x2, x12, x13
        movw(true, 2, 0, 3, 13),                             // kills x13
        // MOVZ + STR (dead temp, disp8; both non-zero imm and 0, plus imm==1 safe fallback)
        movw(false, 2, 0, 0x4242, 13),
        ldst_uimm(2, 0, 2, 17, 13),                          // str w13, [x17, #8]
        movw(false, 2, 0, 0, 13),
        ldst_uimm(2, 0, 3, 17, 13),                          // str w13, [x17, #12]
        movw(false, 2, 0, 1, 13),                            // imm == 1: keeps relocation hygiene
        ldst_uimm(2, 0, 4, 17, 13),                          // str w13, [x17, #16]
        movw(true, 0, 0, 5, 13),                             // movn x13, #5 (-6)
        ldst_uimm(3, 0, 3, 17, 13),                          // str x13, [x17, #24]
        movw(true, 2, 0, 4, 13),                             // kills x13
        // known_constant reuse across ADD, SUBS, CMP, AND, ORR, EOR, TST (x14 kept live!)
        movw(true, 2, 0, 0x00ff, 14),                        // x14 = 0xff (reused, not dead)
        add_shift(true, false, false, 0, 14, 0, 2, 3),       // add x3, x2, x14
        add_shift(true, false, false, 0, 2, 0, 14, 4),       // add x4, x14, x2 (commutative)
        logic_shift(true, 0, 0, false, 14, 0, 11, 5),        // and x5, x11, x14 (movzx!)
        logic_shift(true, 1, 0, false, 14, 0, 5, 6),         // orr x6, x5, x14
        logic_shift(true, 2, 0, false, 14, 0, 6, 7),         // eor x7, x6, x14
        logic_shift(true, 3, 0, false, 14, 0, 11, 31),       // tst x11, x14
        csel(true, false, 6, 0, 0, 7, 15),                   // csel x15, x7, x6, eq
        add_shift(true, true, true, 0, 14, 0, 3, 3),         // subs x3, x3, x14
        csel(true, false, 4, 2, 0, 5, 6),                    // csel x6, x5, x4, cs
        // Adjacent non-flag ADD/SUB #imm chains (Cycles prologue/frame address patterns):
        add_imm(true, true, false, 31, 31, 0x200),           // sub sp, sp, #0x200
        add_imm(true, true, false, 31, 31, 0x30),            // sub sp, sp, #0x30 -> one lea!
        add_imm(true, false, false, 12, 31, 0x100),          // add x12, sp, #0x100
        add_imm(true, false, false, 12, 12, 0x34),           // add x12, x12, #0x34 -> one lea!
        add_imm(true, false, false, 31, 31, 0x200),          // add sp, sp, #0x200
        add_imm(true, false, false, 31, 31, 0x30),           // add sp, sp, #0x30 -> restores sp!
        // Cancelling pair (disp == 0) + SP-must-not-fuse check:
        add_imm(false, false, false, 5, 5, 0x80),            // add w5, w5, #0x80
        add_imm(false, true, false, 5, 5, 0x80),             // sub w5, w5, #0x80 -> zero-ext copy
        add_imm(true, true, false, 31, 31, 0x40),            // sub sp, sp, #0x40 (must update sp!)
        add_imm(true, false, false, 7, 31, 0x10),            // add x7, sp, #0x10 (must NOT drop sp sub!)
        add_imm(true, false, false, 31, 31, 0x40),           // add sp, sp, #0x40
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0x11100 + k);
        if (k == 0) { ctx.x[9] = 0x1f; ctx.x[11] = static_cast<std::uint64_t>(-125); }
        else if (k == 1) { ctx.x[8] = 0x2fffd; ctx.x[11] = 0; }
        r.run(prog, ctx, "wave i const/add " + std::to_string(k));
    }

    // 2. Deterministic codegen check: UBFX lsb==0 emits no RORX (VEX map 3, opc 0xf0),
    //    and adjacent SUB SP + SUB SP shrinks compared to a barrier in between.
    const auto ubfx_reg = translate_words({bitfield(false, 2, 0, 4, 9, 8), ret()}, false);
    // RORX r32, r32, 0 uses 3-byte VEX C4 .. 7B F0 .. 00; check 0x7b 0xf0 does not appear.
    FX_CHECK(!contains(ubfx_reg, {0x7b, 0xf0}));
    const auto sp_fused = translate_words({
        add_imm(true, true, false, 31, 31, 0x200),
        add_imm(true, true, false, 31, 31, 0x30),
        ret(),
    }, false);
    const auto sp_split = translate_words({
        add_imm(true, true, false, 31, 31, 0x200),
        add_imm(true, false, false, 0, 1, 7),
        add_imm(true, true, false, 31, 31, 0x30),
        ret(),
    }, false);
    if (core::isel_on(core::isel_no_fold)) FX_CHECK(sp_fused.stats.hot_bytes < sp_split.stats.hot_bytes);
}

// Waves M–P:
// 1. M4: CSET -> TBNZ/CBZ flag forwarding across zero-byte inline_ret.
// 2. O3/P1: Load-op fusion (`LDR + EOR/ADD/SUB/AND/ORR/CMP/TST` & `ADD + LDR + EOR`
//    Sobol pattern, both straight-line dead_after and full-CFG s_.olive_out).
// 3. O4: Cold CCMP deferral when flags_live_out == true (B.cond -> exit).
// 4. O5b: Tier-2 bounded shift-until-zero Sobol loop (`CLZ; ADD; LDR; EOR; LSLV;
//    ADDS r, r, r; B.NE` + `LSR #1; CBNZ`) interrupt-check elision.
// 5. P2: Dead-source host handoff (`LDR w7, [x16]; ORR x6, x28, x7`, `AND`/`EOR`/
//    `SUB`/`ADDS`/`SUBS`, `d.rn == d.rm` aliasing, and live-flags edge cases).
// 6. P3: `rax` retention at `!flags_live_in` merge + Tier-2 `dirty_into_merge`.
FX_TEST(core_waves_m_to_p_fusions_handoff_and_sobol) {
    using namespace a64;
    auto& r = runner();
    constexpr auto clz32 = [](unsigned rd, unsigned rn) { return 0x5ac01000u | (rn << 5) | rd; };
    constexpr auto lslv32 = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x1ac02000u | (rm << 16) | (rn << 5) | rd;
    };

    // 1. O3/P1 Load-op fusion + P2 dead-source host handoff (32-bit & 64-bit, RMW & non-RMW).
    const std::vector<std::uint32_t> load_op_and_handoff = {
        // Standalone LDR + EOR / ADD / SUB / AND / ORR (dead load reg w8/x8, both RMW and rd==d.rd)
        ldst_uimm(2, 1, 0, 16, 8),                           // ldr w8, [x16]
        logic_shift(false, 2, 0, false, 8, 0, 19, 19),       // eor w19, w19, w8 (pinned RMW!)
        ldst_uimm(2, 1, 1, 16, 8),                           // ldr w8, [x16, #4]
        add_shift(false, false, false, 0, 8, 0, 2, 2),       // add w2, w2, w8 (cached RMW!)
        ldst_uimm(3, 1, 1, 16, 8),                           // ldr x8, [x16, #8]
        add_shift(true, true, false, 0, 8, 0, 3, 4),         // sub x4, x3, x8 (unpinned rd != other!)
        ldst_uimm(2, 1, 4, 16, 8),                           // ldr w8, [x16, #16]
        logic_shift(false, 0, 0, false, 8, 0, 5, 8),         // and w8, w5, w8 (rd == d.rd!)
        ldst_uimm(2, 1, 5, 16, 9),                           // ldr w9, [x16, #20]
        add_imm(false, true, true, 31, 9, 42),               // cmp w9, #42 (fused CMP [mem], imm!)
        movw(false, 2, 0, 0, 9),                             // kills w9
        csel(false, false, 4, 0, 0, 5, 6),                   // csel w6, w5, w4, eq
        ldst_uimm(2, 1, 6, 16, 9),                           // ldr w9, [x16, #24]
        logic_imm(false, 3, 0, 0, 3, 9, 31),                 // tst w9, #0xf (fused TST [mem], imm!)
        movw(false, 2, 0, 0, 9),                             // kills w9
        csel(false, false, 6, 1, 0, 2, 7),                   // csel w7, w2, w6, ne
        ldst_uimm(3, 1, 4, 16, 9),                           // ldr x9, [x16, #32]
        add_shift(true, true, true, 0, 9, 0, 3, 31),         // cmp x3, x9 (fused CMP reg, [mem]!)
        movw(true, 2, 0, 0, 9),                              // kills x9
        csel(true, false, 7, 11, 0, 4, 10),                  // csel x10, x4, x7, lt
        // V8 compressed-pointer idiom: LDR w7, [x16]; ORR x6, x28, x7 (dead x7 -> handoff!)
        ldst_uimm(2, 1, 2, 16, 7),                           // ldr w7, [x16, #8]
        logic_shift(true, 1, 0, false, 7, 0, 28, 6),         // orr x6, x28, x7 (x7 dead!)
        movw(true, 2, 0, 3, 7),                              // kills x7
        // P2 handoff edge cases: d.rn == d.rm (must NOT lose source), logic_imm, add_sub_imm, sub
        logic_shift(true, 2, 0, false, 6, 0, 6, 11),         // eor x11, x6, x6 (rn == rm -> 0)
        logic_imm(false, 0, 0, 0, 4, 6, 12),                 // and w12, w6, #0x1f (x6 dead after!)
        movw(true, 2, 0, 5, 6),                              // kills x6
        add_imm(false, true, true, 13, 12, 1),               // subs w13, w12, #1 (w12 dead!)
        movw(false, 2, 0, 9, 12),                            // kills w12
        add_shift(true, true, false, 0, 10, 0, 13, 14),      // sub x14, x13, x10 (x13 dead!)
        movw(true, 2, 0, 1, 13),                             // kills x13
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0x12000 + k);
        ctx.x[28] = 0x000002f000000000ULL;
        if (k == 0) *reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(ctx.x[16] + 20)) = 42;
        FX_CHECK(r.run(load_op_and_handoff, ctx, "wave op load-op & handoff " + std::to_string(k)));
    }

    // 2. O3 + O5b: Cycles Sobol RNG inner loop (ADD + LDR + EOR + bounded shift-until-zero
    //    `LSLV + ADDS w11, w11, w11 + B.NE` + right-shift `LSR #1 + CBNZ`) in Tier-2.
    const std::vector<std::uint32_t> sobol_loop = {
        movw(false, 2, 0, 0, 10),                            // 0  mov w10, #0 (result)
        movw(false, 2, 0, 0, 12),                            // 1  mov w12, #0 (dim idx)
        // loop1 (offset 2):
        clz32(13, 11),                                       // 2  clz w13, w11
        add_shift(false, false, false, 0, 13, 0, 12, 12),    // 3  add w12, w12, w13
        add_shift(true, false, false, 0, 12, 2, 16, 8),      // 4  add x8, x16, x12, lsl #2
        ldst_uimm(2, 1, 0x20, 8, 8),                         // 5  ldr w8, [x8, #0x80]
        logic_shift(false, 2, 0, false, 8, 0, 10, 10),       // 6  eor w10, w10, w8
        add_imm(false, false, false, 12, 12, 1),             // 7  add w12, w12, #1
        lslv32(11, 11, 13),                                  // 8  lslv w11, w11, w13
        add_shift(false, false, true, 0, 11, 0, 11, 11),     // 9  adds w11, w11, w11 (w11 <<= 1, sets ZF!)
        bcond(1, -8),                                        // 10 b.ne loop1
        // loop2 (offset 11): LSR #1 + CBNZ
        add_shift(false, false, false, 0, 14, 0, 10, 10),    // 11 add w10, w10, w14
        bitfield(false, 2, 1, 31, 14, 14),                   // 12 lsr w14, w14, #1
        cbz(false, true, -2, 14),                            // 13 cbnz w14, loop2
        nop(),
    };
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12100 + k);
        ctx.x[11] = (k == 0) ? 0x80000001u : (k == 1) ? 0xffffffffu : (0x00010101u * (k + 1));
        ctx.x[14] = (k == 0) ? 1u : (0x12345678u >> k);
        FX_CHECK(r.run(sobol_loop, ctx, "wave o5b sobol bounded shift loop " + std::to_string(k)));
    }

    // 3. P3: Multi-predecessor rejoin merge into `!flags_live_in` with 6+ live unpinned regs
    //    (stresses `rax` retention in merge_entry/build_presets & Tier-2 `dirty_into_merge`).
    const std::vector<std::uint32_t> rax_merge = {
        add_imm(true, false, false, 1, 1, 3),                // 0
        add_imm(true, false, false, 2, 2, 5),                // 1
        add_imm(true, false, false, 3, 3, 7),                // 2
        add_imm(true, false, false, 4, 4, 11),               // 3
        add_imm(true, false, false, 5, 5, 13),               // 4
        add_imm(true, false, false, 6, 6, 17),               // 5 (fills all scratches incl. rax!)
        tbz(true, 0, 5, 0),                                  // 6 tbnz w0, #0, slow (11)
        // merge (offset 7, !flags_live_in): reads x1..x6 directly!
        add_shift(true, false, false, 0, 2, 0, 1, 1),        // 7
        add_shift(true, false, false, 0, 4, 0, 3, 3),        // 8
        add_shift(true, false, false, 0, 6, 0, 5, 5),        // 9
        b(3),                                                // 10 -> done (13)
        // slow (offset 11): rejoins merge (7) via backward jump!
        add_imm(true, false, false, 6, 6, 1),                // 11
        b(-5),                                               // 12 -> merge (7)
        // done (offset 13):
        add_shift(true, false, false, 0, 3, 0, 1, 0),        // 13
        add_shift(true, false, false, 0, 5, 0, 0, 0),        // 14
    };
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0x12200 + k);
        ctx.x[0] = k;
        FX_CHECK(r.run(rax_merge, ctx, "wave p3 rax merge " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;

    // 4. M4: CSET -> TBNZ/CBZ across zero-byte inline_ret, plus O4 CCMP+B.cond
    //    both in-region (feeding CSEL) and exiting the region (defer_cold NZCV).
    const std::vector<std::uint32_t> prog4 = {
        bl(7),                                               // 0  bl helper (7)
        tbz(true, 0, 2, 0),                                  // 1  tbnz w0, #0, skip (3)
        add_imm(true, false, false, 3, 3, 19),               // 2
        add_shift(false, true, true, 0, 2, 0, 1, 31),        // 3  cmp w1, w2
        ccmp(false, true, true, 5, 1, 1, 4),                 // 4  ccmp w1, #5, #4, ne (nzcv=4 -> EQ true!)
        bcond(0, 5),                                         // 5  b.eq done (10)
        b(4),                                                // 6  b done (10)
        // helper (offset 7): CMP + CSET + RET (inlined!)
        add_shift(false, true, true, 0, 5, 0, 4, 31),        // 7  cmp w4, w5
        csel(false, false, 31, 1, 1, 31, 0),                 // 8  cset w0, eq (csinc w0, wzr, wzr, ne)
        ret(),                                               // 9  ret
        // done (offset 10):
        csel(true, false, 2, 0, 0, 3, 6),                    // 10 csel x6, x3, x2, eq (reads NZCV from CCMP!)
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12300 + k);
        ctx.x[4] = k & 1;
        ctx.x[5] = (k >> 1) & 1;
        ctx.x[1] = (k == 2) ? 5 : (k & 3);
        ctx.x[2] = (k == 3) ? ctx.x[1] : 99;
        FX_CHECK(r.run(prog4, ctx, "wave m4/o4 inline cset & ccmp " + std::to_string(k)));
    }

    // 5. O4: CCMP + B.EQ exiting directly out of the region (triggers defer_cold immediate-NZCV path).
    const std::vector<std::uint32_t> prog5 = {
        add_shift(false, true, true, 0, 2, 0, 1, 31),        // 0  cmp w1, w2
        ccmp(false, true, true, 5, 1, 1, 4),                 // 1  ccmp w1, #5, #4, ne
        bcond(0, 2),                                         // 2  b.eq exit (4 = stop)
        add_imm(true, false, false, 3, 3, 7),                // 3  fallthrough
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12400 + k);
        ctx.x[1] = (k == 0 || k == 1) ? 5 : k;
        ctx.x[2] = (k == 1 || k == 2) ? ctx.x[1] : 99;
        FX_CHECK(r.run(prog5, ctx, "wave o4 ccmp exit defer_cold " + std::to_string(k)));
    }
}

// Wave Q2: universal CCMP+B.cond taken-target cold deferral (both flags-live
// and flags-dead in-region targets) and branchless dead-CSET byte-OR/AND fusion
// (including CMP SP, #imm and live-CSET non-fusion controls).
FX_TEST(core_wave_q2_ccmp_defer_and_cset_bool_fusion) {
    auto& r = runner();
    using namespace a64;
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;

    // 1. CCMP+B.EQ into in-region targets: one reads NZCV (CSEL), one overwrites NZCV.
    const std::vector<std::uint32_t> ccmp_in_region = {
        add_imm(false, true, true, 1, 31, 0x2d),            // 0  cmp w1, #0x2d
        ccmp(false, true, false, 2, 1, 1, 4),               // 1  ccmp w1, w2, #4, ne (nzcv=Z -> EQ taken!)
        bcond(0, 5),                                        // 2  b.eq live_flags_tgt (7)
        add_imm(false, true, true, 3, 31, 0x11),            // 3  cmp w3, #0x11
        ccmp(false, true, false, 4, 1, 3, 4),               // 4  ccmp w3, w4, #4, ne
        bcond(0, 4),                                        // 5  b.eq dead_flags_tgt (9)
        b(5),                                               // 6  b done (11)
        // live_flags_tgt (7): reads NZCV from CCMP!
        csel(true, false, 5, 0, 0, 6, 0),                   // 7  csel x0, x6, x5, eq
        b(3),                                               // 8  b done (11)
        // dead_flags_tgt (9): overwrites NZCV immediately
        add_imm(false, true, true, 0, 31, 0),               // 9  cmp w0, #0
        add_imm(true, false, false, 0, 0, 77),              // 10 add x0, x0, #77
        // done (11):
        nop(),                                              // 11
    };
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x13000 + k);
        ctx.x[1] = (k % 3 == 0) ? 0x2du : (k % 3 == 1) ? 0x55u : 0x77u;
        ctx.x[2] = 0x55u;
        ctx.x[3] = ((k / 3) % 3 == 0) ? 0x11u : ((k / 3) % 3 == 1) ? 0x66u : 0x88u;
        ctx.x[4] = 0x66u;
        FX_CHECK(r.run(ccmp_in_region, ctx, "wave q2 ccmp defer in-region " + std::to_string(k)));
    }

    // 2. Branchless dead-CSET byte-OR / byte-AND fusion (V8 2-map check idiom),
    //    plus CMP SP, #imm, plus live-CSET control that must keep full zero-ext.
    const std::vector<std::uint32_t> cset_bool = {
        // (a) ORR + CBZ (w8, w9 dead after CBZ)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 0  cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 1  cset w8, eq
        add_shift(false, true, true, 0, 3, 0, 1, 31),       // 2  cmp w1, w3
        csel(false, false, 31, 1, 1, 31, 9),                // 3  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 4  orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 5  cbz w9, +2 (7)
        add_imm(true, false, false, 0, 0, 11),              // 6  add x0, x0, #11
        // (b) AND + TBNZ #0 with CMP SP, #imm (w8, w9, w10 dead)
        add_imm(true, true, true, 4, 31, 7),                // 7  cmp x4, #7
        csel(false, false, 31, 10, 1, 31, 8),               // 8  cset w8, lt (inv=GE=10)
        add_imm(true, true, true, 31, 31, 0),               // 9  cmp sp, #0
        csel(false, false, 31, 0, 1, 31, 9),                // 10 cset w9, ne (inv=EQ=0)
        logic_shift(false, 0, 0, false, 8, 0, 9, 10),       // 11 and w10, w9, w8
        tbz(true, 0, 2, 10),                                // 12 tbnz w10, #0, +2 (14)
        add_imm(true, false, false, 0, 0, 13),              // 13 add x0, x0, #13
        // Overwrite w8, w9, w10 on both paths so olive_out sees them dead:
        movw(false, 2, 0, 0, 8),                            // 14 mov w8, #0
        movw(false, 2, 0, 0, 9),                            // 15 mov w9, #0
        movw(false, 2, 0, 0, 10),                           // 16 mov w10, #0
        // (c) Control: w8 IS live after CBZ (must preserve upper zero bits of w8!)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 17 cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 18 cset w8, eq
        add_shift(false, true, true, 0, 3, 0, 1, 31),       // 19 cmp w1, w3
        csel(false, false, 31, 1, 1, 31, 9),                // 20 cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 21 orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 22 cbz w9, +2 (24)
        add_shift(true, false, false, 0, 8, 0, 0, 0),       // 23 add x0, x0, x8 (reads full 64-bit x8!)
        add_shift(true, false, false, 0, 8, 0, 0, 0),       // 24 add x0, x0, x8
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = r.context(0x13100 + k);
        ctx.x[1] = (k & 3);
        ctx.x[2] = 1;
        ctx.x[3] = 2;
        ctx.x[4] = (k & 4) ? 3u : 10u;
        ctx.x[8] = 0xdeadbeefcafebabeULL;
        ctx.x[9] = 0x123456789abcdef0ULL;
        ctx.x[10] = 0xfeedface11223344ULL;
        FX_CHECK(r.run(cset_bool, ctx, "wave q2 cset bool fusion " + std::to_string(k)));
    }

    // 3. Regression: CCMP (k == true) + B.cond back edge with dirty unpinned
    //    cached registers and a tier-2 loop-header preset (reproduces Blender
    //    crash when CCMP's defer_taken bypassed B.cond's pre-branch flush /
    //    inline edge_cache reconciliation on the CCMP-false path).
    const std::vector<std::uint32_t> ccmp_loop_dirty = {
        // Loop header (0): uses 6+ unpinned regs so x10..x14 live in the write-back cache.
        add_imm(true, false, false, 10, 10, 1),             // 0  add x10, x10, #1
        add_imm(true, false, false, 11, 11, 2),             // 1  add x11, x11, #2
        add_imm(true, false, false, 12, 12, 3),             // 2  add x12, x12, #3
        add_imm(true, false, false, 13, 13, 4),             // 3  add x13, x13, #4
        add_imm(true, false, false, 14, 14, 5),             // 4  add x14, x14, #5
        add_imm(true, false, false, 15, 15, 6),             // 5  add x15, x15, #6
        add_imm(true, true, true, 1, 1, 1),                 // 6  subs x1, x1, #1 (countdown)
        bcond(0, 7),                                        // 7  b.eq exit (14)
        // Modify x10..x15 right before CCMP+B.EQ back-edge so dirty flushes /
        // edge_cache reconciliation are required before jumping back to header (0):
        add_imm(true, false, false, 10, 10, 10),            // 8  add x10, x10, #10
        add_imm(true, false, false, 11, 11, 20),            // 9  add x11, x11, #20
        add_imm(true, false, false, 12, 12, 30),            // 10 add x12, x12, #30
        add_imm(false, true, true, 2, 31, 0),               // 11 cmp w2, #0
        ccmp(false, true, false, 3, 1, 2, 4),               // 12 ccmp w2, w3, #4, ne (k=true for b.eq!)
        bcond(0, -13),                                      // 13 b.eq loop_header (0)
        // exit (14): fold x10..x15 into x0
        add_shift(true, false, false, 0, 11, 0, 10, 0),     // 14 add x0, x10, x11
        add_shift(true, false, false, 0, 12, 0, 0, 0),      // 15 add x0, x0, x12
        add_shift(true, false, false, 0, 13, 0, 0, 0),      // 16 add x0, x0, x13
        add_shift(true, false, false, 0, 14, 0, 0, 0),      // 17 add x0, x0, x14
        add_shift(true, false, false, 0, 15, 0, 0, 0),      // 18 add x0, x0, x15
    };
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0x13200 + k);
        ctx.x[1] = 4;
        ctx.x[2] = (k % 3 == 0) ? 0u : (k % 3 == 1) ? 7u : 9u;   // k%3==0 hits CCMP-false back-edge!
        ctx.x[3] = 7u;
        ctx.x[10] = 100 + k;
        ctx.x[11] = 200 + k;
        ctx.x[12] = 300 + k;
        ctx.x[13] = 400 + k;
        ctx.x[14] = 500 + k;
        ctx.x[15] = 600 + k;
        FX_CHECK(r.run(ccmp_loop_dirty, ctx, "wave q2 ccmp loop dirty back-edge " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;
}

FX_TEST(core_shifted_self_arithmetic) {
    using namespace a64;
    auto& r = runner();
    for (bool wide : {false, true}) {
        for (bool sub : {false, true}) {
            for (unsigned shift : {3u, 4u, 5u, 7u, 30u, 31u, 32u, 63u}) {
                if (!wide && shift >= 32) continue;
                for (unsigned rd : {9u, 10u}) {
                    const auto word = add_shift(wide, sub, false, 0, 9, shift, 9, rd);
                    auto ctx = r.context(9510 + shift);
                    ctx.x[9] |= 1;
                    FX_REQUIRE(r.run({word}, ctx, "shifted self add/sub"));
                    FX_REQUIRE(r.run({add_imm(true, true, true, 31, 0, 1), word,
                                      adc(true, false, false, 7, 8, 11)}, ctx, "shifted arithmetic keeps flags"));
                }
            }
        }
    }
    if (core::isel_on(core::isel_no_fold) && !core::codegen_knob_bits()) {
        const auto size = [](unsigned rm) {
            return translate_words({add_shift(false, false, false, 0, rm, 5, 9, 10)}, false).stats.hot_bytes;
        };
        FX_CHECK(size(9) < size(8));
    }
}

FX_TEST(core_bitfield_insert_masked_destination) {
    using namespace a64;
    auto& r = runner();
    auto dirty = r.context(0x4821);
    dirty.x[17] = ~0ull;
    FX_REQUIRE(r.run({logic_imm(true, 0, true, 58, 46, 17, 2),
                      bitfield(false, 1, 16, 21, 31, 2)}, dirty, "W BFXIL zero must clear high half"));
    for (bool wide : {false, true}) {
        for (bool copy : {false, true}) {
            const auto code = [&](bool clear) {
                const unsigned width = wide ? 64 : 32;
                std::vector<std::uint32_t> words{
                    // The second mask overlaps the field by one bit.
                    logic_imm(wide, 0, wide, width - (clear ? 6 : 5), 5, 17, 2)};
                if (copy) {
                    words.push_back(logic_shift(wide, 1, 0, false, 2, 0, 31, 3));
                    words.push_back(add_imm(wide, false, false, 2, 2, 1));
                }
                words.push_back(bitfield(wide, 1, 16, 21, 10, copy ? 3 : 2));
                return words;
            };
            for (unsigned i = 0; i < 12; ++i) {
                auto ctx = r.context(0x4820 + i);
                if (!i) { ctx.x[17] = ~0ull; ctx.x[10] = 0; }
                for (bool clear : {false, true})
                    FX_REQUIRE(r.run(code(clear), ctx, "BFXIL after masked address"));
            }
            if (!core::codegen_knob_bits())
                FX_CHECK(translate_words(code(true), false).stats.hot_bytes <
                         translate_words(code(false), false).stats.hot_bytes);
        }
    }
}

FX_TEST(core_low_bit_tests_preserve_flags) {
    using namespace a64;
    auto& r = runner();
    const auto branch = [](unsigned bit) {
        return std::vector<std::uint32_t>{
            add_imm(true, true, true, 31, 19, 0),  // CMP x19, #0
            tbz(true, bit, 2, 19),
            add_imm(true, false, false, 0, 0, 1),
            csel(true, false, 1, 4, 0, 2, 3),      // MI observes CMP, not TBNZ
        };
    };
    for (unsigned bit : {0u, 6u, 7u, 8u, 31u, 63u}) {
        for (auto value : {0ull, 1ull << bit, ~(1ull << bit), ~0ull}) {
            auto ctx = r.context(0x16100 + bit);
            ctx.x[19] = value;
            FX_CHECK(r.run(branch(bit), ctx, "TBNZ with live flags"));
            if (bit < 31) {
                for (bool wide : {false, true}) {
                    // A mask including bit 7 must not get a byte TEST's sign flag.
                    FX_CHECK(r.run({logic_imm(wide, 3, wide, 0, bit, 19, 31),
                                    csel(true, false, 1, 4, 0, 2, 3)}, ctx, "TST mask sign"));
                }
            }
        }
    }
    if (translator_register_convention().guest_mask & (1u << 19))
        FX_CHECK(translate_words(branch(7), false).stats.hot_bytes < translate_words(branch(8), false).stats.hot_bytes);
}

// Wave U1:
// 1. U1a: Dead CSET/CSETM elision before adjacent CBZ/CBNZ/TBZ#0/TBNZ#0
//    (both unpinned and pinned destinations, plus live-destination control).
// 2. U1b: Branchless dead-CSET byte-OR/AND fusion across 1 same-page LDR_lit
//    (`CSET; LDR wT/xT, =lit; CMP wX/xX, wT/xT; CSET; ORR/AND; CBZ/CBNZ/TBNZ#0`),
//    including lit_base_reg_ reuse, w2==wT register reuse, and live-wT control.
FX_TEST(core_wave_u1_dead_cset_and_lit_cset_bool) {
    auto& r = runner();
    using namespace a64;
    const auto ldr_lit = [](bool x64_sz, std::int32_t word_off, unsigned rt) {
        return (x64_sz ? 0x58000000u : 0x18000000u) | ((static_cast<std::uint32_t>(word_off) & 0x7ffffu) << 5) | rt;
    };
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;

    // 1. U1a: Dead CSET/CSETM + CBZ/CBNZ/TBZ#0/TBNZ#0 vs live control.
    const std::vector<std::uint32_t> dead_cset = {
        // (a) Dead CSET -> CBZ (w8 overwritten on both paths)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 0  cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 1  cset w8, eq
        cbz(false, false, 2, 8),                            // 2  cbz w8, +2 (4)
        add_imm(true, false, false, 0, 0, 11),              // 3  add x0, x0, #11
        movw(false, 2, 0, 0, 8),                            // 4  mov w8, #0 (kills w8 on both paths)
        // (b) Dead CSETM -> TBNZ #0 (x9 overwritten on both paths)
        add_shift(true, true, true, 0, 3, 0, 1, 31),        // 5  cmp x1, x3
        csel(true, true, 31, 10, 0, 31, 9),                 // 6  csetm x9, lt (CSINV x9, xzr, xzr, ge)
        tbz(true, 0, 2, 9),                                 // 7  tbnz w9, #0, +2 (9)
        add_imm(true, false, false, 0, 0, 17),              // 8  add x0, x0, #17
        movw(true, 2, 0, 0, 9),                             // 9  mov x9, #0 (kills x9)
        // (c) Dead CSET -> CBNZ with pinned-candidate x19 (used heavily, then killed)
        add_imm(true, false, false, 19, 19, 1),             // 10
        add_imm(true, false, false, 19, 19, 2),             // 11
        add_imm(true, false, false, 19, 19, 3),             // 12
        add_shift(false, true, true, 0, 4, 0, 1, 31),       // 13 cmp w1, w4
        csel(false, false, 31, 0, 1, 31, 19),               // 14 cset w19, ne
        cbz(false, true, 2, 19),                            // 15 cbnz w19, +2 (17)
        add_imm(true, false, false, 0, 0, 23),              // 16 add x0, x0, #23
        movw(true, 2, 0, 5, 19),                            // 17 mov x19, #5 (kills x19)
        // (d) Control: LIVE CSETM -> TBZ #0 (must materialize -1 / 0 in x10!)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 18 cmp w1, w2
        csel(true, true, 31, 1, 0, 31, 10),                 // 19 csetm x10, eq
        tbz(false, 0, 2, 10),                               // 20 tbz w10, #0, +2 (22)
        add_imm(true, false, false, 0, 0, 31),              // 21 add x0, x0, #31
        add_shift(true, false, false, 0, 10, 0, 0, 0),      // 22 add x0, x0, x10 (observes full 64-bit x10!)
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = r.context(0x14000 + k);
        ctx.x[1] = (k & 3);
        ctx.x[2] = 1;
        ctx.x[3] = 2;
        ctx.x[4] = 3;
        ctx.x[8] = 0xdeadbeefcafebabeULL;
        ctx.x[9] = 0xfeedface12345678ULL;
        ctx.x[10] = 0xabcdef0123456789ULL;
        FX_CHECK(r.run(dead_cset, ctx, "wave u1a dead cset/csetm " + std::to_string(k)));
    }
    // Codegen size check: dead CSET+CBZ must emit fewer hot bytes than live CSET+CBZ.
    const auto cset_dead_reg = translate_words({
        add_shift(false, true, true, 0, 2, 0, 1, 31),
        csel(false, false, 31, 1, 1, 31, 8),
        cbz(false, false, 2, 8),
        add_imm(true, false, false, 0, 0, 1),
        movw(false, 2, 0, 0, 8),
        ret(),
    }, false);
    const auto cset_live_reg = translate_words({
        add_shift(false, true, true, 0, 2, 0, 1, 31),
        csel(false, false, 31, 1, 1, 31, 8),
        cbz(false, false, 2, 8),
        add_imm(true, false, false, 0, 0, 1),
        add_shift(true, false, false, 0, 8, 0, 0, 0),
        ret(),
    }, false);
    FX_CHECK(cset_dead_reg.stats.hot_bytes < cset_live_reg.stats.hot_bytes);

    // 2. U1b: Branchless CSET; LDR_lit; CMP; CSET; ORR/AND; CBZ/TBNZ#0 (32-bit & 64-bit)
    //    plus consecutive lit_base_reg_ reuse, w2==wT reuse, and live-wT control.
    std::vector<std::uint32_t> lit_bool = {
        // (a) 32-bit V8 2-map check: LDR w16, =map1; CMP w1, w16; CSET w8, eq;
        //     LDR w16, =map2; CMP w1, w16; CSET w9, eq; ORR w9, w8, w9; CBZ w9
        ldr_lit(false, 0, 16),                              // 0  ldr w16, =lit32_a (patched below)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 1  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 8),                // 2  cset w8, eq
        ldr_lit(false, 0, 16),                              // 3  ldr w16, =lit32_b (reuses lit_base_reg_!)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 4  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 5  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 6  orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 7  cbz w9, +2 (9)
        add_imm(true, false, false, 0, 0, 19),              // 8  add x0, x0, #19
        // (b) 64-bit AND + TBNZ #0 with w2 == wT (w16 reused as c2.rd!)
        add_imm(true, true, true, 2, 31, 5),                // 9  cmp x2, #5
        csel(false, false, 31, 10, 1, 31, 8),               // 10 cset w8, lt
        ldr_lit(true, 0, 16),                               // 11 ldr x16, =lit64_a (patched below)
        add_shift(true, true, true, 0, 16, 0, 3, 31),       // 12 cmp x3, x16
        csel(false, false, 31, 1, 1, 31, 16),               // 13 cset w16, eq (w2 == wT!)
        logic_shift(false, 0, 0, false, 8, 0, 16, 9),       // 14 and w9, w16, w8
        tbz(true, 0, 2, 9),                                 // 15 tbnz w9, #0, +2 (17)
        add_imm(true, false, false, 0, 0, 29),              // 16 add x0, x0, #29
        // Kill w8, w9, w16 on both paths:
        movw(false, 2, 0, 0, 8),                            // 17 mov w8, #0
        movw(false, 2, 0, 0, 9),                            // 18 mov w9, #0
        movw(false, 2, 0, 0, 16),                           // 19 mov w16, #0
        // (c) Control: w16 IS live after CBZ (must NOT elide load into w16!)
        add_imm(false, true, true, 1, 31, 7),               // 20 cmp w1, #7
        csel(false, false, 31, 1, 1, 31, 8),                // 21 cset w8, eq
        ldr_lit(false, 0, 16),                              // 22 ldr w16, =lit32_b (patched below)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 23 cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 24 cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 25 orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 26 cbz w9, +2 (28)
        add_imm(true, false, false, 0, 0, 37),              // 27 add x0, x0, #37
        add_shift(true, false, false, 0, 16, 0, 0, 0),      // 28 add x0, x0, x16 (observes w16!)
        b(5),                                               // 29 b end (34)
        // Literal pool (same 4 KiB page):
        0x11223344u,                                        // 30 lit32_a
        0x55667788u,                                        // 31 lit32_b
        0x99aabbccu,                                        // 32 lit64_a lo
        0x00112233u,                                        // 33 lit64_a hi
        nop(),                                              // 34 end
    };
    lit_bool[0] = ldr_lit(false, 30 - 0, 16);
    lit_bool[3] = ldr_lit(false, 31 - 3, 16);
    lit_bool[11] = ldr_lit(true, 32 - 11, 16);
    lit_bool[22] = ldr_lit(false, 31 - 22, 16);
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x14100 + k);
        ctx.x[1] = (k % 3 == 0) ? 0x11223344u : (k % 3 == 1) ? 0x55667788u : 0x7u;
        ctx.x[2] = (k & 4) ? 2u : 9u;
        ctx.x[3] = (k & 2) ? 0x0011223399aabbccULL : 0x123456789abcdef0ULL;
        ctx.x[8] = 0xaaaaaaaa11111111ULL;
        ctx.x[9] = 0xbbbbbbbb22222222ULL;
        ctx.x[16] = 0xcccccccc33333333ULL;
        FX_CHECK(r.run(lit_bool, ctx, "wave u1b lit cset bool fusion " + std::to_string(k)));
    }

    // 3. U1a/U1b fallthrough-dead cold-taken materialization (V8 deopt exit idiom):
    //    both pinned and unpinned registers, ORR+CBZ -> exit (w1=0, w2=0, w3=0,
    //    wT=lit reload), AND+CBNZ -> exit (w1=1, w2=1, w3=1), and 32/64-bit CSETM
    //    -> CBNZ exit (0xffffffff / ~0ULL). Exercises BOTH fallthrough AND taken!
    std::vector<std::uint32_t> cold_deopt = {
        // Pin pressure on x19, x20:
        add_imm(true, false, false, 19, 19, 1),             // 0
        add_imm(true, false, false, 19, 19, 2),             // 1
        add_imm(true, false, false, 20, 20, 1),             // 2
        add_imm(true, false, false, 20, 20, 2),             // 3
        // (a) V8 2-map check with pinned w19, w20 + unpinned w16, exiting on CBZ!
        ldr_lit(false, 0, 16),                              // 4  ldr w16, =map1 (sets lit_base_reg_)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 5  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 19),               // 6  cset w19, eq (pinned!)
        ldr_lit(false, 0, 16),                              // 7  ldr w16, =map2 (same lit page!)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 8  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 20),               // 9  cset w20, eq (pinned!)
        logic_shift(false, 1, 0, false, 19, 0, 20, 20),     // 10 orr w20, w20, w19
        cbz(false, false, 16, 20),                          // 11 cbz w20, deopt_exit (27 = out of region!)
        // Hot fallthrough kills w19, w20, w16:
        movw(false, 2, 0, 1, 19),                           // 12 mov w19, #1
        movw(false, 2, 0, 2, 20),                           // 13 mov w20, #2
        movw(false, 2, 0, 3, 16),                           // 14 mov w16, #3
        // (b) 32-bit CSETM w8 -> CBNZ exit (must materialize 0x00000000ffffffff on taken!)
        add_imm(false, true, true, 31, 2, 7),               // 15 cmp w2, #7
        csel(false, true, 31, 1, 0, 31, 8),                 // 16 csetm w8, eq
        cbz(false, true, 11, 8),                            // 17 cbnz w8, exit (28 = out of region!)
        movw(false, 2, 0, 4, 8),                            // 18 kills w8 on fallthrough
        // (c) 64-bit CSETM x9 -> CBNZ exit (must materialize 0xffffffffffffffff on taken!)
        add_imm(false, true, true, 31, 2, 8),               // 19 cmp w2, #8
        csel(true, true, 31, 1, 0, 31, 9),                  // 20 csetm x9, eq
        cbz(true, true, 8, 9),                              // 21 cbnz x9, exit (29 -> wait, target end!)
        movw(true, 2, 0, 5, 9),                             // 22 kills x9 on fallthrough
        b(4),                                               // 23 b end (27)
        // Literal pool (placed > 4 KiB away? Same block small test here; lit_base_pc_ also covers far):
        0x22334455u,                                        // 24 map1
        0x66778899u,                                        // 25 map2
        nop(),                                              // 26
        nop(),                                              // 27 end (stop target!)
    };
    cold_deopt[4] = ldr_lit(false, 24 - 4, 16);
    cold_deopt[7] = ldr_lit(false, 25 - 7, 16);
    cold_deopt[11] = cbz(false, false, 27 - 11, 20);
    cold_deopt[17] = cbz(false, true, 27 - 17, 8);
    cold_deopt[21] = cbz(true, true, 27 - 21, 9);
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x14200 + k);
        // k%3==2 triggers CBZ deopt exit -> oracle verifies exact w19=0, w20=0, w16=0x66778899!
        ctx.x[1] = (k % 3 == 0) ? 0x22334455u : (k % 3 == 1) ? 0x66778899u : 0x99999999u;
        // k/3 == 1 triggers 32-bit CSETM taken; k/3 == 2 triggers 64-bit CSETM taken!
        ctx.x[2] = (k / 3 == 1) ? 7u : (k / 3 == 2) ? 8u : 1u;
        ctx.x[8] = 0xdeadbeef11111111ULL;
        ctx.x[9] = 0xcafebabe22222222ULL;
        ctx.x[16] = 0x123456789abcdef0ULL;
        ctx.x[19] = 0x1111222233334444ULL;
        ctx.x[20] = 0x5555666677778888ULL;
        FX_CHECK(r.run(cold_deopt, ctx, "wave u1 cold-taken materialize " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;
}

// Regression: galias_resolve() allocating a spare host register must not leave
// lit_base_reg_ pointing at a clobbered register (e.g. rcx holding an earlier
// literal-pool address, reused by galias_resolve for `MOV x0, x3; ADD x3, ...`,
// then dropped from gc_ by `MOV w0, #2` before a subsequent `LDR w4, =lit`).
// Also tests 5-instruction `CSET; LDR_lit; CMP; CSET; ORR` resolving a galias
// whose destination is written at index + 4.
FX_TEST(core_galias_resolve_preserves_lit_base) {
    auto& r = runner();
    using namespace a64;
    const auto ldr_lit = [](bool x64_sz, std::int32_t word_off, unsigned rt) {
        return (x64_sz ? 0x58000000u : 0x18000000u) | ((static_cast<std::uint32_t>(word_off) & 0x7ffffu) << 5) | rt;
    };
    std::vector<std::uint32_t> prog = {
        // Fill the r8..r11 cache slots with live unpinned values so the literal
        // pool base lands in rcx (bit 1) — the first spare bit galias_resolve picks.
        add_imm(true, false, false, 3, 3, 5),               // 0  x3 += 5
        add_imm(true, false, false, 6, 6, 7),               // 1  x6 += 7
        add_imm(true, false, false, 7, 7, 9),               // 2  x7 += 9
        add_imm(true, false, false, 9, 9, 11),              // 3  x9 += 11
        ldr_lit(true, 0, 1),                                // 4  ldr x1, =lit1 (sets lit_base_reg_)
        ldr_lit(true, 0, 27),                               // 5  ldr x27, =lit2 (reuses lit_base_reg_)
        logic_shift(true, 1, 0, false, 3, 0, 31, 0),        // 6  mov x0, x3 (galias: x0 -> x3)
        add_imm(true, false, false, 3, 3, 17),              // 7  add x3, x3, #17 (triggers galias_resolve!)
        add_shift(true, false, false, 0, 0, 0, 1, 5),       // 8  add x5, x1, x0 (uses resolved x0)
        movw(false, 2, 0, 2, 0),                            // 9  mov w0, #2 (drops rcx from gc_!)
        ldr_lit(false, 0, 4),                               // 10 ldr w4, =lit3 (must NOT read stale rcx!)
        add_shift(true, false, false, 0, 4, 0, 5, 5),       // 11 add x5, x5, x4
        add_shift(true, false, false, 0, 6, 0, 7, 6),       // 12 keep x6, x7, x9, x27 live
        add_shift(true, false, false, 0, 9, 0, 27, 9),      // 13
        b(7),                                               // 14 jump past literal pool to nop (21)
        0u,                                                 // 15 padding for 8-byte alignment
        0x11223344u, 0x55667788u,                           // 16..17 lit1 (64-bit)
        0x99aabbccu, 0xddeeff00u,                           // 18..19 lit2 (64-bit)
        0x00123456u,                                        // 20 lit3 (32-bit)
        nop(),                                              // 21 end
    };
    prog[4] = ldr_lit(true, 16 - 4, 1);
    prog[5] = ldr_lit(true, 18 - 5, 27);
    prog[10] = ldr_lit(false, 20 - 10, 4);

    // 5-instruction try_fuse_cset_bool writing an aliased destination at index + 4.
    std::vector<std::uint32_t> galias_cset5 = {
        add_imm(true, false, false, 10, 10, 3),             // 0  x10 += 3 (cached in gc_)
        logic_shift(true, 1, 0, false, 10, 0, 31, 11),      // 1  mov x11, x10 (galias: x11 -> x10)
        add_imm(false, true, true, 31, 1, 5),               // 2  cmp w1, #5
        csel(false, false, 31, 1, 1, 31, 8),                // 3  cset w8, eq
        ldr_lit(false, 0, 16),                              // 4  ldr w16, =lit32
        add_shift(false, true, true, 0, 16, 0, 2, 31),      // 5  cmp w2, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 6  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 10),       // 7  orr w10, w9, w8 (writes x10 at index+4!)
        cbz(false, false, 2, 10),                           // 8  cbz w10, +2 (10)
        add_imm(true, false, false, 0, 0, 13),              // 9  x0 += 13
        movw(false, 2, 0, 0, 8),                            // 10 kill w8, w9, w10, w16
        movw(false, 2, 0, 0, 9),                            // 11
        movw(false, 2, 0, 0, 10),                           // 12
        movw(false, 2, 0, 0, 16),                           // 13
        add_shift(true, false, false, 0, 11, 0, 0, 0),      // 14 x0 += x11 (observes x11!)
        b(2),                                               // 15 jump past literal
        0x33445566u,                                        // 16 lit32
        nop(),                                              // 17 end
    };
    galias_cset5[4] = ldr_lit(false, 16 - 4, 16);

    const auto saved_opt = r.machine.options.optimize;
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0x15000 + static_cast<unsigned>(opt) * 16 + k);
            ctx.x[3] = 0x1000000000000000ULL + k * 0x100;   // unmapped pointer: stale deref would fault!
            ctx.x[6] = 100 + k;
            ctx.x[7] = 200 + k;
            ctx.x[9] = 300 + k;
            FX_CHECK(r.run(prog, ctx, "galias_resolve lit_base opt=" + std::to_string(opt) + " k=" + std::to_string(k)));
        }
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0x15100 + static_cast<unsigned>(opt) * 16 + k);
            ctx.x[1] = (k & 1) ? 5u : 4u;
            ctx.x[2] = (k & 2) ? 0x33445566u : 0x11111111u;
            ctx.x[10] = 0x4242424200000000ULL + k;
            FX_CHECK(r.run(galias_cset5, ctx, "galias cset5 opt=" + std::to_string(opt) + " k=" + std::to_string(k)));
        }
    }
    r.machine.options.optimize = saved_opt;
}
