// Branch, call, return and trap lowering (owner: translator core).
#include "fx/translator/region_emitter.hpp"

#include "fx/runtime/runtime.hpp"   // lookup table encoding (constants only)

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace transmute::fx::core {

using x64::Cond;
using x64::Gp;
using x64::Mem;
using x64::ptr;

// Indirect branch to the guest address in rcx with the state flushed: the
// runtime's stub_indirect lookup inlined (fx/runtime/runtime.hpp), so every
// BR/BLR/RET-miss site has its own predicted `jmp`. Misses and misaligned
// targets store ctx->pc and take stub_indirect_live. Empty slots cannot
// match even an unaligned target. The table has the runtime's fixed size
// (ctx->lookup_mask is not read). Clobbers rax, rdx, r9 and EFLAGS.
void RegionEmitter::emit_indirect_jump() {
    const auto stub = a_.new_label();
    a_.mov(64, Gp::r9, ctx_mem(offsetof(GuestContext, fast_lookup)));
    a_.mov(32, Gp::rax, Gp::rcx);
    a_.shr(32, Gp::rax, static_cast<std::uint8_t>(kFastLookupBits));
    a_.xor_(32, Gp::rax, Gp::rcx);
    a_.and_(32, Gp::rax, static_cast<std::int32_t>(kFastLookupMask4));
    a_.cmp(64, Gp::rcx, ptr(Gp::r9, Gp::rax, 4));
    a_.jcc_short(Cond::ne, stub);
    a_.jmp(ptr(Gp::r9, Gp::rax, 4, 8));
    a_.bind(stub);
    a_.mov(64, ctx_mem(offsetof(GuestContext, pc)), Gp::rcx);       // the miss path reads it
    a_.jmp(ctx_mem(offsetof(GuestContext, stub_indirect_live)));   // convention registers live
}

// A BLR's inline cache (RegionExit::ic_offset), target in rcx, state flushed.
// An entry:
//   cmp rcx, [rip + slot]   ; its target (data after the stubs), kInlineCacheEmpty until filled
//   je rel32                ; the target's entry once linked; initially the lookup
// With two entries the second follows the first (its slot kInlineCacheStride
// after the first's); then `jmp miss`. DS prefixes on the cmp (no-ops) align
// each je's rel32, so a hit runs two instructions. miss: an empty entry is
// filled (exit(link, its je's field)), the first one first; with both full,
// the lookup. The miss and the lookup are cold with Plan::cold_layout.
// Clobbers rax, rdx, r9 and EFLAGS.
void RegionEmitter::emit_inline_cache() {
    const bool cold = plan_.cold_layout && !cold_;
    Stub s{Stub::K::ic_miss, a_.new_label(), FlagsState::ctx, 0, 0, -1};
    s.two_entries = plan_.inline_cache_entries > 1;
    s.lookup = a_.new_label();
    s.slots = a_.new_label();
    const unsigned entries = s.two_entries ? 2u : 1u;
    ic_slots_.push_back({s.slots, static_cast<std::uint32_t>(out_.exits.size()), entries});
    for (unsigned entry = 0; entry < entries; ++entry) {
        // cmp rcx, [rip + d] is 7 bytes and je's opcode 2.
        for (auto pad = (4 - (a_.size() + 9) % 4) % 4; pad != 0; --pad) a_.db(0x3e);
        a_.cmp(64, Gp::rcx, x64::rip(s.slots, static_cast<std::int32_t>(kInlineCacheStride * entry)));
        (entry == 0 ? s.field : s.field2) = a_.bound_label();   // the je's opcode; its rel32 follows
        const auto field_offset = static_cast<std::uint32_t>(a_.jcc(Cond::e, s.lookup));
        if (field_offset % 4 != 0) throw std::logic_error("inline cache je not patchable");
        out_.exits.push_back({field_offset, 0, 0, 0});   // ic_offset: set_inline_cache_offsets
    }
    if (cold) {
        // The last je ends on a dword boundary. Align the trailing jmp's
        // rel32 too so link_exit can redirect it after the last fill.
        a_.nop(3);
        a_.jmp(s.label);
        stubs_.push_back(s);
        no_fall_at_ = a_.size();
        return;
    }
    emit_inline_cache_miss(s);
}

// The last entry is full: the lookup (bound here). Else the first empty
// entry is filled: ExitReason::link for its je's field.
void RegionEmitter::emit_inline_cache_miss(const Stub& s) {
    const auto empty = static_cast<std::int32_t>(kInlineCacheEmpty);
    a_.cmp(64, x64::rip(s.slots, s.two_entries ? static_cast<std::int32_t>(kInlineCacheStride) : 0), empty);
    a_.jcc_short(Cond::ne, s.lookup);
    a_.mov(64, ctx_mem(offsetof(GuestContext, pc)), Gp::rcx);
    if (s.two_entries) {
        const auto fill_second = a_.new_label();
        a_.cmp(64, x64::rip(s.slots), empty);
        a_.jcc_short(Cond::ne, fill_second);
        a_.lea(64, Gp::rax, x64::rip(s.field, 2));
        a_.jmp(ctx_mem(offsetof(GuestContext, stub_link)));
        a_.bind(fill_second);
        a_.lea(64, Gp::rax, x64::rip(s.field2, 2));
    } else {
        a_.lea(64, Gp::rax, x64::rip(s.field, 2));
    }
    a_.jmp(ctx_mem(offsetof(GuestContext, stub_link)));
    a_.bind(s.lookup);
    emit_indirect_jump();
}

void RegionEmitter::emit_inline_cache_slots() {
    for (const auto& site : ic_slots_) {
        a_.align(2 * kInlineCacheStride);
        a_.bind(site.label);
        for (unsigned entry = 0; entry < site.entries; ++entry) a_.dq(kInlineCacheEmpty);
    }
}

void RegionEmitter::set_inline_cache_offsets() {
    for (const auto& site : ic_slots_)
        for (unsigned entry = 0; entry < site.entries; ++entry)
            out_.exits[site.first_exit + entry].ic_offset =
                static_cast<std::uint32_t>(a_.offset_of(site.label)) + kInlineCacheStride * entry;
}

void RegionEmitter::e_branch(const PlanInst& pi) {
    jump_to(pi.taken, static_cast<std::uint64_t>(pi.inst.imm));
}

void RegionEmitter::e_branch_cond(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    if (d.cond >= 14) {
        jump_to(pi.taken, target);
        return;
    }
    if (is_fcmp(flags_)) {   // fused FCMP: one or two jcc on the raw compare flags
        cond_branch_fcmp(fcmp_cond(d.cond), pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    const auto c = condition(d.cond);
    cond_branch(c, pi.taken, target, pi.fall, pi.pc + 4);
}

void RegionEmitter::e_compare_branch(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    const unsigned bits = d.sf ? 64 : 32;
    const auto v = val(d.rd);
    if (v.is_zero()) {   // CBZ XZR always branches, CBNZ XZR never does
        if (d.op == 0) {
            jump_to(pi.taken, target);
        } else if (pi.fall >= 0) {
            edge_inline(pi.fall);
        } else {
            flush_dirty(true);
            emit_direct_exit(pi.pc + 4, current_dirty(), flags_);
        }
        return;
    }
    // CSET/CSETM -> CBZ/CBNZ: EFLAGS still hold the condition directly, so
    // skip prepare_clobber() and test and branch straight off the compare.
    if (cset_inst_ == index_ - 1 && !pi.leader && cset_guest_ == d.rd && !flags_saved_ && bool_reader_ < 0) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? x64::invert(cset_cond_) : cset_cond_, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    // ALU/shift -> CBZ/CBNZ: host ZF already equals (Rd == 0), so skip
    // prepare_clobber() and test (preserving live host flags across the branch).
    const bool reuse_zf = zf_inst_ == index_ - 1 && !pi.leader && zf_guest_ == d.rd && zf_bits_ == bits &&
                          !flags_saved_ && bool_reader_ < 0;
    if (reuse_zf) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? Cond::e : Cond::ne, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    prepare_clobber();
    Gp r = v.is_reg() ? v.r : cached_gpr(v.g);
    if (r == Gp::none && may_cache() && pi.fall == index_ + 1 && (free_gpr_ & ~gc_.mask & ~1u) != 0 &&
        gpr_read_soon(v.g))
        r = read_unpinned(v.g);
    if (r != Gp::none) a_.test(bits, r, r);
    else a_.cmp(bits, gmem(v.g), 0);
    cond_branch(d.op == 0 ? Cond::e : Cond::ne, pi.taken, target, pi.fall, pi.pc + 4);
}

void RegionEmitter::e_test_branch(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    const unsigned bit = d.amount;
    const auto v = val(d.rd);
    if (v.is_zero()) {   // the bit is clear
        if (d.op == 0) {
            jump_to(pi.taken, target);
        } else if (pi.fall >= 0) {
            edge_inline(pi.fall);
        } else {
            flush_dirty(true);
            emit_direct_exit(pi.pc + 4, current_dirty(), flags_);
        }
        return;
    }
    // CSET/CSETM -> TBZ/TBNZ #0: bit 0 equals the condition in host EFLAGS.
    if (bit == 0 && cset_inst_ == index_ - 1 && !pi.leader && cset_guest_ == d.rd && !flags_saved_ &&
        bool_reader_ < 0) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? x64::invert(cset_cond_) : cset_cond_, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    prepare_clobber();
    Cond taken_if_set;
    Gp r = v.is_reg() ? v.r : cached_gpr(v.g);
    if (r == Gp::none && may_cache() && pi.fall == index_ + 1 && (free_gpr_ & ~gc_.mask & ~1u) != 0 &&
        gpr_read_soon(v.g))
        r = read_unpinned(v.g);
    if (r == Gp::none) {
        a_.test(8, ptr(Gp::r15, x_disp(v.g) + static_cast<std::int32_t>(bit / 8)), static_cast<std::int32_t>(1u << (bit % 8)));
        taken_if_set = Cond::ne;
    } else if (bit < 32) {
        // TBZ/TBNZ only consume ZF, including when bit 7 is set.
        a_.test(bit < 8 ? 8 : 32, r, static_cast<std::int32_t>(1u << bit));
        taken_if_set = Cond::ne;
    } else {
        a_.bt(64, r, static_cast<std::uint8_t>(bit));
        taken_if_set = Cond::b;
    }
    cond_branch(d.op == 0 ? x64::invert(taken_if_set) : taken_if_set, pi.taken, target, pi.fall, pi.pc + 4);
}

void RegionEmitter::e_call(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto return_pc = pi.pc + 4;
    if (pi.inline_call) {
        // Inlined callee (laid out next): only x30 = return address. It stays
        // dirty in the register cache (fault maps describe it; a later write
        // before any observation point drops the store). Overwritten before
        // anything can observe it (the next inlined call): no code at all.
        if (dead_after(plan_, index_, 30)) return;
        fixup_imm64(dst(30, false), return_pc);
        return;
    }
    const bool indirect = d.kind == Kind::branch_link_reg;
    const bool hw_rsb = use_hw_rsb();
    // The target first (before x30 changes: BLR x30), while the register
    // cache may still hold it in rax/rdx/r8.
    if (indirect) take_value(Gp::rcx, val(d.rn));
    else if (hw_rsb) take(Gp::rcx);
    take(Gp::rax);
    take(Gp::rdx);
    take(Gp::r8);
    if (plan_.rsb_push == Plan::RsbPush::call) take(Gp::r9);   // the stub's scratch
    // A BL keeps host-form flags through the (flag-free) RSB push: its direct
    // exit stores them, past which a link to a flags-dead entry jumps
    // (emit_direct_exit). A BLR stores them here: the lookup clobbers EFLAGS.
    const bool keep_flags = !indirect && plan_.flag_skip && is_host(flags_) && plan_.rsb_push != Plan::RsbPush::old_masked;
    if (!keep_flags) {
        materialize_state(flags_, false, true);   // a region exit: the raw form (region_emitter.cpp)
        flags_ = FlagsState::ctx;
    }
    // x30 = return pc. Plan::cold_layout: straight into x30's pin (the RSB
    // push stores it from there), else through rdx. When x30 is an evicted or
    // lent convention register (not hw_rsb), exit_pins skips reloading gmem(30)
    // and we materialize return_pc directly into x30's convention host, saving
    // both the gmem(30) store and the store-forwarding stall on reload.
    const bool x30_evicted = !hw_rsb && !pinned(30) &&
                             ((plan_.evicted | (plan_.globals & static_cast<std::uint32_t>(lent_))) & (1u << 30)) != 0;
    Gp ret_reg = Gp::rdx;
    if (x30_evicted) {
        // Materialized into conv.host[30] right after exit_pins below.
    } else if (plan_.cold_layout && pinned(30)) {
        ret_reg = pin(30);
        fixup_imm64(ret_reg, return_pc);
    } else {
        fixup_imm64(Gp::rdx, return_pc);
        if (pinned(30)) a_.mov(64, pin(30), Gp::rdx);
        else a_.mov(64, gmem(30), Gp::rdx);
    }
    cache_drop_guest(gc_, 30);
    note_write(30);
    if (hw_rsb) {
        exit_pins(current_dirty());
        const auto free_mem = ctx_mem(offsetof(GuestContext, hw_rsb_free));
        const auto guest_disp = ctx_disp(offsetof(GuestContext, hw_rsb_guest));
        const bool cont_follows =
            plan_.cold_layout && plan_.inline_entries && !keep_flags &&
            pi.continuation == index_ + 1 &&
            plan_.insts[static_cast<std::size_t>(pi.continuation)].entry &&
            plan_.insts[static_cast<std::size_t>(pi.continuation)].entry_slot > 0 &&
            !plan_.insts[static_cast<std::size_t>(pi.continuation)].loop_header;
        const auto cont_host = [&]() -> x64::Label {
            if (pi.continuation >= 0)
                return entry_labels_[static_cast<std::size_t>(
                    plan_.insts[static_cast<std::size_t>(pi.continuation)].entry_slot)];
            return add_stub(Stub::K::return_trampoline, FlagsState::ctx, 0, return_pc, -1);
        };
        if (indirect) {
            const auto full = a_.new_label(), do_store = a_.new_label(), do_blr = a_.new_label();
            a_.mov(32, Gp::rax, free_mem);
            a_.sub(32, Gp::rax, 1);
            a_.jcc(Cond::b, full);
            a_.bind(do_store);
            a_.mov(32, free_mem, Gp::rax);
            a_.mov(64, ptr(Gp::r15, Gp::rax, 8, guest_disp), ret_reg);
            a_.call(do_blr);
            if (!cont_follows) a_.jmp(cont_host());
            defer_cold([this, full, do_store, do_blr]() {
                a_.bind(full);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov_imm(Gp::rax, kHwRsbEntries - 1);
                a_.jmp(do_store);
                a_.bind(do_blr);
                if (plan_.inline_cache_entries) emit_inline_cache();
                else emit_indirect_jump();
            });
            return;
        }
        const auto exit_flags = flags_;
        flags_ = FlagsState::ctx;
        if (keep_flags) {
            // Preserve live EFLAGS across the HW RSB push using jrcxz + lea.
            const auto full_local = a_.new_label(), full_cold = a_.new_label(), do_store = a_.new_label();
            a_.mov(32, Gp::rcx, free_mem);
            a_.jrcxz_short(full_local);
            a_.bind(do_store);
            a_.lea(32, Gp::r8, ptr(Gp::rcx, -1));
            a_.mov(32, free_mem, Gp::r8);
            a_.mov(64, ptr(Gp::r15, Gp::r8, 8, guest_disp), ret_reg);
            defer_cold([this, full_cold, do_store]() {
                a_.bind(full_cold);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov_imm(Gp::rcx, kHwRsbEntries);
                a_.jmp(do_store);
            });
            emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false, true);
            a_.jmp(cont_host());
            a_.bind(full_local);
            a_.jmp(full_cold);
            return;
        }
        const auto full = a_.new_label(), do_store = a_.new_label();
        a_.mov(32, Gp::rcx, free_mem);
        a_.sub(32, Gp::rcx, 1);
        a_.jcc(Cond::b, full);
        a_.bind(do_store);
        a_.mov(32, free_mem, Gp::rcx);
        a_.mov(64, ptr(Gp::r15, Gp::rcx, 8, guest_disp), ret_reg);
        defer_cold([this, full, do_store]() {
            a_.bind(full);
            a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
            a_.mov_imm(Gp::rcx, kHwRsbEntries - 1);
            a_.jmp(do_store);
        });
        emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false, true);
        if (!cont_follows) a_.jmp(cont_host());
        return;
    }
    if (x30_evicted) {
        exit_pins(current_dirty(), true, 1u << 30);
        const Gp conv_x30 = x64::gp(static_cast<unsigned>(translator_register_convention().host[30]));
        fixup_imm64(conv_x30, return_pc);
        rsb_push(return_pc, pi.continuation, conv_x30);
    } else {
        rsb_push(return_pc, pi.continuation, ret_reg);
        exit_pins(current_dirty());
    }
    if (indirect) {
        if (pi.shadow_base >= 0) {
            // After exit_pins: convention globals are in their convention hosts
            // (callee-saved, never rcx/rdx/r9) and all other guest GPRs are in context.
            const auto& conv = translator_register_convention();
            const auto load_after_exit = [&](Gp dst_reg, unsigned g) {
                if ((conv.guest_mask >> g) & 1u) {
                    const auto h = x64::gp(static_cast<unsigned>(conv.host[g]));
                    if (h != dst_reg) a_.mov(64, dst_reg, h);
                } else {
                    a_.mov(64, dst_reg, gmem(g));
                }
            };
            load_after_exit(Gp::rdx, static_cast<unsigned>(pi.shadow_index));
            load_after_exit(Gp::r9, static_cast<unsigned>(pi.shadow_base));
            if (pi.shadow_index32) a_.mov(32, Gp::rdx, Gp::rdx);
            emit_shadow_dispatch(pi);
        } else if (plan_.inline_cache_entries) {
            emit_inline_cache();
        } else {
            emit_indirect_jump();
        }
        return;
    }
    if (recursive_start_.valid() && !keep_flags && pi.continuation == recursive_continuation_ &&
        static_cast<std::uint64_t>(d.imm) == plan_.start) {
        a_.jmp(recursive_start_);
        return;
    }
    // Other calls leave the region.
    const auto exit_flags = flags_;
    flags_ = FlagsState::ctx;
    emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false);
}

// ---- switch dispatch --------------------------------------------------------------
// BR xN through a recognised jump table (Plan::tables). Dispatch stays in the
// region: index wI selects host table entry k = {target_k - region start,
// host label_k - table}; the jump is taken only if wI < count and xN ==
// target_k, so the guest's own computation decides the target and the table
// is only a fast path. Anything else is the ordinary indirect exit. Pins stay
// in their registers (the dispatch is an internal edge for the dirty-pin
// dataflow); the register cache was stored by emit_instruction and is empty
// on every table edge; flags are in the context.
void RegionEmitter::e_table_branch(const PlanInst& pi) {
    const auto& t = plan_.tables[static_cast<std::size_t>(pi.table)];
    take(Gp::rax);
    take(Gp::rcx);
    take(Gp::rdx);
    take(Gp::r8);
    take(Gp::r9);
    if (pi.flags_live_out) {
        // Out-of-region direct exits and generic indirect exits accept raw flags
        // (next entry normalizes via normalize_entry_flags if needed); only an
        // in-region switch case that reads NZCV requires canonical flags here.
        bool raw_ok = codegen_on(knob_no_raw_flags);
        for (std::uint32_t k = 0; k < t.count && raw_ok; ++k) {
            const auto target = plan_.table_targets[t.first + k];
            if (target >= 0 && s_.flags_read[static_cast<std::size_t>(target)]) raw_ok = false;
        }
        materialize_state(flags_, false, raw_ok);   // clobbers rax only
    }
    flags_ = FlagsState::ctx;
    const bool direct_bounded = t.proven_bounded && !t.by_target;
    const bool target_pinned = t.by_target && pi.inst.rn < 31 && pinned(pi.inst.rn);
    if (!direct_bounded && !target_pinned) load(64, Gp::rcx, val(pi.inst.rn));   // target
    if (!t.by_target) load(direct_bounded && t.guard_index64 ? 64 : 32, Gp::rdx, val(t.index_reg));   // index
    reset_cache(gc_);                            // clean (stored): the context holds every value
    reset_cache(vc_);
    forget_vec_zero();
    // The fallback (pins stored, the ordinary indirect exit) is only reached
    // by the checks' jumps: cold with Plan::cold_layout.
    const auto dirty = current_dirty();
    const bool cold = plan_.cold_layout;
    auto& ht = host_tables_.emplace_back();
    ht.label = a_.new_label();
    ht.table = pi.table;
    // One label per distinct target: in-region blocks (multiway edges), else a linkable direct exit.
    const auto case_label = [&](std::uint32_t k) {
        const auto target = plan_.table_targets[t.first + k];
        return target >= 0 ? multiway_label(target)
                           : add_stub(Stub::K::direct_exit, FlagsState::ctx, dirty, plan_.table_pcs[t.first + k], -1, -1);
    };
    if (direct_bounded) {
        // Proven immutable image code + straight-line bound check: dispatch
        // directly through a dense 4-byte host offset table in parallel with
        // the guest table load. Guard 64-bit LSL indices whose upper 32 bits
        // were not statically proven zero (`cmp rdx, count; jae generic`) and
        // hoisted table pointers (`cmp xT, table_addr; jne generic`).
        const bool has_guard = t.table_reg >= 0 || t.guard_index64;
        x64::Label generic{};
        if (has_guard) {
            generic = cold ? add_stub(Stub::K::indirect_exit, FlagsState::ctx, dirty, 0,
                                      static_cast<std::int32_t>(pi.inst.rn))
                           : a_.new_label();
        }
        if (t.guard_index64) {
            a_.cmp(64, Gp::rdx, static_cast<std::int32_t>(t.count));
            a_.jcc(Cond::ae, generic);
        }
        if (t.table_reg >= 0) {
            fixup_imm64(Gp::rax, t.table_addr);
            const auto tv = val(static_cast<unsigned>(t.table_reg));
            if (tv.is_reg()) a_.cmp(64, tv.r, Gp::rax);
            else a_.cmp(64, Gp::rax, gmem(tv.g));
            a_.jcc(Cond::ne, generic);
        }
        a_.lea(64, Gp::r8, x64::rip(ht.label));
        a_.movsx(64, Gp::r9, ptr(Gp::r8, Gp::rdx, 4), 32);
        a_.add(64, Gp::r9, Gp::r8);
        a_.jmp(Gp::r9);
        if (has_guard && !cold) {
            a_.bind(generic);
            const auto v = val(pi.inst.rn);
            if (v.is_reg()) a_.mov(64, Gp::rcx, v.r);
            else if (v.is_zero()) a_.mov_imm(Gp::rcx, 0);
            else a_.mov(64, Gp::rcx, gmem(v.g));
            exit_pins(dirty);
            emit_indirect_jump();
        }
        ht.entries.resize(t.count);
        for (std::uint32_t k = 0; k < t.count; ++k) {
            const auto pc = plan_.table_pcs[t.first + k];
            std::uint32_t same = k;
            for (std::uint32_t j = 0; j < k && same == k; ++j)
                if (plan_.table_pcs[t.first + j] == pc) same = j;
            ht.entries[k] = same != k ? ht.entries[same] : case_label(k);
        }
        core_counters().tables.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto generic = cold ? add_stub(Stub::K::indirect_exit, FlagsState::ctx, dirty, 0,
                                         target_pinned ? static_cast<int>(pi.inst.rn) : -1)
                              : a_.new_label();
    if (t.by_target) {
        // Descending case PCs let us subtract the target directly from the
        // relocated immediate, without copying it. d = hi - xN selects slot
        // d / 4 when d <= hi - lo and d is aligned; slots of case pcs hold
        // their label, every other slot the fallback. The host table is dense
        // (guest_rel empty: emit_host_tables), one int32 offset per slot.
        std::uint64_t lo = ~0ULL, hi = 0;
        for (std::uint32_t k = 0; k < t.count; ++k)
            if (const auto pc = plan_.table_pcs[t.first + k]; (pc & 3) == 0) {
                lo = std::min(lo, pc);
                hi = std::max(hi, pc);
            }
        if (lo <= hi) {   // the plan bounds hi - lo (kMaxTargetSpan)
            fixup_imm64(Gp::rax, hi);
            a_.sub(64, Gp::rax, target_pinned ? pin(pi.inst.rn) : Gp::rcx);
            // Move misalignment into the high bits so one unsigned check
            // rejects both out-of-range and non-instruction targets.
            a_.ror(64, Gp::rax, 2);
            a_.cmp(64, Gp::rax, static_cast<std::int32_t>((hi - lo) / 4));
            a_.jcc(Cond::a, generic);
            a_.lea(64, Gp::r8, x64::rip(ht.label));
            a_.movsx(64, Gp::r9, ptr(Gp::r8, Gp::rax, 4), 32);
            a_.add(64, Gp::r9, Gp::r8);
            a_.jmp(Gp::r9);
            ht.entries.assign(static_cast<std::size_t>((hi - lo) / 4 + 1), generic);
            for (std::uint32_t k = 0; k < t.count; ++k) {
                const auto pc = plan_.table_pcs[t.first + k];
                if (pc & 3) continue;
                auto& slot = ht.entries[static_cast<std::size_t>((hi - pc) / 4)];
                if (slot.id == generic.id) slot = case_label(k);
            }
        } else {
            a_.jmp(generic);
            ht.entries.assign(1, generic);
        }
        if (!cold) {
            a_.bind(generic);
            if (target_pinned) a_.mov(64, Gp::rcx, pin(pi.inst.rn));
            exit_pins(dirty);
            emit_indirect_jump();   // rcx = target
        }
        core_counters().tables.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    a_.cmp(32, Gp::rdx, static_cast<std::int32_t>(t.count));
    a_.jcc(Cond::ae, generic);
    a_.lea(64, Gp::r8, x64::rip(ht.label));
    a_.movsx(64, Gp::r9, ptr(Gp::r8, Gp::rdx, 8), 32);
    fixup_imm64(Gp::rax, plan_.start);
    a_.add(64, Gp::r9, Gp::rax);
    a_.cmp(64, Gp::r9, Gp::rcx);
    a_.jcc(Cond::ne, generic);
    a_.movsx(64, Gp::r9, ptr(Gp::r8, Gp::rdx, 8, 4), 32);
    a_.add(64, Gp::r9, Gp::r8);
    a_.jmp(Gp::r9);
    // Unrepresentable entries take the fallback.
    ht.entries.resize(t.count);
    ht.guest_rel.resize(t.count);
    for (std::uint32_t k = 0; k < t.count; ++k) {
        const auto pc = plan_.table_pcs[t.first + k];
        const auto rel = static_cast<std::int64_t>(pc - plan_.start);
        std::uint32_t same = k;
        for (std::uint32_t j = 0; j < k && same == k; ++j)
            if (plan_.table_pcs[t.first + j] == pc) same = j;
        if (rel != static_cast<std::int32_t>(rel) || (pc & 3) != 0) {
            ht.entries[k] = generic;
            ht.guest_rel[k] = 0;   // the region start: a match takes the fallback, which is exact
            continue;
        }
        ht.guest_rel[k] = static_cast<std::int32_t>(rel);
        if (same != k) {
            ht.entries[k] = ht.entries[same];
            continue;
        }
        ht.entries[k] = case_label(k);
    }
    if (!cold) {
        a_.bind(generic);
        exit_pins(dirty);
        emit_indirect_jump();   // rcx = target
    }
    core_counters().tables.fetch_add(1, std::memory_order_relaxed);
}

x64::Label RegionEmitter::multiway_label(std::int32_t target) {
    const auto& t = plan_.insts[static_cast<std::size_t>(target)];
    if (is_pending_target(target)) return pending_edge(target, index_, FlagsState::ctx);
    if (t.inherit_flags) inherited_[static_cast<std::size_t>(target)] = FlagsState::ctx;
    if (s_.cache_slot[static_cast<std::size_t>(target)] < 0) decide_entry(target, true);
    const auto& e = s_.cache_snaps[static_cast<std::size_t>(s_.cache_slot[static_cast<std::size_t>(target)])];
    if (reconcile_needs_code(CacheSnapshot{gc_, vc_}, e))
        return add_stub(Stub::K::edge, FlagsState::ctx, 0, 0, target, push_snap());
    return label_of(target);
}

// Index tables: {guest target - region start, host offset} per entry. Target
// (dense) tables, guest_rel empty: one host offset per slot.
void RegionEmitter::emit_host_tables() {
    for (auto& ht : host_tables_) {
        const bool dense = ht.guest_rel.empty();
        a_.align(dense ? 4 : 8);
        a_.bind(ht.label);
        ht.offset = static_cast<std::uint32_t>(a_.size());
        if (dense) {
            for (std::size_t k = 0; k < ht.entries.size(); ++k) a_.dd(0);   // host offset (patch_host_tables)
            continue;
        }
        for (const auto rel : ht.guest_rel) {
            a_.dd(static_cast<std::uint32_t>(rel));
            a_.dd(0);   // host offset (patch_host_tables)
        }
    }
}

void RegionEmitter::patch_host_tables() {
    for (const auto& ht : host_tables_) {
        const std::size_t stride = ht.guest_rel.empty() ? 4 : 8, at = ht.guest_rel.empty() ? 0 : 4;
        for (std::size_t k = 0; k < ht.entries.size(); ++k) {
            const auto host = static_cast<std::int64_t>(a_.offset_of(ht.entries[k])) - static_cast<std::int64_t>(ht.offset);
            a_.put32(ht.offset + stride * k + at, static_cast<std::uint32_t>(static_cast<std::int32_t>(host)));
        }
    }
}

// BR to xT = [xB + xI * 8] on a table the plan could not read (a heap
// dispatch table): the runtime's shadow of the table maps the index to the
// host entry of the target it holds (GuestContext::table_shadow,
// fx/runtime/runtime.hpp). rcx = target, rdx = index, r9 = base:
//   cmp rdx, kTableShadowSlots; jae lookup
//   cmp r9, [table_shadow_base]; jne other
//   mov rax, [table_shadow]
//   cmp rcx, [rax + rdx*8]; jne miss
//   jmp [rax + rdx*8 + host]           ; the slot holds this target
// miss: jmp [rax + rdx*8 + miss]       ; empty: the runtime fills it; else the lookup
// other: another table. Every kTableShadowRetry of those, it becomes this
// thread's table (the miss stub switches the shadow); else the inline lookup.
void RegionEmitter::e_shadow_branch(const PlanInst& pi) {
    // As e_indirect: a target the register cache holds is used in place (take_value).
    take_value(Gp::rcx, val(pi.inst.rn));                                            // target
    take_value(Gp::rdx, val(static_cast<unsigned>(pi.shadow_index)));                // index (or handle)
    take_value(Gp::r9, val(static_cast<unsigned>(pi.shadow_base)));                  // table (or entry ptr)
    if (pi.shadow_index32) a_.mov(32, Gp::rdx, Gp::rdx);
    materialize_state(flags_, false, true);   // a region exit: the raw form; clobbers rax only
    flags_ = FlagsState::ctx;
    exit_pins(current_dirty());
    emit_shadow_dispatch(pi);
}

void RegionEmitter::emit_shadow_dispatch(const PlanInst& pi) {
    if (pi.shadow_rshift) a_.shr(64, Gp::rdx, pi.shadow_rshift);
    if (pi.shadow_sub_stride) {
        a_.mov(64, Gp::rax, Gp::rdx);
        a_.shl(64, Gp::rax, pi.shadow_sub_stride);
        a_.sub(64, Gp::r9, Gp::rax);
    }
    static_assert((kTableShadowSlots & (kTableShadowSlots - 1)) == 0, "kTableShadowSlots must be power of 2");
    // Interleaved 16-byte {pc, host} shadow (single cache line per dispatch).
    // rdx keeps the masked slot index untouched for table_shadow_miss.
    a_.and_(32, Gp::rdx, static_cast<std::int32_t>(kTableShadowSlots - 1));
    const auto other = a_.new_label(), miss = a_.new_label();
    a_.cmp(64, Gp::r9, ctx_mem(offsetof(GuestContext, table_shadow_base)));
    a_.jcc(Cond::ne, other);
    a_.mov(64, Gp::rax, ctx_mem(offsetof(GuestContext, table_shadow)));
    a_.lea(64, Gp::r9, ptr(Gp::rax, Gp::rdx, 8));
    a_.cmp(64, Gp::rcx, ptr(Gp::r9, Gp::rdx, 8));
    a_.jcc(Cond::ne, miss);
    a_.jmp(ptr(Gp::r9, Gp::rdx, 8, 8));
    const auto emit_slow = [this, other, miss]() {
        const auto lookup = a_.new_label();
        a_.bind(miss);
        a_.cmp(64, ptr(Gp::r9, Gp::rdx, 8), 1);   // kDisabledPc: colliding/disabled slot -> own inline lookup
        a_.jcc_short(Cond::e, lookup);
        a_.jmp(ptr(Gp::rax, -8));                 // table_shadow_miss (rcx = target, rdx = slot)
        a_.bind(other);
        a_.alu(x64::Alu::sub, 32, ctx_mem(offsetof(GuestContext, table_shadow_retry)), 1);
        a_.jcc_short(Cond::ne, lookup);
        a_.mov(64, ctx_mem(offsetof(GuestContext, table_shadow_base)), Gp::r9);
        a_.mov(64, Gp::rax, ctx_mem(offsetof(GuestContext, table_shadow)));
        a_.jmp(ptr(Gp::rax, -8));                 // the miss stub
        a_.bind(lookup);
        emit_indirect_jump();
    };
    if (plan_.cold_layout && !cold_) defer_cold(emit_slow);
    else emit_slow();
}

void RegionEmitter::e_indirect(const PlanInst& pi) {
    const auto& d = pi.inst;
    if (pi.inline_ret) {   // RET X30 of an inlined callee: x30 == link_pc here
        if (pi.flow == Flow::jump) {
            jump_to(pi.taken, pi.link_pc);
        } else {
            // Zero-byte fallthrough into the continuation: keep adjacent
            // CSET/ALU flag forwarding alive across the return boundary.
            if (cset_inst_ == index_ - 1) cset_inst_ = index_;
            if (zf_inst_ == index_ - 1) zf_inst_ = index_;
            if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = index_;
        }
        return;            // Flow::normal: the continuation follows
    }
    if (pi.table >= 0) {
        e_table_branch(pi);
        return;
    }
    if (pi.shadow_base >= 0) {
        e_shadow_branch(pi);
        return;
    }
    // Plan::cold_layout: RET compares a pinned target register (x30's
    // convention host) with the RSB directly; only the miss path copies it
    // to rcx. Not when the exit reloads an evicted convention register there.
    Gp target = Gp::rcx;
    if (const auto v = val(d.rn); plan_.cold_layout && d.kind == Kind::ret && v.is_reg()) {
        bool restored = false;
        const auto& conv = translator_register_convention();
        for (auto m = plan_.evicted; m; m &= m - 1)
            restored |= conv.host[std::countr_zero(m)] == static_cast<std::int8_t>(x64::id(v.r));
        if (!restored) target = v.r;
    }
    if (target == Gp::rcx) {
        take_value(Gp::rcx, val(d.rn));
    }
    materialize_state(flags_, false, true);   // a region exit: the raw form (region_emitter.cpp)
    flags_ = FlagsState::ctx;
    const bool x30_ret_evicted = d.kind == Kind::ret && d.rn == 30 && target == Gp::rcx &&
                                 ((plan_.evicted | (plan_.globals & static_cast<std::uint32_t>(lent_))) & (1u << 30)) != 0;
    exit_pins(current_dirty(), true, x30_ret_evicted ? (1u << 30) : 0u);
    if (x30_ret_evicted) {
        a_.mov(64, x64::gp(static_cast<unsigned>(translator_register_convention().host[30])), Gp::rcx);
    }
    if (pi.segment && d.kind == Kind::branch_reg) {
        // The inlined import stub already set x30 at BL, before the
        // potentially faulting load. Only the return prediction remains.
        const auto& conv = translator_register_convention();
        const bool pinned_lr = (conv.guest_mask & (1u << 30)) != 0;
        const auto lr = pinned_lr ? x64::gp(static_cast<unsigned>(conv.host[30])) : Gp::rdx;
        if (!pinned_lr) a_.mov(64, lr, gmem(30));
        rsb_push(pi.link_pc, pi.continuation, lr);
        if (plan_.inline_cache_entries) emit_inline_cache();
        else emit_indirect_jump();
        return;
    }
    if (d.kind == Kind::ret) {
        if (use_hw_rsb()) {
            const auto free_mem = ctx_mem(offsetof(GuestContext, hw_rsb_free));
            const auto guest_disp = ctx_disp(offsetof(GuestContext, hw_rsb_guest));
            const auto miss = a_.new_label();
            a_.mov(32, Gp::rax, free_mem);
            a_.cmp(32, Gp::rax, static_cast<std::int32_t>(kHwRsbEntries));
            a_.jcc(Cond::ae, miss);
            a_.cmp(64, target, ptr(Gp::r15, Gp::rax, 8, guest_disp));
            a_.jcc(Cond::ne, miss);
            a_.lea(32, Gp::rdx, ptr(Gp::rax, 1));
            a_.mov(32, free_mem, Gp::rdx);
            a_.ret();
            defer_cold([this, miss, target]() {
                a_.bind(miss);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov(32, ctx_mem(offsetof(GuestContext, hw_rsb_free)), static_cast<std::int32_t>(kHwRsbEntries));
                if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
                emit_indirect_jump();
            });
            return;
        }
        // A scrubbed continuation redispatches x30. A RET through a
        // different register must use the ordinary lookup instead.
        if (d.rn != 30) {
            if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
            emit_indirect_jump();
            return;
        }
        const auto top = ctx_mem(offsetof(GuestContext, rsb_top));
        const auto rsb = ctx_disp(offsetof(GuestContext, rsb));
        const bool cold = plan_.cold_layout;
        const auto miss = cold ? add_stub(Stub::K::lookup, FlagsState::ctx, 0, 0,
                                          target == Gp::rcx ? -1 : static_cast<std::int32_t>(x64::id(target)))
                               : a_.new_label();
        // A cached continuation can be reused indefinitely, including by
        // a RET to itself. With no secondary entry, every path into this
        // region already passes the region-start check.
        if (options_.interrupt_checks && plan_.entries.size() > 1) {
            a_.cmp(32, ctx_mem(offsetof(GuestContext, interrupt_pending)), 0);
            a_.jcc(Cond::ne, add_stub(Stub::K::interrupt, FlagsState::ctx, 0, pi.pc, -1, -1, true));
        }
        if (recursive_continuation_ >= 0) {
            const auto& next = plan_.insts[recursive_continuation_];
            fixup_imm64(Gp::rax, next.pc);
            a_.cmp(64, target, Gp::rax);
            jcc_label(Cond::e, recursive_return_.valid() ? recursive_return_ : entry_labels_[next.entry_slot]);
        }
        // A zero-initialized RSB entry has a null host pointer.
        a_.test(64, target, target);
        a_.jcc(Cond::e, miss);
        if (use_return_cache()) {
            // Index by instruction address, then validate the full PC.
            a_.mov(32, Gp::rax, target);
            a_.and_(32, Gp::rax, (kRsbEntries - 1) * 4);
            a_.cmp(64, target, ptr(Gp::r15, Gp::rax, 4, rsb));
            a_.jcc(Cond::ne, miss);
            a_.jmp(ptr(Gp::r15, Gp::rax, 4, rsb + 8));
            return;
        }
        a_.movzx(32, Gp::rax, top, 8);
        a_.alu(x64::Alu::sub, 8, Gp::rax, 1);                  // rsb_top - 1, modulo 256 (kRsbEntries)
        a_.lea(32, Gp::rdx, ptr(Gp::rax, Gp::rax, 1));         // index * 2: entries are 16 bytes (scale 8)
        a_.cmp(64, target, ptr(Gp::r15, Gp::rdx, 8, rsb));
        if (cold) a_.jcc(Cond::ne, miss);
        else a_.jcc_short(Cond::ne, miss);
        a_.mov(8, top, Gp::rax);
        a_.jmp(ptr(Gp::r15, Gp::rdx, 8, rsb + 8));
        if (cold) return;
        a_.bind(miss);
    }
    emit_indirect_jump();
}

void RegionEmitter::e_trap(const PlanInst& pi) {
    const auto& d = pi.inst;
    materialize_state(flags_, false);
    flags_ = FlagsState::ctx;
    const auto imm = static_cast<std::uint64_t>(d.imm);
    if (d.kind == Kind::svc) emit_reason_exit(current_dirty(), pi.pc + 4, ExitReason::svc, imm, true);
    else emit_reason_exit(current_dirty(), pi.pc, ExitReason::brk, imm, true);
}

} // namespace transmute::fx::core
