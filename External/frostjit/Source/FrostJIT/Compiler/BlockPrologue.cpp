// BlockPrologue.cpp — how a block is entered: its prologue, its chain and register entries, and the pins of a loop.
//
// translate_block (BlockCompiler.cpp) emits this once the IR is final and the frame is sized. It ends at the block body
// (block_body_start_off_), which a loop's back edge jumps to.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <cstdint>
namespace arm64emu {
// Straight-line scalar copies often overwrite the same temporary for
// each field. Let the existing pin path keep it across accesses: each
// deferred guard snapshots its current value for a precise fault exit.
int FrostJIT::choose_copy_pin(const std::vector<IRInst>& insts) const {
    int copy_pin = -1;
    if (insts.size() >= 24 && fault_sites_ && guest_memory_ && window_base_ &&
        !dbg().no_pin && !dbg().no_pin_inplace && !dbg().jit_verify && !dbg().jit_slow_stores &&
        !dbg().need_store_pc() && !recording_) {
        unsigned writes[31]{};
        for (size_t i = 0; i < insts.size(); ++i) {
            const IRInst& op = insts[i];
            if (op.op == IROp::BR && i + 1 == insts.size()) break;
            if (op.op == IROp::LOAD_MEM || op.op == IROp::STORE_MEM ||
                op.op == IROp::LOAD_REG) continue;
            if (op.op != IROp::STORE_REG || op.dest >= 31 ||
                i == 0 || insts[i - 1].op != IROp::LOAD_MEM ||
                op.src1 <= 32 || op.src1 >= 4096 || op.src1 != insts[i - 1].dest) {
                copy_pin = -1;
                break;
            }
            if (++writes[op.dest] >= 6) copy_pin = op.dest;
        }
    }
    return copy_pin;
}
// Register passing (BIFROST_CARRY, RegisterPassing.cpp): a block that is not a loop (a loop's pins own their registers) and whose entry runs
// nothing a register entry would skip (the block trace, a native libc diversion) loads the guest registers it
// reads first at its entry, and a chain edge whose predecessor already holds them enters past those loads (statistics count past them).
void FrostJIT::plan_register_entry(BlockBuild& b) {
    const bool rp_eligible = !dbg().no_reg_pass && chain_skip_enabled() && !b.loop_block && !recording_ &&
                             !dbg().jit_verify && !dbg().jit_slow_stores &&
                             !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, b.start_pc) &&
                             !(!dbg().no_native_libc && fault_sites_ && b.emu.native_libc_kind(b.start_pc) != NativeLibcKind::None);
    b.rp_possible = b.carry_now && rp_eligible && b.copy_pin < 0;
    if (b.rp_possible) {
        rp_prepare_hints(b.ir_block, b.start_pc);
        rp_select_entry(b.ir_block, b.start_pc);
        rp_entry_ = rp_entry_n_ > 0;
    }
    // A Lean block that Carry would translate differently (a register entry, or formation outside a loop: a loop that stays one
    // block comes out the same) counts its entries towards its Carry translation (emit_carry_budget_check, carry_promote).
    if (b.lean_first && !b.carry_hot && (rp_eligible || (b.side_exits_allowed && !b.loop_block))) {
        lean_budget_ = new_lean_budget();
        *lean_budget_ = static_cast<int32_t>(dbg().carry_after);
    }
}
void FrostJIT::emit_entry_setup(uint32_t frame_bytes) {
    emit_push(RBX); emit_push(RBP); emit_push(R12);
    emit_push(R13); emit_push(R14); emit_push(R15);
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xE5); // mov rbp, rsp
    emit_byte(0x48); emit_byte(0x81); emit_byte(0xEC);
    // Chain-skip (BIFROST_CHAIN_SKIP=1): allocate ONE unified 32 KB frame
    // instead of a per-block stack_bytes frame. Chain successors jump to
    // this block's body WITHOUT pushing/allocating, so they reuse this
    // block's frame — and this block may itself have been chained into
    // from a predecessor whose frame is identical. The 32 KB ceiling
    // (max_vreg 4095 × 8 B) is never exceeded: vreg_slot_ offsets for a
    // block are always ≤ its own max_vreg, and prepare_block_frame caps at
    // 4095. Disabled mode keeps the old per-block frame.
    emit_u32(frame_bytes);
    emit_byte(0x48); emit_byte(0x8D); emit_modrm_disp(CPU_REG, RDI, kCpuBias);  // lea rbx, [rdi+kCpuBias]
    // Stash the ExecutionContext* in CPU::jit_emu. R14 is then FREE
    // for vreg allocation in every block — all emu-consuming codegen sites
    // load emu from there instead of R14. RSI still holds
    // emu at this point (entry arg), untouched since the prologue started.
    emit_store_emu(RSI);
    // R10 holds the window base for the whole chain: loaded here, by the cold entry only. A chain edge enters past this
    // point, so every path that continues in generated code after a call must leave R10 intact (the call sites push and pop it).
    if (window_base_)
        emit_mov_imm64(WIN_REG, reinterpret_cast<uint64_t>(window_base_)), note_host_reloc(HostReloc::Window);
}
void FrostJIT::emit_block_prologue(BlockBuild& b) {
    if (!shared_entry()) emit_entry_setup(chain_skip_enabled() ? kChainSkipFrameBytes : b.stack_bytes);
    // Chain-skip entry (BIFROST_CHAIN_SKIP=1): recorded here, BEFORE the
    // vector-cache prologue loads. Chain edges jump to
    // this offset, skipping the predecessor's frame teardown and THIS
    // block's push/frame/reg-setup (~17 instructions) while still
    // re-running the vec loads: a chain successor must pin the CURRENT
    // guest vectors (the predecessor's epilogue wrote its dirty vectors
    // back to cpu.v_lo/v_hi). R10 is not reloaded: it is the window base
    // from the entry setup. RBX needs no
    // setup — it holds cpu persistently across the chain edge (reserved
    // reg). R14 is allocatable, so emu does NOT flow through
    // a register: the predecessor's epilogue set RSI=emu from CPU::jit_emu,
    // and a successor that skips its own prologue still reads it. Disabled mode leaves
    // chain_entry_off_ unused (chain slots patch to fn instead).
    //
    // A predecessor's patched slot skips its PC store (defer_pc_store), so
    // the entry published for a block that calls out of generated code sets
    // cpu.pc itself; RAX is free here on every entry. The dispatcher's entry
    // falls through it with the same value.
    // Only blocks expected to call out get it inline: these ops' emitters
    // stay inside generated code (guarded accesses reach helpers only through
    // exits that set cpu.pc themselves). The list is a size prediction, not
    // the contract: a call needing the entry PC still gets a stub. A recorded
    // fault exit stores its own PC (see emit_memory_fault_exit).
    chain_entry_pc_off_ = SIZE_MAX;
    // Decide BEFORE selecting register entry: it owns the same host regs.
    b.copy_pin = choose_copy_pin(b.ir_block.insts);
    // Only hot, contiguous scalar regions can promote an unconditional
    // repeat. Decide once: pin ownership, register entry, and the stop
    // sentinel check must agree on which backedges skip the prologue.
    if (!b.ir_block.insts.empty()) {
        const IRInst& last = b.ir_block.insts.back();
        b.loop_block = (last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT) &&
                     last.branch_target() == b.start_pc;
        if (b.repeat_selected && b.repeat_candidate) b.loop_block = true;
    }
    plan_register_entry(b);
    if (defer_pc_store()) {
        bool may_call_out = false;
        for (const IRInst& inst : b.ir_block.insts) {
            const bool branch = op_info(inst.op).kind == OpKind::Branch && inst.op != IROp::BRCOND_SKIP;
            if (has_trait(inst.op, kInline) || inst.op == IROp::CSEL || branch) continue;
            may_call_out = true;
            break;
        }
        // A register-entry block stores the pc after its entry loads, so both entries run it once.
        rp_pc_store_ = may_call_out && rp_entry_;
        if (may_call_out && !rp_entry_) {
            chain_entry_pc_off_ = code_buf_used_;
            emit_mov_imm_to_rax(b.start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
        }
    } else {
        rp_pc_store_ = false;
    }
    chain_entry_off_ = code_buf_used_;
    if (rp_pc_store_) chain_entry_pc_off_ = chain_entry_off_;
    current_block_instr_count_ = b.ir_block.count;
    // -v / BIFROST_STATS_PERIOD: count this entry's guest instructions, after chain_entry_off_ so chain-skip
    // edges count too.
    if (!rp_entry_) {  // a register-entry block counts past its entry loads
        emit_carry_budget_check();
        emit_guest_stat(static_cast<uint32_t>(b.ir_block.count));
    }
    // BIFROST_BLOCK_TRACE: log every cold and chained entry. It runs before anything is cached, so the
    // caller-saved vreg registers are free; WIN_REG is not (the entry setup loaded it and a memory guard
    // reads it), so the call saves it like every other call site that continues in generated code.
    // Self-loop iterations re-enter past the prologue and are not logged.
    if (bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, b.start_pc)) {
        emit_cpu_address(RDI);
        emit_mov_imm64(RSI, b.start_pc);
        emit_mov_imm64(RDX, b.ir_block.fwd_enabled ? 1 : 0);
        emit_push(WIN_REG);
        emit_call_aligned(&jit_trace_block_entry, 1);
        emit_pop(WIN_REG);
    }
    // A guest memcpy/memmove/memset or inflate (recorded by the loader, NativeLibc.hpp): large memory calls and every
    // inflate() leave for the host's routine, and Bionic's mutex functions do a free mutex here and its sincosf an ordinary angle.
    // Not under differential replay (the replay would re-run the guest routine for one block and diverge), store
    // tracing, or a recording compile (the recorder leaves such a block out).
    if (!dbg().no_native_libc && !dbg().jit_verify && !dbg().jit_slow_stores && !dbg().need_store_pc() &&
        fault_sites_ && !recording_) {
        const NativeLibcKind libc_kind = b.emu.native_libc_kind(b.start_pc);
        if (libc_kind == NativeLibcKind::MutexLock || libc_kind == NativeLibcKind::MutexUnlock) {
            if (window_base_ && guest_memory_) emit_native_mutex_entry(b.start_pc, libc_kind == NativeLibcKind::MutexUnlock);
        } else if (libc_kind == NativeLibcKind::SinCosF) {
            if (window_base_ && guest_memory_) emit_native_sincosf_entry(b.start_pc);
        } else if (libc_kind != NativeLibcKind::None) {
            emit_native_libc_entry(b.start_pc, static_cast<uint32_t>(libc_kind));
        }
    }
    // Vector cache prologue loads MUST be emitted before block_body_start_off_
    // is recorded: self-loop re-entry jumps directly to the body start, so
    // these loads run only on cold entry (dispatcher / chain entry) and the
    // pinned XMM regs persist as loop-carried state across iterations.
    if (rp_entry_) {
        // The loads of the registers a predecessor may pass, then the register entry: the pc store (a block that calls out) and the
        // vector loads run on both entries.
        rp_emit_entry_loads();
        regs_entry_off_ = code_buf_used_;
        emit_carry_budget_check();
        emit_guest_stat(static_cast<uint32_t>(b.ir_block.count));
        if (rp_pc_store_) {
            emit_mov_imm_to_rax(b.start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
        }
    }
    vec_emit_prologue_loads();
    emit_accumulator_check();
    pin_guest_registers(b);
    emit_loop_entry(b);
}
// ── Phase 2 loop-carried arch GPR pinning (self-loop blocks) ──────
// For a self-loop block (last op BRCOND/BRCOND_ZERO/BRCOND_BIT taken to
// our own start_pc), up to nine arch GPRs — first of all the loop-carried
// ones, READ before they are WRITTEN in each iteration — are PINNED to fixed
// host regs for the whole loop (select_arch_pins). The prologue preloads them from
// cpu.regs[] once (cold/chain entry); STORE_REG refreshes the pin each
// iteration; the self-loop back-edge jumps to block_body_start_off_ PAST
// these preloads, so the pinned values survive in the registers —
// eliminating the store→cpu.regs[]→load round trip every iteration pays
// for its loop-carried state (bench_mips: x1/x2/x3/x4). The pinned regs
// are excluded from the allocator pool (pinned_host_regs_), so nothing
// else can claim them mid-loop.
//
// Eligibility (conservative — an un-pinned vreg is just a missed
// optimization; an incorrectly pinned one is a miscompile):
//   * the block actually gets the self-loop slot (is_selfloop &&
//     !BIFROST_NO_SELFLOOP, plus chaining enabled in MT — mirrors Branch.cpp).
//   * no call-like ops (CALL_INTERP/BL_CALL/BLR_CALL/SVC/BR): those run
//     interpreter/guest code that writes cpu.regs[] DIRECTLY without a
//     STORE_REG, so the pin would hold a stale value and a later
//     LOAD_REG would read it.
//   * the arch vreg is written ONLY via STORE_REG (FP_F2I_FIXED's GPR form
//     and FMOV_F2G write arch dests directly through store_reg_to_vreg,
//     bypassing pin maintenance).
//   * any register qualifies: READ (LOAD_REG src1 or STORE_REG src1) before
//     its first write (loop-carried), never written (loop-invariant), or
//     written first. The last needs no value across the back edge, but a
//     fault before the write must show the previous iteration's value, so
//     without a pin it costs a store per iteration. BIFROST_NO_PIN_INPLACE
//     leaves the written-first ones out.
void FrostJIT::pin_guest_registers(BlockBuild& b) {
    for (int i = 0; i < 32; i++) arch_pin_[i] = -1;
    pinned_host_regs_ = 0;
    tag_count_reg_ = -1;
    keep_store_dest_ = false;
    bool no_selfloop = (mt_active() && dbg().no_chain) ||
        dbg().no_selfloop;
    if (b.loop_block && !no_selfloop && !dbg().no_pin &&
        !dbg().jit_verify) {
        // Pinning is disabled under BIFROST_JIT_VERIFY: verify mode
        // un-patches the self-loop slot, so the taken back-edge returns
        // to the dispatcher and re-runs the prologue — whose preloads
        // would read STALE cpu.regs[] for the DEFERRED pins (the
        // deferral assumes the tight jmp-to-body loop). Compiling the
        // block without pins restores the eager-store behavior the
        // verifier compares against.
        bool has_call = false;
        for (const IRInst& inst : b.ir_block.insts) {
            if (op_info(inst.op).kind == OpKind::Call || inst.op == IROp::BR) {
                has_call = true;
                break;
            }
        }
        if (!has_call) {
            select_arch_pins(b.ir_block.insts);
            keep_store_dest_ = true;
        }
    }
    if (b.copy_pin >= 0) {
        arch_pin_[b.copy_pin] = PIN_REGS[0];
        pinned_host_regs_ = 1u << PIN_REGS[0];
        keep_store_dest_ = true;
    }
    // A repeat owns its pinned layout. Only the side edges which publish
    // canonical GPRs may advertise that edge's surviving host copies.
    b.loop_pass_allowed = b.loop_block && keep_store_dest_ && chain_skip_enabled() &&
        !dbg().no_reg_pass && !recording_ && !carry_profile_;
    if (b.loop_pass_allowed) {
        // The conditional class already repeats with pins. It receives no
        // new region formation: only its existing, promoted and short
        // scalar loops with ordinary side exits can pass those copies.
        const bool hot_conditional_loop = b.carry_hot && b.carry_formation && mt_active() &&
            block_has_side_exit_ && b.instr_count <= 40 && !block_stats_ &&
            !dbg().need_store_pc() && !dbg().jit_slow_stores &&
            b.ir_block.insts.back().op != IROp::BRCOND_FALLTHRU &&
            !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, b.start_pc) &&
            (dbg().no_native_libc || b.emu.native_libc_kind(b.start_pc) == NativeLibcKind::None) &&
            loop_allows_extra_pins(b.ir_block.insts);
        carry_loop_side_reg_pass_ = (b.repeat_selected && b.repeat_candidate) || hot_conditional_loop;
    }
    rp_mirrors_ = b.rp_possible && !keep_store_dest_;
    if (!rp_mirrors_) rp_clear_hints();
}
void FrostJIT::emit_loop_entry(BlockBuild& b) {
    // A loop owns its pins. Let a matching edge supply clean values in those
    // exact hosts, without installing ordinary register mirrors. Only skip
    // pin loads: any earlier work at the chain entry rules this out.
    uint32_t preloaded = 0;
    if (b.loop_pass_allowed && dbg().carry && b.copy_pin < 0 && !dbg().jit_slow_stores &&
        !dbg().need_store_pc() && !vec_cache_active_ && !fp_cache_active_ &&
        !block_stats_ && !lean_budget_ && code_buf_used_ == chain_entry_off_) {
        for (int a = 0; a <= 30; ++a) {
            const int host = arch_pin_[a];
            if (host < 0 || rp_host_index(host) < 0) continue;
            const uint64_t next = rp_layout_add(b.loop_layout, a, host);
            if (next == b.loop_layout) break;  // packed layout full
            b.loop_layout = next;
            emit_load_arm(host, a);
            preloaded |= 1u << a;
        }
    }
    b.loop_entry = code_buf_used_;
    // Both entries load every remaining pin (including R11, the MT jump
    // scratch) and run the stop check. Only repeats skip the whole prologue.
    // Register all clean mappings in guest order, including max_vreg_ so
    // the first body read sees the pin even before any other allocation.
    for (int a = 0; a <= 30; a++) {
        if (arch_pin_[a] >= 0) {
            if (!(preloaded & (1u << a))) emit_load_arm(arch_pin_[a], a);
            vreg_home_[a] = arch_pin_[a];
            reg_vreg_[arch_pin_[a]] = a;
            vreg_dirty_[a] = false;
            vreg_last_use_[a] = ++regalloc_lru_counter_;
            if (a > max_vreg_) max_vreg_ = a;
        }
    }
    if (b.loop_block && keep_store_dest_ && !mt_active() && !rp_entry_ && !carry_profile_ &&
        inlined_ranges_.empty() && carry_exits_.empty() &&
        !dbg().jit_slow_stores && !dbg().no_chain && cold_stubs_ready_)
        schedule_countdown(b.ir_block.insts);
    // A published MT self-loop checks the callback sentinel once per entry here, past the pin preloads and before
    // the body start the back edge jumps to, so an iteration pays no compare for it.
    if ((b.loop_block || loop_copied_) && mt_active() && !dbg().no_selfloop && !dbg().no_chain) {
        emit_selfloop_stop_entry_check(b.start_pc);
        selfloop_stop_hoisted_ = true;
    }
    // Every entry loads the loop's BZHI count (select_arch_pins); a repeat keeps it.
    if (tag_count_reg_ >= 0) emit_mov_imm32_zext(tag_count_reg_, 56);
    // Record the block body start offset (after prologue). Used for
    // self-loop chaining: the selfloop slot is patched to jmp here.
    block_body_start_off_ = code_buf_used_;
}
} // namespace arm64emu
