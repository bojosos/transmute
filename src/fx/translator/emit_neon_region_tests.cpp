// End-to-end: NEON families inside real translated regions (translator core
// RegionEmitter, linking, fault map) against the oracle (owner: neon).
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_isel.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/emit_fp.hpp"
#include "fx/translator/emit_neon.hpp"
#include "fx/translator/emit_neon_internal.hpp"
#include "fx/translator/region_emitter.hpp"
#include "fx/translator/translator.hpp"

#include <windows.h>
#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

void ensure_registered() {
    static const bool once = [] {
        register_fp_emitters();
        register_neon_emitters();
        return true;
    }();
    (void)once;
}

constexpr std::uint32_t b_cond(unsigned cond, int offset_words) {
    return 0x54000000u | ((static_cast<std::uint32_t>(offset_words) & 0x7ffffu) << 5) | cond;
}
constexpr std::uint32_t kNe = 1;
constexpr std::uint32_t movz_x(unsigned rd, unsigned imm16) { return 0xd2800000u | (imm16 << 5) | rd; }
constexpr std::uint32_t subs_x_imm(unsigned rd, unsigned rn, unsigned imm12) {
    return 0xf1000000u | (imm12 << 10) | (rn << 5) | rd;
}

void run_program(const std::vector<std::uint32_t>& words, const char* label, unsigned seeds = 4) {
    ensure_registered();
    DiffRunner runner;
    for (std::uint64_t seed = 0; seed < seeds; ++seed) {
        const auto ctx = runner.context(seed);
        if (!runner.run(words, ctx, label)) return;
        // Every NEON word must have been translated, not interpreted.
        FX_CHECK_EQ(runner.last.interprets, 0u);
        FX_CHECK(runner.last.translations >= 1u);
        FX_CHECK(runner.oracle_steps >= words.size());
    }
}

} // namespace

FX_TEST(neon_region_vector_add_loop) {
    // x0 = 16; loop: ldp q0, q1, [x16], #32; add v2.4s, v0.4s, v1.4s;
    // eor v3.16b, v2.16b, v0.16b; str q3, [x17], #16; subs x0, x0, #1; b.ne loop
    run_program({movz_x(0, 16), 0xacc10600u, 0x4ea18402u, 0x6e201c43u, 0x3c810623u, subs_x_imm(0, 0, 1),
                 b_cond(kNe, -5)},
                "vector_add_loop");
}

FX_TEST(neon_region_shuffle_reduce_loop) {
    // x0 = 8; loop: ld1 {v0.16b, v1.16b}, [x16], #32; tbl v2.16b, {v0.16b}, v1.16b;
    // zip1 v3.16b, v2.16b, v0.16b; uzp2 v4.8h, v3.8h, v1.8h; ext v5.16b, v4.16b, v3.16b, #3;
    // addv s6, v5.4s; umov w1, v6.s[0]; add x2, x2, x1; subs x0, x0, #1; b.ne loop
    run_program({movz_x(0, 8), 0x4cdfa200u, 0x4e010002u, 0x4e003843u, 0x4e415864u, 0x6e031885u, 0x4eb1b8a6u,
                 0x0e043cc1u, 0x8b010042u, subs_x_imm(0, 0, 1), b_cond(kNe, -9)},
                "shuffle_reduce_loop");
}

FX_TEST(neon_region_structure_loop) {
    // x0 = 4; loop: ld4 {v0.16b-v3.16b}, [x16], #64; uqadd v4.16b, v0.16b, v1.16b;
    // urhadd v5.16b, v2.16b, v3.16b; sqdmulh v6.8h, v4.8h, v5.8h; st2 {v5.16b, v6.16b}, [x17], #32;
    // subs x0, x0, #1; b.ne loop
    run_program({movz_x(0, 4), 0x4cdf0200u, 0x6e210c04u, 0x6e231445u, 0x4e65b486u, 0x4c9f8225u,
                 subs_x_imm(0, 0, 1), b_cond(kNe, -6)},
                "structure_loop");
}

FX_TEST(neon_region_movemask_and_lanes) {
    // cmeq v1.16b, v0.16b, v2.16b; ushr v1.16b, v1.16b, #7; usra v1.8h, v1.8h, #7;
    // usra v1.4s, v1.4s, #14; usra v1.2d, v1.2d, #28; umov w0, v1.b[0]; umov w1, v1.b[8];
    // dup v3.4s, w0; ins v3.s[2], w1; ld1 {v3.s}[1], [x16]; ld1r {v4.8h}, [x17]; st1 {v3.d}[1], [x17], #8
    run_program({0x6e228c01u, 0x6f090421u, 0x6f191421u, 0x6f321421u, 0x6f641421u, 0x0e013c20u, 0x0e113c21u,
                 0x4e040c03u, 0x4e141c23u, 0x0d409203u, 0x4d40c624u, 0x4d9f8623u},
                "movemask_and_lanes");
}

FX_TEST(neon_region_guarded_movemask_flags_and_extract) {
    ensure_registered();
    struct RestoreKnobs { ~RestoreKnobs() { neon::neon_set_knobs_for_testing(-1); } } restore;
    DiffRunner runner;
    for (const unsigned knobs : {0u, unsigned(neon::neon_mask_no_rcx)}) {
      neon::neon_set_knobs_for_testing(knobs);
      for (unsigned seed = 0; seed < 32; ++seed) {
        auto ctx = runner.context(seed);
        if (seed < 16) {
            ctx.v[0][0] = ctx.v[0][1] = 0x0000000100000001ull;
            ctx.v[1][0] = 0x0000000100000000ull;
            ctx.v[1][1] = 0x0000000300000002ull;
        }
        ctx.x[0] = seed & 3;
        ctx.x[1] = 2;
        FX_REQUIRE(runner.run({
            0xeb01001fu, // cmp x0,x1: flags must survive the complete reduction
            0x4e201c42u, // and v2.16b,v2.16b,v0.16b
            0x6ea14442u, // ushl v2.4s,v2.4s,v1.4s
            0x4eb1b842u, // addv s2,v2.4s
            0x1e260040u | ((seed & 1) ? 31u : 13u), // fmov w13/sink WZR,s2
            0x1a9f17e3u, // cset w3,eq
        }, ctx, "guarded movemask and live compare flags"));
        FX_CHECK_EQ(runner.last.interprets, 0u);
        if (neon::features().avx2) {
            // Verify the real context actually selected the intended guard.
            // LEA RCX,[RCX-15]; JRCXZ identifies the flags-preserving form.
            const std::uint8_t signature[] = {0x48, 0x8d, 0x49, 0xf1, 0xe3};
            bool has_rcx_guard = false;
            for (const auto& region : runner.machine.regions)
                has_rcx_guard |= std::search(region.code.begin(), region.code.end(),
                                            std::begin(signature), std::end(signature)) != region.code.end();
            FX_CHECK_EQ(has_rcx_guard, knobs == 0);
        }
      }
    }
}

static bool has_guard_pair(const std::vector<std::uint8_t>& code) {
    for (std::size_t i = 0; i + 7 < code.size(); ++i) {
        std::int32_t disp;
        std::memcpy(&disp, code.data() + i + 3, 4);
        if (code[i] != 0x41 || disp != spill_disp(0) || (i && code[i - 1] == 0x66)) continue;
        if (code[i + 1] == 0x8b && code[i + 2] == 0x8f && code[i + 7] == 0xe3) return true; // mov ecx; jrcxz
        if (code[i + 1] == 0x83 && code[i + 2] == 0xbf && code[i + 7] == 0) return true;    // cmp dword, 0
    }
    return false;
}

FX_TEST(neon_loop_invariant_movemask) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (unsigned seed = 0; seed < 24; ++seed) {
        auto ctx = r.context(5420 + seed);
        ctx.x[0] = 9;
        if (seed & 1) ctx.v[0][0] = ctx.v[0][1] = 0x0000000100000001ull;
        if (seed & 2) {
            ctx.v[1][0] = 0x0000000100000000ull;
            ctx.v[1][1] = 0x0000000300000002ull;
        }
        FX_REQUIRE(r.run({
            0xf1000400u, // subs x0,x0,#1
            0x6ea2e462u, // fcmgt v2.4s,v3.4s,v2.4s
            0x4e201c42u, 0x6ea14442u, 0x4eb1b842u, 0x1e26004du,
            0x8b0d0084u, // add x4,x4,x13
            0x54ffff21u, // b.ne -7
        }, ctx, "loop invariant mask and shift guards"));
        if (!seed && neon::features().avx2 && !core::codegen_knob_bits() && neon::neon_on(neon::neon_mask_no_rcx)) {
            // Read two adjacent 16-bit guards with one flag-preserving load.
            FX_CHECK(has_guard_pair(r.machine.regions.front().code));
        }
    }
}

FX_TEST(neon_weighted_mask_reduction) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (unsigned seed = 0; seed < 48; ++seed) {
        auto ctx = r.context(54201 + seed);
        ctx.x[0] = seed < 16 ? 1 : 5;
        if (seed < 16 || (seed & 1)) {
            ctx.v[0][0] = 0x0000000200000001ull;
            ctx.v[0][1] = 0x0000000800000004ull;
        }
        if (seed < 16) {
            // Compare each of the 16 combinations of 0.0f and 1.0f with zero.
            ctx.v[2][0] = ctx.v[2][1] = ctx.v[3][0] = ctx.v[3][1] = 0;
            for (unsigned i = 0; i < 4; ++i)
                if (seed & (1u << i)) ctx.v[3][i / 2] |= 0x3f800000ull << (32 * (i % 2));
        }
        FX_REQUIRE(r.run({
            subs_x_imm(0, 0, 1),
            0x6ea2e462u,    // fcmgt v2.4s, v3.4s, v2.4s
            0x4e201c42u,    // and v2.16b, v2.16b, v0.16b
            0x4eb1b842u,    // addv s2, v2.4s
            0x1e26004du,    // fmov w13, s2
            0x8b0d0084u,    // add x4, x4, x13
            b_cond(kNe, -6),
        }, ctx, "weighted lane masks, live flags and arbitrary weights"));
        FX_CHECK_EQ(r.last.interprets, 0u);
        if (!seed && neon::features().avx2 && !core::codegen_knob_bits() && neon::neon_on(neon::neon_no_mask_fusion)) {
            const auto& code = r.machine.regions.front().code;
            bool movemask = false;
            for (std::size_t i = 0; i + 2 < code.size(); ++i)
                movemask |= code[i] == 0x0f && code[i + 1] == 0x50 && code[i + 2] >= 0xc0;
            FX_CHECK(movemask);
        }
        FX_REQUIRE(r.run({
            subs_x_imm(0, 0, 1),
            0x4e201c42u, 0x4eb1b842u, 0x1e26004du, 0x8b0d0084u,
            b_cond(kNe, -5),
        }, ctx, "weighted reduction of arbitrary bits"));
        FX_REQUIRE(r.run({
            subs_x_imm(0, 0, 1),
            0x6ea2e462u, 0x4e201c42u, 0x4eb1b842u, 0x1e26004du,
            0x6e211c22u,    // eor v2.16b, v1.16b, v1.16b, killing the vector result
            0x8b0d0084u, b_cond(kNe, -7),
        }, ctx, "weighted reduction with only the scalar result live"));
    }
}

FX_TEST(neon_region_guarded_movemask_internal_entries) {
    ensure_registered();
    DiffRunner runner;
    for (unsigned entry = 1; entry < 4; ++entry) {
        for (unsigned take = 0; take < 2; ++take) {
            auto ctx = runner.context(1234 + entry);
            ctx.x[5] = take;
            ctx.v[0][0] = ctx.v[0][1] = 0x0000000100000001ull;
            ctx.v[1][0] = 0x0000000100000000ull;
            ctx.v[1][1] = 0x0000000300000002ull;
            FX_REQUIRE(runner.run({
                0xb5000005u | ((entry + 1) << 5), // cbnz x5, one of the internal instructions
                0x4e201c42u, 0x6ea14442u, 0x4eb1b842u, 0x1e26004du,
            }, ctx, "guarded movemask internal branch target"));
            FX_CHECK_EQ(runner.last.interprets, 0u);
        }
    }
}

// ---- fp + neon: upper-lane tracking and memory operands --------------------------
// Scalar results skip their zeroing when the first source is known to have
// zero upper lanes (EmitContext::vec_zero_above); unpinned sources are folded
// as memory operands (EmitContext::vsrc). Random contexts give every other
// register garbage upper lanes, so a wrong elision shows up as a mismatch.

FX_TEST(fp_region_scalar_chain_upper_lanes) {
    run_program({
        0x1e220020u, // scvtf s0, w1
        0x1e220041u, // scvtf s1, w2
        0x9e620062u, // scvtf d2, x3
        0x4e0c1c83u, // mov v3.s[1], w4
        0x4e1c1ca3u, // mov v3.s[3], w5
        0x1e2f1003u, // fmov s3, #1.50000000
        0x1e212804u, // fadd s4, s0, s1
        0x1e200885u, // fmul s5, s4, s0
        0x1f0110a6u, // fmadd s6, s5, s1, s4
        0x1e2338c7u, // fsub s7, s6, s3
        0x1e20c0a8u, // fabs s8, s5
        0x1e21c108u, // fsqrt s8, s8
        0x1e22c109u, // fcvt d9, s8
        0x1e62292au, // fadd d10, d9, d2
        0x1e6a094bu, // fmul d11, d10, d10
        0x1e62416cu, // fcvt s12, d11
        0x1e20c0edu, // fabs s13, s7
        0x1e2141aeu, // fneg s14, s13
        0x1e2449cfu, // fmax s15, s14, s4
        0x1e2559f0u, // fmin s16, s15, s5
        0x1e2d6a11u, // fmaxnm s17, s16, s13
        0x1e207a32u, // fminnm s18, s17, s0
        0x1e211a53u, // fdiv s19, s18, s1
        0x1e204274u, // fmov s20, s19
        0x1e342260u, // fcmp s19, s20
        0x1e27ce75u, // fcsel s21, s19, s7, gt
        0xbd400216u, // ldr s22, [x16]
        0xfd400617u, // ldr d23, [x16, #0x8]
        0x1e352ad8u, // fadd s24, s22, s21
        0x1e6a2af9u, // fadd d25, d23, d10
        0xbd000238u, // str s24, [x17]
        0xfd000639u, // str d25, [x17, #0x8]
    }, "scalar_chain", 6);
}

FX_TEST(fp_region_loop_resets_upper_lane_knowledge) {
    // s0 has zero upper lanes on entry to the loop but not on the back edge
    // (INS writes lane 2): the loop header must forget what it knew.
    run_program({
        0xd28000a0u, // mov x0, #0x5 // =5
        0xbd400200u, // ldr s0, [x16]
        0x1e220042u, // scvtf s2, w2
        0x1e222801u, // fadd s1, s0, s2
        0x1e220825u, // fmul s5, s1, s2
        0x4e141c60u, // mov v0.s[2], w3
        0x4e1c1c85u, // mov v5.s[3], w4
        0x1e2128a6u, // fadd s6, s5, s1
        0xf1000400u, // subs x0, x0, #0x1
        0x54ffff41u, // b.ne 0xc <loop>
        0x1e2028c7u, // fadd s7, s6, s0
        0x1e270808u, // fmul s8, s0, s7
    }, "loop_upper_lanes", 6);
}

FX_TEST(fp_region_vector_memory_operands) {
    // More live vector registers than pinning slots: many sources are in
    // GuestContext and get folded as memory operands / broadcasts.
    run_program({
        0x4e21da80u, // scvtf v0.4s, v20.4s
        0x4e21daa1u, // scvtf v1.4s, v21.4s
        0x4e21dac2u, // scvtf v2.4s, v22.4s
        0x4e21dae3u, // scvtf v3.4s, v23.4s
        0x4e21db04u, // scvtf v4.4s, v24.4s
        0x4e21db25u, // scvtf v5.4s, v25.4s
        0x4e21db46u, // scvtf v6.4s, v26.4s
        0x4e21db67u, // scvtf v7.4s, v27.4s
        0x4e21db88u, // scvtf v8.4s, v28.4s
        0x4e21dba9u, // scvtf v9.4s, v29.4s
        0x4e21dbcau, // scvtf v10.4s, v30.4s
        0x4e21dbebu, // scvtf v11.4s, v31.4s
        0x4e21da6cu, // scvtf v12.4s, v19.4s
        0x4ea1d40du, // fsub v13.4s, v0.4s, v1.4s
        0x4ea3d44eu, // fsub v14.4s, v2.4s, v3.4s
        0x4f8499afu, // fmul v15.4s, v13.4s, v4.s[2]
        0x4fa591d0u, // fmul v16.4s, v14.4s, v5.s[1]
        0x4fa718cfu, // fmla v15.4s, v6.4s, v7.s[3]
        0x4ea9cd10u, // fmls v16.4s, v8.4s, v9.4s
        0x4e30f5f1u, // fmax v17.4s, v15.4s, v16.4s
        0x4eaaf632u, // fmin v18.4s, v17.4s, v10.4s
        0x4e2bf631u, // fmax v17.4s, v17.4s, v11.4s
        0x4eb2f592u, // fmin v18.4s, v12.4s, v18.4s
        0x4e32c633u, // fmaxnm v19.4s, v17.4s, v18.4s
        0x4ea0c674u, // fminnm v20.4s, v19.4s, v0.4s
        0x6e21e695u, // fcmge v21.4s, v20.4s, v1.4s
        0x4ea0cab6u, // fcmgt v22.4s, v21.4s, #0.0
        0x4e1c0457u, // dup v23.4s, v2.s[3]
        0x4e23d6f8u, // fadd v24.4s, v23.4s, v3.4s
        0x4ea0fb19u, // fabs v25.4s, v24.4s
        0x6ea0fb3au, // fneg v26.4s, v25.4s
        0x4e3a1ebbu, // and v27.16b, v21.16b, v26.16b
        0x4ebb1f7cu, // mov v28.16b, v27.16b
        0x6e661f95u, // bsl v21.16b, v28.16b, v6.16b
        0x6e2cff1du, // fdiv v29.4s, v24.4s, v12.4s
        0x4e219bbeu, // frintm v30.4s, v29.4s
        0x4ea1bbdfu, // fcvtzs v31.4s, v30.4s
        0x0e0c3fe1u, // mov w1, v31.s[1]
        0x5e1407c2u, // mov s2, v30.s[2]
        0x6e1e23e3u, // ext v3.16b, v31.16b, v30.16b, #0x4
        0x4e9f3864u, // zip1 v4.4s, v3.4s, v31.4s
        0x4e9e5885u, // uzp2 v5.4s, v4.4s, v30.4s
        0x1e260043u, // fmov w3, s2
    }, "vector_memory_operands", 6);
}

// ---- ADD/SUB address folding into SIMD&FP accesses --------------------------------
// The translator core folds an ADD/SUB Xd whose result only feeds the base of
// the next SIMD&FP load/store (FamilyEmitter::address_base) and is dead after
// it into the access's x64 operand (EmitContext::address). Random programs
// compare with the reference interpreter; the folded access's fault sites
// report the producer's pc. Faults of folded accesses rebuild exact guest
// state (fault maps included) and resume like the reference.

namespace {
namespace vf {

constexpr std::uint32_t add_imm(unsigned rd, unsigned rn, unsigned imm) { return 0x91000000u | (imm << 10) | (rn << 5) | rd; }
constexpr std::uint32_t sub_imm(unsigned rd, unsigned rn, unsigned imm) { return 0xd1000000u | (imm << 10) | (rn << 5) | rd; }
constexpr std::uint32_t add_lsl(unsigned rd, unsigned rn, unsigned rm, unsigned amount) {
    return 0x8b000000u | (rm << 16) | (amount << 10) | (rn << 5) | rd;
}
constexpr std::uint32_t add_ext(unsigned rd, unsigned rn, unsigned rm, unsigned option, unsigned amount) {
    return 0x8b200000u | (rm << 16) | (option << 13) | (amount << 10) | (rn << 5) | rd;
}
constexpr std::uint32_t movz(unsigned rd, unsigned imm16) { return 0xd2800000u | (imm16 << 5) | rd; }
constexpr std::uint32_t ldr_x(unsigned rt, unsigned rn, unsigned index8) { return 0xf9400000u | (index8 << 10) | (rn << 5) | rt; }
constexpr std::uint32_t eor16b(unsigned rd, unsigned rn, unsigned rm) { return 0x6e201c00u | (rm << 16) | (rn << 5) | rd; }
constexpr std::uint32_t add4s(unsigned rd, unsigned rn, unsigned rm) { return 0x4ea08400u | (rm << 16) | (rn << 5) | rd; }
// SIMD&FP LDR/STR: size_log 0..4 (B H S D Q).
constexpr std::uint32_t kUimm[5][2] = {{0x3d000000u, 0x3d400000u}, {0x7d000000u, 0x7d400000u}, {0xbd000000u, 0xbd400000u},
                                       {0xfd000000u, 0xfd400000u}, {0x3d800000u, 0x3dc00000u}};
constexpr std::uint32_t kUnscaled[5][2] = {{0x3c000000u, 0x3c400000u}, {0x7c000000u, 0x7c400000u}, {0xbc000000u, 0xbc400000u},
                                           {0xfc000000u, 0xfc400000u}, {0x3c800000u, 0x3cc00000u}};
constexpr std::uint32_t ldst_uimm(unsigned size_log, bool load, unsigned index, unsigned rn, unsigned rt) {
    return kUimm[size_log][load] | (index << 10) | (rn << 5) | rt;
}
constexpr std::uint32_t ldst_unscaled(unsigned size_log, bool load, int imm9, unsigned rn, unsigned rt) {
    return kUnscaled[size_log][load] | ((static_cast<std::uint32_t>(imm9) & 0x1ffu) << 12) | (rn << 5) | rt;
}
constexpr std::uint32_t ldst_reg(unsigned size_log, bool load, unsigned rm, unsigned option, bool s, unsigned rn, unsigned rt) {
    return kUnscaled[size_log][load] | 0x00200800u | (rm << 16) | (option << 13) | (s ? 1u << 12 : 0u) | (rn << 5) | rt;
}
// LDP/STP (mode 2) or LDNP/STNP (mode 0); opc 0 S, 1 D, 2 Q.
constexpr std::uint32_t ldst_pair(unsigned opc, unsigned mode, bool load, int imm7, unsigned rt2, unsigned rn, unsigned rt) {
    return 0x2c000000u | (opc << 30) | (mode << 23) | (load ? 1u << 22 : 0u) | ((static_cast<std::uint32_t>(imm7) & 0x7fu) << 15) |
           (rt2 << 10) | (rn << 5) | rt;
}
constexpr std::uint32_t ldst_multiple(bool q, bool load, unsigned opcode, unsigned size, unsigned rn, unsigned rt) {
    return 0x0c000000u | (q ? 1u << 30 : 0u) | (load ? 1u << 22 : 0u) | (opcode << 12) | (size << 10) | (rn << 5) | rt;
}
constexpr std::uint32_t ldst_lane_s(bool load, unsigned lane, unsigned rn, unsigned rt) {
    return 0x0d008000u | ((lane >> 1) << 30) | (load ? 1u << 22 : 0u) | ((lane & 1u) << 12) | (rn << 5) | rt;
}
constexpr std::uint32_t ldst_lane_d(bool load, unsigned lane, unsigned rn, unsigned rt) {
    return 0x0d008400u | (lane << 30) | (load ? 1u << 22 : 0u) | (rn << 5) | rt;
}
constexpr std::uint32_t ld1r(bool q, unsigned size, unsigned rn, unsigned rt) {
    return 0x0d40c000u | (q ? 1u << 30 : 0u) | (size << 10) | (rn << 5) | rt;
}

std::string hex(const std::vector<std::uint32_t>& words) {
    std::string s;
    char buf[16];
    for (const auto w : words) {
        std::snprintf(buf, sizeof buf, " %08x", w);
        s += buf;
    }
    return s;
}

bool fold_enabled() { return core::isel_on(core::isel_no_fold) && neon::neon_on(neon::neon_no_fold); }

struct Program {
    std::vector<std::uint32_t> words;
    unsigned add_at{};
    bool expect_fold{};
};

constexpr unsigned kXd[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};

// Producer Xd = base + imm / - imm / + Xm << k / + ext(Wm) << k, then one
// SIMD&FP access through Xd; Xd then dead (overwritten), dead only after a
// faulting filler, read, or live until the end.
Program make_program(coretest::Rng& rng) {
    Program p;
    auto& w = p.words;
    const unsigned xd = rng.pick(kXd);
    if (rng.chance(25))   // Xd hot: pinned
        for (unsigned k = 0; k < 5; ++k) w.push_back(add_imm(xd, xd, 1));
    if (rng.chance(40)) w.push_back(add4s(20 + rng.below(4), 21, 22));   // a dirty cached vector
    static constexpr unsigned kBases[] = {16, 17, 31};
    unsigned base = rng.pick(kBases);
    const unsigned producer = rng.below(4);   // 0 add imm, 1 sub imm, 2 add lsl, 3 add ext
    if (producer == 2 && base == 31) base = 16;   // Rn 31 is XZR for shifted ADD
    const unsigned index = rng.chance(50) ? 14u : 12u;   // x14 <= 255, x12 in 1..4
    p.add_at = static_cast<unsigned>(w.size());
    switch (producer) {
    case 0: w.push_back(add_imm(xd, base, rng.below(1024))); break;
    case 1: w.push_back(sub_imm(xd, base, rng.below(1024))); break;
    case 2: w.push_back(add_lsl(xd, base, index, rng.below(4))); break;
    default: {
        static constexpr unsigned o[] = {2, 3, 6, 7};
        w.push_back(add_ext(xd, base, index, rng.pick(o), rng.below(4)));
        break;
    }
    }
    const bool load = rng.chance(60);
    const unsigned rt = rng.below(29);
    bool indexed = false;
    switch (rng.below(7)) {
    case 0: w.push_back(ldst_uimm(rng.below(5), load, rng.below(16), xd, rt)); break;
    case 1: w.push_back(ldst_unscaled(rng.below(5), load, static_cast<int>(rng.below(128)) - 64, xd, rt)); break;
    case 2: {
        static constexpr unsigned o[] = {2, 3, 6, 7};
        w.push_back(ldst_reg(rng.below(5), load, 12, rng.pick(o), rng.chance(50), xd, rt));
        indexed = true;
        break;
    }
    case 3: {
        unsigned rt2 = rng.below(29);
        if (rt2 == rt) rt2 = rt + 1;
        w.push_back(ldst_pair(rng.below(3), rng.chance(70) ? 2u : 0u, load, static_cast<int>(rng.below(8)) - 4, rt2, xd, rt));
        break;
    }
    case 4: {
        static constexpr unsigned ops[] = {0x7, 0xa, 0x6, 0x2, 0x8, 0x4, 0x0};
        const unsigned opcode = rng.pick(ops);
        const bool q = rng.chance(60) || opcode == 0x8 || opcode == 0x4 || opcode == 0x0;
        w.push_back(ldst_multiple(q, load, opcode, rng.below(4), xd, rt));
        break;
    }
    case 5:
        if (rng.chance(50)) w.push_back(ldst_lane_s(load, rng.below(4), xd, rt));
        else w.push_back(ldst_lane_d(load, rng.below(2), xd, rt));
        break;
    default: w.push_back(ld1r(rng.chance(50), rng.below(4), xd, rt)); break;
    }
    if (rng.chance(50)) w.push_back(eor16b(24 + rng.below(4), rt, 24));
    const unsigned shape = rng.below(4);   // 0 dead, 1 dead after a faulting filler, 2 read, 3 live out
    const unsigned other = xd == 9 ? 10u : 9u;
    if (shape == 0) {
        if (rng.chance(50)) w.push_back(add_imm(xd == 7 ? 8 : 7, other, 3));   // non-faulting filler
        if (rng.chance(50)) w.push_back(movz(xd, 0x77));
        else w.push_back(add_imm(xd, other, 5));
        p.expect_fold = !(indexed && producer >= 2);
    } else if (shape == 1) {
        w.push_back(ldr_x(xd == 5 ? 6 : 5, 16, rng.below(8)));   // may fault: Xd still observable
        w.push_back(movz(xd, 0x55));
    } else if (shape == 2) {
        w.push_back(add_imm(0, xd, 1));
    }
    return p;
}

coretest::DiffRunner& runner() {
    static coretest::DiffRunner r;
    return r;
}

} // namespace vf
} // namespace

FX_TEST(neon_region_address_folding_differential) {
    ensure_registered();
    auto& r = vf::runner();
    coretest::Rng rng(5151);
    unsigned folded = 0, expected = 0, failures = 0;
    constexpr unsigned kPrograms = 4000;
    for (unsigned i = 0; i < kPrograms && failures < 8; ++i) {
        const auto p = vf::make_program(rng);
        if (!r.run(p.words, r.context(616000 + i), "vfold" + vf::hex(p.words))) {
            ++failures;
            continue;
        }
        FX_CHECK_EQ(r.last.interprets, 0u);
        const auto add_pc = r.program_base() + 4ull * p.add_at;
        bool fold = false;
        for (const auto& region : r.machine.regions)
            for (const auto& f : region.faults) fold |= f.guest_pc == add_pc;
        expected += p.expect_fold;
        folded += fold;
        if (vf::fold_enabled() && p.expect_fold && !fold) {
            testing::report_failure(__FILE__, __LINE__, "expected a fold:" + vf::hex(p.words));
            ++failures;
        }
        if (fold && !p.expect_fold) {
            testing::report_failure(__FILE__, __LINE__, "unexpected fold:" + vf::hex(p.words));
            ++failures;
        }
        if (!vf::fold_enabled() && fold) {
            testing::report_failure(__FILE__, __LINE__, "fold with nofold:" + vf::hex(p.words));
            ++failures;
        }
    }
    std::printf("    folded %u of %u programs (%u expected)\n", folded, kPrograms, expected);
    if (vf::fold_enabled()) FX_CHECK(folded == expected && expected > 600);
}

FX_TEST(neon_region_address_folding_loop) {
    // x0 = 6; loop: add x8, x16, x0, lsl #3; ldr q1, [x8, #0x10]; add v2.4s, v2.4s, v1.4s;
    // sub x9, x17, #0x40; stur q2, [x9, #-0x20]; sub x8, x17, x0; ld1 {v3.4s, v4.4s}, [x8];
    // eor v5.16b, v3.16b, v4.16b; add x9, x16, #0x100; ldp q6, q7, [x9, #-0x20];
    // movz x8, #0; movz x9, #0; subs x0, x0, #1; b.ne loop
    using namespace vf;
    run_program({movz(0, 6), add_lsl(8, 16, 0, 3), ldst_uimm(4, true, 1, 8, 1), add4s(2, 2, 1), sub_imm(9, 17, 0x40),
                 ldst_unscaled(4, false, -0x20, 9, 2), 0xcb000228u /* sub x8, x17, x0 */, ldst_multiple(true, true, 0xa, 2, 8, 3),
                 eor16b(5, 3, 4), add_imm(9, 16, 0x100), ldst_pair(2, 2, true, -2, 7, 9, 6), movz(8, 0), movz(9, 0),
                 subs_x_imm(0, 0, 1), b_cond(kNe, -13)},
                "address_folding_loop");
}

// ---- exact guest state at faults of folded SIMD&FP accesses -------------------------

namespace {
namespace vf {

struct Fault {
    const TranslatedRegion* region{};
    std::uintptr_t host{};
    bool hit{};
    std::uint64_t guest_pc{};
    FlagsLocation flags{};
    std::uint64_t x[32]{};
    std::uint64_t v[32][2]{};
    std::uint32_t in_host{}, vin_host{};
    const void* resume{};
} g_fault;

LONG CALLBACK fault_handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_fault.region) return EXCEPTION_CONTINUE_SEARCH;
    const auto rip = static_cast<std::uintptr_t>(info->ContextRecord->Rip);
    if (rip < g_fault.host || rip >= g_fault.host + g_fault.region->code.size()) return EXCEPTION_CONTINUE_SEARCH;
    const auto off = static_cast<std::uint32_t>(rip - g_fault.host);
    const DWORD64* regs = &info->ContextRecord->Rax;
    const M128A* xmm = &info->ContextRecord->Xmm0;
    for (const auto& f : g_fault.region->faults) {
        if (off < f.host_begin || off >= f.host_end) continue;
        g_fault.hit = true;
        g_fault.guest_pc = f.guest_pc;
        g_fault.flags = f.flags;
        for_each_fault_register(g_fault.region->pins, f, g_fault.region->fault_maps, g_fault.region->fault_map_regs,
                                [&](unsigned guest, unsigned host, bool vector) {
                                    if (vector) {
                                        g_fault.v[guest & 31][0] = xmm[host & 15].Low;
                                        g_fault.v[guest & 31][1] = static_cast<std::uint64_t>(xmm[host & 15].High);
                                        g_fault.vin_host |= 1u << (guest & 31);
                                    } else {
                                        g_fault.x[guest & 31] = regs[host & 15];
                                        g_fault.in_host |= 1u << (guest & 31);
                                    }
                                });
    }
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(g_fault.resume);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Runs `prog` with x9 = an inaccessible page + x9_offset: the access after
// word `fault_word` faults. The reported pc is the producer's (folded) or the
// access's; the reconstructed guest state equals the reference state before
// that pc, and resuming there with the page readable ends like the reference.
void check_fault(const std::vector<std::uint32_t>& prog, unsigned fault_word, const char* label, unsigned x9_offset = 0x400) {
    ensure_registered();
    auto& r = runner();
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FX_REQUIRE(page);
    for (unsigned k = 0; k < 8192; ++k) page[k] = static_cast<std::uint8_t>(k * 37 + 11);
    DWORD old = 0;
    VirtualProtect(page, 8192, PAGE_NOACCESS, &old);
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    program[prog.size()] = 0xd4200000u | (0xdeadu << 5);
    const coretest::BufferCode code(r.code_base(), r.program_base() + (prog.size() + 1) * 4);
    auto ctx = r.context(73000 + fault_word);
    ctx.x[9] = reinterpret_cast<std::uint64_t>(page) + x9_offset;
    ctx.x[10] = 3;
    ctx.x[11] = 0xfffffffeu;   // SXTW: -2
    const auto initial = ctx;

    r.machine.reset();
    r.machine.prepare(ctx);
    const auto* host = r.machine.entry_for(r.program_base(), code);
    FX_REQUIRE(host != nullptr);
    g_fault = {};
    g_fault.region = &r.machine.regions.back();
    g_fault.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
    g_fault.resume = ctx.stub_dispatch_exit;
    auto* handler = AddVectoredExceptionHandler(1, fault_handler);
    ctx.pc = r.program_base();
    r.machine.enter(ctx, host);
    RemoveVectoredExceptionHandler(handler);
    FX_REQUIRE(g_fault.hit);
    const auto want_pc = r.program_base() + 4ull * (fold_enabled() ? fault_word : fault_word + 1);
    FX_CHECK_EQ(g_fault.guest_pc, want_pc);

    auto state = ctx;
    for (unsigned g = 0; g < 32; ++g) {
        if ((g_fault.in_host >> g) & 1u) state.x[g] = g_fault.x[g];
        if ((g_fault.vin_host >> g) & 1u) {
            state.v[g][0] = g_fault.v[g][0];
            state.v[g][1] = g_fault.v[g][1];
        }
    }
    FX_CHECK(g_fault.flags == FlagsLocation::context);
    state.nzcv = ctx.nzcv;
    state.pc = g_fault.guest_pc;
    auto before = initial;
    before.pc = r.program_base();
    while (before.pc != g_fault.guest_pc) {
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(before.pc));
        FX_REQUIRE(testing::oracle_step(before, word));
    }
    testing::compare_contexts(before, state, std::string(label) + " (state at the fault)");

    VirtualProtect(page, 8192, PAGE_READWRITE, &old);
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

} // namespace vf
} // namespace

FX_TEST(neon_region_folded_access_faults_are_exact) {
    using namespace vf;
    // x9 = inaccessible page + 0x400, x10 = 3, x11 = -2 (as W).
    check_fault({add_imm(8, 9, 0x40), ldst_uimm(4, true, 0, 8, 3), movz(8, 7)}, 0, "add imm + ldr q");
    check_fault({add4s(20, 21, 22), sub_imm(8, 9, 0x10), ldst_unscaled(4, true, -0x100, 8, 3), add4s(21, 20, 3), movz(8, 1)},
                1, "dirty vector + sub imm + ldur q");
    check_fault({add_lsl(8, 9, 10, 3), ldst_multiple(true, true, 0xa, 2, 8, 3), movz(8, 1)}, 0, "add lsl + ld1 x2");
    check_fault({add_imm(8, 9, 0x20), ldst_pair(2, 2, true, 1, 4, 8, 3), add_imm(8, 3, 1)}, 0, "add imm + ldp q");
    check_fault({add_ext(8, 9, 11, 6, 2), ldst_uimm(2, true, 0x10, 8, 3), movz(8, 2)}, 0, "add sxtw + ldr s");
    check_fault({add_imm(8, 9, 8), ldst_lane_s(false, 2, 8, 3), movz(8, 3)}, 0, "add imm + st1 lane");
    check_fault({add_imm(8, 9, 0x40), ldst_reg(4, true, 10, 3, true, 8, 5), movz(8, 4)}, 0, "add imm + ldr q reg lsl 4");
    check_fault({add_imm(8, 9, 0x40), ldst_reg(4, false, 11, 6, true, 8, 5), movz(8, 4)}, 0, "add imm + str q sxtw 4");
    check_fault({add_imm(8, 9, 0x40), ldst_reg(3, false, 11, 6, true, 8, 5), movz(8, 4)}, 0, "add imm + str d sxtw");
    check_fault({add_imm(8, 8, 1), add_imm(8, 8, 1), add_imm(8, 8, 1), add_imm(8, 8, 1), add4s(23, 21, 22),
                 add_imm(8, 9, 0x30), ld1r(true, 2, 8, 5), add4s(24, 23, 5), add_imm(8, 3, 1), add_imm(8, 8, 1)},
                5, "pinned producer dest + ld1r");
    check_fault({add_imm(8, 9, 0x10), ldst_multiple(true, false, 0x0, 2, 8, 4), movz(8, 3)}, 0, "add imm + st4");
}

FX_TEST(neon_region_reused_destination_fault_state) {
    using namespace vf;
    // The arithmetic may reuse the old destination's cached host. The load
    // into that same guest vector must preserve the dirty pre-load value for
    // fault recovery, then resume to the same final state as the interpreter.
    // Also run with TRANSMUTE_FX_CORE=novecpins to force the cache path.
    check_fault({add4s(23, 21, 22), add4s(23, 23, 22), add_imm(8, 9, 0x40),
                 ldst_uimm(4, true, 0, 8, 23), movz(8, 7)},
                2, "reused dirty vector before faulting overwrite");
}

// ---- broadcasts from current context slots, TBL without a temp -------------------
// v18/v23/v19 are loaded (clean cached registers, read again soon): their
// by-element and DUP (element) uses broadcast straight from the slots
// (EmitContext::vec_slot); a slot may also be stale (v19 is computed: dirty).
// Single-table TBL writes its adjusted indices into the destination, also
// when the destination is the index register.
FX_TEST(neon_region_slot_broadcasts_and_tbl) {
    run_program({
        0x3dc00212u, // ldr q18, [x16]
        0x3dc00617u, // ldr q23, [x16, #0x10]
        0x4e37d653u, // fadd v19.4s, v18.4s, v23.4s
        0x4f929863u, // fmul v3.4s, v3.4s, v18.s[2]
        0x4f929021u, // fmul v1.4s, v1.4s, v18.s[0]
        0x4fb29042u, // fmul v2.4s, v2.4s, v18.s[1]
        0x4fb718a4u, // fmla v4.4s, v5.4s, v23.s[3]
        0x5fb790e6u, // fmul s6, s7, v23.s[1]
        0x5fd31928u, // fmla d8, d9, v19.d[1]
        0x4fd3996au, // fmul v10.2d, v11.2d, v19.d[1]
        0x4f9789acu, // mul v12.4s, v13.4s, v23.s[2]
        0x6fb209eeu, // mla v14.4s, v15.4s, v18.s[3]
        0x4e0c06f0u, // dup v16.4s, v23.s[1]
        0x4e180671u, // dup v17.2d, v19.d[1]
        0x5fb29ab4u, // fmul s20, s21, v18.s[3]
        0x4e170258u, // tbl v24.16b, {v18.16b}, v23.16b
        0x4e120339u, // tbl v25.16b, {v25.16b}, v18.16b
        0x4e1a02fau, // tbl v26.16b, {v23.16b}, v26.16b
        0x0e12027bu, // tbl v27.8b, {v19.16b}, v18.8b
        0x3d800223u, // str q3, [x17]
    }, "slot_broadcasts_and_tbl", 6);
}

// ---- mask reductions with vector value facts (emit_neon_fusion.cpp) --------------
// AND 1 / USHR #31, USHL {0,1,2,3}, ADDV, FMOV after every vector compare
// form, with the shift and mask vectors from MOVI (exact), a load (checked
// flag), a static constant mismatch, or the incoming context (inline guard),
// against the interpreter: full guest state and memory.

namespace {
namespace mf {

constexpr std::uint32_t adr(unsigned rd, std::int32_t off) {
    const auto u = static_cast<std::uint32_t>(off);
    return 0x10000000u | ((u & 3u) << 29) | (((u >> 2) & 0x7ffffu) << 5) | rd;
}
constexpr std::uint32_t movi4s(unsigned rd, unsigned imm8) {
    return 0x4f000400u | ((imm8 >> 5) << 16) | ((imm8 & 31u) << 5) | rd;
}
constexpr std::uint32_t ldr_q(unsigned rt, unsigned rn, unsigned offset) {
    return 0x3dc00000u | ((offset / 16) << 10) | (rn << 5) | rt;
}
constexpr std::uint32_t ldr_q_post(unsigned rt, unsigned rn, int imm) {
    return 0x3cc00400u | ((static_cast<std::uint32_t>(imm) & 0x1ffu) << 12) | (rn << 5) | rt;
}
constexpr std::uint32_t add_x_imm(unsigned rd, unsigned rn, unsigned imm) { return 0x91000000u | (imm << 10) | (rn << 5) | rd; }
constexpr std::uint32_t and16b(unsigned d, unsigned n, unsigned m) { return 0x4e201c00u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t ushr31(unsigned d, unsigned n) { return 0x6f210400u | (n << 5) | d; }
constexpr std::uint32_t ushl4s(unsigned d, unsigned n, unsigned m) { return 0x6ea04400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t addv4s(unsigned d, unsigned n) { return 0x4eb1b800u | (n << 5) | d; }
constexpr std::uint32_t fmov_ws(unsigned wd, unsigned sn) { return 0x1e260000u | (sn << 5) | wd; }
constexpr std::uint32_t add_lsl4(unsigned rd, unsigned rn, unsigned rm) { return 0x8b001000u | (rm << 16) | (rn << 5) | rd; }
constexpr std::uint32_t cbz_x(unsigned rt, int words) { return 0xb4000000u | ((static_cast<std::uint32_t>(words) & 0x7ffffu) << 5) | rt; }
constexpr std::uint32_t add4s_v(unsigned d, unsigned n, unsigned m) { return 0x4ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t kNop = 0xd280000au;   // movz x10, #0 (filler; HINT needs the system family)

struct Compare {
    std::uint32_t base;
    bool zero;   // compare with zero (Vn only)
    const char* name;
};
constexpr Compare kCompares[] = {
    {0x6ea0e400u, false, "fcmgt"}, {0x4e20e400u, false, "fcmeq"}, {0x6e20e400u, false, "fcmge"},
    {0x6e20ec00u, false, "facge"}, {0x6ea0ec00u, false, "facgt"}, {0x4ea03400u, false, "cmgt"},
    {0x4ea03c00u, false, "cmge"},  {0x6ea03400u, false, "cmhi"},  {0x6ea03c00u, false, "cmhs"},
    {0x6ea08c00u, false, "cmeq"},  {0x4ea08c00u, false, "cmtst"}, {0x4ea0c800u, true, "fcmgt0"},
    {0x6ea0c800u, true, "fcmge0"}, {0x4ea0d800u, true, "fcmeq0"}, {0x6ea0d800u, true, "fcmle0"},
    {0x4ea0e800u, true, "fcmlt0"}, {0x4ea08800u, true, "cmgt0"},  {0x6ea08800u, true, "cmge0"},
    {0x4ea09800u, true, "cmeq0"},  {0x6ea09800u, true, "cmle0"},  {0x4ea0a800u, true, "cmlt0"},
    {0x4ee0e800u, true, "fcmlt0.2d"}, {0x6ee08c00u, false, "cmeq.2d"},
};

// Data below the program (DiffRunner's literal pool area), reached with ADR.
constexpr std::uint32_t kPool = 0x200;            // code_base() + kPool
constexpr std::uint32_t kCounts = 0, kMask = 16, kA = 32, kB = 32 + 256, kCountsB = 32 + 512;

void put128(std::uint8_t* p, std::uint32_t l0, std::uint32_t l1, std::uint32_t l2, std::uint32_t l3) {
    const std::uint32_t v[4] = {l0, l1, l2, l3};
    std::memcpy(p, v, 16);
}

// a_k lane i = bit i of k ? 2.0 : -0.5, b_k = 1.0 (every 4-bit mask from the
// ordered compares and the compares with zero), or special values (NaN, infinities, zeros, denormals).
void fill_inputs(std::uint8_t* pool, bool special) {
    static constexpr std::uint32_t kSpecial[] = {
        0x7fc00000u, 0xffc00001u, 0x7f800001u, 0x7f800000u, 0xff800000u, 0x00000000u, 0x80000000u,
        0x00000001u, 0x80000001u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0x00800000u, 0x3f800001u,
    };
    for (unsigned k = 0; k < 16; ++k)
        for (unsigned i = 0; i < 4; ++i) {
            std::uint32_t a, b;
            if (!special) {
                a = ((k >> i) & 1u) ? 0x40000000u : 0xbf000000u;   // 2.0 : -0.5
                b = 0x3f800000u;
            } else {
                a = kSpecial[(k * 7 + i * 3) % 14];
                b = kSpecial[(k * 5 + i * 11 + 3) % 14];
            }
            std::memcpy(pool + kA + 16 * k + 4 * i, &a, 4);
            std::memcpy(pool + kB + 16 * k + 4 * i, &b, 4);
        }
}

enum class Src { movi1, movi3, load, context };

struct Variant {
    bool ushr;          // USHR #31 form
    bool alias;         // the reduction overwrites the compare result (Vd == Vn)
    Src mask, counts;   // counts: movi1 means "load" here (MOVI cannot build {0,1,2,3})
    unsigned compare;
};

std::vector<std::uint32_t> program(const Variant& v, std::int32_t pool_off) {
    const auto& c = kCompares[v.compare];
    const unsigned d = v.alias ? 2u : 4u;
    std::vector<std::uint32_t> w;
    w.push_back(adr(5, pool_off));
    w.push_back(v.mask == Src::movi1 ? movi4s(0, 1) : v.mask == Src::movi3 ? movi4s(0, 3)
                : v.mask == Src::load ? ldr_q(0, 5, kMask) : kNop);
    w.push_back(v.counts == Src::context ? kNop : ldr_q(1, 5, kCounts));
    w.push_back(movz_x(0, 0));
    w.push_back(movz_x(6, 16));
    w.push_back(add_x_imm(7, 5, kA));
    // loop:
    w.push_back(ldr_q(2, 7, kB - kA));
    w.push_back(ldr_q_post(3, 7, 16));
    w.push_back(c.zero ? (c.base | (3u << 5) | 2u) : (c.base | (2u << 16) | (3u << 5) | 2u));
    w.push_back(v.ushr ? ushr31(d, 2) : and16b(d, 2, 0));
    w.push_back(ushl4s(d, d, 1));
    w.push_back(addv4s(d, d));
    w.push_back(fmov_ws(13, d));
    w.push_back(add_lsl4(0, 13, 0));
    w.push_back(subs_x_imm(6, 6, 1));
    w.push_back(b_cond(kNe, -9));
    return w;
}

bool contains(const std::vector<std::uint8_t>& code, std::initializer_list<std::uint8_t> bytes) {
    return std::search(code.begin(), code.end(), bytes.begin(), bytes.end()) != code.end();
}

} // namespace mf
} // namespace

FX_TEST(neon_region_mask_facts_differential) {
    using namespace mf;
    ensure_registered();
    struct RestoreKnobs { ~RestoreKnobs() { neon::neon_set_knobs_for_testing(-1); } } restore;
    neon::neon_set_knobs_for_testing(0);
    DiffRunner runner;
    runner.machine.options.optimize = 1;
    auto* pool = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(runner.code_base() + kPool));
    const auto pool_off = static_cast<std::int32_t>(kPool) - static_cast<std::int32_t>(DiffRunner::kProgramOffset);
    struct Counts { std::uint32_t l[4]; } const counts[] = {
        {{0, 1, 2, 3}}, {{0x100, 1, 2, 3}}, {{0, 1, 2, 4}}, {{3, 2, 1, 0}}, {{0xff, 0x81, 31, 32}}, {{0xffffffe0u, 7, 0x7f, 0x80}},
    };
    unsigned runs = 0, flag_paths = 0;
    for (unsigned compare = 0; compare < std::size(kCompares); ++compare)
        for (const bool special : {false, true})
            for (unsigned shape = 0; shape < 10; ++shape) {
                Variant v{};
                v.compare = compare;
                v.ushr = shape >= 7;
                v.alias = (shape & 1u) != 0;
                v.mask = shape < 7 ? std::array{Src::movi1, Src::movi1, Src::movi3, Src::load, Src::load, Src::context,
                                                Src::movi1}[shape]
                                   : Src::movi1;
                v.counts = shape == 6 ? Src::context : Src::load;
                const auto words = program(v, pool_off);
                for (unsigned cv = 0; cv < std::size(counts); ++cv) {
                    fill_inputs(pool, special);
                    const auto& cn = counts[cv];
                    put128(pool + kCounts, cn.l[0], cn.l[1], cn.l[2], cn.l[3]);
                    if (shape == 4) put128(pool + kMask, 1, 1, 0x101, 1);   // loaded, not {1,1,1,1}
                    else put128(pool + kMask, 1, 1, 1, 1);
                    auto ctx = runner.context(9000 + compare * 64 + shape * 8 + cv);
                    if (v.counts == Src::context && (cv & 1u) == 0) {
                        ctx.v[1][0] = 0x0000000100000000ull;
                        ctx.v[1][1] = 0x0000000300000002ull;
                    }
                    if (v.mask == Src::context && (cv & 1u) == 0) ctx.v[0][0] = ctx.v[0][1] = 0x0000000100000001ull;
                    const std::string label = std::string("mask facts ") + kCompares[compare].name + (special ? " special" : "") +
                                              " shape " + std::to_string(shape) + " counts " + std::to_string(cv);
                    if (!runner.run(words, ctx, label)) return;
                    if (runner.last.interprets != 0) {
                        testing::report_failure(__FILE__, __LINE__, label + ": interpreted");
                        return;
                    }
                    ++runs;
                    // FCMGT on the ordered inputs produced each of the 16 masks once
                    // (shapes 2 and 4 AND with other masks).
                    if (compare == 0 && !special && cv == 0 && shape != 2 && shape != 4) FX_CHECK_EQ(runner.actual.x[0], 0x0123456789abcdefull);
                    if (!neon::features().avx2) continue;
                    bool flag = false, pair = false, inline_guard = false;
                    for (const auto& r : runner.machine.regions) {
                        pair |= has_guard_pair(r.code);
                        flag |= contains(r.code, {0x41, 0x0f, 0xb7, 0x8f}) ||   // movzx ecx, word [r15 + disp32]
                                contains(r.code, {0x66, 0x41, 0x83, 0xbf});     // cmp word [r15 + disp32], 0
                        inline_guard |= contains(r.code, {0x48, 0x8d, 0x49, 0xf1, 0xe3}) ||   // lea rcx, [rcx - 15]; jrcxz
                                        contains(r.code, {0x0f, 0x0f, 0x85});                 // cmp r32, 15; jne rel32
                    }
                    // Counts are checked at their load or on entry. Only the
                    // exact mask (MOVI #1 or USHR) needs no second flag.
                    const bool want_flag = v.ushr || v.mask == Src::movi1;
                    FX_CHECK_EQ(flag, want_flag);
                    FX_CHECK_EQ(pair, !want_flag);
                    FX_CHECK(!inline_guard);
                    flag_paths += flag || pair;
                }
            }
    std::printf("    %u runs, %u through checked flags\n", runs, flag_paths);
}

// Definitions on two paths reach the reduction: loads write the same flag,
// whichever ran last decides; an arithmetic redefinition on one path makes
// the value unknown (inline comparison). MOVI #1 on one path and MOVI #2 on
// the other: constant flag stores.
FX_TEST(neon_region_mask_facts_join) {
    using namespace mf;
    ensure_registered();
    DiffRunner runner;
    auto* pool = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(runner.code_base() + kPool));
    const auto pool_off = static_cast<std::int32_t>(kPool) - static_cast<std::int32_t>(DiffRunner::kProgramOffset);
    fill_inputs(pool, false);
    for (unsigned variant = 0; variant < 4; ++variant)
        for (unsigned other = 0; other < 2; ++other)
            for (unsigned take = 0; take < 2; ++take) {
                put128(pool + kCounts, 0, 1, 2, 3);
                if (other) put128(pool + kCountsB, 1, 0, 3, 2);
                else put128(pool + kCountsB, 0, 1, 2, 3);
                std::vector<std::uint32_t> w;
                w.push_back(adr(5, pool_off));                         // 0
                w.push_back(ldr_q(1, 5, kCounts));                      // 1
                w.push_back(movi4s(0, 1));                              // 2
                w.push_back(cbz_x(8, 3));                               // 3: x8 == 0 skips 4..5
                w.push_back(variant == 1 ? add4s_v(1, 1, 1) : ldr_q(1, 5, kCountsB));   // 4
                w.push_back(variant == 2 ? movi4s(0, 2) : kNop);        // 5
                w.push_back(ldr_q(2, 5, kA + 16 * (5 + variant)));      // 6
                w.push_back(ldr_q(3, 5, kB));                            // 7
                w.push_back(0x6ea0e400u | (3u << 16) | (2u << 5) | 2u); // 8: fcmgt v2.4s, v2.4s, v3.4s
                w.push_back(variant == 3 ? ushr31(2, 2) : and16b(2, 2, 0));
                w.push_back(ushl4s(2, 2, 1));
                w.push_back(addv4s(2, 2));
                w.push_back(fmov_ws(9, 2));
                auto ctx = runner.context(4400 + variant * 4 + other * 2 + take);
                ctx.x[8] = take;
                const std::string label = "mask facts join variant " + std::to_string(variant) + " other " +
                                          std::to_string(other) + " take " + std::to_string(take);
                if (!runner.run(w, ctx, label)) return;
                FX_CHECK_EQ(runner.last.interprets, 0u);
            }
}

// A fault right after the fused span: the fault map holds its results (the
// ADDV scalar and Wt may still be dirty in registers) and the checked flag
// state is irrelevant to recovery.
FX_TEST(neon_region_mask_facts_fault_state) {
    using namespace vf;
    using mf::adr;
    auto& r = runner();
    auto* pool = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(r.code_base() + mf::kPool));
    mf::put128(pool + mf::kCounts, 0, 1, 2, 3);
    mf::fill_inputs(pool, true);
    const auto pool_off = static_cast<std::int32_t>(mf::kPool) - static_cast<std::int32_t>(coretest::DiffRunner::kProgramOffset);
    check_fault({adr(5, pool_off), mf::movi4s(0, 1), mf::ldr_q(1, 5, mf::kCounts), mf::ldr_q(2, 5, mf::kA + 48),
                 mf::ldr_q(3, 5, mf::kB + 48), 0x6ea0e400u | (3u << 16) | (2u << 5) | 2u, mf::and16b(2, 2, 0),
                 mf::ushl4s(2, 2, 1), mf::addv4s(2, 2), mf::fmov_ws(13, 2), ldst_uimm(4, true, 0, 9, 4), movz(8, 7)},
                10, "mask reduction then faulting ldr q");
    check_fault({adr(5, pool_off), mf::ldr_q(1, 5, mf::kCounts), mf::ldr_q(2, 5, mf::kA + 80),
                 mf::ushr31(4, 2), mf::ushl4s(4, 4, 1), mf::addv4s(4, 4), ldst_uimm(4, true, 0, 9, 5), movz(8, 7)},
                6, "ushr reduction then faulting ldr q");
}

// ---- tier 2: vector copy aliases (register and slot aliases) ----------------------
// Random blocks of MOV Vd.16B, Vn.16B (rotations, copies back, chains) mixed
// with arithmetic, scalar results (upper-lane zeroing), loads and stores (fault
// sites) and forward branches, in optimized (tier-2) and plain translations,
// against the interpreter: full guest state and memory.

namespace {
namespace ta {

constexpr std::uint32_t mov16b(unsigned d, unsigned n) { return 0x4ea01c00u | (n << 16) | (n << 5) | d; }
constexpr std::uint32_t add4s(unsigned d, unsigned n, unsigned m) { return 0x4ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t eor16b(unsigned d, unsigned n, unsigned m) { return 0x6e201c00u | (m << 16) | (n << 5) | d; }
// Integer only: FP results would differ from the interpreter in NaN signs
// (default NaNs; docs/FX_ENGINE.md), random inputs make NaNs.
constexpr std::uint32_t sub4s(unsigned d, unsigned n, unsigned m) { return 0x6ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t add_d(unsigned d, unsigned n, unsigned m) { return 0x5ee08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t str_q(unsigned rt, unsigned rn, unsigned offset) {
    return 0x3d800000u | ((offset / 16) << 10) | (rn << 5) | rt;
}

std::vector<std::uint32_t> make_program(coretest::Rng& rng) {
    std::vector<std::uint32_t> w;
    std::vector<std::size_t> branches;
    const bool loop = rng.chance(40);
    if (loop) w.push_back(movz_x(0, 3));
    const auto body = w.size();
    if (loop) w.push_back(subs_x_imm(0, 0, 1));   // first: forward branches cannot skip it
    // A small register set makes copies collide; a wide one leaves some unpinned.
    const unsigned span = rng.chance(50) ? 6u : 32u, base = rng.below(32 - std::min(span, 26u));
    const auto reg = [&] { return (base + rng.below(span)) & 31u; };
    const unsigned n = 8 + rng.below(40);
    for (unsigned i = 0; i < n; ++i) {
        const unsigned kind = rng.below(100);
        if (kind < 40) {
            w.push_back(mov16b(reg(), reg()));
        } else if (kind < 46) {   // a rotation and its way back (the noise_fbm pattern)
            const unsigned a = reg(), b = (a + 1) & 31u, c = (a + 2) & 31u, t = reg();
            w.push_back(mov16b(t, c));
            w.push_back(mov16b(c, b));
            w.push_back(mov16b(b, a));
            if (rng.chance(50)) w.push_back(add4s(a, reg(), reg()));
            w.push_back(mov16b(a, b));
            w.push_back(mov16b(b, c));
            w.push_back(mov16b(c, t));
        } else if (kind < 58) {
            w.push_back(add4s(reg(), reg(), reg()));
        } else if (kind < 66) {
            w.push_back(eor16b(reg(), reg(), reg()));
        } else if (kind < 72) {
            w.push_back(sub4s(reg(), reg(), reg()));
        } else if (kind < 78) {
            w.push_back(add_d(reg(), reg(), reg()));   // scalar: zeroes bits 64..127
        } else if (kind < 86) {
            w.push_back(mf::ldr_q(reg(), 16, 16 * rng.below(16)));
        } else if (kind < 93) {
            w.push_back(str_q(reg(), 17, 16 * rng.below(16)));
        } else if (i + 3 < n) {   // forward branch over the next 1..3 words
            branches.push_back(w.size());
            w.push_back(mf::cbz_x(1 + rng.below(6), 2 + static_cast<int>(rng.below(3))));
        }
    }
    if (loop) {
        w.push_back(0xf100001fu);   // cmp x0, #0
        w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    }
    for (const auto k : branches) {   // land inside the program (or on its BRK)
        const auto room = static_cast<std::uint32_t>(w.size() - k);
        const auto off = (w[k] >> 5) & 0x7ffffu;
        if (off > room) w[k] = (w[k] & ~(0x7ffffu << 5)) | (room << 5);
    }
    return w;
}

std::string hex(const std::vector<std::uint32_t>& words) {
    std::string s;
    char buf[16];
    for (const auto w : words) {
        std::snprintf(buf, sizeof buf, " %08x", w);
        s += buf;
    }
    return s;
}

} // namespace ta
} // namespace

FX_TEST(neon_region_tier2_alias_differential) {
    ensure_registered();
    DiffRunner runner;
    coretest::Rng rng(20261003);
    unsigned failures = 0;
    for (unsigned i = 0; i < 3000 && failures < 6; ++i) {
        const auto words = ta::make_program(rng);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            auto ctx = runner.context(880000 + i);
            for (unsigned g = 1; g < 7; ++g) ctx.x[g] &= 1;   // CBZ takes both ways
            if (!runner.run(words, ctx, "tier2 aliases" + std::string(optimize ? " opt" : " plain") + ta::hex(words))) {
                ++failures;
                break;
            }
            if (runner.last.interprets != 0) {
                testing::report_failure(__FILE__, __LINE__, "interpreted:" + ta::hex(words));
                ++failures;
                break;
            }
        }
    }
    runner.machine.options.optimize = -1;
}

// The rotation leaves one copy: the optimized loop body has fewer context
// stores and loads than the plain one, and both match the interpreter.
FX_TEST(neon_region_tier2_rotation_traffic) {
    ensure_registered();
    // A loop over a noise_fbm-like rotation of unpinned registers (more than
    // the 10 vector pins are in use), with arithmetic between.
    std::vector<std::uint32_t> w{movz_x(0, 5)};
    for (unsigned rep = 0; rep < 3; ++rep)   // hot: these get the 10 vector pins
        for (unsigned r = 0; r < 16; ++r) w.push_back(ta::add4s(r, r, (r + 1) & 15u));
    w.push_back(ta::mov16b(8 + 16, 31));
    w.push_back(ta::mov16b(31, 30));
    w.push_back(ta::mov16b(30, 29));
    w.push_back(ta::mov16b(29, 28));
    w.push_back(ta::eor16b(28, 2, 13));
    w.push_back(ta::add4s(20, 28, 28));
    w.push_back(ta::mov16b(28, 29));
    w.push_back(ta::mov16b(29, 30));
    w.push_back(ta::mov16b(30, 31));
    w.push_back(ta::mov16b(31, 8 + 16));
    w.push_back(subs_x_imm(0, 0, 1));
    w.push_back(b_cond(kNe, -static_cast<int>(w.size() - 1)));
    DiffRunner runner;
    unsigned traffic[2] = {};
    for (const int optimize : {0, 1}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
        FX_REQUIRE(runner.run(w, runner.context(31337), optimize ? "rotation opt" : "rotation plain"));
        FX_CHECK_EQ(runner.last.interprets, 0u);
        // movdqu xmm, [r15 + disp32] / movdqu [r15 + disp32], xmm: F3 41 0F 6F/7F;
        // movups (Plan::cold_layout): 41 0F 10/11 87+8*reg disp32
        // The region bodies (the cold section holds exit and edge stubs).
        for (const auto& r : runner.machine.regions)
            for (std::size_t k = 0; k + 3 < (r.stats.hot_bytes ? r.stats.hot_bytes : r.code.size()); ++k)
                traffic[optimize] += (r.code[k] == 0xf3 && (r.code[k + 1] & 0xf0) == 0x40 && r.code[k + 2] == 0x0f &&
                                      (r.code[k + 3] == 0x6f || r.code[k + 3] == 0x7f)) ||
                                     ((r.code[k] & 0xf1) == 0x41 && r.code[k + 1] == 0x0f &&
                                      (r.code[k + 2] == 0x10 || r.code[k + 2] == 0x11) && (r.code[k + 3] & 0xc7) == 0x87);
    }
    runner.machine.options.optimize = -1;
    std::printf("    context vector loads/stores: plain %u, tier 2 %u\n", traffic[0], traffic[1]);
    FX_CHECK(traffic[1] < traffic[0]);
}

// Aliases at a fault: slot aliases are copied into their slots before the
// faulting instruction, dirty register aliases are in the fault map.
FX_TEST(neon_region_tier2_alias_fault_state) {
    using namespace vf;
    auto& r = runner();
    r.machine.options.optimize = 1;
    check_fault({ta::mov16b(24, 31), ta::mov16b(31, 30), ta::mov16b(30, 24), ta::add4s(3, 30, 31),
                 ta::mov16b(25, 3), ldst_uimm(4, true, 0, 9, 4), movz(8, 7)},
                5, "slot and register aliases at a faulting ldr q");
    check_fault({ta::mov16b(26, 27), ta::mov16b(27, 26), ta::mov16b(28, 26), ldst_uimm(4, true, 0, 9, 26), movz(8, 7)},
                3, "copy back, then a faulting load into an alias");
    r.machine.options.optimize = -1;
}

// Tier-up from a hot loop: counted first-tier code exits at the loop header
// when the per-thread iteration counter runs out, and the eager (optimized)
// translation of the header continues the loop with the same state.
FX_TEST(neon_region_tier2_loop_tier_up) {
    ensure_registered();
    std::vector<std::uint32_t> w{movz_x(0, 300)};
    for (unsigned r = 0; r < 16; ++r) w.push_back(ta::add4s(r, r, (r + 1) & 15u));
    w.push_back(ta::mov16b(24, 31));
    w.push_back(ta::mov16b(31, 30));
    w.push_back(ta::mov16b(30, 24));
    w.push_back(ta::eor16b(20, 30, 31));
    w.push_back(subs_x_imm(0, 0, 1));
    w.push_back(b_cond(kNe, -static_cast<int>(w.size() - 1)));
    DiffRunner runner;
    runner.machine.options.lazy = true;
    runner.machine.options.optimize = 2;   // with loop-iteration counting
    runner.machine.options.tier_threshold = 16;
    auto ctx = runner.context(4242);
    ctx.spill[55] = 0;   // the loop counter slot (region_emitter.cpp kLoopCounterSlot)
    FX_REQUIRE(runner.run(w, ctx, "tier-2 loop tier-up"));
    FX_CHECK_EQ(runner.last.interprets, 0u);
    FX_CHECK(runner.last.tier_ups >= 1u);
    runner.machine.options = TranslateOptions{};
}

// ---- random NEON regions ------------------------------------------------------------
// Random blocks of integer SIMD words from every data-processing group the neon
// family decodes (random fields, a small register set so results feed later
// instructions, pinned and unpinned registers), structure and single-element
// loads/stores, lane moves to and from general registers, loops and forward
// branches, against the interpreter: full guest state and memory, in optimized
// (tier-2) and plain translations. Inputs mix random lanes with saturation edges.
// NEON_RANDOM_PROGRAMS / NEON_RANDOM_SEED scale it, NEON_RANDOM_TRACE prints each
// program, NEON_RANDOM_ONLY=<i> runs program i translated-only first (crashes).

namespace {
namespace rn {

struct Group {
    std::uint32_t mask, value;
};
// emit_neon_dispatch.cpp dispatch_data, in order.
constexpr Group kGroups[] = {
    {0x9f200400u, 0x0e200400u}, {0x9f200c00u, 0x0e200000u}, {0x9f3e0c00u, 0x0e200800u}, {0x9f3e0c00u, 0x0e300800u},
    {0x9fe08400u, 0x0e000400u}, {0xbfe08c00u, 0x0e000000u}, {0xbf208c00u, 0x0e000800u}, {0xbfe08400u, 0x2e000000u},
    {0x9f208400u, 0x0e008400u}, {0x9ff80400u, 0x0f000400u}, {0x9f800400u, 0x0f000400u}, {0x9f000400u, 0x0f000000u},
    {0xdf200400u, 0x5e200400u}, {0xdf200c00u, 0x5e200000u}, {0xdf208400u, 0x5e008400u}, {0xdf3e0c00u, 0x5e200800u},
    {0xdf3e0c00u, 0x5e300800u}, {0xdfe08400u, 0x5e000400u}, {0xdf800400u, 0x5f000400u}, {0xdf000400u, 0x5f000000u},
};

// General registers a generated word may write: not x0 (loop counter), x12/x14
// (register strides), x16/x17 (bases), x30, SP.
constexpr std::uint32_t kGprWritable = (0x0000fffeu & ~((1u << 12) | (1u << 14))) | (0x1fffu << 18);

struct Gen {
    coretest::Rng& rng;
    unsigned base, span;
    unsigned reg() { return (base + rng.below(span)) & 31u; }

    // A data-processing word handled by the neon family (not fp), accepted by the
    // oracle, writing no reserved general register.
    std::uint32_t data() {
        for (;;) {
            const auto& g = kGroups[rng.below(static_cast<unsigned>(std::size(kGroups)))];
            std::uint32_t w = g.value | (static_cast<std::uint32_t>(rng.next()) & ~g.mask);
            w = (w & ~0x3ffu) | (reg() << 5) | reg();
            // Rm (bits 20:16) for the three-register groups and TBL; others keep their random fields.
            if (g.value == 0x0e200400u || g.value == 0x0e200000u || g.value == 0x0e008400u || g.value == 0x5e200400u ||
                g.value == 0x5e200000u || g.value == 0x5e008400u || g.value == 0x0e000800u || g.value == 0x2e000000u ||
                g.value == 0x0e000000u)
                w = (w & ~(31u << 16)) | (reg() << 16);
            InstructionUse use{}, fuse{};
            if (!describe_neon(w, use) || fp_describe(w, fuse)) continue;
            if (use.gpr_write & ~kGprWritable) continue;
            // The oracle's UQRSHRN #1 from 64-bit lanes overflows (NOTES_NEON.md).
            if ((w & 0xafbffc00u) == 0x2f3f9c00u) continue;   // vector and scalar
            GuestContext probe{};
            if (!testing::oracle_step(probe, w)) continue;
            return w;
        }
    }

    // A SIMD&FP load or store from x16/x17: no offset, unsigned or signed
    // immediate offsets, pre/post-index by immediate, post-index by register
    // (x12: 1..4, x14: 0..255) and register offsets.
    std::uint32_t memory() {
        const unsigned rn = 16 + rng.below(2);
        const unsigned stride = rng.chance(50) ? 12u : 14u;
        for (;;) {
            std::uint32_t w;
            switch (rng.below(7)) {
            case 0: {   // LD1-LD4 / ST1-ST4 multiple structures
                static constexpr unsigned kOpc[] = {0x0, 0x2, 0x4, 0x6, 0x7, 0x8, 0xa};
                w = 0x0c000000u | (rng.below(2) << 30) | (rng.below(2) << 22) | (kOpc[rng.below(7)] << 12) |
                    (rng.below(4) << 10) | (rn << 5) | reg();
                if (rng.chance(60)) w |= 0x00800000u | ((rng.chance(50) ? 31u : stride) << 16);   // post-index
                break;
            }
            case 1: {   // single structure (and LDnR)
                w = 0x0d000000u | (rng.below(2) << 30) | (rng.below(2) << 22) | (rng.below(2) << 21) |
                    (rng.below(8) << 13) | (rng.below(2) << 12) | (rng.below(4) << 10) | (rn << 5) | reg();
                if (rng.chance(60)) w |= 0x00800000u | ((rng.chance(50) ? 31u : stride) << 16);
                break;
            }
            case 2:
                w = vf::ldst_uimm(rng.below(5), rng.chance(60), rng.below(32), rn, reg());
                break;
            case 3: {   // LDUR/STUR, or pre/post-index (bits 11:10 = 01 post, 11 pre)
                const int imm9 = static_cast<int>(rng.below(512)) - 256;
                w = vf::ldst_unscaled(rng.below(5), rng.chance(60), imm9, rn, reg());
                const unsigned mode = rng.below(3);
                if (mode) w |= (mode == 1 ? 1u : 3u) << 10;
                break;
            }
            case 4: {   // register offset: LSL #0/#size or SXTW/UXTW of x12/x14
                static constexpr unsigned kOption[] = {2, 3, 6, 7};   // UXTW LSL SXTW SXTX
                w = vf::ldst_reg(rng.below(5), rng.chance(60), stride, kOption[rng.below(4)], rng.chance(50), rn, reg());
                break;
            }
            default: {   // LDP/STP (offset, pre-index, post-index) and LDNP/STNP
                const unsigned rt = reg(), rt2 = reg();
                const bool load = rng.chance(60);
                if (load && rt == rt2) continue;   // CONSTRAINED UNPREDICTABLE
                static constexpr unsigned kMode[] = {0, 1, 2, 3};   // non-temporal, post, offset, pre
                w = vf::ldst_pair(rng.below(3), kMode[rng.below(4)], load, static_cast<int>(rng.below(32)) - 16, rt2, rn, rt);
                break;
            }
            }
            InstructionUse use{};
            if (!describe_vector_memory(w, use)) continue;
            if (use.gpr_write & ~kGprWritable & ~(1u << rn)) continue;
            alignas(16) static std::uint8_t scratch[4096];
            GuestContext probe{};
            probe.x[16] = probe.x[17] = reinterpret_cast<std::uint64_t>(scratch) + 2048;
            probe.x[12] = 4;
            probe.x[14] = 255;
            if (!testing::oracle_step(probe, w)) continue;
            return w;
        }
    }
};

std::vector<std::uint32_t> make_program(coretest::Rng& rng) {
    std::vector<std::uint32_t> w;
    std::vector<std::size_t> branches;
    const bool loop = rng.chance(40);
    if (loop) w.push_back(movz_x(0, 3));
    const auto body = w.size();
    if (loop) w.push_back(subs_x_imm(0, 0, 1));
    Gen g{rng, rng.below(32), rng.chance(60) ? 5u : 12u + rng.below(21)};
    const unsigned n = 6 + rng.below(30);
    for (unsigned i = 0; i < n; ++i) {
        const unsigned kind = rng.below(100);
        if (kind < 72) {
            w.push_back(g.data());
        } else if (kind < 90) {
            w.push_back(g.memory());
        } else if (kind < 92) {
            w.push_back(ta::mov16b(g.reg(), g.reg()));
        } else if (kind < 95) {   // SMULL|SMLAL by element chains on one accumulator (fused in pairs)
            const unsigned d = g.reg(), m = g.reg() & 15u, q = rng.below(2), len = 2 + rng.below(3);
            for (unsigned t = 0; t < len; ++t) {
                const unsigned index = rng.below(8);
                const bool acc = t > 0 || rng.chance(50);
                w.push_back((acc ? 0x0f402000u : 0x0f40a000u) | (q << 30) | (((index >> 1) & 1u) << 21) | ((index & 1u) << 20) |
                            (m << 16) | ((index >> 2) << 11) | (g.reg() << 5) | d);
            }
        } else if (i + 3 < n) {
            branches.push_back(w.size());
            w.push_back(mf::cbz_x(1 + rng.below(6), 2 + static_cast<int>(rng.below(3))));
        }
    }
    if (loop) {
        w.push_back(0xf100001fu);   // cmp x0, #0
        w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    }
    for (const auto k : branches) {
        const auto room = static_cast<std::uint32_t>(w.size() - k);
        const auto off = (w[k] >> 5) & 0x7ffffu;
        if (off > room) w[k] = (w[k] & ~(0x7ffffu << 5)) | (room << 5);
    }
    return w;
}

void edge_lanes(GuestContext& ctx, coretest::Rng& rng) {
    static constexpr std::uint64_t kEdges[] = {
        0, ~0ull, 0x8000000000000000ull, 0x7fffffffffffffffull, 0x8000000080000000ull, 0x7fffffff7fffffffull,
        0x8000800080008000ull, 0x7fff7fff7fff7fffull, 0x8080808080808080ull, 0x7f7f7f7f7f7f7f7full,
        0x0001000100010001ull, 0xffff0000ffff0000ull, 0x00000000ffffffffull, 0x0f0e0d0c0b0a0908ull,
        0x1f1e1d1c13121110ull, 0x00ff00ff00ff00ffull,
    };
    for (unsigned r = 0; r < 32; ++r)
        for (unsigned h = 0; h < 2; ++h)
            if (rng.chance(30)) ctx.v[r][h] = kEdges[rng.below(static_cast<unsigned>(std::size(kEdges)))];
    for (unsigned r = 1; r < 16; ++r)   // x12 and x14 stay small strides
        if (r != 12 && r != 14 && rng.chance(30)) ctx.x[r] = kEdges[rng.below(static_cast<unsigned>(std::size(kEdges)))];
}

} // namespace rn
} // namespace

FX_TEST(neon_region_random_differential) {
    ensure_registered();
    DiffRunner runner;
    // Random immediates (MOVI, pool constants) can look like image addresses to
    // the relocation audit; the semantics are what this test checks.
    runner.check_relocatable = false;
    const char* env = std::getenv("NEON_RANDOM_PROGRAMS");
    const unsigned programs = env ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : 1500u;
    const char* seed_env = std::getenv("NEON_RANDOM_SEED");
    coretest::Rng rng(seed_env ? std::strtoull(seed_env, nullptr, 10) : 20261020u);
    unsigned failures = 0, interpreted = 0;
    for (unsigned i = 0; i < programs && failures < 6; ++i) {
        const auto words = rn::make_program(rng);
        static const bool trace = std::getenv("NEON_RANDOM_TRACE") != nullptr;
        if (trace) {
            std::printf("program %u:%s\n", i, ta::hex(words).c_str());
            std::fflush(stdout);
        }
        auto ctx = runner.context(990000 + i);
        rn::edge_lanes(ctx, rng);
        for (unsigned g = 1; g < 7; ++g) ctx.x[g] &= 1;   // CBZ takes both ways
        if (const char* only = std::getenv("NEON_RANDOM_ONLY")) {   // debugging: one program, translated run first
            if (std::strtoul(only, nullptr, 10) != i) continue;
            runner.machine.options.optimize = 1;
            std::printf("translated: %d\n", runner.run_translated(words, ctx) ? 1 : 0);
            std::fflush(stdout);
        }
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            // Quiet run: DiffRunner compares only general registers and memory without
            // reporting, so the vector registers are compared here.
            const auto fails = [&](const std::vector<std::uint32_t>& program) {
                runner.report = false;
                runner.last = {};
                const bool equal = runner.run(program, ctx, "");
                runner.report = true;
                if (!runner.last.ok || runner.expected.pc != runner.actual.pc) return false;   // oracle or run failed
                return !equal || std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) != 0;
            };
            if (fails(words)) {
                // Minimize: replace words with NOPs (branch offsets stay valid) while it still fails.
                auto small = words;
                for (std::size_t k = 0; k < small.size(); ++k) {
                    const auto keep = small[k];
                    if (keep == 0xd503201fu) continue;
                    small[k] = 0xd503201fu;
                    if (!fails(small)) small[k] = keep;
                }
                runner.run(small, ctx, "random neon" + std::string(optimize ? " opt" : " plain") + " (minimized)" +
                                           ta::hex(small) + "; full" + ta::hex(words));
                ++failures;
                break;
            }
            if (!runner.last.ok || runner.expected.pc != runner.actual.pc) {   // report it as it is
                runner.run(words, ctx, "random neon" + std::string(optimize ? " opt" : " plain") + ta::hex(words));
                ++failures;
                break;
            }
            interpreted += runner.last.interprets != 0;
        }
    }
    runner.machine.options.optimize = -1;
    std::printf("    %u programs, %u runs with interpreted words\n", programs, interpreted);
}

// ---- zero-above facts across labels (Plan::vzero_join) ---------------------------------------
// A block starts with the facts all its predecessors agree on: forward
// predecessors from this pass, back edges from tier 2's pass 1. Loop-carried
// scalar FP values then need no upper-lane zeroing in the loop body; a back
// edge that leaves garbage above the scalar (fp_region_loop_resets_upper_lane_knowledge,
// the random programs below) keeps the zeroing.

namespace {
namespace vz {

constexpr std::uint32_t fp3(std::uint32_t base, unsigned d, unsigned n, unsigned m) {
    return base | (m << 16) | (n << 5) | d;
}
constexpr std::uint32_t fp2(std::uint32_t base, unsigned d, unsigned n) { return base | (n << 5) | d; }
constexpr std::uint32_t kFaddS = 0x1e202800u, kFsubS = 0x1e203800u, kFmulS = 0x1e200800u, kFmaxS = 0x1e204800u,
                        kFminS = 0x1e205800u, kFmaxnmS = 0x1e206800u, kFminnmS = 0x1e207800u, kFaddD = 0x1e602800u,
                        kFmulD = 0x1e600800u, kFabsS = 0x1e20c000u, kFnegS = 0x1e214000u, kFmovS = 0x1e204000u,
                        kScvtfSW = 0x1e220000u, kFcvtDS = 0x1e22c000u, kFcvtSD = 0x1e624000u, kFaddV4s = 0x4e20d400u,
                        kFaddV2s = 0x0e20d400u;
constexpr std::uint32_t fmov_imm_s(unsigned d, unsigned imm8) { return 0x1e201000u | (imm8 << 13) | d; }
constexpr std::uint32_t ins_s(unsigned d, unsigned lane, unsigned n) {
    return 0x4e001c00u | (((lane << 3) | 4u) << 16) | (n << 5) | d;
}

// vinsertps xmm, xmm, xmm, 0x0e (VEX.128.66.0F3A 21 /r ib): the scalar upper-lane zeroing.
unsigned count_zeroing(const std::vector<std::uint8_t>& code, std::size_t hot) {
    unsigned n = 0;
    for (std::size_t k = 0; k + 5 < hot && k + 5 < code.size(); ++k)
        n += code[k] == 0xc4 && (code[k + 1] & 0x1f) == 0x03 && code[k + 3] == 0x21 && (code[k + 4] & 0xc0) == 0xc0 &&
             code[k + 5] == 0x0e;
    return n;
}

bool has_nan(const GuestContext& c) {
    for (unsigned r = 0; r < 32; ++r)
        for (unsigned h = 0; h < 2; ++h)
            for (unsigned l = 0; l < 2; ++l) {
                const auto bits = static_cast<std::uint32_t>(c.v[r][h] >> (32 * l));
                if ((bits & 0x7f800000u) == 0x7f800000u) return true;   // NaN or infinity (a double's top half too)
            }
    return false;
}

// Finite floats in every lane and in x1-x3 (INS sources); x4-x6 small integers (SCVTF).
void finite_inputs(GuestContext& ctx, coretest::Rng& rng) {
    const auto f = [&] {
        const float v = (static_cast<float>(rng.below(4000)) - 2000.0f) / 256.0f;
        std::uint32_t b;
        std::memcpy(&b, &v, 4);
        return b;
    };
    for (unsigned r = 0; r < 32; ++r)
        for (unsigned h = 0; h < 2; ++h) ctx.v[r][h] = f() | (std::uint64_t{f()} << 32);
    for (unsigned r = 1; r <= 3; ++r) ctx.x[r] = f();
    for (unsigned r = 4; r <= 6; ++r) ctx.x[r] = rng.below(200);
    ctx.fpcr = 0;
    ctx.fpsr = 0;
}

std::vector<std::uint32_t> fp_program(coretest::Rng& rng) {
    std::vector<std::uint32_t> w;
    const auto reg = [&] { return rng.below(8); };
    const auto op = [&] {
        switch (rng.below(16)) {
        case 0: return fp3(kFaddS, reg(), reg(), reg());
        case 1: return fp3(kFsubS, reg(), reg(), reg());
        case 2: return fp3(kFmulS, reg(), reg(), reg());
        // Min/max in double precision: the oracle's single-precision forms
        // leak source bits 63:32 into the result (NOTES_FP.md).
        case 3: return fp3(kFmaxS | 0x00400000u, reg(), reg(), reg());
        case 4: return fp3(kFminnmS | 0x00400000u, reg(), reg(), reg());
        case 5: return fp3(kFmaxnmS | 0x00400000u, reg(), reg(), reg());
        case 6: return fp3(kFminS | 0x00400000u, reg(), reg(), reg());
        case 7: return fp2(rng.chance(50) ? kFabsS : kFnegS, reg(), reg());
        case 8: return fp2(kFmovS, reg(), reg());
        case 9: return fp2(kScvtfSW, reg(), 4 + rng.below(3));
        case 10: return fp2(rng.chance(50) ? kFcvtDS : kFcvtSD, reg(), reg());
        case 11: return fp3(rng.chance(50) ? kFaddD : kFmulD, reg(), reg(), reg());
        case 12: return ins_s(reg(), rng.below(4), 1 + rng.below(3));   // garbage above the scalar
        case 13: return fp3(rng.chance(50) ? kFaddV4s : kFaddV2s, reg(), reg(), reg());
        case 14: return ta::mov16b(reg(), reg());
        default: return fmov_imm_s(reg(), 0x60u + rng.below(32));
        }
    };
    for (unsigned i = rng.below(4); i > 0; --i) w.push_back(op());   // preheader
    const bool loop = rng.chance(70);
    if (loop) w.push_back(movz_x(0, 3));
    const auto body = w.size();
    if (loop) w.push_back(subs_x_imm(0, 0, 1));
    std::vector<std::size_t> branches;
    const unsigned n = 4 + rng.below(16);
    for (unsigned i = 0; i < n; ++i) {
        if (i + 3 < n && rng.chance(12)) {
            branches.push_back(w.size());
            w.push_back(mf::cbz_x(4 + rng.below(3), 2 + static_cast<int>(rng.below(3))));
        } else {
            w.push_back(op());
        }
    }
    if (loop) {
        w.push_back(0xf100001fu);   // cmp x0, #0
        w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    }
    for (const auto k : branches) {
        const auto room = static_cast<std::uint32_t>(w.size() - k);
        const auto off = (w[k] >> 5) & 0x7ffffu;
        if (off > room) w[k] = (w[k] & ~(0x7ffffu << 5)) | (room << 5);
    }
    return w;
}

struct OverrideGuard {
    core::PlanOverrides o{};
    explicit OverrideGuard(bool join) {
        o = core::default_plan_overrides();
        o.no_vzero_join = !join;
        core::set_overrides_for_testing(&o);
    }
    ~OverrideGuard() { core::set_overrides_for_testing(nullptr); }
};

} // namespace vz
} // namespace

FX_TEST(fp_region_vzero_join_loop_needs_no_zeroing) {
    using namespace vz;
    ensure_registered();
    if (!fp_features().avx) return;   // the count looks for the VEX zeroing
    // s0 and s1 are known zero above the scalar before the loop (FMOV) and on
    // the back edge (scalar results): the loop body needs no zeroing.
    // s5 is loop-invariant (FMOV before the loop, never written in it): its
    // fact needs the fixpoint over the back edge (vzero_solve).
    const std::vector<std::uint32_t> w{
        movz_x(0, 50), fmov_imm_s(0, 0x70), fmov_imm_s(1, 0x60), fmov_imm_s(5, 0x78),
        fp3(kFaddS, 0, 0, 1),   // loop: fadd s0, s0, s1
        fp3(kFmulS, 2, 0, 1),   //       fmul s2, s0, s1
        fp3(kFsubS, 0, 2, 1),   //       fsub s0, s2, s1
        fp3(kFmaxnmS, 3, 0, 2), //       fmaxnm s3, s0, s2
        fp3(kFsubS, 4, 5, 3),   //       fsub s4, s5, s3 (invariant first source)
        subs_x_imm(0, 0, 1), b_cond(kNe, -6),
    };
    unsigned zeroing[2] = {};
    for (const bool join : {true, false}) {
        OverrideGuard guard(join);
        for (const int optimize : {1, 0}) {
            DiffRunner runner;
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            auto ctx = runner.context(7100 + optimize);
            FX_REQUIRE(runner.run(w, ctx, std::string("vzero join loop") + (join ? " join" : " nojoin") + (optimize ? " opt" : " plain")));
            FX_CHECK_EQ(runner.last.interprets, 0u);
            if (optimize)
                for (const auto& r : runner.machine.regions)
                    zeroing[join ? 0 : 1] += count_zeroing(r.code, r.stats.hot_bytes ? r.stats.hot_bytes : r.code.size());
        }
    }
    std::printf("    upper-lane zeroing in the tier-2 loop: join %u, no join %u\n", zeroing[0], zeroing[1]);
    FX_CHECK(zeroing[0] < zeroing[1]);
    FX_CHECK_EQ(zeroing[0], 0u);
}

FX_TEST(fp_region_vzero_join_random_differential) {
    using namespace vz;
    ensure_registered();
    const char* env = std::getenv("VZERO_RANDOM_PROGRAMS");
    const unsigned programs = env ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : 1500u;
    coretest::Rng rng(20261021);
    unsigned failures = 0, nan_skipped = 0;
    DiffRunner runner;
    runner.check_relocatable = false;
    for (unsigned i = 0; i < programs && failures < 6; ++i) {
        const auto words = fp_program(rng);
        auto ctx = runner.context(720000 + i);
        finite_inputs(ctx, rng);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            runner.report = false;
            runner.last = {};
            const bool equal = runner.run(words, ctx, "");
            runner.report = true;
            const bool ran = runner.last.ok && runner.expected.pc == runner.actual.pc;
            const bool same = ran && equal && std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
            if (same) continue;
            if (ran && (has_nan(runner.expected) || has_nan(runner.actual))) {   // NaN payloads are host policy
                ++nan_skipped;
                continue;
            }
            runner.run(words, ctx, "vzero join random" + std::string(optimize ? " opt" : " plain") + ta::hex(words));
            ++failures;
            break;
        }
    }
    runner.machine.options.optimize = -1;
    std::printf("    %u programs, %u skipped (NaN or infinity)\n", programs, nan_skipped);
}

// The mask reduction's general path has internal labels: every register it
// writes must be allocated before them. Allocating Vd after the labels could
// evict a dirty cached register there, which is a write-back retry and makes
// the whole region write-through (every vector result stored at once): seen
// in the hottest region of the Cycles render. Pinned idiom sources, dirty
// unpinned registers right before the idiom, inline guard (sources from the
// context): no retry, and the same state as the interpreter.
FX_TEST(neon_region_mask_reduce_no_writeback_retry) {
    using namespace mf;
    ensure_registered();
    DiffRunner runner;
    unsigned variants = 0;
    // form 0: AND Vd, Vn, Vm; 1: AND Vd, Vd, Vm (as in the render); 2: USHR #31.
    // Vd (v28) is cold (only in the context); the mask and counts are pinned or cold.
    for (unsigned dirty = 0; dirty <= 8; ++dirty)
        for (unsigned form = 0; form < 3; ++form)
            for (const bool pinned_sources : {true, false}) {
            const unsigned rd = 28, rn = form == 1 ? 28u : 21u;
            std::vector<std::uint32_t> w{movz_x(0, 4)};
            // loop: the idiom's sources (or not) and more registers are used often (pins)
            const auto body = w.size();
            for (unsigned rep = 0; rep < 3; ++rep) {
                for (unsigned r : {0u, 1u, 2u, 3u, 4u, 5u, 6u}) w.push_back(ta::add4s(r, r, r));
                if (pinned_sources)
                    for (unsigned r : {21u, 22u, 23u}) w.push_back(ta::add4s(9, r, r));   // read, not written
                else
                    for (unsigned r : {7u, 8u, 9u}) w.push_back(ta::add4s(r, r, r));
            }
            for (unsigned k = 0; k < dirty; ++k) w.push_back(ta::add4s(10 + k, 10 + k, 0));   // dirty, unpinned
            w.push_back(form == 2 ? ushr31(rd, rn) : and16b(rd, rn, 22));
            w.push_back(ushl4s(rd, rd, 23));
            w.push_back(addv4s(rd, rd));
            w.push_back(fmov_ws(13, rd));
            for (unsigned k = 0; k < dirty; ++k) w.push_back(ta::add4s(10 + k, 10 + k, 10 + k));   // still live
            w.push_back(subs_x_imm(0, 0, 1));
            w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
            for (const int optimize : {1, 0}) {
                runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
                auto ctx = runner.context(5300 + dirty * 8 + form * 2 + (pinned_sources ? 1 : 0));
                ctx.v[23][0] = 0x0000000100000000ull;   // {0,1,2,3}: the short path is taken at run time
                ctx.v[23][1] = 0x0000000300000002ull;
                const auto before = core::core_counters().retries.load();
                const std::string label = "mask reduce, " + std::to_string(dirty) + " dirty, form " + std::to_string(form) +
                                          (pinned_sources ? " pinned" : " cold") + (optimize ? " opt" : " plain");
                if (!runner.run(w, ctx, label)) return;
                FX_CHECK_EQ(runner.last.interprets, 0u);
                if (core::core_counters().retries.load() != before)
                    testing::report_failure(__FILE__, __LINE__, label + ": the translation retried");
                ++variants;
            }
        }
    runner.machine.options.optimize = -1;
    std::printf("    %u variants\n", variants);
}

// LD3/LD4/ST3/ST4 beside 10 pinned vector registers: the structure lowerings fit
// the 6 XMM registers left (LD4 Q needed 10 before). Running out of XMM
// registers retries the whole region with 4 pins (core_translator.cpp).
FX_TEST(neon_region_structure_access_with_pins_no_retry) {
    ensure_registered();
    struct RestoreKnobs { ~RestoreKnobs() { neon::neon_set_knobs_for_testing(-1); } } restore;
    DiffRunner runner;
    unsigned retried[2] = {};
    for (const int knobs : {0, static_cast<int>(neon::neon_old_struct)}) {
        neon::neon_set_knobs_for_testing(knobs);
        for (unsigned form = 0; form < 8; ++form)
            for (const unsigned size : {0u, 1u, 2u}) {
                // ld4 Q, ld4 D, ld3 Q, st4 Q, st4 D, ld2 Q, st3 Q, st3 D into v16.. (cold), base x16, post-index by the size.
                static constexpr std::uint32_t kForms[] = {0x4cdf0000u, 0x0cdf0000u, 0x4cdf4000u, 0x4c9f0000u, 0x0c9f0000u,
                                                           0x4cdf8000u, 0x4c9f4000u, 0x0c9f4000u};
                std::vector<std::uint32_t> w{movz_x(0, 3)};
                const auto body = w.size();
                for (unsigned rep = 0; rep < 3; ++rep)
                    for (unsigned r = 0; r < 10; ++r) w.push_back(ta::add4s(r, r, (r + 1) % 10));   // pins
                w.push_back(kForms[form] | (size << 10) | (16u << 5) | 16u);
                w.push_back(ta::add4s(0, 16, 17));
                w.push_back(subs_x_imm(0, 0, 1));
                w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
                for (const int optimize : {1, 0}) {
                    runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
                    auto ctx = runner.context(6600 + form * 8 + size);
                    const auto before = core::core_counters().retries.load();
                    if (!runner.run(w, ctx, "structure with pins form " + std::to_string(form) + " size " + std::to_string(size)))
                        return;
                    FX_CHECK_EQ(runner.last.interprets, 0u);
                    const bool again = core::core_counters().retries.load() != before;
                    retried[knobs ? 1 : 0] += again;
                    if (again && !knobs)
                        testing::report_failure(__FILE__, __LINE__, "structure form " + std::to_string(form) + " size " +
                                                                        std::to_string(size) + (optimize ? " opt" : " plain") +
                                                                        ": the translation retried");
                }
            }
    }
    runner.machine.options.optimize = -1;
    std::printf("    translations that retried: %u (old lowering %u)\n", retried[0], retried[1]);
    FX_CHECK_EQ(retried[0], 0u);
}

// Vector pins the entry's first instructions overwrite before reading them
// (MOVI here) are not loaded from the context (vpins_dead_at_entry; with
// TRANSMUTE_FX_CORE=nodeadpinloads every pin is loaded). A faulting access
// before the overwrite keeps every load: the fault state needs the values.
namespace {
unsigned count_vector_context_loads(const std::vector<std::uint8_t>& code, std::size_t hot) {
    // movups xmm, [r15 + disp32]: (41|45) 0F 10, modrm mod=10 rm=111
    unsigned n = 0;
    for (std::size_t k = 0; k + 3 < hot && k + 3 < code.size(); ++k)
        n += (code[k] == 0x41 || code[k] == 0x45) && code[k + 1] == 0x0f && code[k + 2] == 0x10 && (code[k + 3] & 0xc7) == 0x87;
    return n;
}
} // namespace

FX_TEST(neon_region_dead_vector_pin_loads_skipped) {
    using namespace mf;
    ensure_registered();
    // v0-v2 are written by MOVI before anything reads them; v0-v9 are hot (pins).
    std::vector<std::uint32_t> w{movi4s(0, 1), movi4s(1, 2), movi4s(2, 3), movz_x(0, 20)};
    const auto body = w.size();
    for (unsigned rep = 0; rep < 3; ++rep)
        for (unsigned r = 0; r < 10; ++r) w.push_back(ta::add4s(r, r, (r + 1) % 10));
    w.push_back(subs_x_imm(0, 0, 1));
    w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    DiffRunner runner;
    unsigned loads[2] = {};
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_dead_pin_loads)}) {
        core::set_p2_knobs_for_testing(knob);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            for (unsigned k = 0; k < 3; ++k) {
                if (!runner.run(w, runner.context(78000 + k), "dead vector pin loads " + std::to_string(knob))) {
                    core::set_p2_knobs_for_testing(~0u);
                    return;
                }
                FX_CHECK_EQ(runner.last.interprets, 0u);
            }
            if (optimize)
                for (const auto& r : runner.machine.regions)
                    loads[knob ? 1 : 0] += count_vector_context_loads(r.code, r.stats.hot_bytes ? r.stats.hot_bytes : r.code.size());
        }
    }
    core::set_p2_knobs_for_testing(~0u);
    runner.machine.options.optimize = -1;
    std::printf("    vector context loads: %u, loading every pin %u\n", loads[0], loads[1]);
    FX_CHECK(loads[0] < loads[1]);
}

FX_TEST(neon_region_loop_load_pin) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    auto ctx = r.context(78141);
    ctx.x[0] = 17;
    FX_REQUIRE(r.run({vf::ldst_uimm(4, true, 0, 16, 3), ta::add4s(2, 2, 3),
                      subs_x_imm(0, 0, 1), b_cond(kNe, -3)}, ctx, "loop load pin"));
    // The next load can fault before v3 has been overwritten.
    bool pinned = false;
    for (const auto& pin : r.machine.regions.front().pins)
        pinned |= pin.vector && pin.guest == 3;
    if (!core::codegen_knob_bits()) FX_CHECK(pinned);
}

FX_TEST(neon_region_dead_vector_pin_loads_fault_state) {
    using namespace vf;
    // ldr q3, [x9] faults first: v0-v2, overwritten later, must still hold
    // their entry values in the fault state.
    std::vector<std::uint32_t> w{ldst_uimm(4, true, 0, 9, 3), mf::movi4s(0, 1), mf::movi4s(1, 2), mf::movi4s(2, 3)};
    for (unsigned rep = 0; rep < 3; ++rep)
        for (unsigned r = 0; r < 10; ++r) w.push_back(ta::add4s(r, r, (r + 1) % 10));
    w.push_back(movz(8, 7));
    check_fault(w, 0, "fault before the dead vector pins' overwrite");
}

FX_TEST(neon_region_cfl_ac_shape) {
    // The chroma-from-luma AC shape of AV1 decoders: a loop that sums with
    // UADDLP, then the average by URSHL with a negative register count.
    // x0 = 4; loop: ld1 {v0.8h, v1.8h}, [x16], #32; add v0.8h, v0.8h, v1.8h; shl v0.8h, v0.8h, #1;
    // st1 {v0.8h}, [x17], #16; uaddlp v2.4s, v0.8h; add v24.4s, v24.4s, v2.4s; subs x0, x0, #1; b.ne loop
    // then: movz w7, #5; neg w7, w7; dup v31.4s, w7; addv s0, v24.4s; urshl v4.2s, v0.2s, v31.2s;
    // dup v4.8h, v4.h[0]; sub v5.8h, v1.8h, v4.8h
    run_program({movz_x(0, 4), 0x4cdfa600u, 0x4e618400u, 0x4f115400u, 0x4c9f7620u, 0x6e602802u, 0x4ea28718u,
                 subs_x_imm(0, 0, 1), b_cond(kNe, -7), 0x528000a7u, 0x4b0703e7u, 0x4e040cffu, 0x4eb1bb00u, 0x2ebf5404u,
                 0x4e020484u, 0x6e648425u},
                "cfl_ac_shape", 8);
}

namespace {

// Vector x indexed element words: MUL/MLA (size 1: H[index], size 2: S[index])
// and SMULL/SMLAL (.4S from .4H/.8H by H[index]).
std::uint32_t by_element(std::uint32_t base, bool q, unsigned size, unsigned rd, unsigned rn, unsigned rm, unsigned index) {
    std::uint32_t w = base | (q ? 1u << 30 : 0u) | (size << 22) | (rn << 5) | rd;
    if (size == 1) return w | ((index >> 2) << 11) | (((index >> 1) & 1u) << 21) | ((index & 1u) << 20) | (rm << 16);
    return w | ((index >> 1) << 11) | ((index & 1u) << 21) | (rm << 16);
}
constexpr std::uint32_t kMulElem = 0x0f008000u, kMlaElem = 0x2f000000u, kSmullElem = 0x0f00a000u, kSmlalElem = 0x0f002000u;

} // namespace

// Tier 2: the filter register is loaded before the loop, so the by-element
// multiplies in it read precomputed broadcasts (element_derived_kind) instead
// of shuffling the element out each iteration: same results, smaller code.
FX_TEST(neon_region_by_element_derived_broadcasts) {
    using namespace vf;
    ensure_registered();
    std::vector<std::uint32_t> w{ldst_uimm(4, true, 0, 16, 0), movz_x(0, 6)};
    const auto body = w.size();
    w.push_back(ldst_uimm(4, true, 0, 17, 1));
    w.push_back(ldst_uimm(4, true, 1, 17, 2));
    w.push_back(by_element(kMulElem, true, 1, 3, 1, 0, 0));      // 8-tap shape: mul + mla by h[i]
    for (unsigned i = 1; i < 8; ++i) w.push_back(by_element(kMlaElem, true, 1, 3, i & 1 ? 2 : 1, 0, i));
    w.push_back(by_element(kSmullElem, false, 1, 4, 1, 0, 0));   // pairs (0, 1), (2, 3) and a single even h[4]
    w.push_back(by_element(kSmlalElem, false, 1, 4, 2, 0, 1));
    w.push_back(by_element(kSmullElem, true, 1, 5, 1, 0, 2));
    w.push_back(by_element(kSmlalElem, true, 1, 5, 2, 0, 3));
    w.push_back(by_element(kSmlalElem, false, 1, 4, 3, 0, 4));
    w.push_back(by_element(kMulElem, true, 2, 6, 4, 0, 1));      // mul .4s by s[1]
    w.push_back(by_element(kMlaElem, false, 1, 7, 3, 0, 6));     // mla .4h by h[6]
    w.push_back(subs_x_imm(0, 0, 1));
    w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    DiffRunner runner;
    std::size_t shuffles[2] = {};
    for (const int knobs : {0, static_cast<int>(neon::neon_no_elem_derived)}) {
        neon::neon_set_knobs_for_testing(knobs);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            for (unsigned k = 0; k < 4; ++k) {
                auto ctx = runner.context(79000 + k);
                if (k == 0)
                    for (unsigned r = 0; r < 8; ++r) ctx.v[r][0] = ctx.v[r][1] = 0x8000800080008000ull;
                if (!runner.run(w, ctx, "by element derived " + std::to_string(knobs))) {
                    neon::neon_set_knobs_for_testing(-1);
                    return;
                }
                FX_CHECK_EQ(runner.last.interprets, 0u);
            }
            if (optimize)   // VPSHUFB: C4, map 0F38 (low 5 bits 2), pp = 66, opcode 00
                for (const auto& r : runner.machine.regions)
                    for (std::size_t k = 0; k + 3 < r.code.size(); ++k)
                        shuffles[knobs ? 1 : 0] += r.code[k] == 0xc4 && (r.code[k + 1] & 0x1f) == 2 && (r.code[k + 2] & 3) == 1 &&
                                                   r.code[k + 3] == 0;
        }
    }
    neon::neon_set_knobs_for_testing(-1);
    runner.machine.options.optimize = -1;
    std::printf("    vpshufb: %zu, shuffling each element %zu\n", shuffles[0], shuffles[1]);
    FX_CHECK(shuffles[0] < shuffles[1]);
}

// ---- FP min/max against constants known at translation time (vec_fp_const) ------------------

namespace {
namespace fpc {

constexpr std::uint32_t kConstRegs[] = {16, 17, 18, 19};

// A constant into V`d` (128 bits known): FMOV S/D/vector immediates, MOVI/MVNI
// with float-like patterns, MOVZ/MOVK + FMOV from W/X. Some are zero, denormal,
// infinite or NaN (no fast path: the general lowering must remain). True if
// bits 63:32 are zero (usable by scalar S min/max: the oracle's single-precision
// forms read the 64-bit source, NOTES_FP.md).
bool is_snan32(std::uint64_t v) { return (v & 0x7fc00000u) == 0x7f800000u && (v & 0x3fffffu) != 0; }
bool is_snan64(std::uint64_t v) {
    return (v & 0x7ff8000000000000ull) == 0x7ff0000000000000ull && (v & 0x7ffffffffffffull) != 0;
}

// `snan`: signalling NaN constants allowed; `dbl`: 64-bit element constants
// (FMOV D, FMOV .2D, MOVZ/MOVK X + FMOV D), else 32-bit ones.
bool materialize(std::vector<std::uint32_t>& w, coretest::Rng& rng, unsigned d, bool snan, bool dbl, bool scalar_only = false) {
    static constexpr std::uint32_t kBits32[] = {
        0x447a0000u, 0xc47a0000u, 0x3f800000u, 0xbf000000u, 0x00000000u, 0x80000000u, 0x00000001u,
        0x007fffffu, 0x00800000u, 0x7f7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7fa00000u, 0x3f7fbe77u,
    };
    static constexpr std::uint64_t kBits64[] = {
        0x408f400000000000ull, 0xc08f400000000000ull, 0x3ff0000000000000ull, 0x0000000000000000ull,
        0x8000000000000000ull, 0x0000000000000001ull, 0x0010000000000000ull, 0x7ff0000000000000ull,
        0x7ff8000000000000ull, 0x7ff4000000000000ull, 0xbfe0000000000000ull,
    };
    static constexpr unsigned kForms32[] = {0, 2, 4, 5}, kForms64[] = {1, 3, 6};
    switch (dbl ? kForms64[rng.below(3)] : scalar_only ? (rng.chance(50) ? 0u : 5u) : kForms32[rng.below(4)]) {
    case 0: w.push_back(0x1e201000u | (rng.below(256) << 13) | d); return true;         // FMOV Sd, #imm
    case 1: w.push_back(0x1e601000u | (rng.below(256) << 13) | d); break;               // FMOV Dd, #imm
    case 2: {                                                                            // FMOV Vd.2S/4S, #imm
        const unsigned imm = rng.below(256);
        w.push_back(0x0f00f400u | (rng.below(2) << 30) | ((imm >> 5) << 16) | ((imm & 31u) << 5) | d);
        break;
    }
    case 3: {                                                                            // FMOV Vd.2D, #imm
        const unsigned imm = rng.below(256);
        w.push_back(0x6f00f400u | ((imm >> 5) << 16) | ((imm & 31u) << 5) | d);
        break;
    }
    case 4: {   // MOVI / MVNI Vd.4S, #imm8, LSL #24 (0.5f-like and negative patterns)
        const unsigned imm = rng.below(256);
        w.push_back(0x4f006400u | (rng.below(2) << 29) | ((imm >> 5) << 16) | ((imm & 31u) << 5) | d);
        break;
    }
    case 5: {   // MOVZ W9 (+ MOVK) ; FMOV Sd, W9
        auto v = kBits32[rng.below(static_cast<unsigned>(std::size(kBits32)))];
        while (!snan && is_snan32(v)) v = kBits32[rng.below(static_cast<unsigned>(std::size(kBits32)))];
        w.push_back(0x52a00000u | ((v >> 16) << 5) | 9u);               // movz w9, #hi, lsl 16
        if (v & 0xffffu) w.push_back(0x72800000u | ((v & 0xffffu) << 5) | 9u);   // movk w9, #lo
        w.push_back(0x1e270000u | (9u << 5) | d);
        return true;
    }
    default: {   // MOVZ X9 (+ MOVK) ; FMOV Dd, X9
        auto v = kBits64[rng.below(static_cast<unsigned>(std::size(kBits64)))];
        while (!snan && is_snan64(v)) v = kBits64[rng.below(static_cast<unsigned>(std::size(kBits64)))];
        w.push_back(0xd2e00000u | (static_cast<std::uint32_t>(v >> 48) << 5) | 9u);   // movz x9, #v[63:48], lsl 48
        for (unsigned hw = 0; hw < 3; ++hw)
            if (const auto part = static_cast<std::uint32_t>((v >> (16 * hw)) & 0xffffu))
                w.push_back(0xf2800000u | (hw << 21) | (part << 5) | 9u);     // movk x9, #part, lsl 16*hw
        w.push_back(0x9e670000u | (9u << 5) | d);
        break;
    }
    }
    return false;
}

// FMAX/FMIN/FMAXNM/FMINNM; shape 0 = S, 1 = D, 2 = .2S, 3 = .4S, 4 = .2D.
std::uint32_t minmax(coretest::Rng& rng, unsigned shape, unsigned d, unsigned n, unsigned m) {
    static constexpr std::uint32_t kScalar[] = {0x1e204800u, 0x1e205800u, 0x1e206800u, 0x1e207800u};
    const unsigned op = rng.below(4);   // FMAX, FMIN, FMAXNM, FMINNM
    switch (shape) {
    case 0: return kScalar[op] | (m << 16) | (n << 5) | d;
    case 1: return kScalar[op] | 0x00400000u | (m << 16) | (n << 5) | d;
    default: {
        const bool q = shape != 2, dbl = shape == 4;
        const std::uint32_t base = (op & 2u) ? 0x0e20c400u : 0x0e20f400u;   // NM: 11000, else 11110
        return base | (q ? 1u << 30 : 0u) | ((op & 1u) << 23) | (dbl ? 1u << 22 : 0u) | (m << 16) | (n << 5) | d;
    }
    }
}

// One element size per program (NaN payloads are host policy, so a 32-bit
// NaN lane must not be reread as part of a double). Scalar S forms read only
// registers whose bits 63:32 are zero (v0-v3, scalar constants) and write v0-v3
// or v24-v31; the other forms never write v0-v3.
std::vector<std::uint32_t> program(coretest::Rng& rng, bool snan) {
    std::vector<std::uint32_t> w;
    const bool dbl = rng.chance(40);
    bool s_ok[4] = {};
    for (unsigned k = 0; k < 4; ++k)
        if (rng.chance(80)) s_ok[k] = materialize(w, rng, kConstRegs[k], snan, dbl);
    const bool loop = rng.chance(50);
    if (loop) w.push_back(movz_x(0, 3));
    const auto body = w.size();
    const unsigned n = 3 + rng.below(8);
    for (unsigned i = 0; i < n; ++i) {
        unsigned k = rng.below(4);
        if (rng.chance(8)) {          // a constant register changes inside the loop: no longer constant
            w.push_back(vz::fp3(vz::kFaddS | (dbl ? 0x00400000u : 0u), kConstRegs[k], kConstRegs[k], rng.below(4)));
            s_ok[k] = true;
            continue;
        }
        if (rng.chance(6)) {
            // A different constant on this path; scalar in 32-bit loops (a back edge
            // brings it to the scalar S forms read earlier in the body).
            s_ok[k] = materialize(w, rng, kConstRegs[k], snan, dbl, loop);
            continue;
        }
        static constexpr unsigned kShapes32[] = {0, 2, 3}, kShapes64[] = {1, 4};
        unsigned shape = dbl ? kShapes64[rng.below(2)] : kShapes32[rng.below(3)];
        if (shape == 0) {
            unsigned tries = 0;
            while (!s_ok[k] && tries++ < 4) k = (k + 1) % 4;
            if (!s_ok[k]) shape = 3;
        }
        const unsigned c = kConstRegs[k];
        unsigned x;
        if (rng.chance(15)) {         // both operands constant (or the same register: a tie)
            unsigned j = rng.below(4);
            if (shape == 0 && !s_ok[j]) j = k;
            x = kConstRegs[j];
        } else {
            x = shape == 0 ? rng.below(4) : rng.below(8);
        }
        const unsigned d = rng.chance(70) ? (shape == 0 ? rng.below(4) : 4 + rng.below(4)) : 24 + rng.below(8);
        w.push_back(rng.chance(50) ? minmax(rng, shape, d, x, c) : minmax(rng, shape, d, c, x));
    }
    if (loop) {
        w.push_back(subs_x_imm(0, 0, 1));
        w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    }
    return w;
}

// Inputs: per 32-bit lane (or 64-bit for some registers) a mix of specials:
// +-0, denormals, infinities, quiet and signalling NaNs, normals, and the
// constants' own values (exact ties).
void inputs(GuestContext& ctx, coretest::Rng& rng, bool snan) {
    static constexpr std::uint32_t k32[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807fffffu, 0x7f800000u, 0xff800000u,
                                            0x7fc00000u, 0xffc00001u, 0x7fa00000u, 0xff800001u, 0x3f800000u, 0xc2c80000u,
                                            0x447a0000u, 0xc47a0000u, 0x4479ffffu, 0x3f000000u};
    static constexpr std::uint64_t k64[] = {0, 0x8000000000000000ull, 1, 0x800fffffffffffffull, 0x7ff0000000000000ull,
                                            0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff4000000000000ull,
                                            0x3ff0000000000000ull, 0x408f400000000000ull, 0xc08f400000000000ull};
    // v0-v7 and the constant registers (v16-v19, used unmaterialized too).
    for (unsigned r = 0; r < 20; r = r == 7 ? 16 : r + 1)
        for (unsigned h = 0; h < 2; ++h) {
            const auto pick32 = [&] {
                std::uint64_t v = k32[rng.below(static_cast<unsigned>(std::size(k32)))];
                while (!snan && is_snan32(v)) v = k32[rng.below(static_cast<unsigned>(std::size(k32)))];
                return v;
            };
            if (rng.chance(40)) {
                std::uint64_t v = k64[rng.below(static_cast<unsigned>(std::size(k64)))];
                while (!snan && is_snan64(v)) v = k64[rng.below(static_cast<unsigned>(std::size(k64)))];
                ctx.v[r][h] = v;
            } else {
                const std::uint64_t lo = pick32();
                ctx.v[r][h] = lo | pick32() << 32;
            }
        }
    for (unsigned r = 0; r < 4; ++r) ctx.v[r][0] &= 0xffffffffu;   // scalar S inputs: bits 63:32 zero
}

bool nan32(std::uint64_t v) { return (v & 0x7f800000u) == 0x7f800000u && (v & 0x7fffffu) != 0; }
bool nan64(std::uint64_t v) { return (v & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (v & 0xfffffffffffffull) != 0; }

// Vector registers equal up to NaN payloads (host policy): per 64-bit half
// equal, or both NaN as doubles, or per 32-bit lane equal or both NaN.
bool same_vectors(const GuestContext& a, const GuestContext& b) {
    for (unsigned r = 0; r < 32; ++r)
        for (unsigned h = 0; h < 2; ++h) {
            const auto x = a.v[r][h], y = b.v[r][h];
            if (x == y || (nan64(x) && nan64(y))) continue;
            for (unsigned l = 0; l < 2; ++l) {
                const auto xl = (x >> (32 * l)) & 0xffffffffu, yl = (y >> (32 * l)) & 0xffffffffu;
                if (xl != yl && !(nan32(xl) && nan32(yl))) return false;
            }
        }
    return true;
}

} // namespace fpc
} // namespace

constexpr int kNoConstMinmax = 16;   // the fp family's knob TRANSMUTE_FX_FP=noconstminmax (fp_no_const_minmax)

FX_TEST(fp_region_minmax_const_random_differential) {
    ensure_registered();
    const char* env = std::getenv("FPC_RANDOM_PROGRAMS");
    const unsigned programs = env ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : 3000u;
    coretest::Rng rng(20261026);
    DiffRunner runner;
    runner.check_relocatable = false;
    unsigned failures = 0;
    std::size_t bytes[2] = {};
    unsigned with_snan = 0;
    // The constant forms must equal the general lowering (up to NaN payloads,
    // signalling NaNs included: FMAXNM/FMINNM's documented sNaN gap is shared)
    // and, in programs without signalling NaNs, the oracle. FZ stays off: the
    // runner's translated side does not apply FPCR.FZ.
    for (unsigned i = 0; i < programs && failures < 6; ++i) {
        coretest::Rng prng(20261026u + 7919u * i);   // per program: reproducible by index
        const bool snan = prng.chance(50);
        with_snan += snan;
        const auto words = fpc::program(prng, snan);
        auto ctx = runner.context(830000 + i);
        fpc::inputs(ctx, prng, snan);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            GuestContext result[2];
            bool ran[2] = {};
            for (const int knobs : {0, kNoConstMinmax}) {
                const unsigned side = knobs ? 1 : 0;
                fp_set_knobs_for_testing(knobs);
                runner.report = false;
                runner.last = {};
                const bool equal = runner.run(words, ctx, "");
                runner.report = true;
                ran[side] = runner.last.ok && runner.expected.pc == runner.actual.pc;
                result[side] = runner.actual;
                if (optimize)
                    for (const auto& r : runner.machine.regions) bytes[side] += r.code.size();
                if (!snan && !(ran[side] && equal && fpc::same_vectors(runner.expected, runner.actual))) {
                    runner.run(words, ctx, "fp min/max const vs oracle " + std::string(knobs ? "general" : "const") +
                                               (optimize ? " opt" : " plain") + ta::hex(words));
                    ++failures;
                }
            }
            if (!ran[0] || !ran[1] || !fpc::same_vectors(result[0], result[1]) ||
                std::memcmp(result[0].x, result[1].x, sizeof result[0].x) != 0) {
                std::printf("  FAIL program %u: constant forms differ from the general lowering (%s):%s\n", i,
                            optimize ? "opt" : "plain", ta::hex(words).c_str());
                for (unsigned r = 0; r < 32; ++r)
                    for (unsigned h = 0; h < 2; ++h)
                        if (result[0].v[r][h] != result[1].v[r][h])
                            std::printf("    v%u.%s const %016llx general %016llx\n", r, h ? "hi" : "lo",
                                        static_cast<unsigned long long>(result[0].v[r][h]),
                                        static_cast<unsigned long long>(result[1].v[r][h]));
                FX_CHECK(false);
                ++failures;
            }
        }
    }
    fp_set_knobs_for_testing(-1);
    runner.machine.options.optimize = -1;
    std::printf("    %u programs (%u with signalling NaNs); region bytes %zu with the constant forms, %zu without\n", programs,
                with_snan, bytes[0], bytes[1]);
    FX_CHECK(bytes[0] < bytes[1]);
}

namespace {

// Three different, byte sources: [SU]ADDL/ADDW/SUBL/MULL/MLAL/MLSL (q: the "2" forms).
std::uint32_t three_diff(std::uint32_t opc, bool u, bool q, unsigned d, unsigned n, unsigned m) {
    return 0x0e200000u | (q ? 1u << 30 : 0u) | (u ? 1u << 29 : 0u) | (m << 16) | (opc << 12) | (n << 5) | d;
}

} // namespace

// Tier 2: blend masks set before the loop are widened once after their
// definitions (widen_derived_kind); the widening ops in the loop read the slots.
FX_TEST(neon_region_widen_derived_masks) {
    using namespace vf;
    ensure_registered();
    std::vector<std::uint32_t> w{0x4f01e500u,                       // movi v0.16b, #40
                                 0x4f02e404u,                       // movi v4.16b, #64
                                 0x6e208481u,                       // sub v1.16b, v4.16b, v0.16b
                                 movz_x(0, 6)};
    const auto body = w.size();
    w.push_back(ldst_uimm(4, true, 0, 17, 2));
    w.push_back(ldst_uimm(4, true, 1, 17, 3));
    w.push_back(three_diff(0xc, true, false, 5, 0, 2));    // umull v5.8h, v0.8b, v2.8b (mask first)
    w.push_back(three_diff(0x8, true, false, 5, 3, 1));    // umlal v5.8h, v3.8b, v1.8b (mask second)
    w.push_back(three_diff(0xc, true, true, 6, 0, 2));     // umull2
    w.push_back(three_diff(0x8, true, true, 6, 3, 1));     // umlal2
    w.push_back(three_diff(0x0, true, false, 7, 2, 0));    // uaddl v7.8h, v2.8b, v0.8b
    w.push_back(three_diff(0x2, true, true, 16, 0, 3));    // usubl2 v16.8h, v0.16b, v3.16b (mask first, not commutative)
    w.push_back(three_diff(0x1, true, false, 17, 5, 1));   // uaddw v17.8h, v5.8h, v1.8b
    w.push_back(three_diff(0xc, false, false, 18, 0, 3));  // smull v18.8h, v0.8b, v3.8b
    w.push_back(three_diff(0xa, false, true, 19, 2, 1));   // smlsl2 v19.8h, v2.16b, v1.16b
    w.push_back(subs_x_imm(0, 0, 1));
    w.push_back(b_cond(kNe, -static_cast<int>(w.size() - body)));
    DiffRunner runner;
    std::size_t widenings[2] = {};
    for (const int knobs : {0, static_cast<int>(neon::neon_no_widen_derived)}) {
        neon::neon_set_knobs_for_testing(knobs);
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            for (unsigned k = 0; k < 4; ++k) {
                if (!runner.run(w, runner.context(79500 + k), "widen derived " + std::to_string(knobs))) {
                    neon::neon_set_knobs_for_testing(-1);
                    return;
                }
                FX_CHECK_EQ(runner.last.interprets, 0u);
            }
            if (optimize)   // VPMOVZXBW / VPMOVSXBW (C4, map 0F38, opcode 30 / 20) and VPUNPCKHBW (C5 .. 68)
                for (const auto& r : runner.machine.regions)
                    for (std::size_t k = 0; k + 3 < r.code.size(); ++k) {
                        const auto* c = r.code.data() + k;
                        widenings[knobs ? 1 : 0] += (c[0] == 0xc4 && (c[1] & 0x1f) == 2 && (c[3] == 0x30 || c[3] == 0x20)) ||
                                                    (c[0] == 0xc5 && c[2] == 0x68);
                    }
        }
    }
    neon::neon_set_knobs_for_testing(-1);
    runner.machine.options.optimize = -1;
    std::printf("    widening instructions: %zu, widening each time %zu\n", widenings[0], widenings[1]);
    FX_CHECK(widenings[0] < widenings[1]);
}

namespace {

std::uint64_t fpc_expand(unsigned imm8, bool dbl) {   // A64 VFPExpandImm (FMOV immediates)
    const std::uint64_t sign = (imm8 >> 7) & 1u, b6 = (imm8 >> 6) & 1u, low = (imm8 >> 4) & 3u, frac = imm8 & 15u;
    if (dbl) return sign << 63 | ((b6 ^ 1u) << 10 | (b6 ? 0xffu : 0u) << 2 | low) << 52 | frac << 48;
    return sign << 31 | ((b6 ^ 1u) << 7 | (b6 ? 0x1fu : 0u) << 2 | low) << 23 | frac << 19;
}

} // namespace

// Bit-exactness of the constant forms against the oracle, NaNs included: x is
// FADD(raw, -0.0), which keeps every number (and +-0) and quiets every NaN
// (A64 and x64 alike), so x holds no signalling NaN (vec_fp_quiet) whatever
// the raw input: quiet and signalling NaN payloads, +-0, denormals,
// infinities, normals, and ties with the constant. The result register is
// compared bit for bit, for every op, shape and side of the constant.
FX_TEST(fp_region_minmax_const_bit_exact) {
    ensure_registered();
    static constexpr std::uint32_t kRaw32[] = {0x7fc00000u, 0xffc00001u, 0x7fd23456u, 0x7fa00000u, 0xff800001u, 0x7f8abcdeu,
                                               0x00000000u, 0x80000000u, 0x00000001u, 0x807fffffu, 0x7f800000u, 0xff800000u,
                                               0x3f800000u, 0xbf800000u, 0x447a0000u, 0xc47a0000u, 0x3f000000u, 0xbf000000u,
                                               0x41f80000u, 0x447a0001u, 0x7f7fffffu, 0x00800000u};
    static constexpr std::uint64_t kRaw64[] = {0x7ff8000000000000ull, 0xfff8000000000001ull, 0x7ffc123456789abcull,
                                               0x7ff4000000000000ull, 0xfff0000000000001ull, 0x7ff0abcdef012345ull,
                                               0, 0x8000000000000000ull, 1, 0x800fffffffffffffull, 0x7ff0000000000000ull,
                                               0xfff0000000000000ull, 0x3ff0000000000000ull, 0xbfe0000000000000ull,
                                               0x408f400000000000ull, 0xc08f400000000000ull, 0x403f000000000000ull,
                                               0x3fe0000000000000ull, 0x0010000000000000ull};
    // FMOV immediates usable as vector constants: 0.5, -0.5, 31.0, -1.0 (imm8).
    static constexpr unsigned kImm8[] = {0x60, 0xe0, 0x3f, 0xf0};
    DiffRunner runner;
    runner.check_relocatable = false;
    runner.machine.options.optimize = 1;
    coretest::Rng rng(20261027);
    unsigned checked = 0, failures = 0;
    std::size_t bytes[2] = {};
    for (const unsigned shape : {0u, 1u, 2u, 3u, 4u}) {   // S, D, .2S, .4S, .2D
        const bool dbl = shape == 1 || shape == 4, vector = shape >= 2;
        for (unsigned op = 0; op < 4 && failures < 6; ++op)   // FMAX, FMIN, FMAXNM, FMINNM
            for (const bool c_first : {false, true})
                for (unsigned ci = 0; ci < 4 && failures < 6; ++ci) {
                    std::vector<std::uint32_t> w;
                    std::uint64_t cbits = 0;   // the constant's element (ties)
                    if (vector) {
                        cbits = fpc_expand(kImm8[ci], dbl);   // v16 = constant splat, v17 = -0.0 splat
                        w.push_back((dbl ? 0x6f00f400u : 0x4f00f400u) | ((kImm8[ci] >> 5) << 16) | ((kImm8[ci] & 31u) << 5) | 16u);
                        if (dbl) {
                            w.push_back(0xd2f00009u);                  // movz x9, #0x8000, lsl 48
                            w.push_back(0x4e080c00u | (9u << 5) | 17u);  // dup v17.2d, x9
                        } else {
                            w.push_back(0x4f046411u);                  // movi v17.4s, #0x80, lsl #24
                        }
                        w.push_back((dbl ? 0x4e60d400u : 0x4e20d400u) | (17u << 16) | (0u << 5) | 1u);   // fadd v1, v0, v17
                    } else {        // scalar constants through W/X; s17/d17 = -0.0
                        static constexpr std::uint32_t kC32[] = {0x447a0000u, 0xc47a0000u, 0x00800000u, 0x7f7fffffu};
                        static constexpr std::uint64_t kC64[] = {0x408f400000000000ull, 0xc08f400000000000ull,
                                                                 0x0010000000000000ull, 0x3fe0000000000000ull};
                        if (dbl) {
                            const auto v = kC64[ci];
                            cbits = v;
                            w.push_back(0xd2e00000u | (static_cast<std::uint32_t>(v >> 48) << 5) | 9u);
                            for (unsigned hw = 0; hw < 3; ++hw)
                                if (const auto part = static_cast<std::uint32_t>((v >> (16 * hw)) & 0xffffu))
                                    w.push_back(0xf2800000u | (hw << 21) | (part << 5) | 9u);
                            w.push_back(0x9e670000u | (9u << 5) | 16u);   // fmov d16, x9
                            w.push_back(0xd2f00009u);                    // movz x9, #0x8000, lsl 48
                            w.push_back(0x9e670000u | (9u << 5) | 17u);   // fmov d17, x9
                        } else {
                            const auto v = kC32[ci];
                            cbits = v;
                            w.push_back(0x52a00000u | ((v >> 16) << 5) | 9u);
                            if (v & 0xffffu) w.push_back(0x72800000u | ((v & 0xffffu) << 5) | 9u);
                            w.push_back(0x1e270000u | (9u << 5) | 16u);   // fmov s16, w9
                            w.push_back(0x52b00009u);                    // movz w9, #0x8000, lsl 16
                            w.push_back(0x1e270000u | (9u << 5) | 17u);   // fmov s17, w9
                        }
                        w.push_back((dbl ? 0x1e602800u : 0x1e202800u) | (17u << 16) | (0u << 5) | 1u);   // fadd s1/d1, s0/d0, s17/d17
                    }
                    std::uint32_t mm;
                    const unsigned n = c_first ? 16 : 1, m = c_first ? 1 : 16;
                    if (!vector) {
                        static constexpr std::uint32_t kScalar[] = {0x1e204800u, 0x1e205800u, 0x1e206800u, 0x1e207800u};
                        mm = kScalar[op] | (dbl ? 0x00400000u : 0u) | (m << 16) | (n << 5) | 2u;
                    } else {
                        const std::uint32_t base = (op & 2u) ? 0x0e20c400u : 0x0e20f400u;
                        mm = base | (shape != 2 ? 1u << 30 : 0u) | ((op & 1u) << 23) | (dbl ? 1u << 22 : 0u) | (m << 16) | (n << 5) | 2u;
                    }
                    w.push_back(mm);
                    for (unsigned trial = 0; trial < 24 && failures < 6; ++trial) {
                        auto ctx = runner.context(840000 + trial);
                        for (unsigned h = 0; h < 2; ++h) {
                            if (dbl) {
                                ctx.v[0][h] = kRaw64[rng.below(static_cast<unsigned>(std::size(kRaw64)))];
                            } else {
                                const std::uint64_t lo = kRaw32[rng.below(static_cast<unsigned>(std::size(kRaw32)))];
                                ctx.v[0][h] = lo | static_cast<std::uint64_t>(kRaw32[rng.below(static_cast<unsigned>(std::size(kRaw32)))]) << 32;
                            }
                        }
                        if (trial % 4 == 3) ctx.v[0][0] = (ctx.v[0][0] & ~(dbl ? ~0ull : 0xffffffffull)) | cbits;   // a tie
                        if (!vector) ctx.v[0][0] &= dbl ? ~0ull : 0xffffffffull;   // scalar S inputs: bits 63:32 zero (oracle)
                        runner.report = false;
                        runner.last = {};
                        runner.run(w, ctx, "");
                        runner.report = true;
                        ++checked;
                        if (!(runner.last.ok && runner.expected.pc == runner.actual.pc && runner.expected.v[2][0] == runner.actual.v[2][0] &&
                              runner.expected.v[2][1] == runner.actual.v[2][1])) {
                            std::printf("  FAIL shape %u op %u c_first %d c %u: v0 %016llx %016llx: v2 expected %016llx %016llx got %016llx %016llx\n",
                                        shape, op, c_first ? 1 : 0, ci, static_cast<unsigned long long>(ctx.v[0][1]),
                                        static_cast<unsigned long long>(ctx.v[0][0]), static_cast<unsigned long long>(runner.expected.v[2][1]),
                                        static_cast<unsigned long long>(runner.expected.v[2][0]),
                                        static_cast<unsigned long long>(runner.actual.v[2][1]),
                                        static_cast<unsigned long long>(runner.actual.v[2][0]));
                            FX_CHECK(false);
                            ++failures;
                        }
                    }
                    for (const int knobs : {0, kNoConstMinmax}) {   // the constant form was used
                        fp_set_knobs_for_testing(knobs);
                        runner.run(w, runner.context(840000), "");
                        for (const auto& r : runner.machine.regions) bytes[knobs ? 1 : 0] += r.code.size();
                    }
                    fp_set_knobs_for_testing(-1);
                }
    }
    runner.machine.options.optimize = -1;
    std::printf("    %u runs bit-exact; region bytes %zu with the constant forms, %zu without\n", checked, bytes[0], bytes[1]);
    FX_CHECK(bytes[0] < bytes[1]);
}

// The NaN-exact min/max fixup runs between a compare and its B.cond: the guest
// flags (kept in host EFLAGS) must survive it, and the NaN lanes must match the
// oracle bit for bit (FPProcessNaNs).
FX_TEST(fp_region_minmax_nan_keeps_flags) {
    ensure_registered();
    // cmp x0, x1; fmin s2, s0, s1; fminnm d6, d4, d5; fmax v7.4s, v0.4s, v1.4s;
    // b.ne +3; movz x3, #1; movz x4, #2; movz x5, #3
    const std::vector<std::uint32_t> w{0xeb01001fu, 0x1e215802u, 0x1e657886u, 0x4e21f407u,
                                       b_cond(kNe, 3), movz_x(3, 1), movz_x(4, 2), movz_x(5, 3)};
    static constexpr std::uint64_t kLanes[] = {0x7fc000007fa00001ull, 0xffc00001ff812345ull, 0x3f800000bf800000ull,
                                               0x7ff4000000000001ull, 0x7ff8000000000000ull, 0x8000000000000000ull};
    DiffRunner runner;
    runner.check_relocatable = false;
    unsigned runs = 0;
    for (const int optimize : {1, 0}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
        for (unsigned k = 0; k < 36; ++k) {
            auto ctx = runner.context(85000 + k);
            ctx.x[0] = k & 1;
            ctx.x[1] = (k >> 1) & 1;   // equal or not: both branch directions
            for (const unsigned r : {0u, 1u, 4u, 5u})
                for (unsigned h = 0; h < 2; ++h) ctx.v[r][h] = kLanes[(k + r * 3 + h) % std::size(kLanes)];
            runner.report = false;
            runner.last = {};
            const bool equal = runner.run(w, ctx, "");
            runner.report = true;
            const bool same = equal && runner.last.ok && runner.expected.pc == runner.actual.pc &&
                              std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
            if (!same) {
                runner.run(w, ctx, "min/max NaN fixup between cmp and b.ne");
                runner.machine.options.optimize = -1;
                return;
            }
            ++runs;
        }
    }
    runner.machine.options.optimize = -1;
    std::printf("    %u runs bit-exact, flags intact\n", runs);
}

// Wave D: BSL/BIT/BIF with proven 32-bit lane masks (FCMGT, CMEQ, SSHR #31,
// SSHR .2D #63) lower to 1-instruction vblendvps, while arbitrary bitmasks
// still use exact bit-level blending.
FX_TEST(neon_region_bsl_lane_mask_vblend) {
    ensure_registered();
    // Program 1: proven lane masks from FCMGT .4S, SSHR .4S #31, CMEQ .4S, SSHR .2D #63
    // feeding BSL .16B, BIT .16B, BIF .16B, and BSL .8B.
    const std::vector<std::uint32_t> masked{
        0x6ea1e402u,   // fcmgt v2.4s, v0.4s, v1.4s
        0x6e641c62u,   // bsl   v2.16b, v3.16b, v4.16b
        0x4f2104a5u,   // sshr  v5.4s, v5.4s, #31
        0x6ea51cc6u,   // bit   v6.16b, v6.16b, v5.16b  (wait: BIT Vd, Vn, Vm -> v6, v7, v5: 0x6ea51ce6)
        0x6ea51ce7u,   // bit   v7.16b, v7.16b, v5.16b
        0x6ea88c08u,   // cmeq  v8.4s, v0.4s, v8.4s
        0x6ee81d29u,   // bif   v9.16b, v9.16b, v8.16b
        0x4f41054au,   // sshr  v10.2d, v10.2d, #63
        0x2e6c1d6au,   // bsl   v10.8b, v11.8b, v12.8b
    };
    // Program 2: arbitrary bitmask (not from a lane-mask producer) must remain bit-exact.
    const std::vector<std::uint32_t> bitwise{
        0x6e641c62u,   // bsl v2.16b, v3.16b, v4.16b (v2 holds arbitrary bits from entry)
        0x6ea51ce7u,   // bit v7.16b, v7.16b, v5.16b
        0x6ee81d29u,   // bif v9.16b, v9.16b, v8.16b
    };
    DiffRunner runner;
    runner.check_relocatable = false;
    coretest::Rng rng(0xd2002026u);
    for (const auto& prog : {masked, bitwise}) {
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            for (unsigned k = 0; k < 24; ++k) {
                auto ctx = runner.context(91000 + k);
                for (unsigned r = 0; r < 14; ++r) {
                    ctx.v[r][0] = rng.next();
                    ctx.v[r][1] = rng.next();
                }
                if (k == 0) {   // force sign-bit edge cases + equal floats + NaNs
                    ctx.v[0][0] = 0x3f800000bf800000ull;
                    ctx.v[0][1] = 0x7fc0000000000000ull;
                    ctx.v[1][0] = 0xbf8000003f800000ull;
                    ctx.v[1][1] = 0x0000000080000000ull;
                    ctx.v[5][0] = 0x800000007fffffffull;
                    ctx.v[5][1] = 0x00000000ffffffffull;
                    ctx.v[8][0] = ctx.v[0][0];
                    ctx.v[10][0] = 0x8000000000000000ull;
                    ctx.v[10][1] = 0x7fffffffffffffffull;
                }
                runner.report = false;
                runner.last = {};
                const bool equal = runner.run(prog, ctx, "");
                runner.report = true;
                const bool same = equal && runner.last.ok && runner.expected.pc == runner.actual.pc &&
                                  std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
                if (!same) {
                    runner.run(prog, ctx, "bsl/bit/bif lane mask vblend");
                    runner.machine.options.optimize = -1;
                    FX_CHECK(false);
                    return;
                }
            }
        }
    }
    runner.machine.options.optimize = -1;
}

FX_TEST(neon_independent_minmax_pairs) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    constexpr std::uint32_t edge[] = {0, 0x80000000, 1, 0x80000001, 0x7f800000,
                                      0xff800000, 0x7fc00123, 0xff800042, 0x3f800000};
    for (unsigned k = 0; k < std::size(edge); ++k) {
        for (unsigned fz : {0u, 1u << 24}) {
            auto ctx = r.context(4715 + k);
            ctx.fpcr = fz;
            const auto pair = [&](unsigned a, unsigned b) {
                return edge[a % std::size(edge)] | (std::uint64_t{edge[b % std::size(edge)]} << 32);
            };
            for (unsigned n = 4; n <= 7; ++n) {
                ctx.v[n][0] = pair(k + (n & 1), k + (n == 4));
                ctx.v[n][1] = pair(k + 3 + (n == 6), k + 5);
            }
            FX_REQUIRE(r.run({0x4ea4f4a5u, 0x4e26f4e4u}, ctx, "independent FMIN and FMAX"));
            if (!k && !fz && cpu_features().avx && !core::codegen_knob_bits()) {
                const auto& code = r.machine.regions.front().code;
                unsigned guards = 0;
                for (std::size_t i = 0; i + 2 < code.size(); ++i)
                    if (code[i] == 0xc2 && code[i + 1] >= 0xc0 && code[i + 2] == 8) ++guards;
                FX_CHECK_EQ(guards, 2u);
            }
            // Fresh destinations let the guard borrow an output as scratch.
            constexpr std::uint64_t wide[] = {0, 0x8000000000000000ull, 1, 0x8000000000000001ull,
                0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000123ull,
                0xfff0000000000042ull, 0x3ff0000000000000ull};
            for (unsigned n = 4; n <= 7; ++n) {
                ctx.v[n][0] = wide[(k + (n & 1)) % std::size(wide)];
                ctx.v[n][1] = wide[(k + (n < 6 ? 4 : 0)) % std::size(wide)];
            }
            FX_REQUIRE(r.run({0x4ee4c4a0u, 0x4e66c4e1u}, ctx, "independent double FMINNM and FMAXNM"));
        }
    }
}

FX_TEST(neon_compare_select_minmax) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    constexpr std::uint32_t edge[] = {0, 0x80000000, 1, 0x80000001, 0x7f800000,
                                      0xff800000, 0x7fc00123, 0xff800042, 0x3f800000};
    for (unsigned k = 0; k < std::size(edge); ++k) {
        for (unsigned fz : {0u, 1u << 24}) {
            auto ctx = r.context(4710 + k);
            ctx.fpcr = fz;
            for (unsigned n = 4; n <= 7; ++n)
                for (unsigned h = 0; h < 2; ++h) {
                    const auto i = k + (n & 1) + 2 * h;
                    ctx.v[n][h] = edge[i % std::size(edge)] |
                                  (std::uint64_t{edge[(i + 4) % std::size(edge)]} << 32);
                }
            FX_REQUIRE(r.run({
                0x6ea6e4f1u,   // fcmgt v17.4s,v7.4s,v6.4s
                0x6ea5e490u,   // fcmgt v16.4s,v4.4s,v5.4s
                0x6ef01c85u,   // bif v5.16b,v4.16b,v16.16b
                0x4eb11e24u,   // mov v4.16b,v17.16b
                0x6e661ce4u,   // bsl v4.16b,v7.16b,v6.16b
            }, ctx, "strict compare and select"));
            if (!k && !fz && cpu_features().avx && !core::codegen_knob_bits()) {
                const auto& code = r.machine.regions.front().code;
                unsigned found = 0;
                for (std::size_t i = 0; i + 4 < code.size(); ++i) {
                    const auto op = i + (code[i] == 0xc5 ? 2 : 3);
                    if ((code[i] == 0xc5 || (code[i] == 0xc4 && (code[i + 1] & 31) == 1)) &&
                        (code[op - 1] & 3) == 0 && (code[op] == 0x5d || code[op] == 0x5f))
                        found |= code[op] == 0x5d ? 1u : 2u;
                }
                FX_CHECK_EQ(found, 3u);
            }
            FX_REQUIRE(r.run({
                0x6ee6e4f1u,   // fcmgt v17.2d,v7.2d,v6.2d
                0x6eb11ce6u,   // bit v6.16b,v7.16b,v17.16b
                0x6ea5e490u,   // fcmgt v16.4s,v4.4s,v5.4s
                0x4ea71ce4u,   // mov v4.16b,v7.16b (comparison input changed)
                0x6ef01c85u,   // bif v5.16b,v4.16b,v16.16b
            }, ctx, "compare select with replaced source"));
        }
    }
}

// CMP feeds a branch across a pair of independent min/max operations.
// Check the normal path, signed zero ties and cold NaN replay, with and
// without a third step that reads both results and overwrites one.
FX_TEST(fp_region_minmax_chain_live_flags) {
    ensure_registered();
    DiffRunner runner;
    runner.machine.options.optimize = 1;
    for (const bool dbl : {false, true}) {
        const auto shape = dbl ? 1u << 22 : 0u;
        const auto neg_zero = dbl ? 0x8000000000000000ull : 0x80000000ull;
        const auto qnan = dbl ? 0x7ff8000000000001ull : 0x7fc00001ull;
        const auto snan = dbl ? 0x7ff0000000000001ull : 0x7fa00001ull;
        const auto one = dbl ? 0x3ff0000000000000ull : 0x3f800000ull;
        for (const bool dependent : {false, true}) {
            std::vector<std::uint32_t> words{
                0xd51b443fu, subs_x_imm(31, 9, 1),   // msr fpsr, xzr; cmp x9, #1
                0x4ea1f404u | shape,                   // fmin v4, v0, v1
                0x4e23f445u | shape,                   // fmax v5, v2, v3
            };
            if (dependent) words.push_back(0x4ea5c484u | shape);   // fminnm v4, v4, v5
            words.insert(words.end(), {b_cond(kNe, 2), movz_x(8, 1), 0xd53b4420u});   // mrs x0, fpsr
            for (const auto lane : {one, neg_zero, qnan, snan}) {
                for (const auto value : {0ull, 1ull, 2ull, 0x8000000000000000ull}) {
                    auto ctx = runner.context(99241);
                    ctx.fpcr = 0;
                    ctx.x[8] = 0;
                    ctx.x[9] = value;
                    for (unsigned r = 0; r < 4; ++r) {
                        ctx.v[r][0] = r & 1 ? 0 : neg_zero;
                        ctx.v[r][1] = r == 3 ? lane : 0;
                    }
                    FX_CHECK(runner.run(words, ctx, "live flags through minmax chain"));
                    FX_CHECK_EQ(runner.actual.x[8], value == 1 ? 1u : 0u);
                    FX_CHECK_EQ(runner.actual.x[0] & 1u, lane == snan ? 1u : 0u);
                    if (value == 1 && lane == one && cpu_features().avx && !core::codegen_knob_bits()) {
                        // MOVMSKPS ECX, xmm; JRCXZ over the jump to cold replay.
                        unsigned guards = 0;
                        for (const auto& region : runner.machine.regions) {
                            const auto& c = region.code;
                            for (std::size_t i = 0; i + 5 < c.size(); ++i)
                                if (c[i] == 0x0f && c[i + 1] == 0x50 && (c[i + 2] & 0xf8) == 0xc8 &&
                                    c[i + 3] == 0xe3 && c[i + 4] == 5 && c[i + 5] == 0xe9)
                                    ++guards;
                        }
                        FX_CHECK_EQ(guards, 1u);
                    }
                }
            }
        }
    }
}

// Wave D: batched NaN checks across consecutive 128-bit FMAX/FMIN/FMAXNM/FMINNM
// chains (4S and 2D, with RAW/WAW/in-place dependencies, ±0.0, sNaN, qNaN).
FX_TEST(fp_region_minmax_chain_exact) {
    ensure_registered();
    // 4-op 4S chain matching Embree's triangle intersector topology (RAW + in-place):
    //   fmin   v4.4s, v4.4s, v5.4s   (0x4ea5f484)
    //   fmax   v2.4s, v2.4s, v3.4s   (0x4e23f442)
    //   fminnm v1.4s, v1.4s, v4.4s   (0x4ea4c421)
    //   fmaxnm v0.4s, v0.4s, v2.4s   (0x4e22c400)
    const std::vector<std::uint32_t> chain4s{0x4ea5f484u, 0x4e23f442u, 0x4ea4c421u, 0x4e22c400u};
    // 3-op 2D chain with shared inputs & WAW:
    //   fmax   v2.2d, v0.2d, v1.2d   (0x4e61f402)
    //   fmin   v3.2d, v0.2d, v1.2d   (0x4ee1f403)
    //   fminnm v2.2d, v2.2d, v3.2d   (0x4ee3c442)
    const std::vector<std::uint32_t> chain2d{0x4e61f402u, 0x4ee1f403u, 0x4ee3c442u};
    static constexpr std::uint32_t kEdge32[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u,
        0x7fc00001u, 0xffc00002u, 0x7fa00003u, 0xff800004u, 0x00000001u, 0x80000001u,
    };
    static constexpr std::uint64_t kEdge64[] = {
        0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
        0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000001ull, 0xfff8000000000002ull,
        0x7ff4000000000003ull, 0xfff0000000000004ull,
    };
    DiffRunner runner;
    runner.check_relocatable = false;
    coretest::Rng rng(0xd3002026u);
    for (const int optimize : {1, 0}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
        for (unsigned k = 0; k < 48; ++k) {
            auto ctx = runner.context(92000 + k);
            for (unsigned r = 0; r < 6; ++r) {
                for (unsigned h = 0; h < 2; ++h) {
                    const std::uint32_t lo = kEdge32[k < 8 ? rng.below(6) : rng.below(static_cast<unsigned>(std::size(kEdge32)))];
                    const std::uint32_t hi = kEdge32[k < 8 ? rng.below(6) : rng.below(static_cast<unsigned>(std::size(kEdge32)))];
                    ctx.v[r][h] = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
                }
            }
            runner.report = false;
            runner.last = {};
            const bool equal = runner.run(chain4s, ctx, "");
            runner.report = true;
            const bool same = equal && runner.last.ok && runner.expected.pc == runner.actual.pc &&
                              std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
            if (!same) {
                runner.run(chain4s, ctx, "minmax chain 4s");
                runner.machine.options.optimize = -1;
                FX_CHECK(false);
                return;
            }
        }
        for (unsigned k = 0; k < 32; ++k) {
            auto ctx = runner.context(93000 + k);
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned h = 0; h < 2; ++h)
                    ctx.v[r][h] = kEdge64[k < 6 ? rng.below(6) : rng.below(static_cast<unsigned>(std::size(kEdge64)))];
            runner.report = false;
            runner.last = {};
            const bool equal = runner.run(chain2d, ctx, "");
            runner.report = true;
            const bool same = equal && runner.last.ok && runner.expected.pc == runner.actual.pc &&
                              std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
            if (!same) {
                runner.run(chain2d, ctx, "minmax chain 2d");
                runner.machine.options.optimize = -1;
                FX_CHECK(false);
                return;
            }
        }
    }
    runner.machine.options.optimize = -1;
}

// Wave G: lane-mask dataflow through MOV, SXTL .2D, AND/NOT, .2S compare -> vblendvps;
// bridged min3 + fneg + fcmge + max3 chain under one vptest; 6-op BVH8 FMIN chain
// under high vector pressure; const minmax on non-quiet (entry) inputs with +-0/NaN.
FX_TEST(neon_wave_g_lane_masks_and_minmax) {
    ensure_registered();
    // 1. Embree sorting-network + SXTL .2D + bitwise mask algebra -> BSL/BIT uses vblendvps.
    //   sshr  v0.4s, v0.4s, #31          (0x4f210400)
    //   mov   v7.16b, v0.16b             (0x4ea01c07)  <- copy of lane_masks!
    //   bsl   v7.16b, v1.16b, v2.16b     (0x6e621c27)  <- must lower to vblendvps
    //   not   v6.16b, v0.16b             (0x6e205806)  <- NOT of lane_masks
    //   and   v6.16b, v6.16b, v0.16b     (0x4e201cc6)  <- AND of lane_masks
    //   bit   v3.16b, v1.16b, v6.16b     (0x6ea61c23)  <- must lower to vblendvps
    //   fcmge v4.2s, v4.2s, #0.0         (0x2ea0c884)  <- .2S (Q=0) compare!
    //   sxtl  v4.2d, v4.2s               (0x0f20a484)  <- sign-extend .2S -> .2D!
    //   bit   v5.16b, v1.16b, v4.16b     (0x6ea41c25)  <- must lower to vblendvps
    const std::vector<std::uint32_t> blend_prog{
        0x4f210400u, 0x4ea01c07u, 0x6e621c27u,
        0x6e205806u, 0x4e201cc6u, 0x6ea61c23u,
        0x2ea0c884u, 0x0f20a484u, 0x6ea41c25u,
    };
    const auto count_vblendvps = [](const std::vector<TranslatedRegion>& regs) {
        unsigned n = 0;
        for (const auto& t : regs)
            for (std::size_t k = 0; k + 4 < t.code.size(); ++k)
                if (t.code[k] == 0xc4 && (t.code[k + 1] & 0x1fu) == 3u && (t.code[k + 2] & 3u) == 1u &&
                    t.code[k + 3] == 0x4au)
                    ++n;
        return n;
    };
    const auto count_vptest = [](const std::vector<TranslatedRegion>& regs) {
        unsigned n = 0;
        for (const auto& t : regs)
            for (std::size_t k = 0; k + 3 < t.code.size(); ++k)
                if (t.code[k] == 0xc4 && (t.code[k + 1] & 0x1fu) == 2u && (t.code[k + 2] & 3u) == 1u &&
                    t.code[k + 3] == 0x17u)
                    ++n;
        return n;
    };
    DiffRunner runner;
    runner.check_relocatable = false;
    {
        for (unsigned k = 0; k < 8; ++k)
            FX_CHECK(runner.run(blend_prog, runner.context(94000 + k), "wave_g lane masks"));
        if (cpu_features().avx) FX_CHECK(count_vblendvps(runner.machine.regions) >= 3u);
    }

    // 2. Bridged min3 + fneg + fcmge + max3 on the SAME 3 inputs (v5, v7, v1):
    //   fmin  v12.4s, v5.4s, v7.4s       (0x4ea7f4ac)
    //   fmin  v12.4s, v12.4s, v1.4s      (0x4ea1f58c)
    //   fneg  v3.4s, v10.4s              (0x6ea0f943)
    //   fcmge v12.4s, v12.4s, v3.4s      (0x6e23e58c)
    //   fmax  v0.4s, v5.4s, v7.4s        (0x4e27f4a0)
    //   fmax  v1.4s, v0.4s, v1.4s        (0x4e21f401)
    const std::vector<std::uint32_t> bridged_prog{
        0x4ea7f4acu, 0x4ea1f58cu, 0x6ea0f943u, 0x6e23e58cu, 0x4e27f4a0u, 0x4e21f401u,
    };

    // 3. 6-op BVH8 slab FMIN chain with 7 read-only inputs (exercises mem-slot inputs).
    //   fmin v8.4s,  v0.4s, v1.4s        (0x4ea1f408)
    //   fmin v9.4s,  v2.4s, v3.4s        (0x4ea3f449)
    //   fmin v10.4s, v4.4s, v6.4s        (0x4ea6f48a)
    //   fmin v11.4s, v5.4s, v6.4s        (0x4ea6f4ab)
    //   fmin v8.4s,  v8.4s, v10.4s       (0x4eaaf508)
    //   fmin v9.4s,  v9.4s, v11.4s       (0x4eabf529)
    const std::vector<std::uint32_t> bvh8_prog{
        0x4ea1f408u, 0x4ea3f449u, 0x4ea6f48au, 0x4ea6f4abu, 0x4eaaf508u, 0x4eabf529u,
    };

    // 4. Const minmax with non-quiet entry input + MOV/DUP propagated constants (+1.0, +0.0, -0.0).
    //   fmov  v16.4s, #1.0               (0x4f03f610)
    //   mov   v17.16b, v16.16b           (0x4eb01e11)
    //   fmin  v2.4s, v0.4s, v17.4s       (0x4eb1f402)
    //   movi  v18.4s, #0                 (0x4f000412)
    //   fneg  v19.4s, v18.4s             (0x6ea0fa53)  <- -0.0
    //   fmax  v3.4s, v1.4s, v19.4s       (0x4e33f423)  <- FMAX(x, -0.0) on non-quiet x
    //   fmin  v4.4s, v1.4s, v18.4s       (0x4eb2f424)  <- FMIN(x, +0.0) on non-quiet x
    const std::vector<std::uint32_t> const_prog{
        0x4f03f610u, 0x4eb01e11u, 0x4eb1f402u, 0x4f000412u, 0x6ea0fa53u, 0x4e33f423u, 0x4eb2f424u,
    };

    static constexpr std::uint32_t kEdge32[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u,
        0x7fc00001u, 0xffc00002u, 0x7fa00003u, 0xff800004u, 0x00000001u, 0x80000001u,
    };
    coretest::Rng rng(0x9a1e2026u);
    for (unsigned p = 0; p < 3; ++p) {
        const auto& prog = p == 0 ? bridged_prog : p == 1 ? bvh8_prog : const_prog;
        for (const int optimize : {1, 0}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
            for (unsigned k = 0; k < 24; ++k) {
                auto ctx = runner.context(95000 + p * 100 + k);
                const bool fz = k >= 20;
                if (fz) ctx.fpcr |= 1u << 24;   // FZ=1
                for (unsigned r = 0; r < 12; ++r) {
                    for (unsigned h = 0; h < 2; ++h) {
                        const std::uint32_t lo = kEdge32[k < 4 ? rng.below(6) : rng.below(static_cast<unsigned>(std::size(kEdge32)))];
                        const std::uint32_t hi = kEdge32[k < 4 ? rng.below(6) : rng.below(static_cast<unsigned>(std::size(kEdge32)))];
                        ctx.v[r][h] = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
                    }
                }
                // TestMachine::enter does not load MXCSR from ctx.fpcr; sync host DAZ|FTZ for FZ=1 runs.
                struct MxcsrGuard {
                    unsigned saved;
                    explicit MxcsrGuard(bool enable_fz) : saved(_mm_getcsr()) {
                        if (enable_fz) _mm_setcsr(saved | 0x8040u);
                    }
                    ~MxcsrGuard() { _mm_setcsr(saved); }
                };
                runner.report = false;
                runner.last = {};
                bool equal = false;
                {
                    MxcsrGuard guard(fz);
                    equal = runner.run(prog, ctx, "");
                }
                runner.report = true;
                const bool same = equal && runner.last.ok && runner.expected.pc == runner.actual.pc &&
                                  std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
                if (!same) {
                    MxcsrGuard guard(fz);
                    runner.run(prog, ctx, "wave_g minmax");
                    runner.machine.options.optimize = -1;
                    FX_CHECK(false);
                    return;
                }
                if (k == 0 && optimize == 1 && p < 2 && cpu_features().avx)
                    FX_CHECK_EQ(count_vptest(runner.machine.regions), 1u);
            }
        }
    }
    runner.machine.options.optimize = -1;
}

// Wave I: target_flags_dead scanning through FP/SIMD prologues (STP D8, D9) +
// FCMP (writes_flags) and rejecting FCSEL (reads_flags), plus region-level
// AVX XMM-domain FCSEL (vblendvps/vblendvpd) sharing live integer and fused
// FCMP flags across back-to-back selects.
FX_TEST(neon_wave_i_fcsel_and_fp_prologue_dead_flags) {
    ensure_registered();
    DiffRunner runner;
    runner.check_relocatable = false;

    // 1. target_flags_dead through STP D8, D9, [SP, #-32]! + >16 insns + FCMP S0, S1.
    constexpr std::uint32_t kCmpX1X2 = 0xeb02003fu;     // cmp x1, x2
    constexpr std::uint32_t kBl2 = 0x94000002u;         // bl +8 (word 3)
    constexpr std::uint32_t kNop = 0xd503201fu;         // nop
    constexpr std::uint32_t kStpD8D9 = 0x6dbe27e8u;     // stp d8, d9, [sp, #-32]!
    constexpr std::uint32_t kFcmpS0S1 = 0x1e212000u;    // fcmp s0, s1 (writes_flags)
    constexpr std::uint32_t kFcselEq = 0x1e210c02u;     // fcsel s2, s0, s1, eq (reads_flags)

    const auto translate_cut = [&](const std::vector<std::uint32_t>& words) {
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(runner.program_base()));
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode code(runner.code_base(), runner.program_base() + words.size() * 4);
        code.image = true;
        TranslateOptions options;
        options.max_instructions = 2;
        return translate_region(runner.program_base(), code, options);
    };
    const auto has_raw_store = [](const TranslatedRegion& reg) {
        constexpr std::int32_t kNzcv = ctx_disp(offsetof(GuestContext, nzcv));
        const std::uint8_t pat[8] = {
            0x66, 0x41, 0x89, 0x87,
            static_cast<std::uint8_t>(static_cast<std::uint32_t>(kNzcv)),
            static_cast<std::uint8_t>(static_cast<std::uint32_t>(kNzcv) >> 8),
            static_cast<std::uint8_t>(static_cast<std::uint32_t>(kNzcv) >> 16),
            static_cast<std::uint8_t>(static_cast<std::uint32_t>(kNzcv) >> 24),
        };
        return std::search(reg.code.begin(), reg.code.end(), pat, pat + 8) != reg.code.end();
    };
    const bool dead_on = core::codegen_on(core::knob_no_dead_targets);

    // Cycles-style prologue starting with STP D8, D9 (family insn at k==0) then 18 NOPs then FCMP.
    // (End with kNop rather than kRet so call inlining keeps the BL as an exit.)
    std::vector<std::uint32_t> fp_prologue = {kCmpX1X2, kBl2, kNop, kStpD8D9};
    for (unsigned i = 0; i < 18; ++i) fp_prologue.push_back(kNop);
    fp_prologue.push_back(kFcmpS0S1);
    fp_prologue.push_back(kNop);
    FX_CHECK_EQ(has_raw_store(translate_cut(fp_prologue)), !dead_on);

    // Prologue starting with STP D8, D9 then FCSEL (reads flags!): must keep raw store.
    FX_CHECK(has_raw_store(translate_cut({kCmpX1X2, kBl2, kNop, kStpD8D9, kFcselEq, kFcmpS0S1, kNop})));

    // 2. Back-to-back FCSEL S/D sharing live flags (both integer CMP and fused FCMP,
    //    covering ordered/unordered conditions: EQ, GT, LE, LT, GE, MI, HI) + AVX vblendv check.
    const auto fcsel_w = [](unsigned ftype, unsigned rd, unsigned rn, unsigned rm, unsigned cond) {
        return 0x1e200c00u | (ftype << 22) | (rm << 16) | (cond << 12) | (rn << 5) | rd;
    };
    const std::vector<std::uint32_t> fcsel_prog = {
        0x1e212800u,                  // fadd s0, s0, s1 (zero_above 32)
        0x1e222821u,                  // fadd s1, s1, s2 (zero_above 32)
        0x1e632842u,                  // fadd d2, d2, d3 (zero_above 64)
        0x1e642863u,                  // fadd d3, d3, d4 (zero_above 64)
        0xeb02003fu,                  // cmp x1, x2 (integer flags shared across 2 FCSELs)
        fcsel_w(0, 5, 0, 1, 0),       // fcsel s5, s0, s1, eq
        fcsel_w(1, 6, 2, 3, 12),      // fcsel d6, d2, d3, gt (reads same integer flags!)
        0x1e212000u,                  // fcmp s0, s1 (fused FCMP flags!)
        fcsel_w(0, 7, 5, 0, 12),      // fcsel s7, s5, s0, gt (and_np condition, flags live!)
        fcsel_w(0, 8, 1, 5, 13),      // fcsel s8, s1, s5, le (or_p condition, flags live!)
        fcsel_w(1, 9, 6, 2, 4),       // fcsel d9, d6, d2, mi (single condition, flags live!)
        fcsel_w(1, 10, 3, 6, 8),      // fcsel d10, d3, d6, hi
        0x1e632040u,                  // fcmp d2, d3
        fcsel_w(1, 11, 9, 10, 11),    // fcsel d11, d9, d10, lt
        fcsel_w(0, 12, 7, 8, 10),     // fcsel s12, s7, s8, ge
    };
    const auto count_vblendv = [](const std::vector<TranslatedRegion>& regs, std::uint8_t opc) {
        unsigned n = 0;
        for (const auto& t : regs)
            for (std::size_t k = 0; k + 4 < t.code.size(); ++k)
                if (t.code[k] == 0xc4 && (t.code[k + 1] & 0x1fu) == 3u && (t.code[k + 2] & 3u) == 1u &&
                    t.code[k + 3] == opc)
                    ++n;
        return n;
    };
    static constexpr std::uint32_t kEdgeS[] = {0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7fc12345u};
    static constexpr std::uint64_t kEdgeD[] = {0x0000000000000000ULL, 0x8000000000000000ULL, 0x3ff0000000000000ULL,
                                               0xbff0000000000000ULL, 0x7ff8123456789abcULL};
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = runner.context(96000 + k);
        if (k < 5) {
            ctx.x[1] = k;
            ctx.x[2] = 2;
            ctx.v[0][0] = 0xdeadbeef00000000ULL | kEdgeS[k];
            ctx.v[0][1] = 0xcafebabe01234567ULL;
            ctx.v[1][0] = 0x1122334400000000ULL | kEdgeS[(k + 2) % 5];
            ctx.v[2][0] = kEdgeD[k];
            ctx.v[2][1] = 0xfedcba9876543210ULL;
            ctx.v[3][0] = kEdgeD[(k + 3) % 5];
        }
        FX_CHECK(runner.run(fcsel_prog, ctx, "wave i region fcsel " + std::to_string(k)));
        if (k == 0 && cpu_features().avx) {
            FX_CHECK(count_vblendv(runner.machine.regions, 0x4au) >= 4u);   // vblendvps
            FX_CHECK(count_vblendv(runner.machine.regions, 0x4bu) >= 4u);   // vblendvpd
        }
    }
}

FX_TEST(neon_fcsel_integer_sign_mask) {
    ensure_registered();
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (unsigned variant = 0; variant < 12; ++variant) {
        const bool dbl = (variant & 1) != 0;
        const bool overwrite = (variant & 2) != 0;
        const bool other_bits = (variant & 4) != 0;
        const bool compare = (variant & 8) != 0;
        const auto flags = compare ? (dbl ? 0xf100015fu : 0x7100015fu) // cmp x10/w10,#0
                                   : (dbl ? 0xf241015fu : 0x7201015fu) | (other_bits ? 1u << 10 : 0);
        const auto sel = (dbl ? 0x1e610c02u : 0x1e210c02u) | (compare ? 4u << 12 : 0);
        for (unsigned k = 0; k < 8; ++k) {
            auto ctx = r.context(5128 + k);
            ctx.x[10] = (std::uint64_t{k & 1u} << (dbl ? 63 : 31)) | ((k >> 1) & 1u);
            ctx.x[6] = 4;
            FX_REQUIRE(r.run({
                dbl ? 0x1e612800u : 0x1e212800u,  // fadd s0/d0, s0/d0, s1/d1
                flags,                             // compare with zero or test sign (optionally also bit 0)
                overwrite ? 0xd280000au : 0xd280000bu,
                sel, sel | (1u << 12) | 1u,       // FCSEL EQ/NE or MI/PL
                0xf10004c6u, 0x54ffff41u,         // subs x6,x6,#1; b.ne loop
            }, ctx, "FCSEL sign mask " + std::to_string(variant)));
            if (!k && !overwrite && !other_bits && cpu_features().avx && !core::codegen_knob_bits()) {
                const auto& code = r.machine.regions.front().code;
                for (std::size_t i = 0; i + 2 < code.size(); ++i)
                    FX_CHECK(!(code[i] == 0x0f && (code[i + 1] & 0xfe) == (compare ? 0x48 : 0x44) &&
                               (code[i + 2] & 0xc7) == 5)); // no CMOVcc from the mask literal
            }
        }
    }
}

// Wave N3 + O5a:
// 1. emit_minmax_chain sz_dead single-op vminps/vmaxps lowering when feeding
//    FCMGE/FCMEQ/FCMGT and result is overwritten, while preserving exact signed
//    zeros (-0.0 vs +0.0) when an intermediate or final reduction escapes or
//    crosses a may_fault instruction!
// 2. emit_mask_reduce dead-Vd elision (when fused FMOV extracts to Wt and Vd is
//    immediately overwritten) vs live-Vd preservation.
FX_TEST(neon_waves_n_to_p_minmax_sz_dead_and_mask_drop) {
    ensure_registered();
    DiffRunner runner;
    runner.check_relocatable = false;

    const auto fmin4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4ea0f400u | (rm << 16) | (rn << 5) | rd;   // fmin Vd.4S, Vn.4S, Vm.4S
    };
    const auto fmax4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4e20f400u | (rm << 16) | (rn << 5) | rd;   // fmax Vd.4S, Vn.4S, Vm.4S
    };
    const auto fcmge4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6e20e400u | (rm << 16) | (rn << 5) | rd;   // fcmge Vd.4S, Vn.4S, Vm.4S
    };
    const auto fneg4s = [](unsigned rd, unsigned rn) {
        return 0x6ea0f800u | (rn << 5) | rd;                // fneg Vd.4S, Vn.4S
    };
    const auto eor16b = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6e201c00u | (rm << 16) | (rn << 5) | rd;   // eor Vd.16B, Vn.16B, Vm.16B
    };
    const auto and16b = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4e201c00u | (rm << 16) | (rn << 5) | rd;   // and Vd.16B, Vn.16B, Vm.16B
    };
    const auto ushl4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6ea04400u | (rm << 16) | (rn << 5) | rd;   // ushl Vd.4S, Vn.4S, Vm.4S
    };
    const auto addv4s = [](unsigned rd, unsigned rn) {
        return 0x4eb1b800u | (rn << 5) | rd;                // addv Sd, Vn.4S
    };
    const auto fmov_w_s = [](unsigned wt, unsigned sn) {
        return 0x1e260000u | (sn << 5) | wt;                // fmov Wt, Sn
    };

    // Program 1: Embree-style sz_dead reduction chain (FMIN+FMIN+FNEG+FCMGE overwriting v12)
    // followed by escaping FMIN+FMIN into v13 and escaping FMAX+FMAX into v14 (must keep exact signed zero!).
    const std::vector<std::uint32_t> minmax_prog = {
        fmin4s(12, 1, 7),      // v12 = min(v1, v7)
        fmin4s(12, 12, 5),     // v12 = min(v12, v5)
        fneg4s(2, 10),         // v2 = -v10
        fcmge4s(12, 12, 2),    // v12 = (v12 >= v2) -> overwrites v12: sz_dead!
        fmin4s(13, 1, 7),      // escaping reduction: FMIN(FMIN(+0.0, -0.0), +0.0) MUST be -0.0!
        fmin4s(13, 13, 5),
        fmax4s(14, 1, 7),      // escaping reduction: FMAX(FMAX(-0.0, +0.0), -0.0) MUST be +0.0!
        fmax4s(14, 14, 5),
    };
    // Test all signed-zero, normal, infinity, quiet-NaN, and signaling-NaN combinations.
    static constexpr std::uint32_t kVals[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u,
        0x7f800000u, 0xff800000u, 0x7fc12345u, 0x7f800001u,
    };
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = runner.context(97000 + k);
        const auto p1 = pack4(kVals[k & 7], kVals[(k + 1) & 7], kVals[(k + 2) & 7], kVals[(k + 3) & 7]);
        const auto p7 = pack4(kVals[(k + 1) & 7], kVals[k & 7], kVals[(k + 4) & 7], kVals[(k + 5) & 7]);
        const auto p5 = pack4(kVals[k & 7], kVals[(k + 2) & 7], kVals[(k + 6) & 7], kVals[(k + 7) & 7]);
        const auto p10 = pack4(0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u);
        ctx.v[1][0] = p1.first;  ctx.v[1][1] = p1.second;
        ctx.v[7][0] = p7.first;  ctx.v[7][1] = p7.second;
        ctx.v[5][0] = p5.first;  ctx.v[5][1] = p5.second;
        ctx.v[10][0] = p10.first; ctx.v[10][1] = p10.second;
        FX_CHECK(runner.run(minmax_prog, ctx, "wave n3 minmax sz_dead " + std::to_string(k)));
    }

    // Program 2: Wave O5a emit_mask_reduce with dead Vd (immediately overwritten by eor v4, v1, v2)
    // and with live Vd (escaping v5), tested on both exact {0,1,2,3} fast path and fallback shifts.
    const std::vector<std::uint32_t> mask_prog = {
        and16b(4, 10, 11),     // v4 = v10 & v11 (mask = 1s)
        ushl4s(4, 4, 12),      // v4 = ushl(v4, v12) (shifts = {0,1,2,3} or non-standard)
        addv4s(4, 4),          // s4 = addv(v4.4s)
        fmov_w_s(0, 4),        // w0 = s4
        eor16b(4, 1, 2),       // overwrites v4 immediately -> drop_vd!
        and16b(5, 10, 11),     // second idiom where v5 stays live!
        ushl4s(5, 5, 12),
        addv4s(5, 5),
        fmov_w_s(1, 5),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = runner.context(97500 + k);
        const auto m = pack4((k & 1) ? 0xffffffffu : 0u, (k & 2) ? 0xffffffffu : 0u,
                             (k & 4) ? 0xffffffffu : 0u, (k & 1) ? 0u : 0xffffffffu);
        ctx.v[10][0] = m.first; ctx.v[10][1] = m.second;
        const auto ones = pack4(1u, 1u, 1u, 1u);
        const auto shifts = (k < 4) ? pack4(0u, 1u, 2u, 3u) : pack4(0u, 2u, 0xffffffffu, 4u);
        ctx.v[11][0] = ones.first;   ctx.v[11][1] = ones.second;
        ctx.v[12][0] = shifts.first; ctx.v[12][1] = shifts.second;
        FX_CHECK(runner.run(mask_prog, ctx, "wave o5a mask_reduce drop_vd " + std::to_string(k)));
    }

    // Program 3: Wave O4 FCMP + CCMP + B.NE single-cond fusion (Cycles Blender+0x2e48e0c idiom:
    // `fcmp s10, #0.0; ccmp w9, #3, #0, le; b.ne target`) across <0, -0.0, +0.0, >0, and NaN!
    const std::vector<std::uint32_t> fcmp_ccmp_prog = {
        0x1e202148u,                                         // 0  fcmp s10, #0.0
        0x7a43d920u,                                         // 1  ccmp w9, #3, #0, le (cond=13 LE, nzcv=0)
        0x54000041u,                                         // 2  b.ne +2 (4)
        0x91005400u,                                         // 3  add x0, x0, #21
        0x91002c00u,                                         // 4  add x0, x0, #11
        0x1e202148u,                                         // 5  fcmp s10, #0.0
        0x7a43c924u,                                         // 6  ccmp w9, #3, #4, gt (cond=12 GT, nzcv=4)
        0x54000040u,                                         // 7  b.eq +2 (9)
        0x91007401u,                                         // 8  add x1, x1, #29
        0x91000401u,                                         // 9  add x1, x1, #1
    };
    static constexpr std::uint32_t kFcmpVals[] = {
        0xbf800000u, 0x80000000u, 0x00000000u, 0x3f800000u, 0x7fc00000u,
    };
    for (unsigned i = 0; i < std::size(kFcmpVals); ++i) {
        for (unsigned w9 : {2u, 3u, 4u}) {
            auto ctx = runner.context(97800 + i * 10 + w9);
            ctx.v[10][0] = kFcmpVals[i];
            ctx.x[9] = w9;
            FX_CHECK(runner.run(fcmp_ccmp_prog, ctx, "wave o4 fcmp+ccmp " + std::to_string(i) + "/" + std::to_string(w9)));
        }
    }
}

// Wave Q1: 13-instruction Embree BVH8-style minmax chain (kMaxChain=16) with
// vec_sz_dead_after crossing 4 intervening NEON mask ops to a second FCMGE,
// preserving bit-exact signed zero on escaping outputs and NaN inputs.
FX_TEST(neon_wave_q1_embree_minmax_chain_and_sz_dead) {
    ensure_registered();
    coretest::DiffRunner runner;
    runner.check_relocatable = false;
    auto fmax4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4e20f400u | (rm << 16) | (rn << 5) | rd;
    };
    auto fmin4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4ea0f400u | (rm << 16) | (rn << 5) | rd;
    };
    auto fcmge4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6e20e400u | (rm << 16) | (rn << 5) | rd;
    };
    auto and16b = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4e201c00u | (rm << 16) | (rn << 5) | rd;
    };
    auto ushl4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6ea04400u | (rm << 16) | (rn << 5) | rd;
    };
    auto addv4s = [](unsigned rd, unsigned rn) {
        return 0x4eb1b800u | (rn << 5) | rd;
    };
    auto fmov_w_s = [](unsigned rd, unsigned rn) {
        return 0x1e260000u | (rn << 5) | rd;
    };
    const std::vector<std::uint32_t> bvh8 = {
        // 6 FMAX (tNear_lo -> v9, tNear_hi -> v11, both escape!)
        fmax4s(9, 9, 8),
        fmax4s(11, 11, 4),
        fmax4s(8, 7, 14),
        fmax4s(4, 2, 14),
        fmax4s(9, 9, 8),
        fmax4s(11, 11, 4),
        // 6 FMIN (tFar_lo -> v8, tFar_hi -> v4; v7 & v2 escape so must stay exact!)
        fmin4s(8, 0, 15),
        fmin4s(4, 1, 16),
        fmin4s(7, 1, 17),
        fmin4s(2, 1, 18),
        fmin4s(8, 8, 7),
        fmin4s(4, 4, 2),
        // 13th op in unified chain: FCMGE v4, v4, v11
        fcmge4s(4, 4, 11),
        // 4 intervening mask-reduce ops on v4 (do not touch v8)
        and16b(4, 4, 3),
        ushl4s(4, 4, 10),
        addv4s(4, 4),
        fmov_w_s(14, 4),
        // Second FCMGE overwriting v8 -> proves v8 sz_dead across intervening NEON!
        fcmge4s(8, 8, 9),
        and16b(8, 8, 3),
        ushl4s(8, 8, 10),
        addv4s(8, 8),
        fmov_w_s(12, 8),
    };
    static constexpr std::uint32_t kVals[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u,
        0x40400000u, 0x7f800000u, 0xff800000u, 0x7fc01234u,
    };
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = runner.context(98100 + k);
        const auto ones = pack4(1u, 1u, 1u, 1u);
        const auto shifts = pack4(0u, 1u, 2u, 3u);
        ctx.v[3][0] = ones.first;   ctx.v[3][1] = ones.second;
        ctx.v[10][0] = shifts.first; ctx.v[10][1] = shifts.second;
        for (unsigned reg : {0u, 1u, 2u, 4u, 7u, 8u, 9u, 11u, 14u, 15u, 16u, 17u, 18u}) {
            const unsigned base = (k + reg) & 7u;
            // Keep k < 12 NaN-free (fast path) and k >= 12 with NaNs (cold path).
            const unsigned mask = (k < 12) ? 6u : 7u;
            const auto p = pack4(kVals[base & mask], kVals[(base + 1) & mask],
                                 kVals[(base + 2) & mask], kVals[(base + 3) & mask]);
            ctx.v[reg][0] = p.first;
            ctx.v[reg][1] = p.second;
        }
        FX_CHECK(runner.run(bvh8, ctx, "wave q1 embree bvh8 13-op chain " + std::to_string(k)));
    }
}

// Wave R:
// 1. FP by-element vec_derived hoisting (both loop-invariant and same-depth >=3 uses):
//    FMUL/FMLA/FMLS .4S/.2D by element share precomputed vspill broadcast slots.
// 2. FADDP Vd.4S, Vn.4S, Vn.4S + FADDP Sd2, Vd.2S fusion (bit-exact & FPSR-exact,
//    zero spurious overflow from unused lanes).
// 3. DUP Vd.4S/.2D, Vn.S/D[i] + FSQRT Vd2.4S/.2D, Vd.4S/.2D -> scalar sqrt + broadcast.
FX_TEST(neon_wave_r_fp_derived_faddp_and_dup_fsqrt) {
    ensure_registered();
    coretest::DiffRunner runner;
    runner.check_relocatable = false;
    runner.machine.options.optimize = 1;

    // Helper encodings.
    auto faddp4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x6e20d400u | (rm << 16) | (rn << 5) | rd;   // faddp Vd.4S, Vn.4S, Vm.4S
    };
    auto faddp2s = [](unsigned rd, unsigned rn) {
        return 0x7e30d800u | (rn << 5) | rd;                // faddp Sd, Vn.2S
    };
    auto dup4s = [](unsigned rd, unsigned rn, unsigned idx) {
        return 0x4e000400u | (((idx << 3) | 4u) << 16) | (rn << 5) | rd;
    };
    auto dup2d = [](unsigned rd, unsigned rn, unsigned idx) {
        return 0x4e000400u | (((idx << 4) | 8u) << 16) | (rn << 5) | rd;
    };
    auto fsqrt4s = [](unsigned rd, unsigned rn) { return 0x6ea1f800u | (rn << 5) | rd; };
    auto fsqrt2d = [](unsigned rd, unsigned rn) { return 0x6ee1f800u | (rn << 5) | rd; };
    auto fmul4s_e = [](unsigned rd, unsigned rn, unsigned rm, unsigned idx) {
        const unsigned h = (idx >> 1) & 1u, l = idx & 1u;
        return 0x4f809000u | (l << 21) | (rm << 16) | (h << 11) | (rn << 5) | rd;
    };
    auto fmls4s_e = [](unsigned rd, unsigned rn, unsigned rm, unsigned idx) {
        const unsigned h = (idx >> 1) & 1u, l = idx & 1u;
        return 0x4f805000u | (l << 21) | (rm << 16) | (h << 11) | (rn << 5) | rd;
    };
    auto fadd4s = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x4e20d400u | (rm << 16) | (rn << 5) | rd;
    };
    auto fabs4s = [](unsigned rd, unsigned rn) { return 0x4ea0f800u | (rn << 5) | rd; };
    auto fabs2d = [](unsigned rd, unsigned rn) { return 0x4ee0f800u | (rn << 5) | rd; };

    // Program 1: Embree-style same-depth 4x reuse of v11[0..2] + Cycles-style
    // FADDP.4S + FADDP.2S + DUP + FSQRT (both S and D, lane 0 and non-zero lanes).
    // FABS before DUP+FSQRT guarantees non-negative inputs (except explicit -0.0f)
    // so bit-exact oracle comparison validates exact lane values and FPSR without
    // x64-vs-A64 QNaN sign-bit differences on sqrt(negative).
    const std::vector<std::uint32_t> prog = {
        fadd4s(11, 11, 12),          // single reaching def of v11 at depth 0
        // 4 uses each of v11[2], v11[1], v11[0] -> same-depth >=3 derived hoist!
        fmul4s_e(1, 0, 11, 2),
        fmls4s_e(1, 2, 11, 1),
        fmls4s_e(1, 3, 11, 0),
        fmul4s_e(4, 0, 11, 2),
        fmls4s_e(4, 2, 11, 1),
        fmls4s_e(4, 3, 11, 0),
        fmul4s_e(5, 0, 11, 2),
        fmls4s_e(5, 2, 11, 1),
        fmls4s_e(5, 3, 11, 0),
        fmul4s_e(6, 0, 11, 2),
        fmls4s_e(6, 2, 11, 1),
        fmls4s_e(6, 3, 11, 0),
        // FADDP.4S + FADDP.2S + FABS + DUP.4S[0] + FSQRT.4S (in-place)
        faddp4s(7, 1, 1),
        faddp2s(7, 7),
        fabs4s(7, 7),
        dup4s(7, 7, 0),
        fsqrt4s(7, 7),
        // Non-zero lane DUP + FSQRT (.4S lane 2 and .2D lane 1)
        fabs4s(4, 4),
        dup4s(8, 4, 2),
        fsqrt4s(8, 8),
        fabs2d(5, 5),
        dup2d(9, 5, 1),
        fsqrt2d(9, 9),
        // Explicit -0.0f in lane 0 of v10 -> DUP + FSQRT must preserve -0.0f in all lanes
        dup4s(10, 10, 0),
        fsqrt4s(10, 10),
    };
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };
    static constexpr std::uint32_t kEdge[] = {
        0x3f800000u, 0x40000000u, 0xbf800000u, 0x00000000u,
        0x80000000u, 0x7e800000u, 0xfe800000u, 0x7fc01234u,
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = runner.context(98500 + k);
        // Put -0.0f in v10 lane 0 and non-zero/NaN in upper lanes to verify scalar vsqrtss ignores them.
        const auto m0 = pack4(0x80000000u, 0xbf800000u, 0x7f800001u, 0x00000001u);
        ctx.v[10][0] = m0.first; ctx.v[10][1] = m0.second;
        if (k < 8) {
            // Includes large +/-1e38f pairs to verify FADDP.4S+FADDP.2S raises no
            // spurious overflow FPSR from lane1+lane1!
            const auto p0 = pack4(kEdge[k], kEdge[(k + 5) & 7], kEdge[(k + 6) & 7], kEdge[(k + 1) & 7]);
            ctx.v[0][0] = p0.first;  ctx.v[0][1] = p0.second;
            ctx.v[11][0] = pack4(0x3f000000u, 0xbf000000u, 0x3e800000u, 0x3f800000u).first;
            ctx.v[11][1] = pack4(0x3f000000u, 0xbf000000u, 0x3e800000u, 0x3f800000u).second;
            ctx.v[12][0] = 0; ctx.v[12][1] = 0;
        }
        FX_CHECK(runner.run(prog, ctx, "wave r fp_derived+faddp+dup_fsqrt " + std::to_string(k)));
    }
    // Program 2: negative / NaN / sNaN inputs to DUP + FSQRT produce bit-identical
    // vector lanes and FPSR with fusion (optimize=1) vs unfused (optimize=0).
    const std::vector<std::uint32_t> prog_neg = {
        dup4s(1, 0, 2),
        fsqrt4s(1, 1),
        dup2d(2, 3, 1),
        fsqrt2d(2, 2),
        0xd4200000u,   // BRK #0
    };
    const auto begin = reinterpret_cast<std::uint64_t>(prog_neg.data());
    const auto end = begin + prog_neg.size() * 4;
    const auto stop = begin + (prog_neg.size() - 1) * 4;
    BufferCode neg_code(begin, end);
    const auto run_opt = [&](std::int8_t opt, GuestContext ctx) {
        runner.machine.reset();
        runner.machine.options.optimize = opt;
        ctx.pc = begin;
        const auto res = runner.machine.run(ctx, neg_code, stop);
        FX_CHECK(res.ok);
        return ctx;
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = runner.context(98600 + k);
        const auto p = pack4(kEdge[k], kEdge[(k + 2) & 7], kEdge[(k + 4) & 7], 0x7f800001u);
        ctx.v[0][0] = p.first; ctx.v[0][1] = p.second;
        ctx.v[3][0] = 0xfff0000000000000ULL;
        ctx.v[3][1] = (k & 1) ? 0xbff0000000000000ULL : 0x7ff0000000000001ULL;
        const auto c0 = run_opt(0, ctx);
        const auto c1 = run_opt(1, ctx);
        FX_CHECK_EQ(c1.v[1][0], c0.v[1][0]);
        FX_CHECK_EQ(c1.v[1][1], c0.v[1][1]);
        FX_CHECK_EQ(c1.v[2][0], c0.v[2][0]);
        FX_CHECK_EQ(c1.v[2][1], c0.v[2][1]);
        FX_CHECK_EQ(c1.fpsr, c0.fpsr);
    }
    runner.machine.reset();
    runner.machine.options.optimize = -1;
}

// Wave S: non-adjacent DUP ... FSQRT via vec_broadcast, MOVI/FMOV_vimm + vector
// FADD/FSUB/FMUL/FDIV constant folding, and hoisted FP by-element pin exclusion.
FX_TEST(neon_wave_s_broadcast_fsqrt_and_const_fparith) {
    ensure_registered();
    DiffRunner runner;
    runner.machine.options.optimize = 1;
    // Encodings:
    const auto dup4s = [](unsigned d, unsigned n, unsigned idx) {
        return 0x4e040400u | ((idx & 3u) << 19) | (n << 5) | d;
    };
    const auto dup2d = [](unsigned d, unsigned n, unsigned idx) {
        return 0x4e080400u | ((idx & 1u) << 20) | (n << 5) | d;
    };
    const auto fsqrt4s = [](unsigned d, unsigned n) { return 0x6ea1f800u | (n << 5) | d; };
    const auto fsqrt2d = [](unsigned d, unsigned n) { return 0x6ee1f800u | (n << 5) | d; };
    const auto fabs4s = [](unsigned d, unsigned n) { return 0x4ea0f800u | (n << 5) | d; };
    const auto fabs2d = [](unsigned d, unsigned n) { return 0x4ee0f800u | (n << 5) | d; };
    const auto fadd4s = [](unsigned d, unsigned n, unsigned m) { return 0x4e20d400u | (m << 16) | (n << 5) | d; };
    const auto fsub4s = [](unsigned d, unsigned n, unsigned m) { return 0x4ea0d400u | (m << 16) | (n << 5) | d; };
    const auto fmul4s = [](unsigned d, unsigned n, unsigned m) { return 0x6e20dc00u | (m << 16) | (n << 5) | d; };
    const auto fdiv4s = [](unsigned d, unsigned n, unsigned m) { return 0x6e20fc00u | (m << 16) | (n << 5) | d; };
    const auto fadd2d = [](unsigned d, unsigned n, unsigned m) { return 0x4e60d400u | (m << 16) | (n << 5) | d; };
    const auto fmul2d = [](unsigned d, unsigned n, unsigned m) { return 0x6e60dc00u | (m << 16) | (n << 5) | d; };
    const auto mov16b = [](unsigned d, unsigned n) { return 0x4ea01c00u | (n << 16) | (n << 5) | d; };
    // MOVI Vd.4S, #imm8, LSL #24 -> 0x4f006400 | (abc << 16) | (defgh << 5) | rd
    const auto movi4s_lsl24 = [](unsigned d, unsigned imm8) {
        return 0x4f006400u | (((imm8 >> 5) & 7u) << 16) | ((imm8 & 31u) << 5) | d;
    };
    // FMOV Vd.4S, #imm8 -> 0x4f00f400 | (abc << 16) | (defgh << 5) | rd (0x70 = 1.0f, 0x60 = 0.5f, 0x00 = 2.0f)
    const auto fmov4s = [](unsigned d, unsigned imm8) {
        return 0x4f00f400u | (((imm8 >> 5) & 7u) << 16) | ((imm8 & 31u) << 5) | d;
    };
    // FMOV Vd.2D, #imm8 -> 0x6f00f400 | (abc << 16) | (defgh << 5) | rd (0x70 = 1.0, 0x60 = 0.5)
    const auto fmov2d = [](unsigned d, unsigned imm8) {
        return 0x6f00f400u | (((imm8 >> 5) & 7u) << 16) | ((imm8 & 31u) << 5) | d;
    };

    const std::vector<std::uint32_t> prog = {
        // 1. Non-adjacent DUP.4S + intervening op + FSQRT.4S (both in-place and via MOV alias)
        fabs4s(0, 0),
        dup4s(15, 0, 2),
        fsub4s(14, 1, 2),          // intervening instruction breaks adjacent pair
        fsqrt4s(15, 15),           // must use vec_broadcast scalar vsqrtss + vpbroadcastd
        mov16b(13, 15),            // MOV propagates vec_broadcast
        fsqrt4s(13, 13),           // second broadcast FSQRT
        // 1b. In-place DUP.4S/.2D lane 0 elided before broadcast FSQRT (T4)
        dup4s(15, 15, 0),
        fadd4s(14, 14, 1),         // intervening non-reader
        fsqrt4s(15, 15),
        // 2. Non-adjacent DUP.2D + intervening op + FSQRT.2D
        fabs2d(3, 3),
        dup2d(12, 3, 1),
        fadd2d(11, 4, 5),
        fsqrt2d(12, 12),
        dup2d(12, 12, 0),
        fsqrt2d(12, 12),
        // 3. MOVI + FMUL/FADD/FSUB/FDIV (.4S): 0x3f<<24 = 0x3f000000 = 0.5f, 0x40<<24 = 2.0f
        movi4s_lsl24(6, 0x3fu),    // v6 = {0.5f}
        fmul4s(6, 1, 6),           // rm == rd0, overwrite rd0
        movi4s_lsl24(7, 0x40u),    // v7 = {2.0f}
        fadd4s(8, 7, 2),           // rn == rd0 (commutative swap), v7 dead after (overwritten next)
        movi4s_lsl24(7, 0x3fu),    // v7 = {0.5f}
        fsub4s(7, 8, 7),           // FSUB rm == rd0
        movi4s_lsl24(9, 0x40u),    // v9 = {2.0f}
        fdiv4s(9, 7, 9),           // FDIV rm == rd0
        // 4. FMOV_vimm + FMUL/FADD/FSUB/FDIV (.4S and .2D)
        fmov4s(10, 0x70u),         // v10 = {1.0f}
        fadd4s(10, 10, 9),         // commutative rn == rd0
        fmov4s(10, 0x60u),         // v10 = {0.5f}
        fdiv4s(10, 1, 10),         // non-commutative rm == rd0
        fmov2d(16, 0x70u),         // v16 = {1.0}
        fmul2d(16, 4, 16),         // .2D FMUL
        fmov2d(17, 0x60u),         // v17 = {0.5}
        fadd2d(17, 17, 16),        // .2D FADD commutative
        // 5. MOVI + 128-bit bitwise AND/BIC/ORR/ORN/EOR (.16B)
        movi4s_lsl24(18, 0x80u),                                         // v18 = sign-bit mask
        0x6e201c00u | (18u << 16) | (1u << 5) | 18u,                     // EOR v18.16B, v1.16B, v18.16B
        movi4s_lsl24(19, 0x7fu),                                         // v19 = 0x7f000000
        0x4e201c00u | (2u << 16) | (19u << 5) | 19u,                     // AND v19.16B, v19.16B, v2.16B (rn==rd0)
        movi4s_lsl24(20, 0x80u),                                         // v20 = 0x80000000
        0x4e601c00u | (20u << 16) | (1u << 5) | 20u,                     // BIC v20.16B, v1.16B, v20.16B (rm==rd0)
        movi4s_lsl24(21, 0x55u),                                         // v21 = 0x55000000
        0x4e601c00u | (2u << 16) | (21u << 5) | 21u,                     // BIC v21.16B, v21.16B, v2.16B (rn==rd0)
        movi4s_lsl24(22, 0x3fu),                                         // v22 = 0x3f000000
        0x4ea01c00u | (22u << 16) | (1u << 5) | 22u,                     // ORR v22.16B, v1.16B, v22.16B
        movi4s_lsl24(23, 0x80u),                                         // v23 = 0x80000000
        0x4ee01c00u | (23u << 16) | (2u << 5) | 23u,                     // ORN v23.16B, v2.16B, v23.16B
    };
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };
    static constexpr std::uint32_t kVals[] = {
        0x3f800000u, 0x40400000u, 0xbf000000u, 0x00000000u,
        0x80000000u, 0x41200000u, 0xc0800000u, 0x3dcccccdu,
    };
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = runner.context(98700 + k);
        const auto p0 = pack4(kVals[k & 7], kVals[(k + 1) & 7], kVals[(k + 2) & 7], kVals[(k + 3) & 7]);
        const auto p1 = pack4(kVals[(k + 4) & 7], kVals[(k + 5) & 7], kVals[(k + 6) & 7], kVals[(k + 7) & 7]);
        ctx.v[0][0] = p0.first; ctx.v[0][1] = p0.second;
        ctx.v[1][0] = p1.first; ctx.v[1][1] = p1.second;
        ctx.v[2][0] = p0.second; ctx.v[2][1] = p1.first;
        ctx.v[3][0] = 0x4010000000000000ULL;
        ctx.v[3][1] = (k & 1) ? 0x8000000000000000ULL : 0x4022000000000000ULL;
        ctx.v[4][0] = 0x3ff8000000000000ULL; ctx.v[4][1] = 0xc004000000000000ULL;
        ctx.v[5][0] = 0x4000000000000000ULL; ctx.v[5][1] = 0x3fe0000000000000ULL;
        FX_CHECK(runner.run(prog, ctx, "wave s broadcast_fsqrt+const_fparith " + std::to_string(k)));
    }
    runner.machine.reset();
    runner.machine.options.optimize = -1;
}

// Region-level deferred minmax stubs (scalar/vector minmax_exact_deferred,
// emit_minmax_const, emit_minmax_chain) must never raise FPSR.IOC on quiet NaN,
// while still raising FPSR.IOC on signaling NaN.
FX_TEST(fp_region_minmax_qnan_no_spurious_ioc) {
    ensure_registered();
    DiffRunner runner;
    runner.check_relocatable = false;
    constexpr std::uint32_t kMsrFpsrXzr = 0xd51b443fu;   // msr fpsr, xzr
    constexpr std::uint32_t kMrsX0Fpsr = 0xd53b4420u;    // mrs x0, fpsr
    const auto run_check = [&](const std::vector<std::uint32_t>& body, GuestContext ctx,
                               std::uint64_t want_ioc, const char* label) {
        std::vector<std::uint32_t> prog;
        prog.push_back(kMsrFpsrXzr);
        prog.insert(prog.end(), body.begin(), body.end());
        prog.push_back(kMrsX0Fpsr);
        for (const int opt : {0, 1}) {
            runner.machine.options.optimize = static_cast<std::int8_t>(opt);
            FX_CHECK(runner.run(prog, ctx, label));
            FX_CHECK_EQ(runner.actual.x[0] & 1u, want_ioc);
        }
    };
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };

    // 1. Scalar FMAXNM/FMINNM/FMAX/FMIN (S and D, distinct and aliasing rd==rn).
    for (const std::uint32_t insn : {
             0x1e226823u, 0x1e227823u, 0x1e224823u, 0x1e225823u,   // s3 = op(s1, s2)
             0x1e226821u, 0x1e227821u,                             // s1 = op(s1, s2) alias
             0x1e626823u, 0x1e627823u, 0x1e624823u, 0x1e625823u,   // d3 = op(d1, d2)
             0x1e626821u, 0x1e627821u,                             // d1 = op(d1, d2) alias
         }) {
        const bool dbl = (insn & (1u << 22)) != 0;
        const std::uint64_t one = dbl ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const std::uint64_t qnan = dbl ? 0x7ff8000000000001ULL : 0x7fc00001ULL;
        const std::uint64_t snan = dbl ? 0x7ff0000000000001ULL : 0x7fa00001ULL;
        for (const auto [a, b, ioc] : {std::tuple{qnan, one, 0ULL}, std::tuple{one, qnan, 0ULL},
                                       std::tuple{qnan, qnan, 0ULL}, std::tuple{snan, one, 1ULL},
                                       std::tuple{one, snan, 1ULL}}) {
            auto ctx = runner.context(99100);
            ctx.v[1][0] = a; ctx.v[1][1] = 0;
            ctx.v[2][0] = b; ctx.v[2][1] = 0;
            run_check({insn}, ctx, ioc, "scalar minmax deferred ioc");
        }
    }

    // 2. Scalar constant-operand FMAX/FMIN/FMAXNM/FMINNM with quiet-proven x
    //    (emit_minmax_const Match::scalar_quiet_nan): qNaN must keep FPSR.IOC == 0.
    //    fadd s1, s1, s4 sets vec_fp_quiet(1) while preserving qNaN; fmov s2, #1.0 (0x1e2e1002)
    //    or fmov s2, wzr (0x1e2703e2, +0.0) provides the known constant.
    for (const std::uint32_t load_c : {0x1e2e1002u, 0x1e2703e2u}) {
        for (const std::uint32_t op : {0x1e226823u, 0x1e227823u, 0x1e224823u, 0x1e225823u,
                                       0x1e226821u, 0x1e227821u}) {
            auto ctx = runner.context(99150);
            ctx.v[1][0] = 0x7fc00001ULL; ctx.v[1][1] = 0;
            ctx.v[4][0] = 0x00000000ULL; ctx.v[4][1] = 0;
            run_check({0x1e242821u, load_c, op}, ctx, 0u, "scalar const quiet minmax qnan no ioc");
        }
    }

    // 3. Vector .4S/.2D single deferred + const deferred_single + 2-op chain + const-start chain.
    const std::vector<std::uint32_t> vec_single{0x4e22c423u};                  // fmaxnm v3.4s, v1.4s, v2.4s
    const std::vector<std::uint32_t> vec_const{0x4f03f610u, 0x4eb0c423u};      // fmov v16.4s, #1.0; fminnm v3.4s, v1.4s, v16.4s
    const std::vector<std::uint32_t> vec_chain{0x4e22c423u, 0x4ea2f464u};      // fmaxnm v3.4s, v1, v2; fmin v4.4s, v3, v2
    const std::vector<std::uint32_t> vec_const_chain{
        0x4f03f610u, 0x4e30c423u,   // fmov v16.4s, #1.0; fmaxnm v3.4s, v1.4s, v16.4s
        0x4f00f411u, 0x4eb1c464u,   // fmov v17.4s, #2.0; fminnm v4.4s, v3.4s, v17.4s
    };
    for (const auto& prog : {vec_single, vec_const, vec_chain, vec_const_chain}) {
        auto ctx_q = runner.context(99200);
        const auto pq1 = pack4(0x7fc00001u, 0x40000000u, 0x80000000u, 0x3f800000u);
        const auto pq2 = pack4(0x3f800000u, 0x7fc00002u, 0x00000000u, 0xbf800000u);
        ctx_q.v[1][0] = pq1.first; ctx_q.v[1][1] = pq1.second;
        ctx_q.v[2][0] = pq2.first; ctx_q.v[2][1] = pq2.second;
        run_check(prog, ctx_q, 0u, "vector minmax qnan no ioc");

        auto ctx_s = ctx_q;
        const auto ps1 = pack4(0x7fa00001u, 0x40000000u, 0x80000000u, 0x3f800000u);
        ctx_s.v[1][0] = ps1.first; ctx_s.v[1][1] = ps1.second;
        run_check(prog, ctx_s, 1u, "vector minmax snan sets ioc");
    }
    runner.machine.reset();
    runner.machine.options.optimize = -1;
}

// TRANSMUTE_FX_FP=tinybefore through the region emitter: FMUL, FDIV, FMLA and
// FCVT S<-D on operands whose results lie within a few ulps of +-min_normal,
// once between CMP and B.NE (host flags live: MOVMSKPS/JRCXZ, flags kept) and
// once with dead flags (PTEST/JCC). FPSR (MRS x28), the result registers and
// NZCV against the oracle (round to nearest; the other modes are covered by
// fp_tiny_before_rounding_exact_flags).
FX_TEST(fp_region_tiny_before_rounding_flags) {
    ensure_registered();
    // live: msr fpsr, xzr; cmp x0, x1; fmul s2, s0, s1; fdiv d6, d4, d5; fmla v7.4s, v0.4s, v1.4s;
    //       fcvt s8, d9; b.ne +2; movz x3, #1; mrs x28, fpsr
    // dead: the same without cmp / b.ne / movz
    const std::vector<std::uint32_t> live{0xd51b443fu, 0xeb01001fu, 0x1e210802u, 0x1e651886u, 0x4e21cc07u,
                                          0x1e624128u, b_cond(kNe, 2), movz_x(3, 1), 0xd53b443cu};
    const std::vector<std::uint32_t> dead{0xd51b443fu, 0x1e210802u, 0x1e651886u, 0x4e21cc07u, 0x1e624128u,
                                          0xd53b443cu};
    fp_set_knobs_for_testing(64);   // fpx::fp_tiny_before
    DiffRunner runner;
    runner.check_relocatable = false;
    coretest::Rng rng(20261110);
    const auto scaled = [&](int lo, int hi) {
        const double m = 1.0 + static_cast<double>(rng.next() >> 11) * 0x1p-53;
        return (rng.next() & 1 ? -1.0 : 1.0) * std::ldexp(m, lo + static_cast<int>(rng.next() % static_cast<unsigned>(hi - lo + 1)));
    };
    const auto nudge32 = [&](float x) {
        for (int k = static_cast<int>(rng.next() % 7) - 3; k != 0; k += k > 0 ? -1 : 1)
            x = std::nextafterf(x, k > 0 ? HUGE_VALF : -HUGE_VALF);
        return x;
    };
    const auto nudge64 = [&](double x) {
        for (int k = static_cast<int>(rng.next() % 7) - 3; k != 0; k += k > 0 ? -1 : 1)
            x = std::nextafter(x, k > 0 ? HUGE_VAL : -HUGE_VAL);
        return x;
    };
    const auto b32 = [](float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return static_cast<std::uint64_t>(u); };
    const auto b64 = [](double d) { std::uint64_t u; std::memcpy(&u, &d, 8); return u; };
    unsigned runs = 0, ufc = 0;
    for (const int optimize : {1, 0}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(optimize);
        for (unsigned k = 0; k < 96; ++k) {
            auto ctx = runner.context(91000 + k);
            ctx.fpcr = 0;
            ctx.fpsr = 0;
            ctx.x[0] = k & 1;
            ctx.x[1] = (k >> 3) & 1;
            // s0 * s1 and the four lanes of v0 * v1 near single min_normal.
            for (unsigned lane = 0; lane < 4; ++lane) {
                const float x = static_cast<float>(scaled(-20, 20));
                const float y = nudge32(static_cast<float>(0x1p-126 / x));
                const unsigned shift = (lane & 1) * 32;
                ctx.v[0][lane / 2] = (ctx.v[0][lane / 2] & ~(0xffffffffull << shift)) | b32(x) << shift;
                ctx.v[1][lane / 2] = (ctx.v[1][lane / 2] & ~(0xffffffffull << shift)) | b32(rng.next() & 1 ? y : -y) << shift;
                const float acc = static_cast<float>(std::ldexp(scaled(0, 0), -149 + static_cast<int>(rng.next() % 24)));
                ctx.v[7][lane / 2] = (ctx.v[7][lane / 2] & ~(0xffffffffull << shift)) | b32(acc) << shift;
            }
            // d4 / d5 near double min_normal; d9 near single min_normal.
            const double y = scaled(-20, 20);
            ctx.v[5][0] = b64(y);
            ctx.v[4][0] = b64((rng.next() & 1 ? 1.0 : -1.0) * nudge64(0x1p-1022 * std::fabs(y)));
            ctx.v[9][0] = b64(0x1p-126 * (1.0 + (static_cast<double>(rng.next() >> 11) * 0x1p-52 - 1.0) * 0x1p-20));
            for (const auto* w : {&live, &dead}) {
                runner.report = false;
                runner.last = {};
                const bool equal = runner.run(*w, ctx, "");
                runner.report = true;
                const bool same = equal && runner.last.ok && std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0;
                if (!same) {
                    runner.run(*w, ctx, w == &live ? "tinybefore, flags live" : "tinybefore, flags dead");
                    FX_CHECK(std::memcmp(runner.expected.v, runner.actual.v, sizeof runner.expected.v) == 0);
                    runner.machine.options.optimize = -1;
                    fp_set_knobs_for_testing(-1);
                    return;
                }
                if (runner.expected.x[28] & 8) ++ufc;
                ++runs;
            }
        }
    }
    runner.machine.options.optimize = -1;
    fp_set_knobs_for_testing(-1);
    std::printf("    %u runs match the oracle (FPSR, results, NZCV); UFC set in %u\n", runs, ufc);
    FX_CHECK(ufc > 0);
}

// Wave U3 + U4:
// 1. U3: vec_fp_non_nan (SCVTF/UCVTF + FMAXNM/FMINNM clamp chains) -> 1-insn
//    constant vmax/vmin with exact signed-zero and zero spurious FPSR.IOC.
// 2. U4: Transitive vec_sz_dead_after across FMIN/FMAX/FNEG/MOV -> FCMGE
//    (Embree BVH8 split minmax chain + standalone vector minmax + live control).
FX_TEST(fp_region_wave_u_non_nan_and_sz_prop) {
    ensure_registered();
    DiffRunner runner;
    runner.check_relocatable = false;
    constexpr std::uint32_t kMsrFpsrXzr = 0xd51b443fu;
    constexpr std::uint32_t kMrsX0Fpsr = 0xd53b4420u;
    const auto pack4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return std::pair<std::uint64_t, std::uint64_t>{
            static_cast<std::uint64_t>(a) | (static_cast<std::uint64_t>(b) << 32),
            static_cast<std::uint64_t>(c) | (static_cast<std::uint64_t>(d) << 32),
        };
    };

    // 1. U3a: SCVTF/UCVTF (scalar S/D + vector .4S/.2D) -> constant FMAX/FMIN/FMAXNM/FMINNM
    //    against +0.0, -0.0, 1.0 in both operand orders (must be bit-exact on +-0 and IOC==0).
    const std::vector<std::uint32_t> u3_scvtf = {
        kMsrFpsrXzr,
        0x1e220021u,   // scvtf s1, w1            (non_nan32 & non_nan64)
        0x1e214022u,   // fneg  s2, s1            (preserves non_nan; yields -0.0 when w1==0!)
        0x1e2703e3u,   // fmov  s3, wzr           (+0.0)
        0x1e214064u,   // fneg  s4, s3            (-0.0)
        0x1e2e1005u,   // fmov  s5, #1.0
        0x1e234846u,   // fmax  s6, s2, s3        (max(-0,+0) = +0!)
        0x1e245827u,   // fmin  s7, s1, s4        (min(+0,-0) = -0!)
        0x1e244848u,   // fmax  s8, s2, s4        (c_second=false: max(-0,-0) = -0; max(+0,-0) = +0!)
        0x1e235829u,   // fmin  s9, s1, s3        (c_second=false: min(+0,+0) = +0; min(-0,+0) = -0!)
        0x1e25682au,   // fmaxnm s10, s1, s5
        0x1e2178abu,   // fminnm s11, s5, s1      (constant in rn!)
        0x9e63004cu,   // ucvtf d12, x2           (non_nan64)
        0x9e6703edu,   // fmov  d13, xzr          (+0.0)
        0x1e6141aeu,   // fneg  d14, d13          (-0.0)
        0x1e6e598fu,   // fmin  d15, d12, d14     (min(+0,-0) = -0)
        0x1e6d5990u,   // fmin  d16, d12, d13     (c_second=false)
        0x4e21d811u,   // scvtf v17.4s, v0.4s     (vector non_nan32)
        0x6ea0f932u,   // fneg  v18.4s, v17.4s    (vector -0.0 when lane==0!)
        0x4f000413u,   // movi  v19.4s, #0        (+0.0)
        0x6ea0fa74u,   // fneg  v20.4s, v19.4s    (-0.0)
        0x4e33f655u,   // fmax  v21.4s, v18.4s, v19.4s (max(-0,+0) = +0)
        0x4eb4f636u,   // fmin  v22.4s, v17.4s, v20.4s (min(+0,-0) = -0)
        0x4e34f637u,   // fmax  v23.4s, v17.4s, v20.4s (c_second=false: max(+0,-0) = +0)
        0x4eb3f658u,   // fmin  v24.4s, v18.4s, v19.4s (c_second=false: min(-0,+0) = -0)
        kMrsX0Fpsr,
    };
    for (const int opt : {0, 1}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(opt);
        for (const std::int32_t iv : {0, 1, -1, 5, -5}) {
            auto ctx = runner.context(99400 + static_cast<unsigned>(iv + 10));
            ctx.x[1] = static_cast<std::uint32_t>(iv);
            ctx.x[2] = static_cast<std::uint64_t>(iv < 0 ? 0 : iv);
            const auto p0 = pack4(0u, static_cast<std::uint32_t>(iv), static_cast<std::uint32_t>(-iv), 0xffffffffu);
            ctx.v[0][0] = p0.first; ctx.v[0][1] = p0.second;
            FX_CHECK(runner.run(u3_scvtf, ctx, "wave u3 scvtf const minmax"));
            FX_CHECK_EQ(runner.actual.x[0] & 1u, 0u);
        }
    }

    // 2. U3b: Clamp chain `FADD (quiet) -> FMAXNM(x, +0.0) [now non_nan!] -> FMINNM(y, 1.0)`
    //    (scalar and vector): qNaN yields 0.0 with IOC==0; sNaN sets IOC==1!
    const std::vector<std::uint32_t> u3_clamp = {
        kMsrFpsrXzr,
        0x1e222821u,   // fadd   s1, s1, s2       (quiet32)
        0x1e2703e3u,   // fmov   s3, wzr          (+0.0)
        0x1e2e1004u,   // fmov   s4, #1.0
        0x1e236825u,   // fmaxnm s5, s1, s3       (quiet + non_nan -> non_nan32!)
        0x1e2478a6u,   // fminnm s6, s5, s4       (one_insn vminss!)
        0x4e22d427u,   // fadd   v7.4s, v1.4s, v2.4s (quiet32)
        0x4f000408u,   // movi   v8.4s, #0
        0x4f03f609u,   // fmov   v9.4s, #1.0
        0x4e28c4e5u,   // fmaxnm v5.4s, v7.4s, v8.4s  (non_nan32!)
        0x4ea9c4aau,   // fminnm v10.4s, v5.4s, v9.4s (one_insn vminps!)
        kMrsX0Fpsr,
    };
    for (const int opt : {0, 1}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(opt);
        for (const auto [v1_lane0, want_ioc] :
             {std::pair{0x7fc00001u, 0u}, std::pair{0x7fa00001u, 1u}, std::pair{0x80000000u, 0u},
              std::pair{0xbf800000u, 0u}, std::pair{0x3f000000u, 0u}, std::pair{0x40400000u, 0u}}) {
            auto ctx = runner.context(99450);
            const auto p1 = pack4(v1_lane0, 0x80000000u, 0x3f000000u, 0x40000000u);
            const auto p2 = pack4(0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u);
            ctx.v[1][0] = p1.first; ctx.v[1][1] = p1.second;
            ctx.v[2][0] = p2.first; ctx.v[2][1] = p2.second;
            FX_CHECK(runner.run(u3_clamp, ctx, "wave u3 clamp chain"));
            FX_CHECK_EQ(runner.actual.x[0] & 1u, want_ioc);
        }
    }

    // 3. U4: Transitive vec_sz_dead_after through FMIN -> FNEG -> FMAX -> FCMGE
    //    plus standalone FMIN -> FMIN -> FCMGE (both sz_dead AND live signed-zero control).
    const std::vector<std::uint32_t> u4_sz_prop = {
        kMsrFpsrXzr,
        // Standalone FMIN (v8) -> FNEG (v9, killing v8) -> FMAX (v9) -> FCMGE (v9, killing v9):
        0x4ea2f428u,   // fmin  v8.4s, v1.4s, v2.4s
        0x6ea0f909u,   // fneg  v9.4s, v8.4s
        0x4f000408u,   // movi  v8.4s, #0          (kills v8 before FCMGE!)
        0x4e23f529u,   // fmax  v9.4s, v9.4s, v3.4s
        0x6e24e529u,   // fcmge v9.4s, v9.4s, v4.4s (sz-insensitive, overwrites v9!)
        // Control: v10 escapes alive (must keep exact -0.0 vs +0.0!)
        0x4ea2f42au,   // fmin  v10.4s, v1.4s, v2.4s
        0x4e22f42bu,   // fmax  v11.4s, v1.4s, v2.4s
        kMrsX0Fpsr,
    };
    for (const int opt : {0, 1}) {
        runner.machine.options.optimize = static_cast<std::int8_t>(opt);
        for (unsigned k = 0; k < 6; ++k) {
            auto ctx = runner.context(99500 + k);
            const std::uint32_t z0 = (k & 1) ? 0x00000000u : 0x80000000u;
            const std::uint32_t z1 = (k & 1) ? 0x80000000u : 0x00000000u;
            const std::uint32_t v3 = (k == 4) ? 0x7fc00001u : (k == 5) ? 0x7fa00001u : 0xbf000000u;
            const auto p1 = pack4(z0, z1, 0x3f800000u, 0xbf800000u);
            const auto p2 = pack4(z1, z0, 0x00000000u, 0x80000000u);
            const auto p3 = pack4(v3, 0x00000000u, 0x80000000u, 0x3f000000u);
            const auto p4 = pack4(0x00000000u, 0x80000000u, 0x3f800000u, 0x00000000u);
            ctx.v[1][0] = p1.first; ctx.v[1][1] = p1.second;
            ctx.v[2][0] = p2.first; ctx.v[2][1] = p2.second;
            ctx.v[3][0] = p3.first; ctx.v[3][1] = p3.second;
            ctx.v[4][0] = p4.first; ctx.v[4][1] = p4.second;
            FX_CHECK(runner.run(u4_sz_prop, ctx, "wave u4 sz_dead propagation " + std::to_string(k)));
        }
    }
    runner.machine.reset();
    runner.machine.options.optimize = -1;
}
