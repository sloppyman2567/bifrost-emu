// BlockCompiler.cpp — FrostJIT block translation.
//
// translate_block() translates the ARM64 block at a guest pc to x86-64 code and publishes it. A new block that
// compile_quick (QuickStart.cpp) can take skips stages 1 to 6. The stages, in order; BlockBuild.hpp holds what they hand on:
//   1. form_block (BlockFormation.cpp): decode and translate to IR, and decide where the block ends.
//   2. optimize_block: the IR passes (IR/Passes/).
//   3. prepare_block_frame (BlockFrame.cpp): size the frame, choose the vector or scalar FP cache.
//   4. emit_block_prologue (BlockPrologue.cpp): the block's entries and a loop's pins.
//   5. plan_block_ops (LeanPrescan.cpp): the per-op plan.
//   6. compile_block_ops: each IR op to x86 (compile_ir_inst in FrostJIT.cpp, CodeGen/).
//   7. emit_block_epilogue, emit_block_cold_code, make_block_entry (BlockEpilogue.cpp): exits, cold code, the table entry.
// A block that is mostly interpreter steps stops after 1 and runs in the interpreter.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "FrostJIT/Carry/HotLoop.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
namespace arm64emu {
// BIFROST_PROF sampling-flag toggle (see Bifrost's System/Core/Emulator/JitBridge.cpp).
extern thread_local bool prof_in_translate;
bool bifrost_prof_active();
struct ProfTranslateGuard {
    bool active_, saved_;
    ProfTranslateGuard() : active_(bifrost_prof_active()), saved_(prof_in_translate) {
        if (active_) prof_in_translate = true;
    }
    ~ProfTranslateGuard() { if (active_) prof_in_translate = saved_; }
};
extern thread_local bool bl_call_disabled_;
extern thread_local bool blr_call_disabled_;
// Clears what the last block left in the members that emitters read.
void FrostJIT::reset_block_state() {
    call_interp_branch_patches_.clear();
    branch_target_patches_.clear();
    skip_fixups_.clear();
    rax_holds_next_pc_ = false;
    flags_in_host_ = false;
    flags_match_pstate_ = false;
    flags_from_sub_ = false;
    fp_raw_flags_op_ = kNoFpRawFlags;
    fp_select_end_ = 0;
    fp_run_last_ = SIZE_MAX;
    nzcv_lazy_ = NzcvRecompute{};
    loop_nzcv_ = NzcvRecompute{};
    late_nzcv_ = NzcvRecompute{};
    nzcv_scan_ok_ = false;
    chain_target_pc_ = 0;
    unchainable_end_ = false;
    indirect_exit_ = false;
    followed_calls_open_.clear();
    followed_call_next_ = 0;
    struct_store_sites_.clear();
    has_selfloop_slot_ = false;
    selfloop_stop_hoisted_ = false;
    loop_copied_ = 0;
    loop_takes_time_ = false;
    countdown_pin_ = -1;
    selfloop_patch_off_ = 0;
    selfloop_target_off_ = 0;
    selfloop_reconcile_after_ = false;
    block_has_side_exit_ = false;
    carry_loop_side_reg_pass_ = false;
    carry_exits_.clear();
    carry_exit_next_ = 0;
    carry_profile_ = nullptr;
    lean_budget_ = nullptr;
    lean_counts_ = false;
    near_budget_at_ = SIZE_MAX;
    loop_ticks_ = nullptr;
    carry_trip_jcc_ = SIZE_MAX;
    compiled_side_exits_.clear();
    deferred_side_exits_.clear();
    has_taken_chain_slot_ = false;
    taken_chain_patch_off_ = 0;
    taken_chain_target_pc_ = 0;
    inlined_ranges_.clear();
    flag_deps_scratch_.clear();
    flag_store_skipped_ = false;
    chain_entry_off_ = 0;
    chain_entry_pc_off_ = 0;
    block_calls_out_ = false;
    rp_mirrors_ = false;
    carry_writes_.clear();
    carry_holds_sources_ = false;
    rp_entry_ = false;
    rp_entry_layout_ = 0;
    rp_entry_n_ = 0;
    rp_stub_n_ = 0;
    regs_entry_off_ = 0;
    regs_entry_pc_off_ = SIZE_MAX;
    rp_taken_layout_ = 0;
    rp_target_pc_[0] = rp_target_pc_[1] = 0;
    rp_target_entry_[0] = rp_target_entry_[1] = 0;
    rp_unbind_all();
    late_fall_pc_ = 0;
    frame_return_off_ = SIZE_MAX;
    num_stack_slots_ = 0;
    vreg_slot_[32] = 0;  // XZR is not a scratch register; preserve its lazy sentinel
    vec_cache_reset();
    regalloc_stats_reset();
    allocation_events_.clear();
    allocation_profile_active_ = !dbg().regalloc_profile.empty();
    profile_sections_active_ = dbg().cpu_profile;
    profile_body_begin_ = SIZE_MAX;
    profile_ranges_.clear();
    // Only clear the vreg arrays up to the previous block's max_vreg_+1,
    // not all 4096 entries. Most blocks use only a few dozen vregs.
    int clear_limit = prev_max_vreg_ + 1;
    if (clear_limit > 4096) clear_limit = 4096;
    for (int i = 0; i < clear_limit; i++) {
        vreg_home_[i] = -1;
        vreg_dirty_[i] = false;
        vreg_last_use_[i] = 0;  // reset LRU timestamps
    }
    for (int i = 0; i < NUM_HOST_REGS; i++) reg_vreg_[i] = -1;
    max_vreg_ = 0;
    dirty_host_regs_ = 0;  // reset dirty-bitmask
}
// Whether the interpreter runs the whole block: one that is mostly interpreter steps is faster without the entry, exit and spills
// around each step (__multf3 and __divtf3, cut into about 20 tiny blocks, were 100 to 200 times slower).
bool FrostJIT::runs_interpreted(BlockBuild& b) const {
    // The JIT has a known register-state corruption entering glibc's
    // malloc/free safe-linked freelist code (PROTECT_PTR head reads as 0,
    // corrupting the heap). Blocks inside glibc's allocator hot region
    // run via the interpreter, which is the correct baseline. The region
    // is matched by name + file offset so it survives ASLR.
    if (dbg().malloc_interp) {
        const uint64_t off = b.emu.libc_object_relative_offset(b.start_pc);
        // malloc/free/calloc/realloc + internal _int_malloc/_int_free.
        if (off != ~uint64_t(0) && off >= 0x90480 && off <= 0x92800) return true;
    }
    for (const auto& inst : b.ir_block.insts)
        if (inst.op == IROp::CALL_INTERP) b.call_interp_ops++;
    // Not a block with an inlined leaf: the leaf's body and its implicit BL and RET break the start_pc + count * 4 model that the
    // interpreter's step count relies on.
    if (b.has_inlined_leaf || b.call_interp_ops * 2 <= b.instr_count) return false;
    if (dbg().class_prof) {
        static uint64_t dump_ct = 0;
        if (++dump_ct <= 300) {
            std::string cls_list;
            for (int k = 0; k < b.instr_count; k++) {
                try {
                    uint32_t raw = b.emu.mem().fetch_inst(b.start_pc + 4ull * k);
                    DecodedInst dd;
                    decode(dd, raw);
                    char buf[64];
                    snprintf(buf, sizeof(buf), " %d:%d/%08x", k, (int)dd.cls, raw);
                    cls_list += buf;
                } catch (...) {
                    cls_list += " X";
                }
            }
            fprintf(stderr, "[interp_only] pc=0x%llx n=%d aci=%d%s\n",
                    (unsigned long long)b.start_pc, b.instr_count, b.call_interp_ops,
                    cls_list.c_str());
        }
    }
    return true;
}
// Caches that decision, so that a later dispatch skips the decode and runs exactly instr_count interpreter steps.
void FrostJIT::publish_interpreted(const BlockBuild& b) {
    BlockEntry entry;
    entry.fn = nullptr;
    entry.interp_only = true;
    entry.interp_only_count = b.instr_count;
    entry.ends_with_branch = b.ir_block.ends_with_branch;
    entry.chain_target_pc = 0;
    entry.chained = false;
    entry.instr_count = b.instr_count;
    entry.verified_once = true;  // skip verify for interp-only
    attach_code_words(entry, !b.has_inlined_leaf);
    publish_or_stage(b.start_pc, entry);
    core_->blocks_translated++;
    core_->block_profile.interp_only++;
}
// What differential replay (BIFROST_JIT_VERIFY) must know, from the IR as translated.
void FrostJIT::classify_block(BlockBuild& b) {
    // Replay runs instr_count guest instructions again in the interpreter. A block with a BL_CALL runs its callee's too, and a
    // CALL_INTERP writes cpu.regs[] that the second run then starts from, so both would report differences that are not there.
    // make_block_entry leaves such blocks out of it. These are IR ops: with BL_CALL disabled a BL ends the block and replay is safe.
    for (auto& ir_inst : b.ir_block.insts) {
        if (ir_inst.op == IROp::BL_CALL || ir_inst.op == IROp::BLR_CALL) { b.has_bl_call = true; break; }
        if (ir_inst.op == IROp::CALL_INTERP) { b.has_call_interp = true; }
    }
    // SVC must be scanned in its own loop: the loop above breaks on the first
    // BL_CALL/BLR_CALL, so a block that ends `bl foo; ...; svc #0` (BL_CALL
    // does not end the block, SVC does) would leave has_svc false and let
    // verify re-execute a non-idempotent syscall on the interp re-run.
    for (auto& ir_inst : b.ir_block.insts) {
        if (ir_inst.op == IROp::SVC) { b.has_svc = true; break; }
    }
}
void FrostJIT::optimize_block(BlockBuild& b) {
    // Skip optimization for blocks containing BRCOND_SKIP: optimize_ir's
    // DCE could erase pure-dead ops inside the skip region, which would
    // invalidate the region's op count stored in the BRCOND_SKIP imm (the
    // compile-loop fixup target is an IR op index). The inlined bodies are
    // already tight native FP/GPR code; skipping the pass costs little.
    // It also keeps every scratch value within one guest instruction: one
    // first loaded or spilled inside the region would be missing on the path
    // around it.
    if (!dbg().no_opt && !b.has_brcond_skip) {
        optimize_ir(b.ir_block);
        sink_flag_setters(b.ir_block);
    }
    // Each op against its row in Ops.def and its parameter contract.
    // Validates what codegen is about to consume, after the optimizer.
    if (dbg().ir_validate) validate_ir_block(b.ir_block);
    if (profile_sections_active_ && dbg().pc_hist) note_carry_block(b.start_pc, b.ir_block);
    // BIFROST_DUMP_PC=0x... restricts the IR dump to a single block pc
    // (useful when BIFROST_JIT_DUMP would flood with thousands of blocks).
    if ((dbg().jit_dump && (!dbg().dump_pc || b.start_pc == dbg().dump_pc)) || b.start_pc == force_dump_pc_.load()) {
        fprintf(stderr, "══ Block @ 0x%llx (%d ARM instrs) ══\n",
                static_cast<unsigned long long>(b.start_pc), b.instr_count);
        dump_ir(b.ir_block);
    }
}
// Decides whether the block starts with a profile of its exits or its repeat (Carry/HotSide.cpp).
void FrostJIT::plan_carry_profile(BlockBuild& b) {
    // Profile only promoted, contiguous integer loops. A hot header
    // alone does not tell us how many passes execute per entry.
    static_assert(kCarryMaxExits <= 6);  // the two high bits of flipped mark a loop's profile
    if (b.counts_loop_length) {
        carry_profile_ = new_carry_profile();
        carry_profile_->block_pc = b.start_pc;
        carry_profile_->flipped = kLoopLengthProfile;
        carry_profile_->budget = kLoopLengthPasses;
        return;
    }
    if (b.loop_ticks) {
        loop_ticks_ = new_lean_budget();
        *loop_ticks_ = b.loop_ticks;
        return;
    }
    b.repeat_candidate = b.carry_hot && b.carry_formation && mt_active() &&
            !dbg().no_chain && !dbg().no_carry_follow &&
            !b.ir_block.insts.empty() && b.ir_block.insts.back().op == IROp::BRCOND_FALLTHRU &&
            !block_words_.empty() && (block_words_.back() & 0xfc000000u) == 0x14000000u &&  // B, not BL
            block_has_side_exit_ && !b.has_inlined_leaf && !block_stats_ && !dbg().no_pin &&
            !dbg().jit_slow_stores && !dbg().need_store_pc() && !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, b.start_pc) &&
            (dbg().no_native_libc || b.emu.native_libc_kind(b.start_pc) == NativeLibcKind::None) &&
            hot_carry_loop(b.ir_block.insts, b.start_pc);
    // The profile of a block with exits Carry formed (Carry/HotSide.cpp), unless it had its rounds.
    if (b.carry_formation && !dbg().no_carry_follow && block_has_side_exit_ && !b.profile_done && !b.region) {
        int n = 0;
        bool fits = true;
        for (const CarryExit& e : carry_exits_)
            if (b.repeat_candidate || e.eligible) { ++n; fits &= static_cast<int64_t>(e.pc - b.start_pc) == static_cast<int32_t>(e.pc - b.start_pc); }
        if (n > 0 && n <= kCarryMaxExits && fits && (b.repeat_candidate || !exits_foreseen(b))) {
            carry_profile_ = new_carry_profile();
            carry_profile_->block_pc = b.start_pc;
            if (b.repeat_candidate) carry_profile_->flipped = kCarryRepeatProfile;
            carry_profile_->budget = kCarryProfileBudget;
            if (b.wants_region && !b.repeat_candidate) carry_profile_->tail_pc = b.tail_pc;
            for (const CarryExit& e : carry_exits_) {
                if (!b.repeat_candidate && !e.eligible) continue;
                carry_profile_->branch_off[carry_profile_->exits] = static_cast<int32_t>(e.pc - b.start_pc);
                if (e.flipped) carry_profile_->flipped |= static_cast<uint8_t>(1u << carry_profile_->exits);
                ++carry_profile_->exits;
            }
        }
    }
    // Nothing left to learn about its exits: it counts entries until it is worth a region, and meanwhile learns where it goes next.
    if (!carry_profile_ && b.wants_region) {
        carry_profile_ = new_carry_profile();
        carry_profile_->block_pc = b.start_pc;
        carry_profile_->to_region = true;
        carry_profile_->tail_pc = b.tail_pc;
        carry_profile_->budget = dbg().region_after;
    }
}
void FrostJIT::compile_block_ops(const BlockBuild& b) {
    jit_consts_.clear();
    // Guarded-access cold paths are emitted after the block (emit_block_cold_code).
    deferred_guards_.clear();
    deferred_fp_steps_.clear();
    deferred_f2i_.clear();
    defer_guards_ = true;
    for (size_t i = 0; i < b.ir_block.insts.size(); i++) {
        const IRInst& inst = b.ir_block.insts[i];
        cur_op_index_ = i;
        if (fp_select_end_ && i > fp_select_end_) close_fp_select();
        // NZCV left out of memory (Flags.cpp): only the ops of its window may run before the next setter; anything else stores it first.
        // In a loop whose branch compares again (late_nzcv_) the window goes on to that branch and holds vector code too.
        if (nzcv_lazy_.active && !nzcv_lazy_safe_op(inst) && inst.op != IROp::ADDS && inst.op != IROp::SUBS && inst.op != IROp::TST &&
            !(late_nzcv_.active && (nzcv_window_vector(inst) || i + 1 == b.ir_block.insts.size())))
            resolve_nzcv_lazy();
        // Patch pending BRCOND_SKIP forward jumps: when the op AFTER the
        // skip region is reached, its code starts at the current offset, so
        // a region's jcc (emitted at the branch's position) must target it.
        // The fixup fires exactly once per skip (single-pass match).
        for (auto& f : skip_fixups_) {
            if (f.target_op == static_cast<int>(i)) {
                int32_t rel = static_cast<int32_t>(code_buf_used_ - (f.jcc_offset + 6));
                patch_jcc_rel32(f.jcc_offset, rel);
            }
        }
        if (lazy_load_vreg_ >= 0 && inst.op != IROp::SUBS) materialize_lazy_load();
        if (scaled_vreg_ >= 0 && inst.op != IROp::ADD && inst.op != IROp::LOAD_REG) materialize_scaled();
        // A loop of multiply-adds and its countdown: they have no GPR inputs, results or side exits.
        if (inst.op == IROp::SIMD_FP_FMA && !i && b.loop_block && !dbg().no_selfloop && !dbg().no_chain &&
            !dbg().need_store_pc() && !dbg().jit_verify &&
            !dbg().jit_slow_stores && !recording_ && !nzcv_lazy_.active) {
            if (unsigned count = compile_fp_group(inst)) {
                i += count - 1;
                continue;
            }
        }
        // Folded into an in-place update of a pinned register (scan_pin_inplace): the producer emits it all.
        if (i < pin_skip_.size() && pin_skip_[i]) continue;
        IRInst in_place;
        const IRInst* to_compile = &inst;
        const bool pin_in_place = i < pin_inplace_.size() && pin_inplace_[i];
        if (pin_in_place) {
            in_place = inst;
            in_place.dest = in_place.src1 = static_cast<uint16_t>(pin_inplace_[i] - 1);
            to_compile = &in_place;
        }
        const int pin_dest = !pin_in_place && i < pin_dest_.size() ? pin_dest_[i] - 1 : -1;
        if (pin_dest >= 0) {
            in_place = inst;
            in_place.dest = static_cast<uint16_t>(pin_dest);
            to_compile = &in_place;
        }
        if (!pin_alias_.empty() && inst.op != IROp::LOAD_REG) {
            // Operands that are a pinned register's value read the pin (scan_pin_reads).
            const auto alias = [&](uint16_t v) -> int { return v > 32 && v < 4096 ? pin_alias_[v] : 0; };
            const int handoff = pin_handoff_src_.empty() ? 0 : pin_handoff_src_[i];
            const int a1 = handoff ? handoff : (pin_in_place ? 0 : alias(to_compile->src1));
            const int a2 = alias(to_compile->src2);
            if (a1 || a2) {
                if (to_compile == &inst) in_place = inst;
                if (a1) in_place.src1 = static_cast<uint16_t>(a1 - 1);
                if (a2) in_place.src2 = static_cast<uint16_t>(a2 - 1);
                to_compile = &in_place;
            }
        }
        if (rp_mirrors_ && inst.dest > 32 && inst.dest < 4096) {
            rp_unbind_temp(inst.dest);
            rp_dest_hint_ = rp_pref_[inst.dest] ? rp_pref_[inst.dest] - 1 : -1;
        }
        pin_dest_active_ = pin_dest >= 0;
        nzcv_scan_ok_ = true;
        const bool compile_ended = compile_ir_inst(*to_compile);
        nzcv_scan_ok_ = false;
        // Past the last access whose fault exit needs the recompute, nothing sees NZCV before the setter.
        if (nzcv_lazy_.active && i >= nzcv_lazy_until_) nzcv_lazy_.active = false;
        pin_dest_active_ = false;
        rp_dest_hint_ = -1;
        if (compile_ended) break;
        const int pin_written = pin_in_place ? pin_inplace_[i] - 1 : pin_dest;
        // An in-place update leaves its pin too when a helper call before it dropped the pin: the op then reloaded the register.
        if (pin_written >= 0) finish_pin_dest(pin_written);
        if (pin_written >= 0 && pin_result_[i]) {
            // The new value is read after the STORE_REG: those readers get a copy, off the loop-carried chain.
            const int copy = alloc_reg();
            emit_mov_reg(copy, arch_pin_[pin_written]);
            set_vreg_reg(pin_result_[i], copy);
        }
        // A non-IMM op defining a vreg invalidates any const entry for it
        // (defensive; the monotonic allocator makes collisions impossible).
        if (inst.op != IROp::IMM) jit_consts_.erase(inst.dest);
        // Free host regs of vregs whose last use was this op. Dead vregs
        // are freed immediately, making room for new vregs without eviction.
        if (rp_mirrors_) {
            for (uint16_t v : kills_per_op_[i])
                if (v != inst.dest) rp_release(v);
        } else {
            // Use the original inputs, not a rewritten pin or fold. Match
            // the liveness scan: LOAD_REG has an architectural register
            // number, not a scratch input. Keep in-place results alive.
            auto release = [&](uint16_t v) {
                if (v > 31 && v <= vreg_last_use_high_ && v != inst.dest &&
                    vreg_last_use_op_[v] == static_cast<int>(i))
                    kill_vreg(v);
            };
            if (inst.op != IROp::LOAD_REG) {
                release(inst.src1);
                if (inst.src2 != inst.src1) release(inst.src2);
            }
        }
        // Dead-scratch-dest drop: if THIS op's dest is a scratch vreg
        // (33+) whose last use is at-or-before this op — never read as a
        // source, or read only in-place (dest == src1) — the value is dead
        // once the op has been emitted. Drop its host mapping NOW (no
        // spill) so it neither occupies a host reg for the rest of the
        // block nor gets written back by the epilogue's flush. Exact
        // because vreg numbers are block-local unique-per-definition
        // (VregAlloc monotonic) and the use-scan covers src1 and src2.
        if (inst.dest > 32 && inst.dest < 4096 &&
            vreg_last_use_op_[inst.dest] <= static_cast<int>(i)) {
            kill_vreg(inst.dest);
        }
    }
    kill_ops_ = 0;
    clear_plan();
    reset_vreg_uses();
}
// The code buffer or its chunk is full: drops what was emitted. True: a fresh chunk is ready, translate the block again. False: the
// interpreter runs it, for now or, once the budget is spent, for good.
bool FrostJIT::recover_from_overflow(const BlockBuild& b) {
    rewind_codegen(b.block_start);
    // The chunk is full, not the buffer: once more in a fresh one. A block is far smaller than a chunk. The recorder
    // has only its own buffer.
    if ((core_ != this || recycles_code_) && !recording_ && code_lease_end_ - b.block_start < kCodeChunk && take_code_lease()) {
        discard_staged();
        return true;
    }
    // A recording that does not fit leaves the block unrecorded; the budget is not the reason. Recycling is freeing
    // chunks: interpret for now and translate again once one is free (no fallback entry, no renewal).
    if (recording_ || lease_waiting_) {
        discard_staged();
        if (!recording_) core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // The budget is fixed for this JIT. Cache the failure so every
    // subsequent call does not repeat decode/IR/codegen before stepping.
    BlockEntry fallback;
    fallback.interp_only = true;
    fallback.interp_only_count = 1;
    fallback.instr_count = 1;
    fallback.verified_once = true;
    publish_or_stage(b.start_pc, fallback);
    core_->code_cache_overflows.fetch_add(1, std::memory_order_relaxed);
    core_->code_budget_exhausted_ = true;
    core_->renewal_wanted_.store(true, std::memory_order_relaxed);
    return false;
}
void FrostJIT::print_block_code(const BlockBuild& b) const {
    size_t code_len = code_buf_used_ - b.block_start;
    fprintf(stderr, "  → %zu bytes of x86 code @ %p:\n    ",
            code_len, static_cast<void*>(code_buf_ + b.block_start));
    for (size_t i = 0; i < code_len; i++) {
        fprintf(stderr, "%02x ", code_buf_[b.block_start + i]);
        if ((i & 31) == 31 && i + 1 < code_len) fprintf(stderr, "\n    ");
    }
    fprintf(stderr, "\n");
}
// ── translate_block ───────────────────────────────────────────────
uint64_t (*FrostJIT::translate_block(ExecutionContext& emu, uint64_t start_pc))(CPU*, ExecutionContext*) {
    ProfTranslateGuard prof_g;
    BIFROST_ZONE("translate block");
    BIFROST_ZONE_CPU_TIME(start_pc);
    struct CompileTimer {
        FrostJIT* jit;  // null: nobody reads the times (dump_compile_stats)
        std::chrono::steady_clock::time_point start = jit ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        ~CompileTimer() {
            if (!jit) return;
            const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
            jit->lean_compile_ns.fetch_add(ns, std::memory_order_relaxed);
            uint64_t max = jit->lean_compile_max_ns.load(std::memory_order_relaxed);
            while (ns > max && !jit->lean_compile_max_ns.compare_exchange_weak(
                       max, ns, std::memory_order_relaxed)) {}
        }
    } compile_timer{core_->block_stats_ ? core_ : nullptr};
    block_words_.clear();
    if (!code_buf_) return nullptr;
    // The first lease of a parallel compiler can also arrive while a full cache drains.
    // Do not poison the entire generation for a temporary miss, or reuse a sealed tail.
    if (!code_lease_end_ && !recording_ && !take_code_lease()) {
        if (lease_waiting_) {
            core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        core_->code_budget_exhausted_ = true;
    }
    if (core_->code_budget_exhausted_.load(std::memory_order_relaxed)) {
        core_->renewal_wanted_.store(true, std::memory_order_relaxed);  // retried: a renewal may have been refused
        BlockEntry fallback;
        fallback.interp_only = true;
        fallback.interp_only_count = fallback.instr_count = 1;
        fallback.verified_once = true;
        publish_or_stage(start_pc, fallback);
        core_->code_cache_budget_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    // BL_CALL (native call-within-block) does NOT compose with chain-skip:
    // a callee block entered at fn() inside jit_call_helper eventually
    // reaches the chain-skip cold exit (`mov rsp,rbp; pop×6; ret`), which
    // resets rsp to the chain root's frame and discards the BL_CALL /
    // jit_call_helper return address on the stack — corrupting the host
    // call chain (busybox id hung in do_wait after printing its output).
    // Chain-skip is on by default, so BL_CALL runs only under
    // BIFROST_NO_CHAIN_SKIP=1; otherwise BL uses a chain slot unless Carry
    // follows it inside this frame.
    bl_call_disabled_ = chain_skip_enabled();
    // Bisection gates: BIFROST_NO_BL_CALL / BIFROST_NO_BLR_CALL disable the
    // native call-within-block for that form only (BL/BLR falls back to a
    // plain block-end dispatch, or CALL_INTERP for BLR).
    static const bool no_bl_call_ = dbg().no_bl_call;
    static const bool no_blr_call_ = dbg().no_blr_call;
    bl_call_disabled_ = bl_call_disabled_ || no_bl_call_;
    blr_call_disabled_ = no_blr_call_;
    // A block that spent its entry budget is compiled for good (Carry/HotSide.cpp), never taken from the disk cache again.
    const bool may_count = dbg().carry && dbg().carry_after > 0 && !recording_ && !dbg().jit_verify;
    const bool carry_hot = may_count && core_->carry_hot_starts_.may_contain(start_pc) &&
                           with_table([&](const FrostJIT& t) { return t.carry_hot_.count(start_pc) != 0; });
    // Ahead of the first block, also one from the persistent cache: its code calls the stubs, and only a JIT that starts with
    // them has the shared entry setup. A guarded access exists only with fault sites and the window; a fault trace
    // needs each exit's block PC.
    if (!recording_ && !cold_stubs_ready_ && fault_sites_ && guest_memory_ && window_base_ && !dbg().fault_trace) {
        make_writable();
        code_buf_overflow_ = false;
        emit_cold_stubs();
        make_executable();
    }
    // Persistent cache (CacheRecording.cpp): reuse a translation an earlier process recorded. A block without one is
    // compiled below as if there were no cache; the recorder makes the record on its own thread.
    if (!recording_ && !carry_hot && disk_cache_ready(emu)) {
        if (auto cached = install_cached(emu, start_pc)) return cached;
        // Installing a cached body can also seal the compiler's last chunk.
        if (!code_lease_end_) {
            if (lease_waiting_) core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
            else core_->renewal_wanted_.store(true, std::memory_order_relaxed);
            return nullptr;
        }
    }
    // W^X: toggle the code buffer to writable before emitting x86 code.
    // (No-op if W^X is disabled or the buffer is already writable.)
    make_writable();
    current_start_pc_ = start_pc;
    compile_edge_mark_ = mt_edges_.size();
    code_buf_overflow_ = false;
    reset_block_state();
    struct FlagScanScope {
        bool& active;
        ~FlagScanScope() { active = false; }
    } flag_scan_scope{flag_scan_active_};
    flag_scan_active_ = true;
    BlockBuild b{emu, start_pc};
    b.block_start = code_buf_used_;
    b.ir_block.keep_guest_pc = recording_;
    b.ir_block.start_pc = start_pc;
    struct ReuseInsts {  // a block's IR keeps the memory of the one before
        std::vector<IRInst>& kept; std::vector<IRInst>& used;
        ReuseInsts(std::vector<IRInst>& k, std::vector<IRInst>& u) : kept(k), used(u) { used.swap(kept); used.clear(); }
        ~ReuseInsts() { used.swap(kept); }
    } reuse_insts{ir_insts_scratch_, b.ir_block.insts};
    ir_reset_vreg_alloc();
    b.lean_first = may_count;
    b.carry_hot = carry_hot;
    b.carry_now = dbg().carry && (!may_count || carry_hot);
    // On the timeline: which translation this is (its text names the guest pc; a pc seen again is a translation made again).
    BIFROST_ZONE_RENAME(b.carry_now ? "translate carry" : "translate lean");
    b.side_exits_allowed = !dbg().no_side_exit && !dbg().no_selfloop && !dbg().jit_verify && !dbg().enable_leaf_inline &&
                           !(mt_active() && dbg().no_chain) && !recording_;
    b.carry_formation = b.carry_now && b.side_exits_allowed;
    b.region = carry_hot && b.carry_formation && (region_now_ == start_pc || (core_->carry_tripped_.may_contain(start_pc) &&
               with_table([&](const FrostJIT& t) { return t.carry_regions_.count(start_pc) != 0; })));
    region_now_ = 0;
    const bool quick = compile_quick(b);
    if (!quick) {
        form_block(b);
        if (b.instr_count == 0) {
            make_executable();  // W^X: balance the make_writable() above
            return nullptr;
        }
        if (region_foreseen(b)) {  // nothing is emitted yet
            region_now_ = start_pc;
            make_executable();
            return translate_block(emu, start_pc);
        }
        if (runs_interpreted(b)) {
            publish_interpreted(b);
            make_executable();
            return nullptr;
        }
        classify_block(b);
        optimize_block(b);
        b.stack_bytes = prepare_block_frame(b.ir_block);  // the prologue chooses between this frame and the shared chain frame
        plan_carry_profile(b);
        emit_block_prologue(b);
        plan_block_ops(b);
        struct InstsScope {
            const std::vector<IRInst>*& slot;
            ~InstsScope() { slot = nullptr; }
        } insts_scope{cur_insts_};
        cur_insts_ = &b.ir_block.insts;
        compile_block_ops(b);
        if (fp_select_end_) close_fp_select();
        emit_block_epilogue(b);
        emit_block_cold_code(b);
        if (dbg().regalloc_stats) print_regalloc_stats(b);
        defer_guards_ = false;
        write_allocation_profile(b.block_start, b.epilogue_off, b.recovery_start);
        note_profile_sections(b.block_start, b.epilogue_off, b.recovery_start);
    }
    if (code_buf_overflow_) {
        const bool again = recover_from_overflow(b);
        make_executable();
        return again ? translate_block(emu, start_pc) : nullptr;
    }
    if (dbg().jit_dump || start_pc == force_dump_pc_.load()) print_block_code(b);
    BlockEntry entry = make_block_entry(b);
    entry.quick = quick;
    const auto fn = entry.fn;
    if (recording_) {  // publishes nothing
        capture_compile(*record_out_, start_pc, b.block_start, entry, b.has_inlined_leaf);
        prev_max_vreg_ = max_vreg_;
        make_executable();
        return nullptr;
    }
    // Store footprints serve differential replay alone (Dispatch.cpp, gated by the same flag); building them cost two
    // 4096-entry tables (36 KB cleared) per translated block.
    if (dbg().jit_verify) record_verification_stores(b.ir_block, start_pc, entry);
    attach_code_words(entry, !b.has_inlined_leaf || (loop_copied_ && entry.inlined_ranges().empty()));
    collect_edges(entry);
    if (!compiled_side_exits_.empty()) ++core_->side_exit_blocks;
    if (!mt_active()) {
        if (!compiled_side_exits_.empty()) side_exit_table_[start_pc] = compiled_side_exits_;
        else side_exit_table_.erase(start_pc);
    }
    // Save max_vreg_ so the next translate_block only clears what's needed.
    prev_max_vreg_ = max_vreg_;
    // Verify dirty_host_regs_ invariant (active in debug or with
    // BIFROST_REGALLOC_CHECK=1 — catches regalloc maintenance bugs).
    verify_dirty_host_regs_();
    if (staging_) {
        staged_entry_ = std::move(entry);
        staged_ = staged_linked_ = true;
    } else {
        publish_translation(start_pc, entry);
    }
    // W^X: toggle the code buffer back to executable before returning.
    // The block is fully emitted and patched; execution will read from it.
    make_executable();
    return fn;
}
// Publishes a native translation of any tier and links it with the table: back
// references, chaining in both directions and pending direct calls. The
// caller holds blocks_mutex_ exclusively.
void FrostJIT::publish_translation(uint64_t start_pc, const BlockEntry& entry) {
    publish_block(start_pc, entry);
    blocks_translated++;
    if (mt_active()) { link_mt_block(start_pc, edge_target(start_pc), blocks_[start_pc]); return; }
    // Maintain the back-reference index: this block's fall-through and
    // taken slots target T, so chain_back_references(T) finds it in O(k)
    // when T is translated later (e.g. a loop whose back-edge target is
    // only translated on the second iteration).
    const uint64_t target = entry.chain_target_pc, taken = entry.taken_chain_target_pc;
    if (target != 0) add_back_ref(target, start_pc);
    if (taken != 0 && taken != target) add_back_ref(taken, start_pc);
    // Try to chain this block to its already-translated target, and
    // also patch any existing blocks whose chain target is this block.
    // BIFROST_NO_CHAIN disables chaining for debugging.
    if (!dbg().no_chain) {
        try_chain_block(blocks_[start_pc]);
        chain_back_references(start_pc);
    }
    // Patch any direct BL call slots (from already-translated callers)
    // that target this block to call `fn` directly.
    if (direct_call_enabled())
        patch_pending_calls(start_pc, reinterpret_cast<const uint8_t*>(entry.fn));
    register_side_exit_stubs(start_pc);
}
void FrostJIT::publish_or_stage(uint64_t pc, const BlockEntry& entry) {
    if (recording_) return;
    if (!staging_) { publish_block(pc, entry); return; }
    staged_entry_ = entry;
    staged_ = true;
    staged_linked_ = false;
}
} // namespace arm64emu
