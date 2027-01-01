// Branch.cpp — FrostJIT branch/call IR-op codegen.
//
// split out of FrostJIT.cpp. This file holds the
// BRCOND_ZERO / BRCOND_BIT / BRCOND / BRCOND_FALLTHRU / CALL_INTERP /
// SVC case bodies of the IR-op switch, extracted into a separate method
// (compile_ir_branch) for readability. The main switch in FrostJIT.cpp
// dispatches to this method before its residual cases.
//
// No behavior change — pure file split. The method is a member of
// FrostJIT (declared in Source/FrostJIT/Compiler/FrostJIT.hpp) so it has full access
// to the JIT's emit_*, alloc_*, flush_*, etc. helpers.
//
// Return value (int — see FrostJIT.hpp):
//   -1 = op not handled here (caller falls through to next dispatcher)
//    0 = op handled, does NOT end the block
//    1 = op handled AND ends the block
// Mid-block exits and followed direct edges continue in the same frame.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeStructure.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdlib>  // getenv (BIFROST_NO_SELFLOOP)
#include <stdexcept>
namespace arm64emu {
// Keep the current frame and cached loop state. ST patches the slot; MT code
// stays immutable and leaves through the preemption epoch (any invalidation
// advances it). The helper can clobber host RFLAGS. Callers must commit flags
// first unless they're dead or every observable exit reconstructs them.
bool FrostJIT::selfloop_pins_in_place() const {
    for (int v = 0; v < 31; ++v)
        if (arch_pin_[v] >= 0 && vreg_home_[v] != arch_pin_[v]) return false;
    return true;
}
bool FrostJIT::emit_selfloop_backedge(uint64_t target_pc, bool compact_epoch) {
    static const bool no_selfloop = dbg().no_selfloop;
    // The body expects every pin in its register. A helper or interpreter call may have dropped one, and the ops after it
    // then worked on cpu.regs[]: jumping to the body would write the stale host register back. Leave through the exit.
    if (target_pc != current_start_pc_ || no_selfloop || !selfloop_pins_in_place() ||
        (mt_active() && dbg().no_chain)) return false;
    has_selfloop_slot_ = true;
    // Count the iteration: the back edge jumps to the body, past the prologue's stats counter. The caller has committed
    // guest flags by here (or the loop carries none, which is why the edge exists), so only host RFLAGS is lost.
    emit_guest_stat(static_cast<uint32_t>(current_block_instr_count_));
    // The back-edge jumps to the body start, whose allocator state holds
    // only the loop-carried pins. Any other dirty architectural register
    // cached in a host register (e.g. x11 written by UMOV) must reach
    // cpu.regs[] first, or the next iteration's LOAD_REG reads the previous
    // iteration's value. Mapping and dirty state stay for the exits below.
    store_dirty_unpinned_arch_regs();
    // R11 may hold a deferred STORE_REG value. Use only RAX, preserving
    // its old mapping before the guard and writing the next PC on cold exit.
    clobber_host_reg(RAX);
    // A loop that profiles its exits (Carry/HotSide.cpp) spends its budget per pass, not per entry: the back edge skips the
    // entry's check, and an exit is taken at most once per entry, so a budget of entries made the exit most runs leave by
    // look like the hot side, and following it broke the loop. A spent budget leaves through this edge's own exit, and the
    // next entry trips.
    size_t spent = SIZE_MAX;
    if (carry_profile_) {
        emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(&carry_profile_->budget));
        emit_byte(0x83); emit_byte(0x28); emit_byte(0x01);  // sub dword [rax], 1
        spent = emit_jcc_rel32_placeholder(0xE);            // jle
    }
    if (!mt_active()) {
        // Nothing else returns an ST self-loop to the dispatcher: a stop request or a queued host signal has to
        // (Preemption.hpp). The back edge reads the poll page and jumps, and a protected page takes the read to the caller's
        // exit, right after the jump. Without a page it polls the epoch like MT code, and a moved epoch falls into that
        // exit. The slot is the jump, or the poll's `je`: make_block_entry points its rel32 at the body. Unpatched (rel32 0,
        // or zeroed by differential replay) it falls into the exit either way.
        const bool page = can_read_poll_page();
        if (page) emit_poll_page_read(RAX);
        else emit_preempt_compare(CPU_REG, RAX);
        // The loop-layout reconcile belongs only to the patched edge: the
        // caller's exit assumes the layout at the branch.
        // emit_selfloop_reconcile_stub() places the reconcile after that exit
        // and the slot is patched to it.
        selfloop_patch_off_ = code_buf_used_;
        selfloop_target_off_ = block_body_start_off_;
        selfloop_reconcile_after_ = true;
        if (page) { emit_byte(0x48); emit_byte(0xE9); }  // jmp rel32 with an idle prefix, so its rel32 is where the je has it
        else { emit_byte(0x0F); emit_byte(0x84); }       // je rel32
        emit_u32(0);
        if (spent != SIZE_MAX) patch_jcc_rel32(spent, static_cast<int32_t>(code_buf_used_ - (spent + 6)));
        return true;
    }
    selfloop_patch_off_ = code_buf_used_;
    // Published MT code is immutable, so the body is a direct jump. It leaves
    // on the callback sentinel or when the preemption epoch moves (a tick or
    // any invalidation); both checks only read. The epoch exit rebuilds RAX
    // for the caller's cold exit out of line.
    emit_preempt_compare(CPU_REG, RAX);
    // The epoch comparison can be the back edge if no other action must
    // precede a repeat. The short tagged form also serves existing callers.
    const size_t distance = code_buf_used_ + 2 - block_body_start_off_;
    if ((compact_epoch || (distance <= 128 && data_tbi())) && selfloop_stop_hoisted_ && !vec_allocator_active_ &&
        !recording_) {
        if (distance <= 128) {
            const size_t repeat = emit_jcc_rel8_placeholder(4);  // je body
            patch_jcc_rel8(repeat, static_cast<int8_t>(-static_cast<int>(distance)));
        } else {
            const size_t repeat = emit_jcc_rel32_placeholder(4);
            patch_jcc_rel32(repeat, -static_cast<int32_t>(distance + 4));
        }
        if (spent != SIZE_MAX) patch_jcc_rel32(spent, static_cast<int32_t>(code_buf_used_ - (spent + 6)));
        return true;  // expired: caller reloads the PC and commits this iteration
    }
    const size_t expired = emit_jcc_rel32_placeholder(5);  // jne exit
    size_t stop = 0;
    if (!selfloop_stop_hoisted_) {
        // No entry check was emitted for this block (its prologue ran before the MT decision): compare here.
        stop = emit_selfloop_stop_compare(target_pc, 0x4);
    }
    // Reconcile the loop layout only after every exit check: a cold exit
    // below still observes the original branch-point layout.
    vec_writeback_dynamic();
    emit_byte(0xE9);
    emit_u32(static_cast<uint32_t>(static_cast<int32_t>(block_body_start_off_ - (code_buf_used_ + 4))));
    patch_jcc_rel32(expired, static_cast<int32_t>(code_buf_used_ - (expired + 6)));
    if (stop) patch_jcc_rel32(stop, static_cast<int32_t>(code_buf_used_ - (stop + 6)));
    if (spent != SIZE_MAX) patch_jcc_rel32(spent, static_cast<int32_t>(code_buf_used_ - (spent + 6)));
    emit_mov_imm_to_rax(target_pc);
    // The caller emits the taken cold exit, committing GPRs and vectors.
    return true;
}
extern "C" void jit_count_loop(FrostJIT* jit, int32_t* ticks, uint64_t pc);  // Carry/HotSide.cpp
// The exit of a conditional back edge, with the loop's head in RAX: verification and an expired or revoked MT edge leave here. Commits the
// iteration without consuming fall-through dirtiness. A tick stops whatever loop is running, so a loop that takes time comes by here
// every few milliseconds, and counting that costs its passes nothing.
void FrostJIT::emit_selfloop_exit(uint64_t target_pc) {
    flush_all_vregs_keep();
    vec_cache_writeback_all(false);
    emit_store(CPU_REG, PC_OFF, RAX);
    if (loop_nzcv_.active || late_nzcv_.active) {
        const NzcvRecompute saved = nzcv_lazy_;
        nzcv_lazy_ = late_nzcv_.active ? late_nzcv_ : loop_nzcv_;
        emit_nzcv_recompute(true);
        nzcv_lazy_ = saved;
        emit_mov_imm_to_rax(target_pc);
    }
    if (loop_ticks_) {
        emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(loop_ticks_));
        emit_byte(0x83); emit_byte(0x28); emit_byte(0x01);         // sub dword [rax],1
        const size_t more = emit_jcc_rel32_placeholder(0xF);       // jg
        const bool calls_out_before = block_calls_out_;            // the pc is stored above
        emit_mov_imm64(RDI, reinterpret_cast<uint64_t>(core_));
        emit_mov_imm64(RSI, reinterpret_cast<uint64_t>(loop_ticks_));
        emit_mov_imm64(RDX, target_pc);
        emit_call_aligned(reinterpret_cast<void*>(&jit_count_loop), 0, false);
        block_calls_out_ = calls_out_before;
        patch_jcc_rel32(more, static_cast<int32_t>(code_buf_used_ - (more + 6)));
        emit_mov_imm_to_rax(target_pc);
    }
    emit_cpu_address(RDI);
    emit_load_emu(RSI);
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
    emit_pop(R15); emit_pop(R14); emit_pop(R13);
    emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
    emit_ret();
    emit_selfloop_reconcile_stub();
}
// Compares cpu.jit_stop_pc with a self-loop's own head and returns the jcc (je = 0x4: leave on a match). A pc that fits
// imm32 compares exactly; above that (Android code lives above 2 GiB) there is no imm32 form and loading the pc
// costs a 10-byte movabs, so the sentinel's low 32 bits are compared: an equal sentinel always matches, and a
// different one that shares them only leaves early, where the dispatcher compares the whole pc.
size_t FrostJIT::emit_selfloop_stop_compare(uint64_t target_pc, uint8_t condition) {
    record_needs_proof_ = true;  // embeds only the low 32 bits of the PC
    if (target_pc <= INT32_MAX && !wide_guest_pc(target_pc)) {
        // cmp qword [rbx+jit_stop_pc],imm32
        emit_byte(0x48);
    } else {
        // cmp dword [rbx+jit_stop_pc],imm32
    }
    emit_byte(0x81); emit_modrm_disp(7, CPU_REG, offsetof(CPU, jit_stop_pc));
    emit_u32(static_cast<uint32_t>(target_pc));
    return emit_jcc_rel32_placeholder(condition);
}
// Once per entry of a published MT self-loop, instead of once per iteration: the sentinel cannot change while the
// loop runs (only this thread sets it), so a sentinel naming the loop's head only has to be noticed on entry. The
// first iteration still runs and the first back edge leaves, as the per-iteration compare did: the entry moves this
// CPU's lease half the epoch range away, so that back edge's poll fails and takes the same exit.
void FrostJIT::emit_selfloop_stop_entry_check(uint64_t start_pc) {
    // Not equal (the common case) jumps over the poisoning, so an entry costs a compare and a taken jump.
    const size_t differs = emit_selfloop_stop_compare(start_pc, 0x5);
    if (loop_copied_) {
        // Two passes run before this block's back edge, and only one may. The interpreter takes the first instruction, and the
        // blocks that follow from there come back to the head over an edge that compares the sentinel.
        const bool calls_out_before = block_calls_out_;  // the pc is stored here
        emit_mov_imm64(RAX, start_pc);
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_load_emu(RDI);
        emit_cpu_address(RSI);
        emit_call_aligned(reinterpret_cast<void*>(&jit_interp_step), 0);
        emit_load(RAX, CPU_REG, PC_OFF);
        emit_frame_return(true);
        block_calls_out_ = calls_out_before;
    } else {
        // RAX is free here, as at every entry: seen = epoch + 2^30 (a tick cannot make them equal within a loop run).
        emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(&g_jit_preempt_epoch));
        note_host_reloc(HostReloc::Image);
        emit_byte(0x8B); emit_byte(0x00);                                  // mov eax,[rax]
        emit_byte(0x05); emit_u32(0x40000000u);                            // add eax,0x40000000
        emit_store32(CPU_REG, offsetof(CPU, jit_epoch_seen), RAX);  // mov [rbx+seen],eax
    }
    // The tag mask and guard make the loop body longer. Align its two hot
    // jump targets (entry and back edge) together. The common entry jumps
    // over the gap; the rare sentinel path can safely fall through it.
    // A short body that crosses into one more cache line than it must takes up to a cycle more per pass.
    if (data_tbi() || loop_takes_time_) {
        const size_t gap = (-code_buf_used_) & (loop_takes_time_ ? 63 : 15);
        for (size_t i = 0; i < gap; ++i) emit_nop();
    }
    patch_jcc_rel32(differs, static_cast<int32_t>(code_buf_used_ - (differs + 6)));
}
// Out-of-line reconcile for a single-thread self-loop back-edge: reconcile the
// demand-slot layout, then enter the body. Emitted after the exit that follows
// the slot (state-neutral, like the MT edge), and only when the layout differs;
// otherwise the slot keeps jumping straight to the body.
void FrostJIT::emit_selfloop_reconcile_stub() {
    if (!selfloop_reconcile_after_) return;
    selfloop_reconcile_after_ = false;
    const size_t stub = code_buf_used_;
    vec_writeback_dynamic();
    if (code_buf_used_ == stub) return;
    emit_byte(0xE9);
    emit_u32(static_cast<uint32_t>(static_cast<int32_t>(block_body_start_off_ - (code_buf_used_ + 4))));
    selfloop_target_off_ = stub;
}
void FrostJIT::emit_call_depth_guard() {
    emit_load(RCX, CPU_REG, offsetof(CPU, jit_call_depth));
    emit_alu_imm(RCX, 7, CPU::JIT_MAX_CALL_DEPTH); // CMP
    size_t enter = emit_jcc_rel32_placeholder(0x2); // JB
    emit_mov_imm64(RAX, 1);
    emit_store8(CPU_REG, offsetof(CPU, jit_dispatch_requested), RAX);
    emit_load(RAX, CPU_REG, PC_OFF);
    // Inputs, LR and target PC are committed before reaching this guard.
    // Do not run a caller continuation or write its old cached state back.
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC);
    emit_pop(R15); emit_pop(R14); emit_pop(R13);
    emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
    emit_ret();
    patch_jcc_rel32(enter, static_cast<int32_t>(code_buf_used_ - (enter + 6)));
    emit_add_reg_imm(RCX, 1);
    emit_store(CPU_REG, offsetof(CPU, jit_call_depth), RCX);
    // The callee's returns must come back here, not chain through the table. jit_call_helper binds the thread's table
    // again when it leaves the outermost call; after a native callee the next dispatch does.
    emit_mov_imm64(RCX, reinterpret_cast<uint64_t>(&no_targets_));
    note_host_reloc(HostReloc::Image);
    emit_store(CPU_REG, offsetof(CPU, jit_ibl_table), RCX);
}
void FrostJIT::emit_call_depth_leave() {
    emit_load(RCX, CPU_REG, offsetof(CPU, jit_call_depth));
    emit_add_reg_imm(RCX, -1);
    emit_store(CPU_REG, offsetof(CPU, jit_call_depth), RCX);
}
// Called after a native callee, with all caller state already flushed and
// mappings invalidated. Do not write cached vectors back here: the callee's
// CPU state is authoritative. This exit is never a patchable chain slot.
void FrostJIT::emit_call_stop_guard() {
    emit_load(RAX, CPU_REG, PC_OFF);
    // Guest exit (or a stopped sibling) must unwind every native caller.
    // Continuing after exit_group executes libc's deliberate BRK fallback
    // and can overwrite the successful process status with SIGTRAP.
    emit_load8(RCX, CPU_REG, offsetof(CPU, running));
    emit_test_reg(RCX, RCX);
    size_t stopped = emit_jcc_rel32_placeholder(0x4);
    emit_load8(RCX, CPU_REG, offsetof(CPU, jit_dispatch_requested));
    emit_test_reg(RCX, RCX);
    size_t dispatch = emit_jcc_rel32_placeholder(0x5);
    emit_load(RCX, CPU_REG, offsetof(CPU, jit_stop_pc));
    emit_cmp_reg(RAX, RCX);
    size_t resume = emit_jcc_rel32_placeholder(0x5);
    patch_jcc_rel32(stopped, static_cast<int32_t>(code_buf_used_ - (stopped + 6)));
    patch_jcc_rel32(dispatch, static_cast<int32_t>(code_buf_used_ - (dispatch + 6)));
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp,rbp
    emit_pop(R15); emit_pop(R14); emit_pop(R13);
    emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
    emit_ret();
    patch_jcc_rel32(resume, static_cast<int32_t>(code_buf_used_ - (resume + 6)));
}
// ── FrostJIT::emit_taken_path_epilogue ─────────────────────────────────
// Emits the conditional-branch TAKEN-path tail. RAX must hold the taken
// next-PC. Writes back dirty cached vectors, stores the PC, sets RDI/RSI
// for the next block's prologue, restores callee-saved regs, then emits
// `ret` + 4 NOPs as a SECOND chain slot. try_chain_block() patches the
// ret to `jmp rel32 → target block entry` once the taken target is
// translated, so the loop-back edge of a hot conditional loop skips the
// C++ dispatcher entirely (the dispatcher only chained the fall-through
// edge before this).
void FrostJIT::emit_taken_path_epilogue(uint64_t canonical_layout) {
    // Write back dirty cached vectors first (see BRCOND_ZERO above).
    // clear_flags=false: this is the TAKEN-path exit, but the FALL-THROUGH
    // (main) epilogue is emitted LATER in codegen and must ALSO get the
    // writeback for its own exit path. vec_cache_writeback_all() clears the
    // dirty flags as a side effect, so emitting here with the default would
    // silently drop the writeback from the fall-through epilogue (the vec
    // cache's dirty state is a codegen-time concept, not a runtime one).
    vec_cache_writeback_all(false);
    // The taken target is static. Under defer_pc_store its PC store follows
    // the slot, and so does the load of RAX unless the slot reads RAX (an MT
    // backward edge compares it with the stop sentinel). mt_active() is read
    // once: it can change while this block compiles.
    const bool mt = mt_active();
    const bool pc_after_slot = defer_pc_store();
    const bool imm_after_slot = pc_after_slot && !(mt && taken_chain_target_pc_ <= current_start_pc_);
    if (!imm_after_slot) emit_mov_imm_to_rax(taken_chain_target_pc_);
    // Flush dirty GPR vregs: the taken exit returns to the dispatcher
    // (or a chained successor that reloads from home slots), so every
    // value computed before the branch must be written home. Without
    // this, a dirty vreg in a non-RAX reg (e.g. umov results feeding a
    // CBZ) is silently dropped on the taken path while the fall-through
    // epilogue still writes it — zlib's inflate loop read stale x22/x19
    // and died in a null call. Cold path: loop exits and returns only.
    // KEEP (not evict): the fall-through (main) epilogue is emitted LATER
    // and needs the same dirty state for its own writeback — a consuming
    // flush here would move the stale-reg bug to the fall-through path.
    // Only architectural registers: nothing after this exit reads a scratch
    // stack slot.
    flush_arch_vregs_keep();
    if (!pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
    // RDI/RSI only for the ordinary layout's fn targets (see the block epilogue).
    if (!chain_skip_enabled()) {
        emit_cpu_address(RDI);
        emit_load_emu(RSI);
    }
    // ── Taken-path chain slot ──
    // 5 bytes reserved at the end of the taken path. Under chain-skip the
    // slot is 5 NOPs followed by the cold exit (`mov rsp,rbp; pop×6; ret`),
    // matching the shared epilogue's lease layout so patch_chain() can
    // patch either slot to the successor's chain_entry. Otherwise it's
    // `ret` + 4 NOPs (the original layout). Until patched, the taken path
    // returns to the dispatcher as before (falling through the NOPs into
    // the cold exit under chain-skip).
    //
    // CRITICAL: taken_chain_patch_off_ must be recorded at the START of
    // the actual 5-byte slot in BOTH layouts (patch_chain() guards on the
    // slot's first byte being kSlotNop5[0] / 0xC3). Under chain-skip the slot is
    // the five-byte NOP emitted first; under the default layout the slot is the
    // `ret` emitted AFTER the callee-saved restore. Recording at the top of
    // the function (before the restore) left the default-mode offset 13
    // bytes early (pointing at `mov rsp,rbp`), so every default-mode
    // taken-path chain failed the 0xC3 guard and silently never patched
    // (regression introduced by the chain-skip restructure). A direct BL
    // call relies on the callee's taken-path chain, so that silent failure
    // surfaced as the callee returning after its entry block.
    if (chain_skip_enabled()) {
        // A promoted loop's side edge already planned its canonical
        // copies from the branch snapshot, after the NZCV/scratch clobbers.
        rp_taken_layout_ = canonical_layout ? canonical_layout : rp_fixup_exit(taken_chain_target_pc_);
        const size_t expired = mt ? SIZE_MAX : emit_st_slot_poll(taken_chain_target_pc_, CPU_REG, false);
        taken_chain_patch_off_ = code_buf_used_;
        has_taken_chain_slot_ = true;
        if (mt) emit_mt_chain_slot(taken_chain_target_pc_);
        else emit_slot_nop5();
        if (expired != SIZE_MAX) patch_jcc_rel8(expired, static_cast<int8_t>(code_buf_used_ - (expired + 2)));
        // Cold exit (only reached when the slot above is unpatched).
        if (imm_after_slot) emit_mov_imm_to_rax(taken_chain_target_pc_);
        if (pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(false);
    } else {
        // Default layout (original): restore the callee-saved regs FIRST,
        // then the slot is a bare `ret` + 4 NOPs. When patched, the jmp
        // skips the restore (the target's prologue re-pushes); when
        // unpatched, the ret returns to the dispatcher with a balanced
        // stack. The restore MUST precede the slot — a `ret` before it
        // would pop the dispatcher's return address off the block's own
        // frame and jump to garbage.
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        if (!mt) emit_st_slot_poll(taken_chain_target_pc_, RDI, true);
        taken_chain_patch_off_ = code_buf_used_;
        has_taken_chain_slot_ = true;
        if (mt) emit_mt_chain_slot(taken_chain_target_pc_, false, RDI);
        emit_ret();                                  // 0xC3
        emit_nop(); emit_nop(); emit_nop(); emit_nop();  // 4 × 0x90
    }
}
// ── FrostJIT::compile_ir_branch ────────────────────────────────────────
// Handles conditional/unconditional branch ops and supervisor calls.
// All of these set rax_holds_next_pc_=true and return 1 (ends block)
// except CALL_INTERP, mid-block exits and followed direct edges.
int FrostJIT::compile_ir_branch(const IRInst& inst) {
    // TEST/BT consumed the last input. Earlier exits have their own
    // snapshots and a back edge reads pins, never a block-local scratch
    // slot. A deferred write ends before its replacement STORE_REG,
    // so its last observer precedes this terminal branch.
    auto release_test_rax = [&]() {
        const int v = inst.src1;
        if (v > 32 && reg_vreg_[RAX] == v && !(pinned_host_regs_ & (1u << RAX)) &&
            !carry_profile_ && !nzcv_lazy_.active &&
            cur_op_index_ + 1 == kill_ops_ && vreg_last_use_this_op(v))
            rp_release(v);  // RAX carries the next PC, never a register-passing slot.
        else
            clobber_host_reg(RAX);
    };
    switch (inst.op) {
        case IROp::BRCOND_ZERO: {
            if (inst.aux == 1) return compile_cbz_side_exit(inst);  // a mid-block exit (SideExit.cpp)
            const BrCondZeroParams bp = inst.brcond_zero_params();
            // NZCV is authoritative in pstate after clobber_flags(). TEST
            // may overwrite host flags; neither edge needs PUSHFQ/POPFQ.
            // Test the allocator's existing home without moving the operand
            // into RAX or destructively clearing its high half for W-form.
            // The store is dead when both successors overwrite the flags first.
            clobber_flags(flags_in_host_ && exit_flags_dead(inst.arm_pc + 4) &&
                          exit_flags_dead(bp.target));
            int s1 = ensure_vreg(inst.src1);
            if (const uint8_t prefix = rex(bp.sf, s1 >= 8, false, s1 >= 8); prefix != 0x40) emit_byte(prefix);
            emit_byte(0x85); emit_byte(modrm(3, s1 & 7, s1 & 7));
            // RAX will hold the next PC. Any necessary stores preserve TEST flags.
            release_test_rax();
            // With the entry stop check and no vector layout to reconcile,
            // let this untagged repeat fall into its existing epoch poll.
            // Keep the normal branch layout when recording/proving cache
            // entries, verifying, or when another action must precede a repeat.
            // ST keeps the normal layout: inverting it measured slower on CoreMark.
            const bool invert = bp.target == current_start_pc_ && mt_active() && !data_tbi() &&
                selfloop_stop_hoisted_ && pinned_host_regs_ && selfloop_pins_in_place() &&
                !dbg().no_chain && !dbg().no_selfloop && !dbg().jit_verify && !vec_allocator_active_ &&
                !carry_profile_ && !recording_;
            const uint8_t cc = (bp.cond == 0) ? 4 /*JE*/ : 5 /*JNE*/;
            const size_t jcc_patch = emit_jcc_rel32_placeholder(invert ? (cc ^ 1) : cc);
            const auto emit_fall = [&]() {
                const uint64_t fall = inst.arm_pc + 4;
                if (defer_pc_store()) late_fall_pc_ = fall;
                else emit_mov_imm_to_rax(fall);
            };
            if (!invert) {
                emit_fall();
                const size_t jmp_to_epilogue = emit_jmp_rel32_placeholder();
                branch_target_patches_.push_back({jmp_to_epilogue, 0});
                patch_jcc_rel32(jcc_patch, static_cast<int32_t>(code_buf_used_ - (jcc_patch + 6)));
            }
            // ── Self-loop chaining (mirrors BRCOND) ──
            // A CBZ/CBNZ while-loop (bench_mips's counter loop, GCC
            // vectorized memchr/strchr) gets the self-loop slot (ST: the
            // back edge's jump) patched to the block body start, skipping the dispatcher and
            // prologue every iteration. This is ALSO required for loop-
            // carried pinning: deferred pins only persist when the back-edge
            // jumps to the body — a taken path returning to the dispatcher
            // re-runs the prologue, whose preloads read STALE cpu.regs[]
            // for the deferred pins (infinite loop).
            emit_selfloop_backedge(bp.target, invert);
            if (has_selfloop_slot_) emit_mov_imm_to_rax(bp.target);  // else emit_taken_path_epilogue
            rax_holds_next_pc_ = true;
            chain_target_pc_ = inst.arm_pc + 4;  // fall-through PC
            if (!has_selfloop_slot_) {
                // Taken path: store PC, restore regs, ret-with-chain-slot.
                // The ret is a chain slot patched to `jmp taken_target` once
                // the taken target is translated (loop-back edges skip the
                // dispatcher).
                taken_chain_target_pc_ = bp.target;
                emit_taken_path_epilogue();
            } else {
                emit_selfloop_exit(bp.target);
            }
            if (invert) {
                patch_jcc_rel32(jcc_patch, static_cast<int32_t>(code_buf_used_ - (jcc_patch + 6)));
                emit_fall();
            }
            return 1;
        }
        case IROp::BRCOND_BIT: {
            if (inst.aux == 1) return compile_bit_side_exit(inst);  // a mid-block exit (SideExit.cpp)
            const BrCondBitParams bp = inst.brcond_bit_params();
            // As with CBZ, guest NZCV has been committed before BT.
            // Use the operand in place and let BT overwrite dead host CF.
            clobber_flags(flags_in_host_ && exit_flags_dead(inst.arm_pc + 4) &&
                          exit_flags_dead(bp.target));
            int s1 = ensure_vreg(inst.src1);
            emit_byte(rex(true, false, false, s1 >= 8));
            emit_byte(0x0F); emit_byte(0xBA);
            emit_byte(modrm(3, 4, s1 & 7)); // BT /4 (not BTS /5)
            emit_byte(bp.bit);
            release_test_rax();
            // jcc: TBZ (cond=0, EQ) → JNC (bit==0, CF=0) → JAE (cc=3)
            //      TBNZ (cond=1, NE) → JC (bit==1, CF=1) → JB (cc=2)
            uint8_t cc = (bp.cond == 0) ? 3 /*JNC/JAE*/ : 2 /*JC/JB*/;
            size_t jcc_patch = emit_jcc_rel32_placeholder(cc);
            // Not taken: RAX = fall-through.
            uint64_t fall = inst.arm_pc + 4;
            if (defer_pc_store()) late_fall_pc_ = fall;
            else emit_mov_imm_to_rax(fall);
            size_t jmp_to_epilogue = emit_jmp_rel32_placeholder();
            branch_target_patches_.push_back({jmp_to_epilogue, 0});
            // Taken: patch jcc to here.
            int32_t taken_rel = static_cast<int32_t>(code_buf_used_ - (jcc_patch + 6));
            patch_jcc_rel32(jcc_patch, taken_rel);
            // ── Self-loop chaining (mirrors BRCOND/BRCOND_ZERO) ──
            // TBZ/TBNZ while-loops get the self-loop slot patched to
            // the block body start. Also required for loop-carried pinning:
            // deferred pins only persist across a back-edge that jumps to the
            // body, not one that re-enters the prologue (stale preloads).
            emit_selfloop_backedge(bp.target);
            if (has_selfloop_slot_) emit_mov_imm_to_rax(bp.target);  // else emit_taken_path_epilogue
            rax_holds_next_pc_ = true;
            chain_target_pc_ = inst.arm_pc + 4;  // fall-through PC
            if (!has_selfloop_slot_) {
                // Taken path: store PC, restore regs, ret-with-chain-slot.
                taken_chain_target_pc_ = bp.target;
                emit_taken_path_epilogue();
            } else {
                emit_selfloop_exit(bp.target);
            }
            return 1;
        }
        case IROp::BRCOND: {
            if (inst.aux == 1) return compile_cond_side_exit(inst);  // a mid-block exit (SideExit.cpp)
            const BrCondParams bp = inst.brcond_params();
            if (nzcv_lazy_.active) emit_late_flags(bp.cond);
            // Test stored NZCV directly for single flags and HI/LS.
            // The stored C bit is x86 CF, the inverse of ARM C.
            bool direct_taken_if_set = false;
            const uint32_t direct_mask = stored_flag_mask(bp.cond, direct_taken_if_set);
            // Raw ucomis flags from the FP_CMP just before (fp_raw_flags_live): one jcc on them, and each exit that
            // needs NZCV converts them itself.
            const bool fp_raw = fp_raw_flags_live();
            if (!flags_in_host_ && !direct_mask) {
                // Other conditions reload RFLAGS (mov eax; add al; sahf). The
                // load clobbers only RAX, so vregs in every other register stay
                // cached across it. No pushfq/popfq: the goal is to LOAD flags.
                flush_dirty_host_regs(1u << RAX);
                flush_scratch_host_regs(1u << RAX);
                emit_load_flags_from_pstate();
                invalidate_host_regs(1u << RAX);
                flags_from_sub_ = true;  // CF is now in SUB convention
                flags_in_host_ = true;
                flags_match_pstate_ = true;  // BRCOND only consumes them
            }
            // Resolve condition code, handling carry polarity (ADD/TST vs SUB).
            // With flags_from_sub_=true (SUB convention, whether originally
            // from SUB or normalized), the default mapping is used.
            bool need_cmc_for_hi_ls = false;
            uint8_t cc;
            if (fp_raw) {
                bool swapped_unused = false;
                if (!fp_raw_flags_cc(bp.cond, swapped_unused, cc))
                    throw std::logic_error("raw FP flags reached a BRCOND they cannot serve");
            } else {
                cc = direct_mask ? (direct_taken_if_set ? 5 /*JNE: bit set*/ : 4 /*JE: bit clear*/)
                           : resolve_arm_cond_with_carry(bp.cond, need_cmc_for_hi_ls);
            }
            // Emit the JCC first — it consumes host RFLAGS directly, so no
            // flag materialization is needed before it. Flags are materialized
            // to pstate on each path separately (the next block may read pstate).
            // Stores don't clobber RFLAGS, so the flush needs no
            // pushfq/popfq wrapper here. Loop-carried pins stay in their registers,
            // as across a CBZ back-edge: flushing them here stored every pin
            // on every iteration of a `cmp; b.cond` loop. The exits write them
            // back, and the body reads them only through their mapping (the
            // preload raises max_vreg_), never from cpu.regs[].
            flush_all_vregs_but_pins();
            if (direct_mask) {
                emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, NZCV_OFF);  // test dword [nzcv], mask
                emit_u32(direct_mask);
            } else if (need_cmc_for_hi_ls) {
                emit_byte(0xF5);  // cmc — invert CF for HI/LS after ADD/TST
            }
            // Raw FP flags set ZF for an unordered compare too: EQ must not take it, NE must. The parity jump decides
            // that before the ZF jump (EQ hops over it, NE takes the branch).
            const bool fp_zf_cond = fp_raw && (bp.cond & 0xE) == 0;
            size_t parity_patch = 0;
            if (fp_zf_cond) parity_patch = emit_jcc_rel32_placeholder(0xA);  // JP
            // Fall through into the epoch poll on a repeat. The inverse
            // condition skips the entire edge and its cold return, keeping
            // the original flags for the normal exit. No loop-carried NZCV
            // or floating-point parity handling on this path.
            // A multi-latch loop can return to the runtime on any poll.
            // Even flags dead at the next iteration are visible to a pending
            // signal before that iteration starts. Keep the terminal edge
            // exact just like the inner repeats in SideExit.cpp.
            bool multi_latch = false;
            if (bp.target == current_start_pc_ && !carry_exits_.empty() && cur_insts_) {
                for (const IRInst& op : *cur_insts_)
                    if (op.op == IROp::BRCOND && op.aux == 1 && op.branch_target() == bp.target) {
                        multi_latch = true;
                        break;
                    }
            }
            const bool flags_carried = flags_loop_carried_ && !loop_nzcv_.active;
            const bool invert = !multi_latch && bp.target == current_start_pc_ && mt_active() &&
                selfloop_pins_in_place() &&
                !dbg().no_chain && !dbg().no_selfloop && !flags_carried && !fp_raw &&
                !vec_allocator_active_ && selfloop_stop_hoisted_ &&
                !recording_;
            size_t jcc_patch = emit_jcc_rel32_placeholder(invert ? (cc ^ 1) : cc);
            if (fp_zf_cond && (bp.cond & 0xF) == 0)
                patch_jcc_rel32(parity_patch, 6);  // EQ, unordered: past the 6-byte jcc, into the fall-through path
            // ── Fall-through (not-taken) path: materialize flags, set RAX = fall-through PC ──
            // If CMC was emitted (for HI/LS after ADD/TST), re-invert CF so
            // materialize_flags_to_pstate sees the original carry flag.
            //
            // A successor may forward NZCV to later blocks, return to a
            // caller, or be invalidated. Preserve architectural flags on
            // every cross-block edge; a local consumer scan is not liveness.
            // The exception is a successor whose own first instructions
            // rewrite all four flags before anything can observe them
            // (exit_flags_dead): the store is then dead.
            const bool clean = host_flags_match_pstate();  // loaded above, unchanged
            const bool fall_dead = countdown_pin_ < 0 && (clean || exit_flags_dead(inst.arm_pc + 4));
            const auto known = [&](bool taken) {  // what either side of a B.EQ or B.NE says about the flags
                return flags_in_host_ && !fp_raw && bp.cond < 2 ? known_nzcv(*cur_insts_, cur_op_index_, taken == (bp.cond == 0)) : -1;
            };
            auto emit_fall = [&]() {
                if (need_cmc_for_hi_ls && !fall_dead) emit_byte(0xF5);
                // JCC has consumed the host flags. Only architectural NZCV must
                // survive the exit; restoring RFLAGS here is dead work.
                if (fp_raw) materialize_fp_raw_flags_to_pstate(fall_dead);
                else        materialize_flags_to_pstate(false, fall_dead, known(false));
                if (defer_pc_store()) late_fall_pc_ = inst.arm_pc + 4;
                else emit_mov_imm_to_rax(inst.arm_pc + 4);
            };
            if (!invert) {
                emit_fall();
                size_t jmp_to_epilogue = emit_jmp_rel32_placeholder();
                branch_target_patches_.push_back({jmp_to_epilogue, 0});
            }
            // ── Taken path ──
            int32_t taken_rel = static_cast<int32_t>(code_buf_used_ - (jcc_patch + 6));
            if (!invert) patch_jcc_rel32(jcc_patch, taken_rel);
            if (fp_zf_cond && (bp.cond & 0xF) == 1)
                patch_jcc_rel32(parity_patch, static_cast<int32_t>(code_buf_used_ - (parity_patch + 6)));  // NE, unordered
            static bool no_selfloop_ = dbg().no_selfloop;
            bool is_selfloop = (bp.target == current_start_pc_) &&
                (!mt_active() || !dbg().no_chain) && selfloop_pins_in_place();
            // On a self-loop back-edge, skip the pstate materialization
            // entirely when the block never reads loop-carried flags
            // (flags_loop_carried_, from scan_loop_carried_flags) or its
            // faults recompute them (plan_loop_nzcv): the
            // next iteration's first flag-setting op re-establishes host
            // flags before any consumer, so the pstate store is dead work
            // every iteration (~60 bytes of pushfq/bit-extract/store). MT
            // code shares this: its epoch/sentinel exits resume at the same
            // head, which rewrites the flags before reading them.
            bool skip_taken_materialize =
                countdown_pin_ >= 0 || (is_selfloop && !no_selfloop_ && !flags_carried && !multi_latch);
            // Otherwise the taken target may itself overwrite the flags first.
            if (!skip_taken_materialize && (clean || (!multi_latch && exit_flags_dead(bp.target))))
                skip_taken_materialize = true;
            // If CMC was emitted, re-invert CF before materializing flags.
            // Skipped along with the materialize: the loop body re-sets CF
            // before any consumer reads it.
            if (skip_taken_materialize) {
                // This internal self-loop never
                // reads pstate — omit materialize AND cmc restore.
            } else {
                if (need_cmc_for_hi_ls) {
                    emit_byte(0xF5);  // cmc — restore CF to original
                }
                // Materialize flags to pstate (the taken-target block may read them).
                if (fp_raw) materialize_fp_raw_flags_to_pstate(false);
                else        materialize_flags_to_pstate(false, false, known(true));

            }
            // ── Self-loop chaining ──
            // If the taken target is the block's own start PC, emit the back
            // edge and its patchable rel32 (emit_selfloop_backedge). After the block is fully compiled,
            // make_block_entry patches this slot to jump directly to the block
            // body start, creating a tight loop that skips the epilogue,
            // dispatcher, and prologue. This is the single biggest win for
            // tight loops (e.g. bench_mips: 7.4s → 1.4s).
            //
            // Disable with BIFROST_NO_SELFLOOP=1 for debugging.
            emit_selfloop_backedge(bp.target, invert);
            if (countdown_pin_ >= 0) emit_countdown_flags(false);
            if (has_selfloop_slot_) emit_mov_imm_to_rax(bp.target);  // else emit_taken_path_epilogue
            rax_holds_next_pc_ = true;
            //
            // Both the inverted path and normal path have consumed the
            // branch flags, but the inverted exit still needs their polarity.
            if (!invert) {
                flags_in_host_ = false;
                fp_raw_flags_op_ = kNoFpRawFlags;
            }
            // OLD: unchainable_end_ = true (both paths return to dispatcher)
            // NEW: The fall-through (not-taken) path chains to the block at
            //      pc+4 via the shared epilogue's chain slot. The taken path
            //      emits its own "store PC + restore regs + ret" to return
            //      to the dispatcher independently.
            //
            // This is the biggest perf win for call-heavy code (fib, qsort).
            // Before: every conditional branch went through the C dispatcher
            // on BOTH paths. Now: the common (not-taken) path chains directly
            // to the next block, skipping the dispatcher. Only the taken path
            // (typically the less-common branch, e.g., loop exit, function
            // return) goes through the dispatcher.
            //
            // The taken path emits a complete epilogue (store PC, restore
            // callee-saved regs, ret) BEFORE the shared epilogue. This
            // duplicates ~10 instructions of epilogue code per conditional
            // branch block, but the code size increase is negligible (<1%
            // of the 64MB code buffer for typical programs).
            chain_target_pc_ = inst.arm_pc + 4;  // fall-through PC
            // emit the taken-path epilogue with a SECOND chain
            // slot so the taken edge (typically the loop-back of a hot
            // conditional loop) also skips the dispatcher. Skipped when a
            // self-loop slot was emitted — that jmp already goes straight
            // to the block body, and the epilogue after it is dead code.
            if (!has_selfloop_slot_) {
                taken_chain_target_pc_ = bp.target;
                emit_taken_path_epilogue();
            } else {
                emit_selfloop_exit(bp.target);
            }
            if (invert) {
                patch_jcc_rel32(jcc_patch, static_cast<int32_t>(code_buf_used_ - (jcc_patch + 6)));
                emit_fall();
                flags_in_host_ = false;
                fp_raw_flags_op_ = kNoFpRawFlags;
            }
            return 1;
        }
        case IROp::BRCOND_FALLTHRU: {
            const BrCondFallthruParams bp = inst.fallthru_params();
            if (bp.edge != FollowedEdge::None) {
                // Nothing to test on the way: no path goes through a callback's stop pc (keep_stop_apart), and code that
                // follows calls has no nested native callers (it needs chain-skip, where BL_CALL is off).
                if (bp.edge == FollowedEdge::Call && take_open_call()) {
                    clobber_flags(false, /*preserve_gprs=*/true);
                    emit_followed_call(inst.arm_pc + 4);
                }
                return 0;
            }
            // Only selected Carry regions hoist the stop check for a
            // terminal B. Keep the pins across repeats, never across a
            // chain slot. The poll overwrites host flags; commit NZCV
            // first, including on the revoked-lease path. That path runs
            // the normal epilogue, but must return to the dispatcher.
            if (selfloop_stop_hoisted_ && bp.target == current_start_pc_) {
                clobber_flags(false, /*preserve_gprs=*/true);
                emit_selfloop_backedge(bp.target);
                unchainable_end_ = true;
                emit_mov_imm_to_rax(bp.target);
                rax_holds_next_pc_ = true;
                return 1;
            }
            // Ends the block: scratch values are dead at the exit.
            flush_all_vregs_exit();
            emit_mov_imm_to_rax(bp.target);
            rax_holds_next_pc_ = true;
            // Unconditional branch with statically-known target — record
            // it for block chaining. try_chain_block() will patch the
            // epilogue's chain slot to jmp directly to the target block
            // once it has been translated.
            chain_target_pc_ = bp.target;
            return 1;
        }
        case IROp::BR_EXPECT:
            return compile_expected_branch(inst);
        case IROp::CALL_INTERP:
            emit_call_interp(inst.arm_pc, false);
            return 0;
        case IROp::BRCOND_SKIP: {
            const BrCondSkipParams bp = inst.brcond_skip_params();
            // mid-block conditional skip (leaf inlining). If
            // cond(imm) holds, jump over the next `imm` IR ops (the skip
            // region). Unlike BRCOND this does NOT end the block and does
            // NOT touch PC or materialize flags — both paths stay inline.
            // The flags come from the preceding flag-setting op (the branch
            // in the leaf follows a tst/cmp), which set host RFLAGS.
            if (!flags_in_host_) {
                constexpr uint16_t FLAGS3 = (1u << RAX) | (1u << RCX) | (1u << RDX);
                flush_dirty_host_regs(FLAGS3);
                flush_scratch_host_regs(FLAGS3);
                emit_load_flags_from_pstate();
                invalidate_host_regs(FLAGS3);
                flags_from_sub_ = true;  // CF is now in SUB convention
                flags_in_host_ = true; flags_match_pstate_ = false;
            }
            bool need_cmc_for_hi_ls = false;
            uint8_t cc = resolve_arm_cond_with_carry(bp.cond, need_cmc_for_hi_ls);
            // The leaf scan only accepts non-carry conditions (EQ/NE/MI/PL/
            // VS/VC/GE/LT/GT/LE), so the cmc dance never fires here — kept
            // for symmetry with BRCOND and to be safe if that list grows.
            if (need_cmc_for_hi_ls) emit_byte(0xF5);  // cmc — invert CF
            size_t jcc_patch = emit_jcc_rel32_placeholder(cc);
            if (need_cmc_for_hi_ls) emit_byte(0xF5);  // cmc — restore CF
            // Record the fixup: compile_block_ops patches the
            // rel32 when it reaches the op AFTER the region (index = this
            // op + 1 + region size). Flags stay in host; the region's own
            // ops clobber them as the guest requires on the not-taken path.
            skip_fixups_.push_back(
                {jcc_patch, static_cast<int>(cur_op_index_ + 1 + bp.count)});
            return 0;
        }
        case IROp::SIMD_NATIVE_STRUCT: {
            clobber_flags(); flush_all_vregs();
            emit_mov_imm64(RAX, inst.arm_pc); emit_store(CPU_REG, PC_OFF, RAX);
            emit_load_emu(RDI); emit_cpu_address(RSI);
            emit_mov_imm64(RDX, inst.native_structure_params().pack());
            emit_push(WIN_REG);
            emit_call_aligned(&native_structure, 1);
            emit_pop(WIN_REG);
            invalidate_all_vregs();
            rax_holds_next_pc_=true; unchainable_end_=true;
            return 1;
        }
        case IROp::SVC:
            // Bifrost syscall dispatch. vDSO clock stubs keep their fast
            // path (jit_vdso_clock_svc reads the host clock directly,
            // skipping syscall dispatch). ALL other SVCs go through
            // jit_native_svc, which advances pc to svc_pc+4 and calls
            // Emulator::syscall() directly — no interpreter round-trip.
            // The interpreter's SVC_IMM pc-advance semantics are mirrored
            // so signal frames and the execve/rt_sigreturn pc-change check
            // stay consistent.
            if (core_->guest_svc_exits_) {
                // Use the same event path as step(). No x8 thunk dispatch or pending
                // syscall slot (whose empty sentinel conflicts with guest PC zero).
                emit_call_interp(inst.arm_pc, /*ends_block=*/true);
            } else if (in_vdso(fetch_address(inst.arm_pc))) {
                emit_call_vdso_clock(inst.arm_pc);
            } else {
                emit_call_native_svc(inst.arm_pc);
            }
            rax_holds_next_pc_ = true;
            unchainable_end_ = true;  // syscall may modify PC
            return 1;
        default:
            return -1;  // not handled — caller falls through
    }
}
} // namespace arm64emu
