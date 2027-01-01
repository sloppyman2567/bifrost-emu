// Memory.cpp — FrostJIT memory IR-op codegen.
//
// split out of FrostJIT.cpp. This file holds the
// LOAD_MEM / STORE_MEM / LOAD_REG / STORE_REG case bodies of the IR-op
// switch, extracted into a separate method (compile_ir_mem) for
// readability. The main switch in FrostJIT.cpp dispatches to this method
// before its residual cases.
//
// No behavior change — pure file split. The method is a member of
// FrostJIT (declared in Source/FrostJIT/Compiler/FrostJIT.hpp) so it has full access
// to the JIT's emit_*, alloc_*, flush_*, etc. helpers.
//
// Return value (int — see FrostJIT.hpp):
//   -1 = op not handled here (caller falls through to next dispatcher)
//    0 = op handled, does NOT end the block
//    1 = op handled AND ends the block
// All memory ops in this file return 0 (handled, does not end block).
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/CodeGen/Native/NativeStructure.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <type_traits>
namespace arm64emu {
// Scalar native accesses use allocator-selected scratch registers. Only the
// cold exit spills live state for a C call; successful accesses retain all
// other mappings.
bool FrostJIT::access_unguarded(uint64_t pc) const {
    return core_->renewable_ && fault_sites_ && guest_memory_ && (!data_tbi() || lazy_tags()) &&
           (!guest_memory_->uffd_tracking() || guest_memory_->host_covers_missing()) &&
           !dbg().jit_verify && !dbg().need_store_pc() && !core_->tagged_accesses_.may_contain(pc);
}
bool FrostJIT::lazy_tags() const {
    return data_tbi() && guest_memory_->late_tag_strip();
}
bool FrostJIT::lazy_tag_strip(uint64_t width) const {
    // The tail needs the gate table: a width without an entry compares with an immediate limit instead.
    return lazy_tags() && use_cold_stubs() && width <= Memory::JIT_WINDOW_LIMIT_MAX_WIDTH;
}
bool FrostJIT::untag_with_bzhi() const {
    return data_tbi() && has_bmi2() && !dbg().no_bzhi && !recording_;
}
// Is RFLAGS, which holds NZCV, read by a select or branch soon after this access, with nothing in between that must store NZCV first?
// The access itself must leave RFLAGS alone. `fault` becomes the recipe with which its fault exit gets NZCV back, and stays inactive if
// there is none: then NZCV has to be in memory before the access.
bool FrostJIT::flags_wanted_after_access(const IRInst& inst, NzcvRecompute& fault) const {
    if (!flags_in_host_ || fp_raw_flags_live() || nzcv_lazy_.active || !flag_scan_active_ || !skip_fixups_.empty() || !cur_insts_)
        return false;
    NzcvRecompute recipe;
    const bool recompute = nzcv_scan_ok_ && !recording_ && !host_flags_match_pstate() &&
        nzcv_recipe(*cur_insts_, cur_op_index_, recipe);
    const size_t reach = cur_op_index_ + (recompute ? 12 : 5);
    for (size_t i = cur_op_index_ + 1; i < cur_insts_->size() && i <= reach; ++i) {
        const auto& next = (*cur_insts_)[i];
        if ((recompute && (nzcv_lazy_safe_op(next) || flag_neutral_vector_access(next))) ||
            next.op == IROp::NOP || next.op == IROp::LOAD_REG || next.op == IROp::STORE_REG ||
            (next.op == inst.op && next.arm_pc == inst.arm_pc)) continue;
        if (next.op != IROp::CSEL && next.op != IROp::BRCOND) return false;
        if (recompute) {
            fault = recipe;
            fault.active = true;
        }
        return true;
    }
    return false;
}
// A Q-register access that compile_guarded_vector makes a plain MOVUPD. Should it get checks after all, they store NZCV first.
bool FrostJIT::flag_neutral_vector_access(const IRInst& inst) const {
    return (inst.op == IROp::SIMD_LD16 || inst.op == IROp::SIMD_ST16) && guards_vector_access(inst) && access_unguarded(inst.arm_pc);
}
// Does compile_guarded_mem take this LOAD_MEM or STORE_MEM, rather than leave it to the checked paths?
bool FrostJIT::guards_scalar_access(const IRInst& inst) const {
    if (!fault_sites_ || !guest_memory_ || !window_base_ || !inst.arm_pc) return false;
    const MemParams mp = inst.op == IROp::LOAD_MEM ? inst.load_mem_params() : inst.store_mem_params();
    const int64_t offset = static_cast<int64_t>(mp.offset);
    return (mp.width == 1 || mp.width == 2 || mp.width == 4 || mp.width == 8) && offset >= INT32_MIN && offset <= INT32_MAX;
}
// The same for compile_guarded_vector and a SIMD_LD16 or SIMD_ST16 of one register.
bool FrostJIT::guards_vector_access(const IRInst& inst) const {
    if (!fault_sites_ || !guest_memory_ || !window_base_ || !inst.arm_pc) return false;
    const bool load = inst.op == IROp::SIMD_LD16;
    const unsigned count = load ? inst.ld16_params().count : inst.st16_params().count;
    const int64_t offset = static_cast<int64_t>(load ? inst.ld16_params().offset : inst.st16_params().offset);
    return count <= 1 && offset >= INT32_MIN && offset <= INT32_MAX;
}
bool FrostJIT::compile_guarded_mem(const IRInst& inst, int fp_store_xmm) {
    if (inst.op == IROp::SIMD_LD16 || inst.op == IROp::SIMD_ST16 || inst.op == IROp::SIMD_STRUCT_LANE)
        return compile_guarded_vector(inst);
    if (inst.op == IROp::LDXR_FAST && !inst.llsc_exclusive()) {
        // LDAR is an acquire load, not a reservation. Keep the original
        // atomic IR as an optimizer barrier; reuse only the guarded emitter.
        IRInst load = IRInst::make_load_mem(inst.dest, inst.src1,
            MemParams{inst.llsc_width(), 0}, inst.arm_pc);
        return compile_guarded_mem(load);
    }
    const bool load = inst.op == IROp::LOAD_MEM;
    if ((!load && inst.op != IROp::STORE_MEM) || !guards_scalar_access(inst)) return false;
    const MemParams mp = load ? inst.load_mem_params() : inst.store_mem_params();
    const int64_t offset = static_cast<int64_t>(mp.offset);
    // Forced slow-store tracing disables fault_sites_, retaining the old path.
    // A pair (LDP/STP) takes this path too: translation completes both loads
    // before writing either register and writes no register before a store, so
    // a fault on either half restarts the whole instruction from unchanged state.
    DecodedInst decoded;
    if (!decode(decoded, fetch_code(inst.arm_pc))) return false;
    // Only a plain scalar S/D store can take a cached XMM here. Keep the
    // original bridge for paired and writeback forms and inline guards.
    if (fp_store_xmm >= 0 && (!defer_guards_ || load || !decoded.is_vec || decoded.writeback ||
        (mp.width != 4 && mp.width != 8) ||
        (decoded.cls != InstClass::STR_IMM && decoded.cls != InstClass::STR_UNS && decoded.cls != InstClass::STR_REG)))
        return false;
    // LDR S/D whose FP register is cached: the load writes its XMM directly
    // (fp_load_). The slot is claimed here, before the guard captures the
    // layout, exactly as the FMOV_G2F's own preparation would.
    int fp_reg = -1, fp_xmm = -1;
    size_t fp_move = SIZE_MAX;  // the FMOV_G2F
    if (load && defer_guards_ && vec_cache_active_ && cur_insts_ && cur_op_index_ < fp_load_.size() && fp_load_[cur_op_index_])
        fp_move = cur_op_index_ + fp_load_[cur_op_index_];
    if (fp_move < SIZE_MAX && fp_load_[cur_op_index_] == 2 && !vec_allocator_active_) fp_move = SIZE_MAX;
    if (fp_move < SIZE_MAX && fp_load_[cur_op_index_] == 2 && (*cur_insts_)[cur_op_index_ + 1].op == IROp::LOAD_MEM) {
        fp_xmm = 0;  // the first of a pair; XMM1 and XMM2 can hold a run's values
    } else if (fp_move < SIZE_MAX) {
        fp_reg = (*cur_insts_)[fp_move].dest & 31;
        if (vec_allocator_active_) vec_prepare_operands(0, uint32_t(1) << fp_reg);
        fp_xmm = vec_xmm(fp_reg);
    }

    // An earlier access of this block already checked this address (scan_covered_guards): no gate compare.
    // The access stays a registered fault site, so a host fault still recovers through its fault exit. An
    // acquire load keeps its alignment check, which is not part of the gate.
    // In unguarded mode (access_unguarded) every plain access is compiled the same way.
    const bool unguarded = defer_guards_ && decoded.cls != InstClass::LDAR && access_unguarded(inst.arm_pc);
    const bool tagged = data_tbi() && !unguarded;
    // A tagged integer LDP/STP can share one bounds and page test. The
    // first access must cover the entire pair before either access runs.
    // Leave the two native accesses and both recovery sites intact.
    // A core built before tagged addresses were enabled might have
    // invalidated instead of renewing. It keeps its old scalar path.
    const bool pair = tagged && !decoded.is_vec && use_cold_stubs() && pair_stubs_ready_ &&
        decoded.cls == (load ? InstClass::LDP : InstClass::STP) &&
        (mp.width == 4 || mp.width == 8) && cur_insts_ && skip_fixups_.empty();
    int prior = -1;
    if (pair && !deferred_guards_.empty()) {
        const DeferredGuard& prev = deferred_guards_.back();
        // A nonzero pair_end proves the matching next IR op. No emitted
        // instruction or control flow may intervene. Reserve the unmapped
        // effective address before the allocator can reuse it.
        if (prev.inst.op == inst.op && prev.pair_end && prev.pair_end == code_buf_used_ &&
            prev.state.op_index + 1 == cur_op_index_ && prev.inst.src1 == inst.src1 &&
            reg_vreg_[prev.effective] < 0)
            prior = prev.effective;
    }
    const bool covered = prior >= 0 || unguarded || (defer_guards_ && cur_op_index_ < guard_cover_.size() &&
        guard_cover_[cur_op_index_] != UINT32_MAX && guard_checked_[guard_cover_[cur_op_index_]] &&
        decoded.cls != InstClass::LDAR);
    if (unguarded) {
        core_->unguarded_accesses.fetch_add(1, std::memory_order_relaxed);
        record_unguarded_ = true;
    }

    memory_fault_stub_ = 0;
    // An unguarded integer access emits a flag-neutral MOV: RFLAGS stay for a nearby select or branch. Each half of a pair must
    // qualify independently. A fault exit recomputes the flags if the setter's inputs are still there; else NZCV is published first.
    NzcvRecompute fault_nzcv;
    if (cur_op_index_ < loop_nzcv_head_ && loop_nzcv_.active) fault_nzcv = loop_nzcv_;
    const bool may_keep = unguarded && !decoded.is_vec && !decoded.pc_relative && !tagged && (!load || !sext_load_requested(inst));
    if (may_keep && flags_wanted_after_access(inst, fault_nzcv)) {
        if (!fault_nzcv.active && !host_flags_match_pstate()) {
            emit_materialize_flags(flags_from_sub_, rax_holds_next_pc_ || reg_vreg_[RAX] >= 0);
            // The pack leaves host CF in the saved (inverted ARM C) form.
            flags_from_sub_ = true;
            flags_match_pstate_ = true;
        }
    } else {
        clobber_flags(false, /*preserve_gprs=*/true);
    }
    GprScope regs(*this);
    const uint16_t outer = unavailable_gprs();
    int address, value = -1;
    if (prior >= 0) {
        address = prior;
        regs.hold(prior);
        if (!load) value = ensure_vreg(inst.src2);
    } else if (load || fp_store_xmm >= 0) address = ensure_vreg(inst.src1);
    else ensure_two_vregs(inst.src1, inst.src2, &address, &value);
    regs.hold(address);
    if (value >= 0) regs.hold(value);
    // A tagged address (guest data TBI) is untagged in a copy: the access
    // and its checks use `effective`, the guest register keeps its tag.
    // With lazy_tag the copy goes to the gate as it is and only the cold
    // tail strips it; either way `effective` has no tag past the gate.
    // For a zero displacement the destination can also supply the count.
    // For a displaced stack access, LEA must run first: borrow the gate's
    // existing scratch for the count, never the tagged guest register.
    // A loop with tag_count_reg_ reads the count from there instead.
    const bool lazy_tag = !covered && lazy_tag_strip(mp.width * 2);  // a pair tests both halves at once
    if (lazy_tag) core_->lazy_tag_accesses.fetch_add(1, std::memory_order_relaxed);
    const bool bzhi = !lazy_tag && untag_with_bzhi();
    const bool stack_bzhi = bzhi && mp.offset && decoded.rn == 31 && !covered;
    const auto clear_tag = [&](int dst, int src, int count) {
        // BZHI reads both operands before writing. VEX.W1.0F38 F5 /r,
        // inverted R, B and vvvv. Keep the index independent of src.
        if (tag_count_reg_ >= 0) {
            count = tag_count_reg_;  // the loop holds 56 there (select_arch_pins)
        } else if (dst == src) {
            // Only the low byte of the index is consumed. REX selects
            // SPL..DIL instead of the legacy high bytes, or R8B..R15B.
            if (count >= 4) emit_byte(count < 8 ? 0x40 : 0x41);
            emit_byte(0xb0 | (count & 7));
            emit_byte(56);
        } else {
            emit_mov_imm32_zext(count, 56);
        }
        emit_byte(0xc4);
        emit_byte(0x42 | (dst < 8 ? 0x80 : 0) | (src < 8 ? 0x20 : 0));
        emit_byte(0x80 | ((count ^ 15) << 3));
        emit_byte(0xf5);
        emit_byte(0xc0 | ((dst & 7) << 3) | (src & 7));
    };
    int effective = address;
    // A covered access whose cover is the access just before it, with nothing
    // emitted since, finds its untagged address in that access's scratch: the
    // access wrote no register but its result, and its cold paths preserve the
    // scratch. The cover proves the same base value and offset.
    int same = -1;
    int32_t same_disp = 0;
    if (covered && prior < 0 && tagged && defer_guards_ && !deferred_guards_.empty() &&
        cur_op_index_ < guard_cover_.size()) {
        const DeferredGuard& prev = deferred_guards_.back();
        if (prev.end && prev.end == code_buf_used_ && guard_cover_[cur_op_index_] == prev.state.op_index &&
            reg_vreg_[prev.effective] < 0 && !(unavailable_gprs() & (1u << prev.effective))) {
            same = prev.effective;
            same_disp = prev.disp;
        }
    }
    // With no gate or page checks, only the access needs the sum. A tagged
    // pointer still needs the addition before removing the top byte.
    const bool fold_offset = covered && !tagged;
    const int32_t disp = same >= 0 ? same_disp : prior >= 0 ? mp.width : fold_offset ? static_cast<int32_t>(offset) : 0;
    // A dying address temporary is already a private copy. Retire its
    // owner before masking it in place, keeping the host pinned until
    // after the load. Never change an architectural or passable value,
    // or an implicit input to a fault snapshot.
    const bool consume = same < 0 && load && !mp.offset && tagged && !bzhi && defer_guards_ &&
        !decoded.is_vec && decoded.cls != InstClass::LDP && decoded.cls != InstClass::LDAR &&
        !rp_mirrors_ && !carry_holds_sources_ && !(outer & (1u << address)) &&
        inst.src1 > 32 && inst.src1 != inst.dest && reg_vreg_[address] == inst.src1 &&
        vreg_last_use_this_op(inst.src1);
    if (same >= 0) {
        effective = same;
        regs.hold(effective);
    } else if (consume) {
        kill_vreg(inst.src1);
        if (!lazy_tag) emit_untag_data_address(effective, true);
    } else if (prior < 0 && !fold_offset && (mp.offset || tagged)) {
        effective = regs.scratch();
        // WIN_REG holds the window base here: the bound compare below reads its header page too.
        if (!mp.offset && bzhi) {
            clear_tag(effective, address, effective);
        } else if (mp.offset) {
            emit_byte(rex(true, effective >= 8, false, address >= 8));
            emit_byte(0x8D);
            emit_modrm_disp(effective, address, static_cast<int32_t>(mp.offset));
            if (!stack_bzhi && !lazy_tag) emit_untag_data_address(effective, true);
        } else {
            emit_mov_reg(effective, address);
            if (!lazy_tag) emit_untag_data_address(effective, true);
        }
    }
    // A covered access needs no scratch register for the compare.
    const int temp = covered ? -1 : regs.scratch();
    if (stack_bzhi) clear_tag(effective, effective, temp);
    // The page-check scratch doubles as the integer load result. A covered
    // store or a load directly into a pin or XMM needs neither use.
    const int pin = load && fp_xmm < 0 && defer_guards_ ? pin_for_dest(inst.dest) : -1;
    const bool need_result = load && fp_xmm < 0 && pin < 0;
    const int page = (!covered || need_result) ? regs.scratch(need_result ? inst.dest : -1) : -1;

    std::vector<size_t> cold;
    if (decoded.cls == InstClass::LDAR && mp.width > 1) {
        // Aligned x86 loads are atomic and acquire ordered. Leave unaligned
        // accesses on the existing interpreter path instead of allowing a
        // native access to tear across a cache-line/page boundary. Before the
        // gate: the checked path rejoins at the access.
        // TEST r/m8, imm8 checks the low address bits without a scratch copy.
        // Force REX for SPL..DIL and extend the register number for R8B..R15B.
        if (effective >= 4) emit_byte(effective < 8 ? 0x40 : 0x41);
        emit_byte(0xF6); emit_byte(modrm(3, 0, effective & 7)); emit_byte(mp.width - 1);
        cold.push_back(emit_jcc_rel32_placeholder(5));
    }
    // The gate reads 0 while some page needs software checks, which can start
    // while this code runs: never hoist it out of a loop. A width without a
    // table entry compares with the window limit and tests the flag instead.
    bool gated = false;
    size_t checked = 0;
    uint8_t span = mp.width;
    if (!covered) {
        if (pair && cur_op_index_ + 1 < cur_insts_->size()) {
            const IRInst& next = (*cur_insts_)[cur_op_index_ + 1];
            if (next.op == inst.op && next.arm_pc == inst.arm_pc && next.src1 == inst.src1) {
                const auto second = load ? next.load_mem_params() : next.store_mem_params();
                if (second.width == mp.width && second.offset == mp.offset + mp.width)
                    span = mp.width * 2;
            }
        }
        const int outside = emit_window_bound_cmp(effective, span, temp, true);
        gated = outside == kJccAE;
        if (gated) {
            checked = emit_jcc_rel32_placeholder(outside);
        } else {
            cold.push_back(emit_jcc_rel32_placeholder(outside));
            emit_test_software_checks();
            checked = emit_jcc_rel32_placeholder(5);  // JNE
        }
    }
    const uint8_t required = Memory::GUEST_PAGE_MAPPED |
        (load ? Memory::GUEST_PROT_READ : Memory::GUEST_PROT_WRITE);
    const uint8_t mask = required | Memory::GUEST_PAGE_UFFD_MISSING;
    if (defer_guards_) {
        // Fast path falls through to the access; the software page checks
        // and the fault exit follow the block (flush_deferred_guards). The
        // GPR/vector state is captured here, where both cold paths divert,
        // exactly as the inline fault exit below would see it.
        DeferredGuard guard{inst, effective, temp, page, span, required, mask,
                            0, checked, 0, false, gated,
                            std::move(cold), capture_guard_state()};
        if (fault_nzcv.active) guard.state.nzcv = fault_nzcv;
        guard.covered = covered;
        guard.lazy_tag = lazy_tag;
        guard.run = open_fp_run();
        guard.access = code_buf_used_;
        // Placeholder recovery offset: flush_deferred_guards patches the
        // registered site with the real stub offset before publication.
        memory_fault_stub_ = 1;
        const uint64_t sites_before = fault_sites_added_;
        int written = -1;  // the GPR the access writes
        if (load && fp_xmm >= 0) {
            // movss/movsd xmm, [WIN_REG + effective + disp]: zeroes the bits above, as
            // the MOVQ of the FMOV_G2F did. A fault leaves the XMM untouched.
            register_memory_fault_site();
            emit_byte(mp.width == 8 ? 0xF2 : 0xF3);
            emit_byte(rex(false, fp_xmm >= 8, effective >= 8, true));
            emit_byte(0x0F); emit_byte(0x10);
            emit_modrm_sib_win(fp_xmm, effective, disp);
            (fp_reg < 0 ? fp_load_scratch_ : fp_load_done_) = fp_move;
        } else if (load) {
            // LDRSB/LDRSH/LDRSW: one sign-extending load (see sext_load_).
            const bool sext = sext_load_requested(inst);
            // `page` stays the tail's scratch: a pin the load writes must keep its value until the load succeeds.
            const int into = pin >= 0 ? pin : page;
            emit_load_mem(into, effective, disp, mp.width, sext, true);
            if (sext) sext_load_done_ = cur_op_index_;
            set_vreg_reg(inst.dest, into);
            written = into;
        } else if (fp_store_xmm >= 0) {
            // Move the low bits, without changing the XMM or floating-point
            // environment. The original guard, access width and fault site
            // still describe the same guest store.
            register_memory_fault_site();
            emit_byte(mp.width == 8 ? 0xF2 : 0xF3);
            emit_byte(rex(false, fp_store_xmm >= 8, effective >= 8, true));
            emit_byte(0x0F); emit_byte(0x11);
            emit_modrm_sib_win(fp_store_xmm, effective, disp);
        } else {
            emit_store_mem(effective, disp, value, mp.width, true);
        }
        if (gated && span != mp.width) guard.pair_end = code_buf_used_;
        guard.end = written == effective ? 0 : code_buf_used_;
        guard.disp = disp;
        guard.has_site = fault_sites_added_ == sites_before + 1;
        guard.site_index = fault_last_site_;
        memory_fault_stub_ = 0;
        deferred_guards_.push_back(std::move(guard));
        if (cur_op_index_ < guard_checked_.size()) guard_checked_[cur_op_index_] = covered || gated;
        if (load && fp_xmm >= 0 && fp_reg >= 0) {
            // After the capture: the fault exit sees the layout before the load.
            vec_cache_mark_dirty(fp_reg);
            if (fp_cache_active_) fp_zero_hi(fp_reg);  // the lo-only cache keeps v_hi in memory
        }
        return true;
    }
    // Inline checks (no deferred tail): the open gate or a clear flag jumps over them.
    const size_t bypass_pages = emit_jmp_rel32_placeholder();
    patch_jcc_rel32(checked, static_cast<int32_t>(code_buf_used_ - (checked + 6)));
    std::vector<GuardJump> passed = emit_guard_page_checks(effective, temp, page, mp.width,
                                                           required, mask, gated);
    passed.push_back({bypass_pages, true});
    const size_t cold_offset = code_buf_used_;
    for (size_t p : cold)
        patch_jcc_rel32(p, static_cast<int32_t>(cold_offset - (p + 6)));
    emit_memory_fault_exit(inst, true);
    const size_t access = code_buf_used_;
    patch_guard_jumps(passed, access);
    if (load) {
        // The result uses a scratch register, leaving the original address
        // and every mapped architectural value intact if the load faults.
        const bool sext = sext_load_requested(inst);
        emit_load_mem(page, effective, 0, mp.width, sext, true);
        if (sext) sext_load_done_ = cur_op_index_;
        set_vreg_reg(inst.dest, page);
    } else {
        emit_store_mem(effective, 0, value, mp.width, true);
    }
    return true;
}
// A single Q-register load or store, or one element of a single-lane LD1/ST1
// (Lean): the scalar guard above at width 16 or the element size, then one
// access between guest memory and the register's pinned XMM, or XMM0 and cpu.v
// when it is not cached (MOVUPD for a Q register, PINSR/PEXTR for a lane). A
// fault leaves the register and memory untouched, so the fault exit interprets
// the whole instruction. Unguarded mode (access_unguarded) drops the gate
// compare as for a scalar access. A 16-byte access may cross a page in bytes
// 8-15, so its page checks stay in its own tail rather than the shared stubs
// (the 16-byte stub serves integer pairs only). Adjacent Q transfers from
// one tagged pair can share a 32-byte inline check. LD1/ST1 lists of Q registers
// always check the entire span in software before the first transfer.
bool FrostJIT::compile_guarded_vector(const IRInst& inst) {
    if (!defer_guards_ || !fault_sites_ || !guest_memory_ || !window_base_ || !inst.arm_pc) return false;
    bool load;
    uint64_t offset = 0;
    unsigned count;
    int reg, width, lane = -1;
    if (inst.op == IROp::SIMD_STRUCT_LANE) {
        const NativeStructureParams p = inst.native_structure_params();
        if (!has_sse41()) return false;  // compile_simd_lane_ steps the instruction instead
        load = p.load; count = p.count; reg = p.first & 31; width = p.size; lane = p.lane;
    } else if (inst.op == IROp::SIMD_LD16) {
        const auto p = inst.ld16_params();
        load = true; offset = p.offset; count = p.count ? p.count : 1; reg = inst.dest & 31; width = 16;
    } else {
        const auto p = inst.st16_params();
        load = false; offset = p.offset; count = p.count ? p.count : 1; reg = inst.src2 & 31; width = 16;
    }
    const int64_t disp = static_cast<int64_t>(offset);
    if (disp < INT32_MIN || disp > INT32_MAX) return false;
    // Check a whole LD1/ST1 list before changing any destination. Broadcast
    // STP uses a repeated register and keeps its existing pair emitter.
    const bool list = lane < 0 && count >= 2 && count <= 4 &&
        (load || !inst.st16_params().broadcast);
    if (count != 1 && !list) return false;
    const bool unguarded = !list && access_unguarded(inst.arm_pc);
    if (unguarded) {
        core_->unguarded_accesses.fetch_add(1, std::memory_order_relaxed);
        record_unguarded_ = true;
    }

    // LDP/STP Q produces two adjacent accesses from a single instruction.
    // Test the complete span, but keep each native fault site and its own
    // architectural state. Never borrow an address across emitted code.
    int prior = -1;
    int span = width;
    int reuse = -1;
    int32_t delta = 0;
    const bool tagged_q = !list && lane < 0 && !unguarded && data_tbi() && use_cold_stubs() &&
        cur_insts_ && skip_fixups_.empty();
    if (tagged_q) {
        if (!deferred_guards_.empty()) {
            const DeferredGuard& prev = deferred_guards_.back();
            if (prev.pair_end && prev.pair_end == code_buf_used_ &&
                prev.state.op_index + 1 == cur_op_index_ && prev.inst.op == inst.op &&
                prev.inst.src1 == inst.src1 && reg_vreg_[prev.effective] < 0) {
                if (prev.width == 32 && prev.inst.arm_pc == inst.arm_pc)
                    prior = prev.effective;
                // Reuse only the already normalized address, never the guard,
                // across distinct instructions. The prior gate or its cold
                // checks proved it lies below 2^46: a nonnegative signed
                // displacement cannot carry into bit 56.
                if (prev.width == 16 && prev.inst.arm_pc + 4 == inst.arm_pc &&
                    inst.src1 > 32 && inst.src1 < 4096) {
                    const auto old = load ? prev.inst.ld16_params().offset : prev.inst.st16_params().offset;
                    const uint64_t distance = offset - old;
                    if (distance <= INT32_MAX) {
                        reuse = prev.effective;
                        delta = static_cast<int32_t>(distance);
                    }
                }
            }
        }
        if (prior < 0 && cur_op_index_ + 1 < cur_insts_->size()) {
            const IRInst& next = (*cur_insts_)[cur_op_index_ + 1];
            if (next.op == inst.op && next.arm_pc == inst.arm_pc && next.src1 == inst.src1) {
                DecodedInst decoded;
                const auto n = load ? next.ld16_params().count : next.st16_params().count;
                const auto off = load ? next.ld16_params().offset : next.st16_params().offset;
                if (n <= 1 && off == offset + 16 &&
                    decode(decoded, fetch_code(inst.arm_pc)) &&
                    decoded.is_vec && decoded.cls == (load ? InstClass::LDP : InstClass::STP))
                    span = 32;
            }
        }
    }
    const bool covered = unguarded || prior >= 0;
    const bool lazy_tag = !covered && !list && lazy_tag_strip(span);
    if (lazy_tag) core_->lazy_tag_accesses.fetch_add(1, std::memory_order_relaxed);
    memory_fault_stub_ = 0;
    // As for a scalar access, but RFLAGS stay only if the fault exit has a recipe; otherwise NZCV is stored and they are given up.
    NzcvRecompute fault_nzcv;
    if (cur_op_index_ < loop_nzcv_head_ && loop_nzcv_.active) fault_nzcv = loop_nzcv_;
    if (NzcvRecompute recipe; lane < 0 && unguarded && flags_wanted_after_access(inst, recipe) && recipe.active) fault_nzcv = recipe;
    else clobber_flags(false, /*preserve_gprs=*/true);
    const int address = prior >= 0 ? prior : reuse >= 0 ? reuse : ensure_vreg(inst.src1);
    GprScope regs(*this);
    regs.hold(address);
    int effective = address;
    if (reuse >= 0) {
        if (delta) {
            emit_byte(rex(true, reuse >= 8, false, reuse >= 8));
            emit_byte(0x8D);
            emit_modrm_disp(reuse, reuse, delta);
        }
    } else if (!covered && (disp || data_tbi())) {
        effective = regs.scratch();
        if (disp) {
            emit_byte(rex(true, effective >= 8, false, address >= 8));
            emit_byte(0x8D);
            emit_modrm_disp(effective, address, static_cast<int32_t>(disp));
        } else {
            emit_mov_reg(effective, address);
        }
        if (!lazy_tag) emit_untag_data_address(effective, true);  // WIN_REG holds the window base: the bound compare reads it too
    }
    // An unguarded access has no compare and no page checks, so it needs neither scratch register.
    // Each is reserved before the next allocation, which would otherwise hand out the same register.
    int temp = -1, page = -1;
    if (!covered) {
        temp = regs.scratch();
        page = regs.scratch();
    }
#ifdef FROST_CHECK_EFFECTS
    // The guard and its failure path precede each checked transfer. A
    // cached store reads its pin without writing any host register. An
    // uncached transfer stages through XMM0, including partial lanes.
    auto check_transfer = [&](size_t begin, int xmm) {
        InstructionEffects effects;
        instruction_effects(inst, effects);  // the operands the vector cache loaded
        if (xmm < 0) effects.xmm_clobbers = 1;
        check_body(inst.arm_pc, begin, effects);
    };
#endif
    if (list) {
        const uint8_t required = Memory::GUEST_PAGE_MAPPED |
            (load ? Memory::GUEST_PROT_READ : Memory::GUEST_PROT_WRITE);
        const auto passed = emit_guard_page_checks(effective, temp, page, 16 * count,
                                                   required, required | Memory::GUEST_PAGE_UFFD_MISSING, true);
        const size_t failed = code_buf_used_;
        emit_memory_fault_exit(inst, false);
        patch_guard_jumps(passed, code_buf_used_);
        // A page can be lost to a shortened file. A store's transfers are fault sites: they change nothing that the exit above
        // commits, and the step repeats the ones already done. A load's transfers are not, since each changes a register: as in
        // emit_memory_guard, both ends of the span are touched first, while the state is still the one before the instruction.
        for (const unsigned at : {0u, 16 * count - 1}) {
            if (!load) break;
            append_fault_site(code_buf_used_, failed);
            emit_byte(rex(false, temp >= 8, effective >= 8, true));  // movzx temp, byte [WIN_REG + effective + at]
            emit_byte(0x0F); emit_byte(0xB6);
            emit_modrm_sib_win(temp, effective, static_cast<int32_t>(at));
        }
        for (unsigned i = 0; i < count; ++i) {
            const int v = (reg + i) & 31;
            const int xmm = vec_xmm(v);
#ifdef FROST_CHECK_EFFECTS
            const size_t begin = code_buf_used_;
#endif
            if (!load) {
                if (xmm < 0) load_v16(0, v);
                append_fault_site(code_buf_used_, failed);
            }
            emit_byte(0x66);  // movupd between XMM and [WIN_REG + effective + 16*i]
            emit_byte(rex(false, xmm >= 8, effective >= 8, true));
            emit_byte(0x0F); emit_byte(load ? 0x10 : 0x11);
            emit_modrm_sib_win(xmm >= 0 ? xmm : 0, effective, 16 * i);
            if (load) {
                if (xmm >= 0) vec_cache_mark_dirty(v);
                else store_v16(0, v);
            }
#ifdef FROST_CHECK_EFFECTS
            check_transfer(begin, xmm);
#endif
        }
        return true;
    }
    std::vector<size_t> cold;
    bool gated = false;
    size_t checked = 0;
    if (!covered) {
        const int outside = emit_window_bound_cmp(effective, span, temp, true);
        gated = outside == kJccAE;
        if (gated) {
            checked = emit_jcc_rel32_placeholder(outside);
        } else {
            cold.push_back(emit_jcc_rel32_placeholder(outside));
            emit_test_software_checks();
            checked = emit_jcc_rel32_placeholder(5);  // JNE
        }
    }
    const uint8_t required = Memory::GUEST_PAGE_MAPPED |
        (load ? Memory::GUEST_PROT_READ : Memory::GUEST_PROT_WRITE);
    const uint8_t mask = required | Memory::GUEST_PAGE_UFFD_MISSING;
    DeferredGuard guard{inst, effective, temp, page, static_cast<uint8_t>(span), required, mask,
                        0, checked, 0, false, gated, std::move(cold), capture_guard_state()};
    if (fault_nzcv.active) guard.state.nzcv = fault_nzcv;
    guard.covered = covered;
    guard.lazy_tag = lazy_tag;
    guard.run = open_fp_run();
    guard.access = code_buf_used_;
    memory_fault_stub_ = 1;  // placeholder; flush_deferred_guards patches the site
    const uint64_t sites_before = fault_sites_added_;
    // instruction_effects made the register resident when the block caches vectors (a lane load reads it too).
    const int pinned = (lane < 0 || !fp_cache_active_) ? vec_xmm(reg) : -1;
    auto access = [&](int xmm) {
        register_memory_fault_site();
        emit_byte(0x66);
        if (lane < 0) {
            // movupd xmm, [WIN_REG + effective + disp]: 66 REX(R=xmm, X=index, B=1) 0F 10/11.
            emit_byte(rex(false, xmm >= 8, effective >= 8, true));
            emit_byte(0x0F); emit_byte(load ? 0x10 : 0x11);
        } else {
            // pinsrb/w/d/q or pextrb/w/d/q with [WIN_REG + effective] and the lane as imm8.
            emit_byte(rex(width == 8, xmm >= 8, effective >= 8, true));
            if (load && width == 2) {
                emit_byte(0x0F); emit_byte(0xC4);
            } else {
                emit_byte(0x0F); emit_byte(0x3A);
                emit_byte(load ? (width == 1 ? 0x20 : 0x22) : (width == 1 ? 0x14 : width == 2 ? 0x15 : 0x16));
            }
        }
        emit_modrm_sib_win(xmm, effective, prior >= 0 ? 16 : unguarded ? static_cast<int32_t>(disp) : 0);
        if (lane >= 0) emit_byte(static_cast<uint8_t>(lane));
    };
    if (load) {
        if (pinned < 0 && lane >= 0) load_v16(0, reg);  // the other lanes stay
        access(pinned >= 0 ? pinned : 0);
        if (pinned >= 0) {
            vec_cache_mark_dirty(reg);
        } else {
            store_v16(0, reg);
        }
    } else {
        if (pinned < 0) {
            load_v16(0, reg);
        }
        access(pinned >= 0 ? pinned : 0);
    }
#ifdef FROST_CHECK_EFFECTS
    check_transfer(guard.access, pinned);
#endif
    if (tagged_q && gated && cur_op_index_ + 1 < cur_insts_->size() &&
        (*cur_insts_)[cur_op_index_ + 1].op == inst.op)
        guard.pair_end = code_buf_used_;
    guard.has_site = fault_sites_added_ == sites_before + 1;
    guard.site_index = fault_last_site_;
    memory_fault_stub_ = 0;
    deferred_guards_.push_back(std::move(guard));
    return true;
}
// The fault exit reads only the host-register mappings, their dirty bits and
// the vector cache's live layout and dirty flags. Lean's demand allocator
// may reuse an XMM between the access and deferred recovery emission.
FrostJIT::GuardState FrostJIT::capture_guard_state() const {
    GuardState state;
    for (int r = 0; r < 16; ++r) state.reg_vreg[r] = reg_vreg_[r];
    state.op_index = cur_op_index_;
    state.dirty_mask = dirty_host_regs_;
    if (const NzcvRecompute* pending = pending_nzcv()) state.nzcv = *pending;
    std::memcpy(state.vec_dirty, vec_dirty_, sizeof(state.vec_dirty));
    std::memcpy(state.vec_valid, vec_valid_, sizeof(state.vec_valid));
    std::memcpy(state.vec_cache, vec_cache_, sizeof(state.vec_cache));
    std::memcpy(state.vec_owner, vec_xmm_owner_, sizeof(state.vec_owner));
    std::memcpy(state.vec_pinned, vec_pinned_, sizeof(state.vec_pinned));
    state.vec_count = vec_pinned_count_;
    state.vec_active = vec_cache_active_;
    return state;
}
void FrostJIT::swap_guard_state(GuardState& state) {
    GuardState live = capture_guard_state();
    live.nzcv = nzcv_lazy_;
    for (int r = 0; r < 16; ++r) {
        if (reg_vreg_[r] < 0) continue;
        vreg_home_[reg_vreg_[r]] = -1;
        vreg_dirty_[reg_vreg_[r]] = false;
        reg_vreg_[r] = -1;
    }
    for (int r = 0; r < 16; ++r) {
        const int v = state.reg_vreg[r];
        if (v < 0) continue;
        reg_vreg_[r] = v;
        vreg_home_[v] = r;
        vreg_dirty_[v] = (state.dirty_mask >> r) & 1;
    }
    dirty_host_regs_ = state.dirty_mask;
    nzcv_lazy_ = state.nzcv;
    std::memcpy(vec_dirty_, state.vec_dirty, sizeof(state.vec_dirty));
    std::memcpy(vec_valid_, state.vec_valid, sizeof(state.vec_valid));
    std::memcpy(vec_cache_, state.vec_cache, sizeof(state.vec_cache));
    std::memcpy(vec_xmm_owner_, state.vec_owner, sizeof(state.vec_owner));
    std::memcpy(vec_pinned_, state.vec_pinned, sizeof(state.vec_pinned));
    vec_pinned_count_ = state.vec_count;
    vec_cache_active_ = state.vec_active;
    state = live;
}
// Emit each deferred guard's cold code after the block: the software page
// checks (jumping back to the access when they pass) and the recoverable
// fault exit, with the state captured at the access temporarily installed.
void FrostJIT::patch_guard_jumps(const std::vector<GuardJump>& jumps, size_t target) {
    for (const GuardJump& j : jumps) {
        if (j.jmp) patch_jmp_rel32(j.offset, static_cast<int32_t>(target - (j.offset + 5)));
        else patch_jcc_rel32(j.offset, static_cast<int32_t>(target - (j.offset + 6)));
    }
}
std::vector<FrostJIT::GuardJump> FrostJIT::emit_guard_page_checks(int effective, int temp, int page,
                                                                  int width, uint8_t required,
                                                                  uint8_t mask, bool bound) {
    std::vector<size_t> fail;  // rel8 to the end of the sequence
    std::vector<GuardJump> passed;
    if (bound) {
        // A closed gate diverts every address: check the real bound first.
        fail.push_back(emit_jcc_rel8_placeholder(
            static_cast<uint8_t>(emit_window_bound_cmp(effective, width, temp, false))));
    }
    emit_mov_reg(page, effective);
    emit_shift_imm8(page, 5, 12);
    // check: temp = page_flags[page] through the pointer in the header page, so
    // the tail embeds no host address. Byte-sized and/cmp; a crossing access
    // repeats the check with its last page, which then matches and leaves.
    const size_t check = code_buf_used_;
    emit_load(temp, WIN_REG, Memory::JIT_PAGE_FLAGS_OFF);
    const uint8_t index = rex(false, temp >= 8, page >= 8, temp >= 8);
    if (index != 0x40) emit_byte(index);
    emit_byte(0x0F); emit_byte(0xB6);  // movzx temp32, byte [temp + page]
    if ((temp & 7) == 5) {
        emit_byte(modrm(1, temp & 7, 4)); emit_byte(sib(0, page & 7, temp & 7)); emit_byte(0);
    } else {
        emit_byte(modrm(0, temp & 7, 4)); emit_byte(sib(0, page & 7, temp & 7));
    }
    auto alu8 = [&](int kind, uint8_t imm) {  // and/cmp temp8, imm8 (REX for spl..dil, r8b..)
        if (temp >= 4) emit_byte(rex(false, false, false, temp >= 8));
        emit_byte(0x80); emit_byte(modrm(3, kind, temp & 7)); emit_byte(imm);
    };
    alu8(4, mask);
    alu8(7, required);
    fail.push_back(emit_jcc_rel8_placeholder(5));  // JNE
    if (width > 1) {
        emit_byte(rex(true, temp >= 8, false, effective >= 8));  // lea temp, [effective + width - 1]
        emit_byte(0x8D);
        emit_modrm_disp(temp, effective, width - 1);
        emit_shift_imm8(temp, 5, 12);
        emit_cmp_reg(temp, page);
        passed.push_back({emit_jcc_rel32_placeholder(4), false});  // JE: same page
        emit_mov_reg(page, temp);
        emit_byte(0xEB);  // jmp check
        emit_byte(static_cast<uint8_t>(static_cast<int8_t>(check - (code_buf_used_ + 1))));
    } else {
        passed.push_back({emit_jmp_rel32_placeholder(), true});
    }
    for (size_t p : fail) patch_jcc_rel8(p, static_cast<int8_t>(code_buf_used_ - (p + 2)));
    return passed;
}
constexpr bool FrostJIT::cold_stub_register(int r) {
    for (int allocatable : ALLOC_REGS)
        if (allocatable == r) return true;
    return false;
}
// Called once before a JIT's first block. A page-check stub takes the address in
// its register, preserves every register and returns ZF set when the access may
// proceed. The fault exit takes the guest PC in RAX and ends the frame, whichever
// block jumps to it: both frame layouts return the same way.
void FrostJIT::emit_cold_stubs() {
    const size_t start = code_buf_used_;
    static constexpr int widths[] = {1, 2, 4, 8, 16};
    static_assert(std::size(widths) == std::extent_v<decltype(guard_stub_), 1>);
    const size_t count = data_tbi() ? std::size(widths) : std::size(widths) - 1;
    for (int reg = 0; reg < 16; ++reg) {
        if (!cold_stub_register(reg)) continue;
        const int first = reg == RAX ? RCX : RAX;
        const int second = reg == RDX ? RCX : RDX;
        for (size_t w = 0; w < count; ++w) {
            for (int write = 0; write < 2; ++write) {
                guard_stub_[reg][w][write] = static_cast<uint32_t>(code_buf_used_);
                const uint8_t required = Memory::GUEST_PAGE_MAPPED |
                    (write ? Memory::GUEST_PROT_WRITE : Memory::GUEST_PROT_READ);
                emit_push(first);
                emit_push(second);
                const std::vector<GuardJump> passed = emit_guard_page_checks(
                    reg, first, second, widths[w], required,
                    required | Memory::GUEST_PAGE_UFFD_MISSING, true);
                // test rsp,rsp: a nonzero register clears ZF for the failing path.
                emit_byte(0x48); emit_byte(0x85); emit_byte(0xE4);
                patch_guard_jumps(passed, code_buf_used_);
                emit_pop(second);
                emit_pop(first);
                emit_ret();
            }
        }
    }
    fault_exit_stub_ = static_cast<uint32_t>(code_buf_used_);
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_push(RAX);  // aligns the call; the frame return drops it
    emit_call_abs(reinterpret_cast<void*>(&jit_fault_step));
    frame_exit_stub_ = static_cast<uint32_t>(code_buf_used_);
    emit_frame_return(false);
    const uint32_t stop_return = static_cast<uint32_t>(code_buf_used_);
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(false);
    emit_fp_step_stub();
    for (const bool dbl : {false, true}) {
        nan_fix_stub_[dbl] = static_cast<uint32_t>(code_buf_used_);
        emit_packed_nan_fix_body(dbl);
        emit_ret();
        fma_nan_fix_stub_[dbl] = static_cast<uint32_t>(code_buf_used_);
        emit_fma_nan_fix_body(dbl);
        emit_ret();
    }
    // Only ahead of every block: one compiled earlier has its own setup.
    const bool shared_entry = chain_skip_enabled() && core_ == this && start == 0;
    const size_t enter = code_buf_used_;
    if (shared_entry) {
        emit_entry_setup(kChainSkipFrameBytes);
        emit_return_ring_setup(stop_return);
        emit_byte(0xFF); emit_byte(0xE2);  // jmp rdx
        emit_quick_stubs();
    }
    if (code_buf_overflow_) {
        code_buf_used_ = start;
        code_buf_overflow_ = false;
        return;
    }
    core_->pin_code_range(start, code_buf_used_);
    pair_stubs_ready_ = count == std::size(widths);
    cold_stubs_ready_ = true;
    if (shared_entry) enter_ = reinterpret_cast<EnterFn>(code_buf_ + enter);
}
void FrostJIT::flush_deferred_guards() {
    for (DeferredGuard& g : deferred_guards_) {
        // A covered access has no gate jump and no page checks to reach: only its fault exit follows.
        size_t tail = code_buf_used_;
        size_t checked = SIZE_MAX, stripped = SIZE_MAX;
        uint32_t target = 0;
        const bool integer_pair = g.width == 16 && g.pair_end &&
            (g.inst.op == IROp::LOAD_MEM || g.inst.op == IROp::STORE_MEM);
        if (g.lazy_tag) {
            // A tag, a closed gate or a bad address. `effective` is the access's own scratch, so what reuses it after
            // the access (a pair's second half, a covered access) finds no tag in it on this path either.
            emit_untag_data_address(g.effective, true);
            stripped = emit_jcc_rel32_placeholder(emit_window_bound_cmp(g.effective, g.width, g.temp, true) ^ 1);
        }
        size_t call = code_buf_used_;
        if (g.covered) {
            // nothing: the tail starts at the fault exit
        } else if (g.gated && (g.width <= 8 || integer_pair) && use_cold_stubs() && cold_stub_register(g.effective)) {
            const int width = g.width == 1 ? 0 : g.width == 2 ? 1 : g.width == 4 ? 2 : g.width == 8 ? 3 : 4;
            target = guard_stub_[g.effective][width][(g.required & Memory::GUEST_PROT_WRITE) ? 1 : 0];
            emit_stub(0xE8, target);
            checked = emit_jcc_rel32_placeholder(4);  // JE
        } else {
            patch_guard_jumps(emit_guard_page_checks(g.effective, g.temp, g.page, g.width,
                                                     g.required, g.mask, g.gated), g.access);
        }
        size_t stub = code_buf_used_;
        const size_t at = g.state.op_index;
        swap_guard_state(g.state);
        emit_carry_writes(at);
        if (g.run) {
            const size_t repeated = emit_fp_run_replay(g.run);
            patch_jmp_rel32(repeated, static_cast<int32_t>(code_buf_used_ - (repeated + 5)));
        }
        emit_memory_fault_exit(g.inst, true);
        swap_guard_state(g.state);
        // Keep the hot self-loop and its normal exits together. Pack recovery
        // backwards in the same leased chunk, so it retires with its block.
        // Only the shared guard call, the conditional returns and the terminal
        // jump to fault_exit_stub_ are relative. Never move inline page checks or a run's repeat, which calls a stub.
        if (has_selfloop_slot_ && !g.run && data_tbi() && (g.covered || checked != SIZE_MAX) && g.has_site &&
            use_cold_stubs() && core_->recycles_code_ && !recording_ && !code_buf_overflow_) {
            const size_t bytes = code_buf_used_ - tail;
            const size_t dest = code_lease_end_ - bytes;
            std::memmove(code_buf_ + dest, code_buf_ + tail, bytes);
            patch_jmp_rel32(code_lease_end_ - 5, static_cast<int32_t>(fault_exit_stub_ - code_lease_end_));
            code_buf_used_ = tail;
            stub += dest - tail;
            if (checked != SIZE_MAX) checked += dest - tail;
            if (stripped != SIZE_MAX) stripped += dest - tail;
            call += dest - tail;
            tail = dest;
            code_lease_end_ = dest;
        }
        if (!g.covered) patch_jcc_rel32(g.sw_jump, static_cast<int32_t>(tail - (g.sw_jump + 6)));
        if (checked != SIZE_MAX) {
            patch_call_rel32(call, code_buf_ + target);
            patch_jcc_rel32(checked, static_cast<int32_t>(g.access - (checked + 6)));
        }
        if (stripped != SIZE_MAX) patch_jcc_rel32(stripped, static_cast<int32_t>(g.access - (stripped + 6)));
        for (size_t p : g.cold)
            patch_jcc_rel32(p, static_cast<int32_t>(stub - (p + 6)));
        if (g.has_site) {
            const uint64_t entry = fault_sites_[g.site_index].load(std::memory_order_relaxed);
            fault_sites_[g.site_index].store((entry & ~uint64_t(0xFFFFFFFF)) | stub,
                                             std::memory_order_relaxed);
            for (const size_t site : g.more_sites)
                fault_sites_[site].store((fault_sites_[site].load(std::memory_order_relaxed) & ~uint64_t(0xFFFFFFFF)) | stub,
                                         std::memory_order_relaxed);
        }
    }
    deferred_guards_.clear();
    memory_fault_stub_ = 0;
}
// ── FrostJIT::compile_ir_mem ───────────────────────────────────────────
// Handles LOAD_MEM, STORE_MEM, LOAD_REG, STORE_REG. These are the only
// IR ops that touch cpu.regs[]/cpu.v[].lo/memory directly via the
// regalloc-aware helpers (load_vreg_to_reg, store_reg_to_vreg,
// emit_load_mem, emit_store_mem, emit_load_arm, emit_store_arm).
// A lazy LOAD_REG whose consumer did not fold it: load it now. Nothing ran
// since the LOAD_REG, so cpu.regs[] still holds the value it would have read.
void FrostJIT::materialize_lazy_load() {
    if (lazy_load_vreg_ < 0) return;
    const int v = lazy_load_vreg_;
    lazy_load_vreg_ = -1;
    const int d = alloc_reg();
    emit_load_arm(d, lazy_load_arch_);
    set_vreg_reg(v, d);
}
int FrostJIT::compile_ir_mem(const IRInst& inst) {
    switch (inst.op) {
        case IROp::LOAD_REG:
            // dest = arm64_reg[src1]. src1 is the ARM64 reg index.
            //
            // If the ARM reg vreg (src1, in 0..31) is already cached in a
            // host reg — e.g., because a previous FP_F2I / FP_I2F / FMOV_F2G
            // wrote directly to it via store_reg_to_vreg(src1, RAX) without
            // going through STORE_REG — reuse the cached value. Otherwise
            // we would emit a load from cpu.regs[src1], which is STALE
            // (the dirty vreg hasn't been flushed yet). This was the root
            // cause of `fcvtzs w1, d0; add w19, w19, w1` losing the
            // conversion result: FP_F2I cached vreg 1, then LOAD_REG v34, x1
            // reloaded the stale cpu.regs[1] instead of the cached vreg 1.
            {
                kill_vreg(inst.dest);
                // Read only by the CMP that follows, and the register's value
                // is in cpu.regs[] (not cached): the compare reads it there.
                if (cur_op_index_ < lazy_load_.size() && lazy_load_[cur_op_index_] &&
                    vreg_home_[inst.src1] < 0) {
                    lazy_load_vreg_ = inst.dest;
                    lazy_load_arch_ = inst.src1;
                    return 0;
                }
                int d;
                if (rp_mirrors_ && inst.src1 <= 30 && vreg_home_[inst.src1] >= 0 &&
                    !vreg_dirty_[inst.src1]) {
                    // A clean copy of the register is in a host register (loaded by the entry, or left by an earlier temporary):
                    // the temporary takes the host register over, and the copy goes (memory still holds the value).
                    const int s = vreg_home_[inst.src1];
                    vreg_home_[inst.src1] = -1;
                    reg_vreg_[s] = -1;
                    set_vreg_reg(inst.dest, s);
                    rp_bind(inst.src1, inst.dest);
                    return 0;
                }
                if (inst.src1 <= 31 && vreg_home_[inst.src1] >= 0) {
                    int s = vreg_home_[inst.src1];
                    d = alloc_reg_excluding(s, -1, inst.dest);
                    emit_mov_reg(d, s);
                } else {
                    d = alloc_reg(rp_mirrors_ && inst.src1 <= 30 ? rp_want_host_[inst.src1] : -1, inst.dest);
                    emit_load_arm(d, inst.src1);
                }
                set_vreg_reg(inst.dest, d);
                rp_bind(inst.src1, inst.dest);
            }
            return 0;
        case IROp::STORE_REG:
            // arm64_reg[dest] = src1. Write to cpu.regs[dest].
            //
            // Phase 2 (self-loop pins): KEEP dest cached after the
            // store and DEFER the cpu.regs[] write. The value stays in a
            // register (a pinned loop-carried vreg in its pin, or the
            // transferred reg of a dead src1) marked DIRTY; the block's own
            // later LOAD_REG reads reuse the cached register, and the loop
            // exit (the self-loop fall-through, which runs
            // flush_all_vregs before returning OR chaining) writes it back to
            // cpu.regs[dest] ONCE. Per loop iteration this replaces a store→
            // cpu.regs→load round trip with pure register traffic.
            //
            // This kind of deferral uses keep_store_dest_ exclusively
            // for self-loop blocks (Carry writes below use exit snapshots), whose
            // exits always flush: a self-loop's taken edge is the loop-back
            // (taken target == start_pc, so the exit is the fall-through →
            // shared epilogue with flush_all_vregs). Call-like ops (interpreter, BL/BLR, SVC)
            // are excluded from pinning — they read cpu.regs[] directly and
            // would see the stale (deferred) value.
            //
            //   * Pinned arch vreg (arch_pin_[dest] >= 0): move src1 into the
            //     pin (the loop reads it from there), mark dest dirty.
            //   * Unpinned, src1 dead after this op: transfer src1's register
            //     to dest (dest stays hot for its later reads), dirty.
            //   * src1 == dest: dest's own reg already holds the value, dirty.
            //   * Otherwise (src1 still live): old behavior — eager store to
            //     cpu.regs[dest], kill the dest mapping.
            // src1 itself is never touched (stays cached in its reg).
            {
                // Keep a written value only where flag preparation and the back edge leave it
                // intact. Reserve R8 for read-only pins in the narrower loops selected by
                // select_arch_pins. Never steal another guest register's pin.
                if (inst.dest <= 30 && keep_store_dest_) {
                    int pin = arch_pin_[inst.dest];
                    if (pin >= 0) {
                        int s = ensure_vreg(inst.src1);
                        if (s != pin) emit_mov_reg(pin, s);
                        if (vreg_home_[inst.dest] != pin) {
                            if (vreg_home_[inst.dest] >= 0) {
                                dirty_host_regs_ &= ~(1u << vreg_home_[inst.dest]);
                                reg_vreg_[vreg_home_[inst.dest]] = -1;
                            }
                            vreg_home_[inst.dest] = pin;
                            reg_vreg_[pin] = inst.dest;
                        }
                        // Deferred store: dest lives in its pin, dirty.
                        vreg_dirty_[inst.dest] = true;
                        dirty_host_regs_ |= (1u << pin);
                        vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
                        return 0;
                    }
                    int s = ensure_vreg(inst.src1);
                    const bool s_safe =
                        (s != RAX && s != RCX && s != RDX && s != R8) &&
                        !(pinned_host_regs_ & (1u << s));
                    if (s_safe && inst.src1 == inst.dest) {
                        // Self-store: dest's own reg already holds the value.
                        vreg_dirty_[inst.dest] = true;
                        dirty_host_regs_ |= (1u << s);
                        vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
                        return 0;
                    }
                    if (s_safe &&
                        vreg_last_use_op_[inst.src1] <= static_cast<int>(cur_op_index_)) {
                        // src1 dead after this op — transfer its reg to dest.
                        if (vreg_home_[inst.dest] >= 0) {
                            dirty_host_regs_ &= ~(1u << vreg_home_[inst.dest]);
                            reg_vreg_[vreg_home_[inst.dest]] = -1;
                            vreg_home_[inst.dest] = -1;
                        }
                        vreg_home_[inst.dest] = s;
                        reg_vreg_[s] = inst.dest;
                        vreg_home_[inst.src1] = -1;
                        vreg_dirty_[inst.src1] = false;
                        vreg_dirty_[inst.dest] = true;
                        dirty_host_regs_ |= (1u << s);
                        vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
                        return 0;
                    }
                    // src1 still live (or its reg is unsafe) — eager store.
                    emit_store_arm(inst.dest, s);
                    kill_vreg(inst.dest);
                    return 0;
                }
                rp_unbind(inst.dest);
                for (CarryWrite& w : carry_writes_) {
                    if (w.store != static_cast<int>(cur_op_index_)) continue;
                    // A rematerializable constant has no spill slot contents: the exits write it themselves.
                    const auto constant = jit_consts_.find(inst.src1);
                    if (w.constant != (constant != jit_consts_.end())) {
                        w.through = w.store;
                        break;
                    }
                    if (w.constant) w.value = constant->second;
                    kill_vreg(inst.dest);
                    return 0;
                }
                if (const auto constant = jit_consts_.find(inst.src1); constant != jit_consts_.end() &&
                    vreg_home_[inst.src1] < 0 && vreg_last_use_this_op(inst.src1) && inst.dest <= 31) {
                    // Nothing else wants the constant in a register: store it as an immediate if it fits.
                    const int64_t c = static_cast<int64_t>(constant->second);
                    if (static_cast<int64_t>(static_cast<int32_t>(c)) == c) {
                        emit_store_arm_imm32(inst.dest, static_cast<int32_t>(c));
                        kill_vreg(inst.dest);
                        return 0;
                    }
                }
                int s = ensure_vreg(inst.src1);
                emit_store_arm(inst.dest, s);
                // Kill any stale dest mapping (dest's value is now in cpu.regs).
                if (inst.dest <= 31) {
                    kill_vreg(inst.dest);
                }
                rp_bind(inst.dest, inst.src1);
            }
            return 0;
        case IROp::LOAD_MEM: {
            const MemParams mp = inst.load_mem_params();
            // Memory access via emit_load_mem. The slow path calls
            // jit_load_mem_slow (clobbers caller-saved regs); the fast
            // path uses RAX/RDX/RCX/R10 internally. Now that
            // load_vreg_to_reg is cache-aware, we only need to flush
            // caller-saved dirty vregs — callee-saved vregs (R12/R13/
            // R15) survive the C call and load_vreg_to_reg will mov
            // from them correctly.
            //
            // replaced O(max_vreg_) flush + 6-reg
            // invalidate loop with two O(popcount) bitmask walks.
            resolve_nzcv_lazy();  // the slow path's helper can raise a guest fault
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            // Fast path: if src1 is a dead scratch vreg already cached in
            // RAX, keep it there (skip the flush→reload sandwich). The
            // address is consumed by emit_load_mem, which then OVERWRITES
            // RAX with the loaded data — so drop src1's mapping afterwards
            // (safe: src1 is dead, and its value was consumed as the base).
            //
            // Direct-index fast path (indexed addressing, 2026-08-21): the
            // emitter NEVER destroys the address register, so a src1 cached
            // in a CALLEE-SAVED reg (an arch pin — the common loop-carried
            // pointer shape) rides the SIB index directly: no staging copy
            // into RAX at all. Only taken when neither keep applies; the
            // full MEM_CLOBBER flush+invalidate still protects other live
            // vregs from the slow-path C call.
            const bool keep_rax =
                vreg_fast_keep_candidate(inst.src1, RAX, inst.dest);
            const int ahome = vreg_home_[inst.src1];
            // A pinned destination skips its SEXT (see sext_load_), so this
            // path must extend whenever the guarded load would have.
            const bool sext = sext_load_requested(inst);
            if (!keep_rax && ahome >= R12 && ahome <= R15) {
                flush_dirty_host_regs(MEM_CLOBBER);
                flush_scratch_host_regs(MEM_CLOBBER);
                invalidate_host_regs(MEM_CLOBBER);
                emit_load_mem(RAX, ahome, static_cast<int32_t>(mp.offset),
                              mp.width, sext);
            } else {
                uint16_t kept = load_vreg_to_reg_fast(RAX, inst.src1,
                                                      inst.dest, MEM_CLOBBER);
                emit_load_mem(RAX, RAX, static_cast<int32_t>(mp.offset),
                              mp.width, sext);
                if (kept & (1u << RAX)) kill_vreg(inst.src1);
            }
            if (sext) sext_load_done_ = cur_op_index_;
            // Keep dest cached in RAX (set_vreg_reg) instead of storing to
            // memory: the loaded value is usually consumed immediately
            // (STORE_REG / next op), and store_reg_to_vreg would kill the
            // mapping so the consumer reloads from the stack slot — a
            // redundant sandwich. The epilogue flushes dest if the block ends
            // before it's read.
            set_vreg_reg(inst.dest, RAX);
            return 0;
        }
        case IROp::STORE_MEM: {
            const MemParams mp = inst.store_mem_params();
            // Same as LOAD_MEM: only flush caller-saved dirty vregs.
            resolve_nzcv_lazy();
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            // Fast path for both operands: if src1/src2 are dead scratch
            // vregs already cached in RAX/RCX, keep them there. emit_store_mem
            // (indexed-address variant, 2026-08-21) PRESERVES both RAX (the
            // addr rides the SIB index — never copied or destroyed) and RCX
            // (pushed/popped around the slow call), so kept mappings stay
            // valid after the store. Decide BOTH operands BEFORE flushing
            // so src2's cache isn't wiped by src1's flush, then
            // flush+invalidate only the non-kept regs.
            bool keep1 = vreg_fast_keep_candidate(inst.src1, RAX, inst.dest);
            bool keep2 = vreg_fast_keep_candidate(inst.src2, RCX, inst.dest);
            // Direct-index fast path (2026-08-21): operands cached in
            // CALLEE-SAVED regs (arch pins) are passed straight to the
            // emitter — the address rides the SIB index and the value is
            // read from its own register, so the pin→RAX/RCX staging movs
            // disappear. Only when neither keep applies (a keep is cheaper
            // still); the full MEM_CLOBBER flush+invalidate still runs.
            const int ahome = vreg_home_[inst.src1];
            const int vhome = vreg_home_[inst.src2];
            if (!keep1 && !keep2 &&
                ahome >= R12 && ahome <= R15 &&
                vhome >= R12 && vhome <= R15) {
                flush_dirty_host_regs(MEM_CLOBBER);
                flush_scratch_host_regs(MEM_CLOBBER);
                invalidate_host_regs(MEM_CLOBBER);
                emit_store_mem(ahome, static_cast<int32_t>(mp.offset),
                               vhome, mp.width);
                return 0;
            }
            uint16_t kept_mask = 0;
            if (keep1) kept_mask |= (1u << RAX);
            if (keep2) kept_mask |= (1u << RCX);
            flush_dirty_host_regs(MEM_CLOBBER & ~kept_mask);
            flush_scratch_host_regs(MEM_CLOBBER & ~kept_mask);
            invalidate_host_regs(MEM_CLOBBER & ~kept_mask);
            if (!keep1) load_vreg_to_reg(RAX, inst.src1);
            if (!keep2) load_vreg_to_reg(RCX, inst.src2);
            emit_store_mem(RAX, static_cast<int32_t>(mp.offset), RCX, mp.width);
            return 0;
        }
        default:
            return -1;  // not handled — caller falls through
    }
}
} // namespace arm64emu
