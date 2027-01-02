// BlockEpilogue.cpp — how a block is left: its exit code and chain slot, the cold code after it, and its table entry.
//
// translate_block (BlockCompiler.cpp) runs these after the last op. The taken path of a branch has its own exit
// (emit_taken_path_epilogue, Branch.cpp); this is the fall-through one.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <utility>
namespace arm64emu {
void FrostJIT::emit_block_epilogue(BlockBuild& b) {
    resolve_nzcv_lazy();  // never active here (the window ends at a setter inside the block); kept as the last guard
    b.epilogue_off = code_buf_used_;
    // Materialize pending host flags to cpu.pstate before returning.
    // If a flag-setting op (ADDS/SUBS/TST) was the last to touch flags
    // and no subsequent BRCOND consumed them, the flags are still in
    // the host CPU's RFLAGS but haven't been written to pstate. The
    // next block (or the interpreter) would see stale pstate.
    // clobber_flags() handles the flush+materialize+invalidate pattern.
    // When the exit target is static and overwrites NZCV before anything can
    // observe it (a block-limit fall-through or a direct B), the store is dead.
    bool exit_flags_are_dead = false;
    if (flags_in_host_ && !unchainable_end_ && !indirect_exit_) {
        if (!rax_holds_next_pc_)
            exit_flags_are_dead = exit_flags_dead(
                b.has_inlined_leaf ? b.cur_pc : b.start_pc + b.ir_block.count * 4);
        else if (!b.ir_block.insts.empty() && b.ir_block.insts.back().op == IROp::BRCOND_FALLTHRU)
            exit_flags_are_dead = exit_flags_dead(b.ir_block.insts.back().fallthru_params().target);
    }
    clobber_flags(exit_flags_are_dead);
    // Write back dirty architectural vregs before returning (so cpu.regs[]
    // is up to date); dead scratch values need no stack store at the exit.
    flush_all_vregs_exit();
    // Write back dirty vectors at the exit. Retained self-loops keep the
    // fixed loop core in XMM; their demand-allocated tail was committed
    // before the backedge so body-entry loads see the current values.
    vec_cache_writeback_all();
    if (!rax_holds_next_pc_) {
        // inline blocks' instr_count is not a contiguous
        // guest-pc count (the inlined leaf body + implicit BL/RET break
        // the linear model), so the fall-through next_pc is the builder's
        // cur_pc — the first untranslated instruction (BL+4 or the cap
        // point). Blocks without inlined leaves keep the cheap formula.
        uint64_t next_pc = b.has_inlined_leaf ? b.cur_pc : b.start_pc + b.ir_block.count * 4;
        late_fall_pc_ = next_pc;  // loaded below, on the right side of the slot
        // Fall-through (the block limit hit before any block-ender): the next
        // PC is statically known, so this block is chainable to it.
        if (!unchainable_end_ && chain_target_pc_ == 0) {
            chain_target_pc_ = next_pc;
        }
    }
    // ── PC store point ───────────────────────────────────────────
    // At this point, flags are materialized and vregs are flushed.
    // RAX holds the next PC (either from rax_holds_next_pc_ or the
    // static fall-through).
    // A static chain-skip exit stores it after the slot instead: a patched
    // slot jumps past the store, and every other way out of the slot (still
    // unpatched, an empty or revoked MT edge, the backward-edge checks) falls
    // into it. An indirect exit stores it after its lookup for the same reason.
    // Other unchainable exits keep the store here.
    const bool pc_after_slot = defer_pc_store() && (indirect_exit_ || !unchainable_end_);
    // A next pc not yet in RAX (late_fall_pc_) follows the slot with the store,
    // unless the slot reads RAX: an MT backward edge compares it with the stop
    // sentinel. mt_active() is read once; it can change during this compile.
    const bool mt = mt_active();
    const bool imm_after_slot = late_fall_pc_ && pc_after_slot &&
                                !(mt && chain_target_pc_ <= current_start_pc_);
    if (late_fall_pc_ && !imm_after_slot) emit_mov_imm_to_rax(late_fall_pc_);
    if (!pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
    // ── Chain-capable epilogue ────────────────────────────────────
    // For block chaining we jump directly from one block's epilogue to
    // the next block's prologue. The next prologue reloads RBX from
    // RDI (the System-V arg register) and stashes emu from RSI into its
    // frame slot, so before restoring our own callee-saved regs we copy
    // the live CPU/EMU pointers into RDI/RSI (emu re-read from the frame
    // slot — R14 is a free vreg register now).
    // When the block returns (unchained `ret`), clobbering RDI/RSI is
    // fine — they're caller-saved and the dispatcher doesn't read them
    // after the call. Under chain-skip nothing reads them: every chain
    // target (block, IBL hit) enters past its
    // prologue's `lea rbx` and the emulator store, and the MT slot and
    // IBL probe address the CPU through RBX. Only the ordinary layout's
    // slots jump to fn, whose prologue reads RDI=cpu / RSI=emu.
    if (chain_skip_enabled()) {
        // ── Chain-skip epilogue ─────────────────────────────────────
        // Chain edge layout: [slot] [cold exit]. The 5-byte slot is all
        // NOPs initially; patch_chain() overwrites it with `jmp rel32` →
        // successor's chain_entry (past its push/frame/reg-setup). The
        // successor reuses THIS block's 32 KB frame, so the callee-saved
        // regs are NOT restored on the chain edge — the cold exit
        // (`mov rsp,rbp; pop×6; ret`) is only reached when the slot is
        // still unpatched, at which point it restores the frame exactly as
        // the old `ret`+NOPs layout did. RBX/R14 already went to RDI/RSI
        // for the successor's prologue-agnostic body (it reads cpu/emu
        // from RDI/RSI at chain_entry just like fn does).
        // The fix-ups for the successor's register entry go in front of the slot (rp_fixup_exit).
        b.rp_exit_layout = (unchainable_end_ || indirect_exit_) ? 0 : rp_fixup_exit(chain_target_pc_);
        const size_t expired =
            mt ? SIZE_MAX : emit_st_slot_poll((unchainable_end_ || indirect_exit_) ? 0 : chain_target_pc_, CPU_REG, false);
        b.chain_patch_off = code_buf_used_;
        const uint64_t return_pc = uses_return_ring() ? b.ir_block.return_pc : 0;
        if (mt) emit_mt_chain_slot(unchainable_end_ ? 0 : chain_target_pc_, false, CPU_REG, return_pc);
        else emit_slot_nop5();
        if (expired != SIZE_MAX) patch_jcc_rel8(expired, static_cast<int8_t>(code_buf_used_ - (expired + 2)));
        // A register branch's slot is never patched (dynamic target); try
        // the indirect-branch table instead of returning to the dispatcher.
        if (indirect_exit_) emit_carry_target_sample();
        if (indirect_exit_ && !dbg().no_chain) {
            if (b.ir_block.ends_in_ret && uses_return_ring()) emit_ring_return();
            emit_indirect_branch_probe(return_pc);
        }
        // Cold exit (only reached when the slot above is unpatched, or the lookup missed).
        if (imm_after_slot) emit_mov_imm_to_rax(late_fall_pc_);
        if (pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(false);
    } else {
        // ── Chain-capable epilogue (original layout) ────────────────
        emit_cpu_address(RDI);
        emit_load_emu(RSI);
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        // ── Chain slot ──
        // 5 bytes reserved at the end of every block. Initially `ret` + 4
        // NOPs (acts as a plain return to the C dispatcher). When the
        // block's chain target has been translated, patch_chain() overwrites
        // all 5 bytes with `jmp rel32` → target block's entry, skipping the
        // dispatcher entirely for straight-line / unconditional-branch code.
        if (!mt) emit_st_slot_poll(unchainable_end_ ? 0 : chain_target_pc_, RDI, true);
        b.chain_patch_off = code_buf_used_;
        if (mt) emit_mt_chain_slot(unchainable_end_ ? 0 : chain_target_pc_, false, RDI);
        emit_ret();                                  // 0xC3
        emit_nop(); emit_nop(); emit_nop(); emit_nop();  // 4 × 0x90
    }
    // Patch branch targets to epilogue.
    for (auto& p : branch_target_patches_) {
        int32_t rel = static_cast<int32_t>(b.epilogue_off - (p.patch_off + 5));
        patch_jmp_rel32(p.patch_off, rel);
    }
    if (!call_interp_branch_patches_.empty()) {
        // ── Dynamic CALL_INTERP exit ────────────────────────────────
        // The interpreter changed the PC (signal delivery, exception
        // return, ...): RAX holds that dynamic PC. It must return to the
        // dispatcher, never pass through the chain slot above — once
        // patched (or in MT, once its edge is linked) that slot jumps
        // to the STATIC successor and drops the new PC. emit_call_interp
        // already materialized flags and flushed vregs before the JNE.
        size_t dyn_exit_off = code_buf_used_;
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        emit_ret();
        for (size_t off : call_interp_branch_patches_) {
            int32_t rel = static_cast<int32_t>(dyn_exit_off - (off + 6));
            patch_jcc_rel32(off, rel);
        }
    }
}
// Everything after the hot code: checks and fault exits, side exits, and the entries that store the pc first.
void FrostJIT::emit_block_cold_code(BlockBuild& b) {
    // Cold software page checks and fault exits of guarded accesses, after
    // all hot code; their registered fault sites get the real stub offsets.
    b.recovery_start = code_buf_used_;
    flush_deferred_guards();
    flush_deferred_fp_steps();
    flush_deferred_f2i();
    flush_deferred_side_exits();
    emit_carry_trip_stub(b.start_pc);
    emit_accumulator_stub(b.start_pc);
    // The chain entry to publish (see chain_entry_pc_off_). A block that
    // called out without the inline PC store gets it here, ahead of a jump
    // to the plain entry.
    b.chain_entry_publish = chain_entry_off_;
    if (defer_pc_store() && block_calls_out_) {
        if (chain_entry_pc_off_ == SIZE_MAX) {
            chain_entry_pc_off_ = code_buf_used_;
            emit_mov_imm_to_rax(b.start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
            const size_t jump = emit_jmp_rel32_placeholder();
            patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(chain_entry_off_) -
                                                       static_cast<int64_t>(jump + 5)));
        }
        b.chain_entry_publish = chain_entry_pc_off_;
    }
    // The register entry of a block that calls out stores the pc too: inline when the call-out was predicted (rp_pc_store_), else
    // through a stub like the plain entry's.
    b.regs_entry_publish = regs_entry_off_;
    if (rp_entry_ && defer_pc_store() && block_calls_out_ && !rp_pc_store_) {
        regs_entry_pc_off_ = code_buf_used_;
        emit_mov_imm_to_rax(b.start_pc);
        emit_store(CPU_REG, PC_OFF, RAX);
        const size_t jump = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(regs_entry_off_) - static_cast<int64_t>(jump + 5)));
        b.regs_entry_publish = regs_entry_pc_off_;
    }
    rp_stub_first_ = static_cast<uint32_t>(reg_stubs_.size());
    if (rp_entry_) rp_emit_stubs(b.regs_entry_publish);
}
// ── Regalloc bloat diagnostic (BIFROST_REGALLOC_STATS=1) ─────
// Counts the spill/reload instruction density of THIS block. A high
// reload:spill ratio for the same vreg within a block is the bloat
// signal (stack round-trips the allocator should have avoided).
void FrostJIT::print_regalloc_stats(const BlockBuild& b) const {
    const auto& rs = regalloc_stats_get();
    uint64_t spills = rs.spill_stack + rs.spill_arm;
    uint64_t reloads = rs.reload_stack + rs.reload_arm;
    fprintf(stderr, "[regalloc] pc=%#llx insts=%zu spill=%llu(%llu/arm %llu) reload=%llu(%llu/arm %llu) evict=%llu vec-spill=%llu vec-reload=%llu vec-evict=%llu remat=%llu remat-spill-avoided=%llu hot-bytes=%zu cold-bytes=%zu\n",
            (unsigned long long)b.start_pc, b.ir_block.insts.size(),
            (unsigned long long)spills, (unsigned long long)rs.spill_stack,
            (unsigned long long)rs.spill_arm, (unsigned long long)reloads,
            (unsigned long long)rs.reload_stack, (unsigned long long)rs.reload_arm,
            (unsigned long long)rs.evicts, (unsigned long long)vec_spills_,
            (unsigned long long)vec_reloads_, (unsigned long long)vec_evictions_,
            (unsigned long long)rs.rematerialized,
            (unsigned long long)rs.rematerializable_spills_avoided,
            b.recovery_start - b.block_start, code_buf_used_ - b.recovery_start);
}
// The table entry of the finished block. Patches its self-loop slot, which needs the final offsets.
BlockEntry FrostJIT::make_block_entry(const BlockBuild& b) {
    // If the block ended with an unchainable op (BR/BRCOND/SVC), force
    // chain_target_pc_ to 0 so try_chain_block() skips it.
    if (unchainable_end_) chain_target_pc_ = 0;
    BlockEntry entry;
    entry.fn = (uint64_t(*)(CPU*, ExecutionContext*))(code_buf_ + b.block_start);
    entry.emitted_bytes = code_buf_used_ - b.block_start;
    // Chain-skip entry point (BIFROST_CHAIN_SKIP=1): chain slots patch to
    // the body start past the push/frame/reg-setup prologue instead of fn.
    // Only set when the gate is on; otherwise chain slots target fn and
    // try_chain_block ignores this field.
    if (chain_skip_enabled())
        entry.chain_entry = (uint64_t(*)(CPU*, ExecutionContext*))(code_buf_ + b.chain_entry_publish);
    {
        RegPass info;
        if (rp_entry_ && chain_skip_enabled()) {
            info.regs_entry_off = static_cast<uint32_t>(b.regs_entry_publish);
            info.entry_layout = rp_entry_layout_;
            info.stub_first = rp_stub_first_;
            info.stub_count = static_cast<uint8_t>(rp_stub_n_);
        } else if (b.loop_layout && !block_calls_out_) {
            // No partial stubs or deferred PC store. An incomplete match
            // must take the plain entry and reload all pins.
            info.regs_entry_off = static_cast<uint32_t>(b.loop_entry);
            info.entry_layout = b.loop_layout;
        }
        info.exit_layout = b.rp_exit_layout;
        info.taken_layout = has_taken_chain_slot_ ? rp_taken_layout_ : 0;
        if (info.regs_entry_off || info.exit_layout || info.taken_layout) entry.reg_pass = add_reg_pass(info);
    }
    entry.ends_with_branch = b.ir_block.ends_with_branch;
    entry.chain_patch_off = b.chain_patch_off;
    entry.chain_target_pc = chain_target_pc_;
    entry.chained = false;
    // Taken-path chain info (BRCOND/CBZ/CBNZ/TBZ/TBNZ emit a second chain
    // slot on the taken path; see emit_taken_path_epilogue).
    entry.has_taken_chain_slot = has_taken_chain_slot_;
    entry.taken_chain_patch_off = taken_chain_patch_off_;
    entry.taken_chain_target_pc = taken_chain_target_pc_;
    entry.taken_chained = false;
    entry.instr_count = b.instr_count;
    if (loop_copied_ && inlined_ranges_.size() == 1 && inlined_ranges_[0].first == b.start_pc && inlined_ranges_[0].second <= loop_copied_ &&
        std::equal(block_words_.begin() + loop_copied_, block_words_.end(), block_words_.begin())) {
        // Both copies come from the same words, so the block depends on one contiguous range (attach_code_words can then record it, and
        // an mprotect that changes nothing keeps the block).
        entry.instr_count = loop_copied_;
        block_words_.resize(loop_copied_);
        inlined_ranges_.clear();
    }
    // Runtime hot-interp promotion uses the same post-optimization IR count
    // as the translate-time interp_only decision. The pre-translation
    // predictor is intentionally only a block-splitting heuristic and may
    // overestimate native FP/SIMD instructions.
    entry.call_interp_count = b.call_interp_ops;
    entry.verified_once = b.has_bl_call || b.has_call_interp || b.has_inlined_leaf || block_has_side_exit_;
    // SVC presence: the verify-mode interp re-run re-executes the syscall —
    // non-idempotent syscalls (read/poll/...) return different values the
    // second time, so verify quarantines SVC blocks (see run_block gate).
    entry.has_svc = b.has_svc;
    // Calls mid-block break the fixed-step re-run the same way (it steps
    // INTO the callee while the JIT called-and-continued), so they share
    // the quarantine.
    // A block with a mid-block exit runs a different number of instructions per entry, so differential replay (a fixed count) skips it
    // as it skips a block with a call; formation is off under BIFROST_JIT_VERIFY, so verify never meets one.
    entry.has_call = b.has_bl_call || b.has_call_interp || block_has_side_exit_;
    // Local input analysis is used only to limit verification comparisons;
    // cross-block exits always preserve NZCV for transitive consumers.
    entry.reads_pstate_before_set = flags_loop_carried_;
    if (!inlined_ranges_.empty()) entry.make_extras().inlined_ranges = std::move(inlined_ranges_);
    inlined_ranges_.clear();
    if (!flag_deps_scratch_.empty() && flag_deps_scratch_.size() <= UINT16_MAX &&
        flag_dep_table_.size() < UINT32_MAX - flag_deps_scratch_.size()) {
        entry.flag_deps_off = static_cast<uint32_t>(flag_dep_table_.size());
        entry.flag_deps_count = static_cast<uint16_t>(flag_deps_scratch_.size());
        for (const auto& dep : flag_deps_scratch_)
            flag_dep_table_.push_back({dep.pc, static_cast<uint32_t>(dep.words.size()), UINT32_MAX});
    }
    entry.skips_dead_flag_store = flag_store_skipped_;
    // Record self-loop info: if the block has a selfloop slot, patch it
    // to jump back to the block body start (skipping epilogue+dispatcher+
    // prologue). This is the single biggest win for tight loops.
    if (has_selfloop_slot_) {
        entry.has_selfloop_slot = true;
        entry.selfloop_patch_off = selfloop_patch_off_;
        // MT body edges were emitted immutable (an epoch-polled jump, or an
        // edge of their own in timed sampling code). Never patch their instructions
        // or redirect them to a different prologue.
        if (!mt_active()) {
            // Patch the selfloop slot, the back edge's `jmp` or `je rel32`: → block body
            // start, or the reconcile stub that precedes it when the loop layout needs one.
            patch_jcc_rel32(selfloop_patch_off_, static_cast<int32_t>(selfloop_target_off_ - (selfloop_patch_off_ + 6)));
        }
    }
    return entry;
}
} // namespace arm64emu
