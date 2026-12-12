// NEON fusions (owner: neon): SIMD mask reductions and long-multiply pairs.
// Mask reductions: Embree and similar code turns a vector
// compare into a lane bit mask with
//   AND  Vd.16B, Vn.16B, Vm.16B      (Vm = {1,1,1,1})   or   USHR Vd.4S, Vn.4S, #31
//   USHL Vd.4S, Vd.4S, Vs.4S         (Vs = {0,1,2,3})
//   ADDV Sd, Vd.4S
//   [FMOV Wt, Sd]
// which x64 does with MOVMSKPS. Every intermediate write goes to Vd, so only
// the ADDV result (a scalar: Vd's other bits zero) and Wt are live after the
// span. The compare itself is not part of the span: its NaN and FPSR
// behaviour is the fp family's, unchanged.
//
// The short form needs Vs == {0,1,2,3} (and Vm == {1,1,1,1} for AND). The
// register values are never inferred from register numbers or addresses:
//  * EmitContext::vec_fact exact: the only reaching definition proves them
//    (MOVI for Vm); no check.
//  * flag: the only reaching definition is a 128-bit load (Embree loads Vs
//    once from .rdata); FamilyFacts::check ran right after it, so a test of
//    one flag selects the short form or the exact general path.
//  * otherwise both values are compared inline (the first lowering).
// The general path computes AND/USHR, USHL (signed low-byte counts: negative
// shifts right, magnitudes >= 32 give zero) and the wrapping ADDV exactly.
// If Vn holds lane masks (its only reaching definition is a vector compare),
// AND 1 keeps each lane's sign bit and MOVMSKPS reads Vn directly.
// The shorter AND {1,2,4,8}, ADDV form needs no USHL. Only use it when
// Vn is proven to contain lane masks and the weights are proven or guarded.
//
// TRANSMUTE_FX_NEON=nomaskfusion keeps the instructions separate;
// TRANSMUTE_FX_CORE=nofacts disables the weighted form and compares
// the shifted form's operands inline.
#include "fx/translator/emit_neon_internal.hpp"

#include <cstdlib>
#include <string>

namespace transmute::fx::neon {

namespace {

using Value = EmitContext::VecValue;
constexpr Value kLaneIndex{0x0000000100000000ull, 0x0000000300000002ull};
constexpr Value kOnes32{0x0000000100000001ull, 0x0000000100000001ull};
constexpr Value kWeights{0x0000000200000001ull, 0x0000000800000004ull};

struct MaskIdiom {
    bool weighted{};             // AND with {1,2,4,8}, no USHL
    bool ushr{};                 // USHR #31 form (else AND)
    unsigned rd{}, rn{}, rm{}, shifts{};
    bool extract{};              // FMOV Wt, Sd follows
    unsigned wt{};
};

bool match_mask_idiom(std::span<const std::uint32_t> words, MaskIdiom& m) {
    if (words.size() < 3) return false;
    const auto w0 = words[0], w1 = words[1], w2 = words[2];
    if ((w0 & 0xffe0fc00u) == 0x4e201c00u) {        // AND Vd.16B, Vn.16B, Vm.16B
        m.ushr = false;
        m.rm = (w0 >> 16) & 31u;
    } else if ((w0 & 0xfffffc00u) == 0x6f210400u) { // USHR Vd.4S, Vn.4S, #31
        m.ushr = true;
    } else {
        return false;
    }
    m.rd = w0 & 31u;
    m.rn = (w0 >> 5) & 31u;
    if (!m.ushr && (w1 & 0xfffffc00u) == 0x4eb1b800u && (w1 & 31u) == m.rd && ((w1 >> 5) & 31u) == m.rd &&
        (w2 & 0xfffffc00u) == 0x1e260000u && ((w2 >> 5) & 31u) == m.rd) {
        m.weighted = m.extract = true;
        m.wt = w2 & 31u;
        return true;
    }
    if ((w1 & 0xffe0fc00u) != 0x6ea04400u ||        // USHL Vd.4S, Vd.4S, Vs.4S
        (w2 & 0xfffffc00u) != 0x4eb1b800u)          // ADDV Sd, Vd.4S
        return false;
    m.shifts = (w1 >> 16) & 31u;
    // Every write is to Vd, and the shift counts are not the first write's.
    if ((w1 & 31u) != m.rd || ((w1 >> 5) & 31u) != m.rd || (w2 & 31u) != m.rd || ((w2 >> 5) & 31u) != m.rd ||
        m.shifts == m.rd)
        return false;
    m.extract = words.size() >= 4 && (words[3] & 0xfffffc00u) == 0x1e260000u && ((words[3] >> 5) & 31u) == m.rd;
    m.wt = m.extract ? (words[3] & 31u) : 0u;
    return true;
}

// FCMxx / FACxx / CMxx (register and zero forms) with 32- or 64-bit lanes,
// plus SSHR .4S/.2S #31 and SSHR .2D #63 (sign-bit splat to all ones/zeros):
// each 32-bit lane of the result is all ones or all zeros.
bool is_lane_mask_compare(std::uint32_t w) {
    static constexpr std::uint32_t kThree[] = {   // mask 0xffa0fc00 (bit 22: S/D)
        0x4e20e400u, 0x6e20e400u, 0x6ea0e400u, 0x6e20ec00u, 0x6ea0ec00u,   // FCMEQ FCMGE FCMGT FACGE FACGT
        0x4ea03400u, 0x4ea03c00u, 0x6ea03400u, 0x6ea03c00u, 0x6ea08c00u, 0x4ea08c00u,   // CMGT CMGE CMHI CMHS CMEQ CMTST
    };
    static constexpr std::uint32_t kZero[] = {    // mask 0xffbffc00 (bit 22: S/D)
        0x4ea0c800u, 0x6ea0c800u, 0x4ea0d800u, 0x6ea0d800u, 0x4ea0e800u,   // FCMGT FCMGE FCMEQ FCMLE FCMLT #0
        0x4ea08800u, 0x6ea08800u, 0x4ea09800u, 0x6ea09800u, 0x4ea0a800u,   // CMGT CMGE CMEQ CMLE CMLT #0
    };
    for (const auto e : kThree)
        if ((w & 0xffa0fc00u) == e) return true;
    for (const auto e : kZero)
        if ((w & 0xffbffc00u) == e) return true;
    if ((w & 0xbffffc00u) == 0x0f210400u) return true;   // SSHR Vd.4S/.2S, Vn, #31 (upper 64 zero for 2S)
    if ((w & 0xfffffc00u) == 0x4f410400u) return true;   // SSHR Vd.2D, Vn.2D, #63
    return false;
}

// LDR Q (unsigned offset, unscaled, pre/post-index, register offset,
// literal) and LDP/LDNP Q: a full 128-bit load into V`vec`.
bool is_q_load(std::uint32_t w, unsigned vec) {
    const unsigned rt = w & 31u, rt2 = (w >> 10) & 31u;
    if ((w & 0xffc00000u) == 0x3dc00000u) return rt == vec;                       // LDR Q, [Xn, #uimm]
    if ((w & 0xffe00000u) == 0x3cc00000u && ((w >> 10) & 3u) != 2u) return rt == vec;   // LDUR / post / pre
    if ((w & 0xffe00c00u) == 0x3ce00800u) return rt == vec;                       // LDR Q, [Xn, Xm{, ext}]
    if ((w & 0xff000000u) == 0x9c000000u) return rt == vec;                       // LDR Q, literal
    if ((w & 0xffc00000u) == 0xad400000u || (w & 0xffc00000u) == 0xacc00000u ||   // LDP Q offset / post
        (w & 0xffc00000u) == 0xadc00000u || (w & 0xffc00000u) == 0xac400000u)     // LDP Q pre / LDNP Q
        return rt != rt2 && (rt == vec || rt2 == vec);
    return false;
}

// MOVI / MVNI (not the ORR/BIC forms, not FMOV): the written constant.
bool modified_immediate_value(std::uint32_t w, Value& value) {
    if ((w & 0x9ff80400u) != 0x0f000400u || bit(w, 11)) return false;
    const bool q = bit(w, 30), opb = bit(w, 29);
    const unsigned cmode = bits(w, 15, 12);
    if (cmode == 0xf) return false;
    const std::uint64_t imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5);
    std::uint64_t imm64 = 0;
    bool invert = false;
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3:
        if (cmode & 1) return false;   // ORR / BIC
        imm64 = rep32(static_cast<std::uint32_t>(imm8 << (8 * (cmode >> 1))));
        invert = opb;
        break;
    case 4: case 5:
        if (cmode & 1) return false;
        imm64 = rep16(static_cast<std::uint16_t>(imm8 << (8 * ((cmode >> 1) & 1))));
        invert = opb;
        break;
    case 6:
        imm64 = rep32(cmode & 1 ? static_cast<std::uint32_t>((imm8 << 16) | 0xffff)
                                : static_cast<std::uint32_t>((imm8 << 8) | 0xff));
        invert = opb;
        break;
    default:   // cmode 1110
        if (!opb) {
            imm64 = rep8(static_cast<std::uint8_t>(imm8));
        } else {
            for (unsigned i = 0; i < 8; ++i)
                if (imm8 & (1ULL << i)) imm64 |= 0xffULL << (8 * i);
        }
        break;
    }
    const auto v = invert ? ~imm64 : imm64;
    value = {v, q ? v : 0};
    return true;
}

// t = (src == value) per 32-bit lane (all ones / zeros), src in a register or memory.
void lanes_equal(V& v, Xmm t, const Src& src, const Value& value) {
    if (!src.is_mem) {
        v.op(op::pcmpeqd, t, src.reg, v.k(Const128{value.lo, value.hi}));
        return;
    }
    v.a.movdqa(t, v.k(Const128{value.lo, value.hi}));
    v.op(op::pcmpeqd, t, t, src.mem);
}

} // namespace

namespace {

bool is_smull_smlal_h_elem(std::uint32_t w, bool accumulate) {
    return (w & 0xbfc0f400u) == (accumulate ? 0x0f402000u : 0x0f40a000u);
}

unsigned h_element_index(std::uint32_t w) { return (bits(w, 11, 11) << 2) | (bits(w, 21, 21) << 1) | bits(w, 20, 20); }

// SMULL|SMLAL + SMLAL by element into one accumulator (emit_mull_pair below).
struct MullPair {
    unsigned rd, ra, rb, rm, i, j;
    bool q, acc;
};

bool match_mull_pair(std::span<const std::uint32_t> words, MullPair& p) {
    if (words.size() < 2 || !neon_on(neon_no_mull_pair)) return false;
    const auto w0 = words[0], w1 = words[1];
    p.acc = is_smull_smlal_h_elem(w0, true);
    if (!p.acc && !is_smull_smlal_h_elem(w0, false)) return false;
    if (!is_smull_smlal_h_elem(w1, true)) return false;
    p.rd = w0 & 31u;
    p.ra = (w0 >> 5) & 31u;
    p.rm = (w0 >> 16) & 15u;
    p.rb = (w1 >> 5) & 31u;
    p.q = bit(w0, 30);
    p.i = h_element_index(w0);
    p.j = h_element_index(w1);
    return bit(w1, 30) == p.q && (w1 & 31u) == p.rd && ((w1 >> 16) & 15u) == p.rm && p.rb != p.rd && p.rm != p.rd;
}

} // namespace

// Tier 2: by-element multiplies read their broadcast element precomputed after
// Vm's definitions (EmitContext::vec_derived) instead of shuffling it out each
// time (8-tap filters keep the taps in one register across the loop). Kinds:
// 16 + i = halfword i in every lane (MUL/MLA/MLS .4H/.8H), 24 + k = word k in
// every lane (MUL/MLA/MLS .2S/.4S; halfwords 2k, 2k+1 for SMULL/SMLAL/SMLSL by
// an even element and the long-multiply pairs). TRANSMUTE_FX_NEON=noelemderived.
unsigned element_derived_kind(std::uint32_t w) {
    if ((w & 0x9f000400u) != 0x0f000000u || !neon_on(neon_no_elem_derived)) return 0;   // vector x indexed element
    const bool u = bit(w, 29);
    const unsigned size = bits(w, 23, 22), opc = bits(w, 15, 12);
    const bool mul = (opc == 0x8 && !u) || ((opc == 0x0 || opc == 0x4) && u);
    if (mul && size == 1) return 16 + h_element_index(w);
    if (mul && size == 2) return 24 + ((bits(w, 11, 11) << 1) | bits(w, 21, 21));
    const bool smull = !u && (opc == 0xa || opc == 0x2 || opc == 0x6) && size == 1;
    if (smull && neon_on(neon_old_mull_elem) && (h_element_index(w) & 1u) == 0) return 24 + h_element_index(w) / 2;
    return 0;
}

// Tier 2: widening ops on bytes (three different, size 0: [SU]ADDL/SUBL,
// [SU]ADDW/SUBW, [SU]MULL/MLAL/MLSL, low or high halves) read a source widened
// after its definitions (blend masks set once per row or block): kind 40 +
// 2 * signed + high. `which`: 0 = Vn, 1 = Vm; 0 if that source is not widened.
// TRANSMUTE_FX_NEON=nowidenderived.
unsigned widen_derived_kind(std::uint32_t w, unsigned which) {
    if ((w & 0x9f200c00u) != 0x0e200000u || bits(w, 23, 22) != 0 || !neon_on(neon_no_widen_derived)) return 0;
    const unsigned opc = bits(w, 15, 12);
    const bool both = opc == 0x0 || opc == 0x2 || opc == 0x8 || opc == 0xa || opc == 0xc;
    const bool m_only = opc == 0x1 || opc == 0x3;
    if (!(both || (m_only && which == 1))) return 0;
    return 40 + (bit(w, 29) ? 0u : 2u) + (bit(w, 30) ? 1u : 0u);
}

// The kind a long-multiply pair at words[0] reads (its elements a word apart), else 0.
unsigned mull_pair_derived_kind(std::span<const std::uint32_t> words) {
    MullPair p;
    if (!neon_on(neon_no_elem_derived) || !match_mull_pair(words, p) || p.j != p.i + 1 || (p.i & 1u)) return 0;
    return 24 + p.i / 2;
}

// TBL (not TBX) with `count` table registers: its adjusted indices, one per
// table register (emit_neon_perm.cpp), may come precomputed (tier 2).
bool tbl_word(std::uint32_t w, unsigned& rm, unsigned& count) {
    if ((w & 0xbfe09c00u) != 0x0e000000u) return false;   // TBL/TBX (q, len, op), op = TBL
    rm = (w >> 16) & 31u;
    count = ((w >> 13) & 3u) + 1;
    return true;
}

unsigned mask_fact_want(std::span<const std::uint32_t> words, FamilyFactWant* out) {
    if (unsigned rm, count; tbl_word(words[0], rm, count) && neon_on(neon_no_tbl_derived)) {
        for (unsigned k = 0; k < count; ++k)
            out[k] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(rm), {k, 0}};
        return count;
    }
    if (const unsigned kind = mull_pair_derived_kind(words)) {
        out[0] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>((words[0] >> 16) & 15u), {kind, 0}};
        return 1;
    }
    if (const unsigned kind = element_derived_kind(words[0])) {
        const unsigned size = bits(words[0], 23, 22);
        out[0] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 19, 16) | (size == 2 ? bits(words[0], 20, 20) << 4 : 0u)),
                  {kind, 0}};
        return 1;
    }
    if (const unsigned km = widen_derived_kind(words[0], 1)) {
        unsigned count = 0;
        out[count++] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 20, 16)), {km, 0}};
        if (const unsigned kn = widen_derived_kind(words[0], 0))
            out[count++] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 9, 5)), {kn, 0}};
        return count;
    }
    // BSL/BIT/BIF with a proven 32-bit all-ones/all-zeros lane mask lowers to
    // a single 1-uop vblendvps with zero scratch XMM registers.
    if ((words[0] & 0xbf20fc00u) == 0x2e201c00u) {
        const unsigned size = (words[0] >> 22) & 3u;
        if (size != 0) {
            const unsigned mask_reg = size == 1 ? (words[0] & 31u) : ((words[0] >> 16) & 31u);
            out[0] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(mask_reg), {}};
            return 1;
        }
    }
    MaskIdiom m;
    if (!neon_on(neon_no_mask_fusion) || !match_mask_idiom(words, m)) return 0;
    unsigned n = 0;
    if (!m.weighted) out[n++] = {FamilyFactWant::K::value, static_cast<std::uint8_t>(m.shifts), kLaneIndex};
    if (!m.ushr) {
        out[n++] = {FamilyFactWant::K::value, static_cast<std::uint8_t>(m.rm), m.weighted ? kWeights : kOnes32};
        out[n++] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(m.rn), {}};
    }
    return n;
}

FamilyFactDef mask_fact_def(std::uint32_t w, unsigned vec, Value& value) {
    if ((w & 31u) == vec && modified_immediate_value(w, value)) return FamilyFactDef::constant;
    if ((w & 31u) == vec && is_lane_mask_compare(w)) return FamilyFactDef::lane_masks;
    if (is_q_load(w, vec)) return FamilyFactDef::load128;
    return FamilyFactDef::unknown;
}

// flag = 0 iff all 128 bits equal `value`: pcmpeqd; pmovmskb (0xffff iff
// equal); lea +1 (low 16 bits zero iff equal); 16-bit store. No EFLAGS.
void mask_fact_check(EmitContext& ctx, Xmm reg, bool in_reg, const Mem& slot, const Value& value, const Mem& flag) {
    auto& as = ctx.as();
    begin_instruction_constants(as);
    V v(ctx);
    const Xmm t = ctx.temp_vec();
    const Gp r = ctx.temp_gpr();
    Src src;
    src.is_mem = !in_reg;
    src.reg = reg;
    src.mem = slot;
    lanes_equal(v, t, src, value);
    as.pmovmskb(r, t);
    as.lea(32, r, x64::ptr(r, 1));
    as.mov(16, flag, r);
    flush_instruction_constants(as);
}

// Derived value `kind` of TBL's index vector: idx - 16 * kind with bit 7
// set where it lies outside [0, 16) (pshufb then zeroes the lane). Kinds 16+:
// broadcast elements (element_derived_kind); 40+: widened bytes
// (widen_derived_kind).
void tbl_derive(EmitContext& ctx, Xmm src, unsigned kind, const Mem& out) {
    auto& as = ctx.as();
    begin_instruction_constants(as);
    V v(ctx);
    const Xmm t = ctx.temp_vec();
    if (kind >= 40) {
        widen(v, 0, (kind & 2u) != 0, (kind & 1u) != 0, t, src);
    } else if (kind >= 24) {
        v.pshufd(t, src, static_cast<std::uint8_t>((kind - 24) * 0x55));
    } else if (kind >= 16) {
        dup_element(v, 1, t, src, kind - 16);
    } else if (kind == 0) {
        v.op(op::paddusb, t, src, splat8(0x70));
    } else {
        v.op(op::psubb, t, src, splat8(static_cast<std::uint8_t>(16 * kind)));
        v.op(op::paddusb, t, t, splat8(0x70));
    }
    as.movdqu(out, t);
    flush_instruction_constants(as);
}

unsigned emit_mask_reduce(EmitContext& ctx, std::span<const std::uint32_t> words) {
    MaskIdiom m;
    if (!neon_on(neon_no_mask_fusion) || !match_mask_idiom(words, m)) return 0;
    using K = EmitContext::VecFact::K;
    const auto counts_fact = m.weighted ? EmitContext::VecFact{K::exact, {}} : ctx.vec_fact(m.shifts, kLaneIndex);
    const auto mask_fact = m.ushr ? EmitContext::VecFact{K::exact, {}} : ctx.vec_fact(m.rm, m.weighted ? kWeights : kOnes32);
    // AND 1 keeps bit 0; MOVMSKPS reads bit 31. Equal for lane masks.
    const bool sign_is_bit0 = m.ushr || ctx.vec_lane_masks(m.rn);
    if (m.weighted && !sign_is_bit0) return 0;
    // Two adjacent mismatch flags can be checked together: both must be zero.
    const bool exact = counts_fact.k == K::exact && mask_fact.k == K::exact;
    const EmitContext::VecFact* flag = nullptr;
    bool pair = false;
    bool inline_counts = false, inline_mask = false;
    if (!exact) {
        if (counts_fact.k == K::flag && mask_fact.k == K::exact) flag = &counts_fact;
        else if (mask_fact.k == K::flag && counts_fact.k == K::exact) flag = &mask_fact;
        else if (counts_fact.k == K::flag && mask_fact.k == K::flag &&
                 counts_fact.flag.base == Gp::r15 && mask_fact.flag.base == Gp::r15 &&
                 counts_fact.flag.index == Gp::none && mask_fact.flag.index == Gp::none &&
                 mask_fact.flag.disp == counts_fact.flag.disp + 2) {
            flag = &counts_fact;
            pair = true;
        } else {
            inline_counts = counts_fact.k != K::exact;
            inline_mask = mask_fact.k != K::exact;
        }
    }
    if (!exact && !features().avx2) return 0;   // the general path uses vpsllvd/vpsrlvd

    const bool defer = !exact && ctx.can_defer_cold();
    if (m.weighted && !exact && (!flag || !defer)) return 0;
    const bool flags_live = ctx.host_flags_live();
    // A preceding compare often still feeds a later B.cond: a guard with RCX
    // (JRCXZ) keeps the host flags; when host flags are dead, a direct flag
    // compare avoids RCX/JRCXZ and macro-fuses with jne.
    Gp counter = Gp::none;
    if (!exact) {
        if (!flags_live) {
            ctx.clobber_host_flags();
        } else {
            counter = neon_on(neon_mask_no_rcx) ? ctx.temp_gpr_prefer(Gp::rcx) : Gp::none;
            if (counter == Gp::none) ctx.clobber_host_flags();
        }
    }
    V v(ctx);
    auto& a = v.a;
    // Rule 5: every operand and temp before the first label. The shift and
    // mask sources stay in memory when they are there: only the general
    // path (or an inline comparison) reads them.
    const Xmm n = in_reg(ctx, source(ctx, m.rn));
    // A source only the general path reads stays in its slot when that is
    // current (no load on the short path); else it is already in a register.
    const auto lazy = [&](unsigned index) {
        Src s;
        s.guest = index;
        if (ctx.vec_slot(index, s.mem)) s.is_mem = true;
        else s = source(ctx, index);
        return s;
    };
    Src counts{}, mask{};
    if (!exact) {
        if (!m.weighted) counts = inline_counts ? source(ctx, m.shifts) : lazy(m.shifts);
        if (!m.ushr) mask = inline_mask ? source(ctx, m.rm) : lazy(m.rm);
    }
    const bool need_inline_cmp = inline_counts || inline_mask;
    const Xmm t0 = ((!exact && (!defer || need_inline_cmp)) || !sign_is_bit0) ? ctx.temp_vec() : Xmm{};
    const Xmm t1 = (!exact && (!defer || inline_mask)) ? ctx.temp_vec() : Xmm{};
    const Xmm t2 = (!exact && !defer) ? ctx.temp_vec() : Xmm{};
    const Gp guard = !exact && (counter != Gp::none || need_inline_cmp)
                         ? (counter != Gp::none ? counter : ctx.temp_gpr())
                         : Gp::none;
    const Gp out = m.extract ? ctx.write_gpr(m.wt) : ctx.temp_gpr();
    // The destination too: allocated after the labels it could evict a dirty
    // cached register there, a write-back retry that leaves the whole region
    // without write-back (every vector result stored at once). Allocating it
    // early is safe: dst is written only by the final MOVD, after every read
    // of n, the counts and the mask (also when one of them is Vd: its host
    // or its unchanged slot still holds the old value until then). When the
    // fused FMOV extracts the result to Wt and Vd is dead immediately after,
    // skip writing Vd (saves MOVD and frees an XMM register).
    const unsigned consumed = m.extract && !m.weighted ? 4u : 3u;
    const bool drop_vd = m.extract && ctx.vec_dead_after(consumed, m.rd);
    const Xmm dst = drop_vd ? Xmm{} : ctx.write_vec(m.rd);
    const auto fast = a.new_label(), done = a.new_label();

    if (!exact) {
        if (flag) {
            if (counter == Gp::none) a.cmp(pair ? 32 : 16, flag->flag, 0);
            else if (pair) a.mov(32, counter, flag->flag);
            else a.movzx(32, counter, flag->flag, 16);
        } else {
            if (inline_counts) lanes_equal(v, t0, counts, kLaneIndex);
            if (inline_mask) {
                lanes_equal(v, t1, mask, kOnes32);
                if (inline_counts) v.pand(t0, t0, t1);
                else v.mov(t0, t1);
            }
            a.movmskps(guard, t0);
            if (counter != Gp::none) a.lea(64, counter, x64::ptr(counter, -15));
            else a.cmp(32, guard, 15);
        }
        if (defer) {
            const auto cold = a.new_label();
            if (counter != Gp::none) {
                a.jrcxz_short(fast);
                a.jmp(cold);
                a.bind(fast);
            } else {
                a.jcc(x64::Cond::ne, cold);
            }
            // Fast path runs straight through inline; general fallback is deferred cold.
            if (sign_is_bit0) {
                a.movmskps(out, n);
            } else {
                v.pslld(t0, n, 31);
                a.movmskps(out, t0);
            }
            a.bind(done);
            if (!drop_vd) {
                a.movd(dst, out);   // every source is consumed
                ctx.note_vec_zero_above(m.rd, 32);
            }

            const Mem neg1 = m.weighted ? Mem{} : v.k(splat32(0xffffffffu));
            std::uint32_t used = 1u << x64::id(n);
            if (!drop_vd) used |= 1u << x64::id(dst);
            if (!m.weighted && !counts.is_mem) used |= 1u << x64::id(counts.reg);
            if (!m.ushr && !mask.is_mem) used |= 1u << x64::id(mask.reg);
            const auto pick_free = [&]() {
                for (unsigned r = 0; r < 16; ++r) {
                    if (!((used >> r) & 1u)) {
                        used |= 1u << r;
                        return x64::xmm(r);
                    }
                }
                throw std::logic_error("neon: no free xmm for cold mask_reduce stub");
            };
            // In the weighted form VPAND consumes both sources before
            // writing its result. The shift form still needs its counts.
            const bool use_dst = m.weighted && !drop_vd;
            const Xmm ct0 = pick_free(), ct1 = pick_free(), ct2 = use_dst ? dst : pick_free();
            auto* const as = &a;
            const bool ushr = m.ushr;
            const bool weighted = m.weighted;

            ctx.defer_cold([=]() {
                const auto vspill = [](unsigned slot) {
                    return x64::ptr(Gp::r15, ctx_disp(offsetof(GuestContext, vspill) + 16u * slot));
                };
                as->bind(cold);
                if (!weighted) {
                    as->movups(vspill(28), ct0);
                    as->movups(vspill(29), ct1);
                }
                if (!use_dst) as->movups(vspill(30), ct2);

                if (ushr) {
                    as->vex_rr({1, 1, 0x72, false}, false, 2, x64::id(ct2), x64::id(n));   // vpsrld ct2, n, 31
                    as->db(31);
                } else if (mask.is_mem) {
                    as->vex_rm({1, 1, 0xdb, false}, false, x64::id(ct2), x64::id(n), mask.mem);   // vpand
                } else {
                    as->vex_rr({1, 1, 0xdb, false}, false, x64::id(ct2), x64::id(n), x64::id(mask.reg));
                }
                if (!weighted) {
                    Xmm c = ct1;
                    if (counts.is_mem) as->movdqu(c, counts.mem);
                    else c = counts.reg;
                    as->vex_rr({1, 1, 0x72, false}, false, 6, x64::id(ct1), x64::id(c));     // vpslld ct1, c, 24
                    as->db(24);
                    as->vex_rr({1, 1, 0x72, false}, false, 4, x64::id(ct1), x64::id(ct1));   // vpsrad ct1, ct1, 24
                    as->db(24);
                    as->vex_rr(vop::vpsllvd, false, x64::id(ct0), x64::id(ct2), x64::id(ct1));
                    as->vex_rm({1, 2, 0x0a, false}, false, x64::id(ct1), x64::id(ct1), neg1);   // vpsignd
                    as->vex_rr(vop::vpsrlvd, false, x64::id(ct2), x64::id(ct2), x64::id(ct1));
                    as->vex_rr({1, 1, 0xeb, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct0));   // vpor
                }
                as->vex_rr({1, 2, 0x02, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct2));   // vphaddd
                as->vex_rr({1, 2, 0x02, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct2));   // vphaddd
                as->movd(out, ct2);

                if (!use_dst) as->movups(ct2, vspill(30));
                if (!weighted) {
                    as->movups(ct1, vspill(29));
                    as->movups(ct0, vspill(28));
                }
                as->jmp(done);
            });
            return consumed;
        }
        if (counter != Gp::none) a.jrcxz_short(fast);
        else a.jcc_short(x64::Cond::e, fast);

        // General path. t2 = lanes in {bit 0 of AND, or n >> 31}.
        if (m.ushr) v.psrld(t2, n, 31);
        else v.op(op::pand, t2, n, mask);
        Xmm c = t1;   // signed low bytes of the counts
        if (counts.is_mem) a.movdqu(c, counts.mem);
        else c = counts.reg;
        v.pslld(t1, c, 24);
        v.psrad(t1, t1, 24);
        v.vex3(vop::vpsllvd, t0, t2, t1);          // counts 0..31 (larger and negative ones: 0)
        v.op(op::psignd, t1, t1, v.k(splat32(0xffffffffu)));   // -counts
        v.vex3(vop::vpsrlvd, t2, t2, t1);          // counts -1..-31 (others: 0, or count 0: x)
        v.por(t2, t2, t0);                          // count 0: x | x
        v.op(op::phaddd, t2, t2, t2);
        v.op(op::phaddd, t2, t2, t2);
        a.movd(out, t2);
        a.jmp_short(done);
        a.bind(fast);
    }
    // {0,1,2,3} shifts of single bits: the sum is the lane bit mask.
    if (sign_is_bit0) {
        a.movmskps(out, n);
    } else {
        v.pslld(t0, n, 31);
        a.movmskps(out, t0);
    }
    a.bind(done);
    if (!drop_vd) {
        a.movd(dst, out);   // every source is consumed
        ctx.note_vec_zero_above(m.rd, 32);
    }
    return consumed;
}

// Pairs of 16-bit long multiplies by element into one accumulator (8-tap
// filters, IDCT rotations):
//   SMULL|SMLAL Vd.4S, Va.4H, Vm.H[i]    (SMULL2/SMLAL2 from .8H: Q = 1)
//   SMLAL       Vd.4S, Vb.4H, Vm.H[j]    (same Q)
// Vd = [Vd +] Va*e_i + Vb*e_j: PUNPCK{L,H}WD interleaves Va and Vb, PSHUFB puts
// (e_i, e_j) in every dword, and one PMADDWD sums both products. Exact mod 2^32
// like the two accumulations: PMADDWD's one wrapping case (all four words
// 0x8000) is 2^31, the wrapped sum. The second instruction must not read Vd
// (Vb, Vm != Vd), which the first one wrote. TRANSMUTE_FX_NEON=nomullpair
// keeps them separate. Elements a word apart (2k, 2k+1) may come precomputed
// (element_derived_kind).
unsigned emit_mull_pair(EmitContext& ctx, std::span<const std::uint32_t> words) {
    MullPair p;
    if (!match_mull_pair(words, p)) return 0;
    Mem slot{};
    const unsigned kind = mull_pair_derived_kind(words);
    const bool derived = kind && ctx.vec_derived(p.rm, kind, slot);

    V v(ctx);
    const Xmm a = ctx.read_vec(p.ra);
    const Xmm b = ctx.read_vec(p.rb);
    const Xmm m = derived ? Xmm{} : ctx.read_vec(p.rm);
    const Xmm dold = p.acc ? ctx.read_vec(p.rd) : Xmm{};
    const Xmm d = ctx.write_vec(p.rd);
    const Xmm t = v.temp();
    v.op(p.q ? op::punpckhwd : op::punpcklwd, t, a, b);
    const Xmm prod = p.acc ? t : d;
    if (derived) {
        v.op(op::pmaddwd, prod, t, slot);
    } else {
        const Xmm c = v.temp();
        const auto ei = static_cast<std::uint8_t>(2 * p.i), ej = static_cast<std::uint8_t>(2 * p.j);
        v.pshufb(c, m, splat32(ei | (ei + 1u) << 8 | static_cast<std::uint32_t>(ej) << 16 | (ej + 1u) << 24));
        v.op(op::pmaddwd, prod, t, c, true);
    }
    if (p.acc) v.op(op::paddd, d, dold, t, true);
    return 2;
}

// Broadcast-then-sqrt fusion (Cycles normalize/length):
//   DUP   Vd.4S, Vn.S[i]   (or .2D, Vn.D[i])
//   FSQRT Vd2.4S, Vd.4S    (or .2D)
// when Vd2 == Vd or Vd is dead after the pair. Because every lane holds the
// exact same element, scalar vsqrtss/vsqrtsd followed by vpbroadcastd/vmovddup
// is bit-exact and FPSR-exact (identical exceptions) and 2x higher throughput
// than packed vsqrtps/vsqrtpd on E-cores.
unsigned emit_dup_fsqrt(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2) return 0;
    const auto w0 = words[0], w1 = words[1];
    // DUP Vd.4S/.2D, Vn.S/D[i]: 0x4e000400 (Q=1, op=0, imm4=0)
    if ((w0 & 0xffe0fc00u) != 0x4e000400u) return 0;
    const unsigned imm5 = (w0 >> 16) & 31u;
    const bool is_s = (imm5 & 7u) == 4u;
    const bool is_d = (imm5 & 15u) == 8u;
    if (!is_s && !is_d) return 0;
    const unsigned idx = is_s ? (imm5 >> 3) : (imm5 >> 4);
    const unsigned rd0 = w0 & 31u, rn0 = (w0 >> 5) & 31u;
    // FSQRT Vd2.4S, Vd.4S (0x6ea1f800) or FSQRT Vd2.2D, Vd.2D (0x6ee1f800)
    const std::uint32_t want_sqrt = is_s ? 0x6ea1f800u : 0x6ee1f800u;
    if ((w1 & 0xfffffc00u) != want_sqrt) return 0;
    const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u;
    if (rn1 != rd0) return 0;
    if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;

    V v(ctx);
    if (!v.avx2) return 0;
    const Xmm n = ctx.read_vec(rn0);
    const Xmm t = idx != 0 ? v.temp() : Xmm{};
    const Xmm d = ctx.write_vec(rd1);
    auto& a = v.a;
    if (is_s) {
        Xmm sreg = n;
        if (idx != 0) {
            v.op_imm(op::insertps, t, n, n, static_cast<std::uint8_t>((idx << 6) | 0x0e));
            sreg = t;
        }
        // vsqrtss d, sreg, sreg (VEX.F3.0F 51)
        a.vex_rr(VexOp{2, 1, 0x51, false}, false, x64::id(d), x64::id(sreg), x64::id(sreg));
        v.vex2(vop::vpbroadcastd, d, d);
    } else {
        Xmm sreg = n;
        if (idx != 0) {
            v.psrldq(t, n, 8);
            sreg = t;
        }
        // vsqrtsd d, sreg, sreg (VEX.F2.0F 51)
        a.vex_rr(VexOp{3, 1, 0x51, false}, false, x64::id(d), x64::id(sreg), x64::id(sreg));
        // vmovddup d, d (VEX.F2.0F 12)
        a.vex_rr(VexOp{3, 1, 0x12, false}, false, x64::id(d), 0, x64::id(d));
    }
    ctx.note_vec_broadcast(rd1, is_s ? 32u : 64u);
    return 2;
}

// Constant-load + vector FP arithmetic fusion (Embree/Cycles):
//   MOVI/MVNI Vd.4S/.2D, #imm   (q=1, not ORR/BIC)
//   FADD/FSUB/FMUL/FDIV Vd2.4S/.2D, Vn, Vm
// when AVX is available, Vd is an operand (for FSUB/FDIV only Vm; for FADD/FMUL
// either operand when the constant contains no NaN), and Vd2 == Vd or Vd is dead
// after the pair. Folding the constant directly into the VEX memory operand
// eliminates the vmovdqa load and frees a scratch XMM register.
unsigned emit_movi_fparith(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2) return 0;
    const auto w0 = words[0], w1 = words[1];
    if (!bit(w0, 30)) return 0;   // q == 1 (128-bit) only
    Value val{};
    if (!modified_immediate_value(w0, val)) return 0;
    const unsigned rd0 = w0 & 31u;

    // Also fold MOVI/MVNI + 128-bit bitwise AND/BIC/ORR/ORN/EOR (.16B) directly
    // into a single AVX memory-operand bitwise op (vpand/vpandn/vpor/vpxor).
    const std::uint32_t bitop = w1 & 0xffe0fc00u;
    if (bitop == 0x4e201c00u || bitop == 0x4e601c00u || bitop == 0x4ea01c00u || bitop == 0x4ee01c00u ||
        bitop == 0x6e201c00u) {
        const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u, rm1 = (w1 >> 16) & 31u;
        if (rn1 == rm1) return 0;
        if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;
        std::uint8_t opc = 0;
        unsigned src_g = 0;
        Const128 cval{val.lo, val.hi};
        if (bitop == 0x4e201c00u) {   // AND
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xdb;   // vpand
        } else if (bitop == 0x4e601c00u) {   // BIC: Vn & ~Vm
            if (rm1 == rd0) {
                src_g = rn1;
                cval = {~val.lo, ~val.hi};
                opc = 0xdb;   // vpand(Vn, ~const)
            } else if (rn1 == rd0) {
                src_g = rm1;
                opc = 0xdf;   // vpandn(Vm, const) = ~Vm & const
            } else {
                return 0;
            }
        } else if (bitop == 0x4ea01c00u) {   // ORR
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xeb;   // vpor
        } else if (bitop == 0x4ee01c00u) {   // ORN: Vn | ~Vm
            if (rm1 == rd0) {
                src_g = rn1;
                cval = {~val.lo, ~val.hi};
                opc = 0xeb;   // vpor(Vn, ~const)
            } else {
                return 0;
            }
        } else {   // EOR
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xef;   // vpxor
        }
        V v(ctx);
        if (!v.avx) return 0;
        const Xmm src = ctx.read_vec(src_g);
        const Xmm d = ctx.write_vec(rd1);
        v.a.vex_rm(VexOp{1, 1, opc, false}, false, x64::id(d), x64::id(src), constant(ctx, cval));
        return 2;
    }

    // Decode 128-bit vector FADD/FSUB/FMUL/FDIV (.4S or .2D).
    const std::uint32_t base1 = w1 & 0xffa0fc00u;
    const bool dbl = ((w1 >> 22) & 1u) != 0;
    std::uint8_t opcode = 0;
    bool commutative = false;
    bool may_tiny = false;
    switch (base1) {
    case 0x4e20d400u: opcode = 0x58; commutative = true; break;                       // FADD
    case 0x4ea0d400u: opcode = 0x5c; break;                                           // FSUB
    case 0x6e20dc00u: opcode = 0x59; commutative = true; may_tiny = true; break;      // FMUL
    case 0x6e20fc00u: opcode = 0x5e; may_tiny = true; break;                          // FDIV
    default: return 0;
    }
    if (may_tiny) {
        static const bool tiny_before = [] {
            if (const char* v = std::getenv("TRANSMUTE_FX_FP")) {
                const std::string s = std::string(",") + v + ",";
                return s.find(",tinybefore,") != std::string::npos;
            }
            return false;
        }();
        if (tiny_before) return 0;
    }
    const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u, rm1 = (w1 >> 16) & 31u;
    if (rn1 == rm1) return 0;   // both operands are the constant (rare)
    unsigned src_g = 0;
    if (rm1 == rd0) {
        src_g = rn1;
    } else if (commutative && rn1 == rd0) {
        // Swapping operands of FADD/FMUL is bit-exact when the constant has no NaN lanes.
        bool has_nan = false;
        if (!dbl) {
            for (const std::uint64_t half : {val.lo, val.hi}) {
                const auto lo32 = static_cast<std::uint32_t>(half);
                const auto hi32 = static_cast<std::uint32_t>(half >> 32);
                if ((lo32 & 0x7fffffffu) > 0x7f800000u || (hi32 & 0x7fffffffu) > 0x7f800000u) has_nan = true;
            }
        } else {
            if ((val.lo & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL ||
                (val.hi & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL)
                has_nan = true;
        }
        if (has_nan) return 0;
        src_g = rm1;
    } else {
        return 0;
    }
    if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;

    V v(ctx);
    if (!v.avx) return 0;
    const Xmm src = ctx.read_vec(src_g);
    const Xmm d = ctx.write_vec(rd1);
    const Mem cm = constant(ctx, Const128{val.lo, val.hi});
    v.a.vex_rm(VexOp{static_cast<std::uint8_t>(dbl ? 1 : 0), 1, opcode, false}, false, x64::id(d), x64::id(src), cm);
    return 2;
}

} // namespace transmute::fx::neon

namespace transmute::fx {

const FamilyFacts* neon_family_facts() {
    static const FamilyFacts facts{&neon::mask_fact_want, &neon::mask_fact_def, &neon::mask_fact_check, &neon::tbl_derive};
    return &facts;
}

} // namespace transmute::fx
