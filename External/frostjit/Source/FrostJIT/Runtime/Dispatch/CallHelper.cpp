// CallHelper.cpp — the BL/BLR callee dispatcher generated code calls.
//
// Runs the callee until it returns (PC = LR), dispatching blocks through
// FrostJIT so a call keeps the JIT fast path. Uses only ExecutionContext, so
// both Bifrost and the standalone frost::CPU library link it.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/HostFloat.hpp"
#include <cstdint>
#include <cstdio>
namespace arm64emu {
// Runs the callee until it returns (PC = LR). This means dispatching
// multiple blocks in a loop — the callee's first block only executes
// part of the function. We must keep dispatching until RET sets PC=LR.
extern "C" uint64_t jit_call_helper(CPU* cpu, ExecutionContext* emu, uint64_t target_pc) {
    uint64_t return_pc = cpu->regs[30];  // LR set by BL_CALL's STORE_REG
    cpu->pc = target_pc;
    const HostFloatCall host_float(*cpu);
    // BIFROST_INTERP_BL_CALL=1: run every BL_CALL/BLR_CALL callee through
    // the interpreter (bisection gate — confirms corruption originates in a
    // callee block, which jit_call_helper dispatches WITHOUT the run_block
    // verify path, so MEMFULL never sees those blocks).
    static const bool interp_bl_call_ = dbg().interp_bl_call;
    // Starts on the instance whose code called this helper; once that instance is retired the
    // loop moves to the current one (below), so a long callee does not interpret forever.
    auto* jit = FrostJIT::running(*emu);
    FrostJIT::FaultScope helper_scope(jit);
    // ── Block-dispatch watchdog (mirrors run_block) ────────────────
    // Thread-local count of dispatches through this helper, checked
    // against GLOBAL_BLOCK_LIMIT (1e12 ≈ 14h of pure dispatch). The old
    // per-invocation `steps > 10000000` cap broke LEGITIMATE long-running
    // BL_CALLs: window_loop's helper dispatches >10M blocks in ~40s of
    // gameplay, so the cap cut it off mid-game and returned a garbage pc
    // (0x41fd7c) into main's block. main's block then overwrote cpu.pc
    // with its static fall-through (0x400f38), main's tail block popped
    // the frame and ret'd through a stack-resident LR (pc=0x3efffbb8) →
    // DecodeError. A legit callee must never be cut off; like run_block's
    // watchdog this is a pure codegen-bug safety valve, opt-in through
    // BIFROST_HANG_WATCHDOG.
    static const bool hang_watchdog = dbg().hang_watchdog;
    thread_local uint64_t tls_call_blocks_ = 0;
    static const bool dbg_call_trace_ = dbg().dbg_guard;
    // Keep nested tiny calls from turning batched counters into contended
    // per-call atomic writes. The outermost return still publishes tails,
    // including callback/nonlocal-return exits; regular loops flush at 64K.
    static thread_local unsigned call_depth = 0;
    struct CallStatsGuard {
        FrostJIT* jit;
        CPU* cpu;
        unsigned& depth;
        CallStatsGuard(FrostJIT* j, CPU* c, unsigned& d) : jit(j), cpu(c), depth(d) { ++depth; }
        ~CallStatsGuard() { if (--depth == 0 && jit) jit->flush_stat_tls(cpu); }
    } stats_guard(jit, cpu, call_depth);
    static const bool verify_mode_ = dbg().jit_verify;
    uint64_t dbg2_count = 0;
    while (cpu->running && !cpu->jit_dispatch_requested && cpu->pc != return_pc &&
           (!cpu->jit_stop_pc || cpu->pc != cpu->jit_stop_pc)) {
        if (__builtin_expect(jit && jit->retired(), 0)) {
            FrostJIT* current = emu->current_jit();
            if (current && current != jit) { jit = current; FrostJIT::retarget_scope(jit); }
        }
        bool debug_step = emu->debugger_poll(*cpu);
        if (!cpu->running || cpu->jit_dispatch_requested) break;
        if (debug_step) { emu->step(*cpu); continue; }
        // The callee ended at an SVC it left unrun (see emit_call_native_svc).
        if (__builtin_expect(cpu->jit_svc_pc != 0, 0) && jit && jit->run_pending_svc(*cpu, *emu)) continue;
        if (__builtin_expect(hang_watchdog && ++tls_call_blocks_ > FrostJIT::GLOBAL_BLOCK_LIMIT, 0)) {
            if (jit) jit->jit_disabled_.store(true, std::memory_order_relaxed);
            fprintf(stderr, "[JIT] jit_call_helper watchdog: %llu blocks dispatched by a thread — disabling JIT (likely codegen bug)\n",
                    static_cast<unsigned long long>(tls_call_blocks_));
            break;
        }
        if (jit && !interp_bl_call_) {
            // Verify mode: route BL_CALL/BLR_CALL targets through run_block
            // so the register + MEMFULL verify machinery covers callee
            // blocks. lookup_call_target dispatches fn directly, bypassing
            // run_block's verify path — so a corrupting SIMD_ST16 callee
            // (the inflate copy loop) was invisible to BIFROST_JIT_VERIFY
            // (MFTRACE never fired; the block is entered via `bl`, not the
            // dispatcher). Under verify this is slower but catches the bug.
            if (verify_mode_) {
                cpu->pc = jit->run_block(*cpu, *emu);
                continue;
            }
            // Fast path mirrors run_block (last-block + inline caches) but
            // ALSO populates them — jit_call_helper is the only entry point
            // for BL_CALL/BLR_CALL targets and previously never wrote the
            // caches, so every worldgen noise call (grad3 ×8 per noise3,
            // ~40K compute calls per fresh chunk column) fell to the
            // mutex-protected unordered_map. The caches are thread-local
            // and written exactly like run_block's slow path.
            int ic = 0;
            auto fn = jit->lookup_call_target(*emu, cpu->pc, ic);
            if (fn) {
                if (__builtin_expect(jit->poll_page_.armed(), 0) && !jit->mt_active()) jit->poll_page_.disarm();
                jit_grant_lease(*cpu);
                // A request (Preemption.hpp) is handled by the depth-0 dispatcher: unwind the generated frames that
                // called this helper, as a debugger stop does, instead of running the callee again.
                if (__builtin_expect(jit_take_request(*cpu), 0)) {
                    cpu->jit_dispatch_requested = true;
                    break;
                }
                // A cloned CPU may still carry another thread's table.
                jit->bind_ibl(*cpu);
                uint64_t pcbefore = cpu->pc;
                // Bounded-staleness stats (2026-08-21): the callee's own prologue counts it when the run prints the
                // counts (-v or BIFROST_STATS_PERIOD); without that, keep the dispatcher-side figure as it was.
                // Either way the flush also publishes the CPU's generated counts — a game's frame loop parked in this
                // helper used to be invisible to the stats reporter.
                if (!jit->block_stats_) FrostJIT::tls_stat_instr_ += ic;
                if (__builtin_expect((++FrostJIT::tls_stat_exec_ & 0xFFFF) == 0, 0)) jit->flush_stat_tls(cpu);
                {
                    const GuestFloatScope float_scope(*cpu);
                    const FrostJIT::StCodeScope st_scope(*jit);
                    cpu->pc = jit->call_block(fn, cpu, emu);
                }
                if (dbg_call_trace_) {
                    fprintf(stderr, "[DBG3] %llu: 0x%llx -> 0x%llx (fn=0x%llx sp=0x%llx x30=0x%llx)\n",
                            (unsigned long long)++dbg2_count, (unsigned long long)pcbefore,
                            (unsigned long long)cpu->pc, (unsigned long long)fn,
                            (unsigned long long)cpu->sp, (unsigned long long)cpu->regs[30]);
                    // TEMP-NEVERBALL-DEBUG: regs at loop-block entries.
                    uint64_t pb = pcbefore, pa = cpu->pc;
                    if ((pa >= 0x10570000 && pa < 0x10580000) ||
                        (pb >= 0x10570000 && pb < 0x10580000)) {
                        fprintf(stderr, "[DBG3-REGS 0x%llx->0x%llx] x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx x15=0x%llx x19=0x%llx x21=0x%llx\n",
                                (unsigned long long)pb, (unsigned long long)pa,
                                (unsigned long long)cpu->regs[0], (unsigned long long)cpu->regs[1],
                                (unsigned long long)cpu->regs[2], (unsigned long long)cpu->regs[3],
                                (unsigned long long)cpu->regs[4], (unsigned long long)cpu->regs[5],
                                (unsigned long long)cpu->regs[6], (unsigned long long)cpu->regs[7],
                                (unsigned long long)cpu->regs[15],
                                (unsigned long long)cpu->regs[19],
                                (unsigned long long)cpu->regs[21]);
                    }
                }
                continue;
            }
        }
        if (dbg().dbg_guard) {
            fprintf(stderr, "[STEP] pc=0x%llx sp=0x%llx x30=0x%llx\n",
                    (unsigned long long)cpu->pc, (unsigned long long)cpu->sp,
                    (unsigned long long)cpu->regs[30]);
        }
        if (jit) {
            FrostJIT::tls_stat_instr_++;
            if ((++FrostJIT::tls_stat_exec_ & 0xFFFF) == 0) jit->flush_stat_tls(cpu);
        }
        // This helper is itself called through generated frames: guest
        // memory exceptions must be handled before crossing that boundary.
        jit_interp_step(emu, cpu);
    }
    // The outermost caller's own block goes on now, so its returns may chain again (emit_call_depth_guard).
    if (cpu->jit_call_depth == 1 && !verify_mode_)
        if (auto* table = FrostJIT::tls_ibl_.get()) cpu->jit_ibl_table = table;
    return cpu->pc;
}
} // namespace arm64emu
