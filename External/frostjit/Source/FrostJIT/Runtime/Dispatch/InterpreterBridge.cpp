// InterpreterBridge.cpp — interpreter-step trampoline for JIT fallback.
//
// split out of FrostJIT.cpp. Holds the
// jit_interp_step() extern "C" trampoline, which is called from
// JIT-compiled code (via CALL_INTERP) to fall back to the interpreter
// for one instruction. This is used for:
//   - Instructions the JIT doesn't support (exotic SIMD, system regs)
//   - SVC (syscall) — the interpreter handles the syscall
//   - Debugging (BIFROST_STEP_TRACE=1 logs each fallback)
//
// CRITICAL: this is extern "C" — C++ exceptions cannot propagate
// through it. The interpreter's step() may throw UnmappedMemory; we
// catch it here and translate to SIGSEGV delivery.
#include "System/Core/CPU.hpp"
#include "System/Core/HostFloat.hpp"
#include "System/Core/SignalAbi.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/Runtime/Profiling/FallbackProfile.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/StateRecord.hpp"
#include "FrostJIT/Runtime/CodeCache/Generations.hpp"
#include "Interpreter/Core/Interpreter.hpp"
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace arm64emu {
// Forward-decls of extern "C" slow-path helpers (defined in X86Emitter.cpp).
extern "C" {
    uint64_t jit_load_mem_slow(ExecutionContext* emu, CPU* cpu, uint64_t addr, int width);
    void     jit_store_mem_slow(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
}
} // namespace arm64emu
// BIFROST_JIT_STOP_STEPS: whether this step is one that a stop request meets. The block must then leave with the state it has here.
static bool stopped_at_step() {
    static const uint32_t one_in = dbg().jit_stop_steps;
    if (!one_in) return false;
    static thread_local uint32_t random = 0x9e3779b9u;
    random ^= random << 13; random ^= random >> 17; random ^= random << 5;
    return random % one_in == 0;
}
// ── jit_interp_step — called from JIT-compiled code ────────────────────
// Invalidates the CPU's page cache before stepping, then dispatches to
// the interpreter. Optional BIFROST_STEP_TRACE env var logs each step.
//
// CRITICAL: this is extern "C" — C++ exceptions cannot propagate
// through it. The interpreter's step() may throw UnmappedMemory; we
// catch it here and translate to SIGSEGV delivery.
static void interp_step(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu,
                        arm64emu::InterpretedProfileReason reason) {
    if (stopped_at_step()) return;
    const arm64emu::HostFloatCall host_float(*cpu);
    // Cache the env lookup — this runs on every CALL_INTERP fallback.
    static const bool step_trace_ = dbg().step_trace;
    if (step_trace_) {
        fprintf(stderr, "    [step] pc=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x24=0x%llx x27=0x%llx pstate=0x%x\n",
                static_cast<unsigned long long>(cpu->pc),
                static_cast<unsigned long long>(cpu->regs[0]),
                static_cast<unsigned long long>(cpu->regs[1]),
                static_cast<unsigned long long>(cpu->regs[2]),
                static_cast<unsigned long long>(cpu->regs[24]),
                static_cast<unsigned long long>(cpu->regs[27]),
                cpu->nzcv());
    }
    try {
        if (!dbg().fallback_profile.empty()) {
            arm64emu::InterpretedProfileScope profile(reason);
            emu->step(*cpu);
        } else {
            emu->step(*cpu);
        }
    } catch (arm64emu::UnmappedMemory& e) {
        // Deliver SIGSEGV with the fault address and proper si_code.
        int si_code = e.segv_code();
        emu->raise_signal(*cpu, e.signo(), si_code, e.addr);
    } catch (arm64emu::DecodeError& e) {
        if (dbg().crash_dump) fprintf(stderr, "[decode] %s\n", e.what());
        // Same mapping as the interpreter run loop: an undefined
        // instruction is guest SIGILL (zero-page pc: SIGSEGV). Letting the
        // exception reach JIT frames (no unwind info) called
        // std::terminate and killed the emulator instead of the guest.
        const uint64_t fault_pc = cpu->pc;
        if (fault_pc < 4096)
            emu->raise_signal(*cpu, arm64emu::BIFROST_SIGSEGV,
                                     arm64emu::SEGV_MAPERR_EMU, fault_pc);
        else
            emu->raise_signal(*cpu, arm64emu::BIFROST_SIGILL,
                                     arm64emu::ILL_ILLOPC_EMU, fault_pc);
    }
    if (step_trace_) {
        fprintf(stderr, "    [step] pc=0x%llx done x0=0x%llx x24=0x%llx pstate=0x%x\n",
                static_cast<unsigned long long>(cpu->pc),
                static_cast<unsigned long long>(cpu->regs[0]),
                static_cast<unsigned long long>(cpu->regs[24]),
                cpu->nzcv());
    }
}
extern "C" void jit_interp_step(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu) {
    interp_step(emu, cpu, arm64emu::InterpretedProfileReason::General);
}
extern "C" void jit_fp_interp_step(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu) {
    interp_step(emu, cpu, arm64emu::InterpretedProfileReason::FpSpecial);
}
// A float instruction of a run by its word: it touches vector registers and FPSR only, so there is no pc to move and no fault to raise.
extern "C" void jit_fp_word_step(arm64emu::CPU* cpu, uint32_t word) {
    const arm64emu::HostFloatCall host_float(*cpu);
    const arm64emu::InterpretedProfileScope profile(arm64emu::InterpretedProfileReason::FpSpecial);
    uint64_t next_pc = cpu->pc + 4;
    arm64emu::interp_execute(*static_cast<arm64emu::ExecutionContext*>(cpu->jit_emu), word, next_pc, *cpu);
}
extern "C" uint64_t jit_fp_record_step(const uint64_t* gprs, arm64emu::VReg* xmms, arm64emu::CPU* cpu) {
    using arm64emu::StateRecord;
    constexpr int kJumpBytes = 5;
    const uint64_t resume = gprs[16];
    StateRecord at;
    at.read(reinterpret_cast<const uint8_t*>(resume + kJumpBytes));
    for (unsigned m = at.gprs; m; m &= m - 1) {
        const int host = std::countr_zero(m), guest = at.gpr_guest[host];
        (guest == 31 ? cpu->sp : cpu->regs[guest]) = gprs[host];
    }
    for (unsigned m = at.stored; m; m &= m - 1) {
        const int host = std::countr_zero(m);
        std::memcpy(&cpu->v[at.xmm_guest[host]], &xmms[host], at.flags & StateRecord::LowHalves ? 8 : 16);
    }
    if (at.flags & StateRecord::Helper) {  // steps_in_helper
        native_simd_helper(arm64emu::classify_native_simd(at.opcode))(cpu, at.opcode);
    } else if (at.flags & StateRecord::Run) {
        for (int s = 0; s < 2; ++s)
            if (at.run_saved[s] < 32) cpu->v[at.run_saved[s]] = xmms[1 + s];
        cpu->pc = at.pc;  // the run's first instruction, for the profile of interpreted instructions
        for (unsigned k = 0; k < at.run_count; ++k) jit_fp_word_step(cpu, at.run[k]);
    } else {
        cpu->pc = at.pc;
        jit_fp_interp_step(static_cast<arm64emu::ExecutionContext*>(cpu->jit_emu), cpu);
        // An unexpected decode or fetch fault must leave with the handler's state.
        if (cpu->pc != at.pc + 4) return 0;
    }
    // Every slot, also one that is not `stored`: memory is current now, and a vector guard's destination has changed.
    for (unsigned m = at.xmms; m; m &= m - 1) {
        const int host = std::countr_zero(m);
        xmms[host] = cpu->v[at.xmm_guest[host]];
    }
    return resume;
}
// BIFROST_FAULT_TRACE: memory-guard exits call this instead of
// jit_interp_step so a fault delivered by the step names its block.
extern "C" void jit_guard_step(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu, uint64_t block_pc) {
    arm64emu::fault_trace_block_pc() = block_pc;
    jit_interp_step(emu, cpu);
    arm64emu::fault_trace_block_pc() = 0;
}
// BIFROST_BLOCK_TRACE: called from the prologue of blocks whose start pc
// is in range, after the chain-skip entry, so chained entries log too.
// Architectural registers are all in cpu.regs at block entry. One fprintf
// per line keeps concurrent threads' lines intact. Flags are in
// cpu.nzcv_host at entry too (cold entries load them, chain edges flush
// them first); `host` is that raw image.
extern "C" void jit_trace_block_entry(arm64emu::CPU* cpu, uint64_t block_pc, uint64_t fwd) {
    const auto& r = cpu->regs;
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    fprintf(stderr, "[block] tid=%d pc=0x%llx fwd=%d nzcv=%x host=0x%04x x0=0x%llx x1=0x%llx "
            "x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx sp=0x%llx lr=0x%llx\n",
            cpu->tid, u(block_pc), static_cast<int>(fwd), cpu->nzcv() >> 28, cpu->nzcv_host,
            u(r[0]), u(r[1]), u(r[2]), u(r[3]), u(r[4]), u(r[5]), u(r[6]), u(r[7]),
            u(cpu->sp), u(r[30]));
}
// ── jit_vdso_clock_svc — JIT native vDSO clock fast path ───────────────
// Emitted by the JIT for SVC instructions that live inside the vDSO
// mapping (the gettimeofday/clock_gettime/clock_getres stubs). Unlike
// jit_interp_step, this does NOT decode the SVC in the interpreter — it
// advances pc to the stub's `ret` (the return address), reads the syscall
// number, and either:
//   - runs the clock fast path (host clock read, no syscall dispatch), or
//   - falls back to the full Emulator::syscall() (e.g. the vDSO
//     __kernel_rt_sigreturn stub, num 139).
// Mirrors the interpreter's SVC_IMM pc-advance semantics so signal
// frames and the execve/rt_sigreturn pc-change check stay consistent.
extern "C" void jit_vdso_clock_svc(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu,
                                   uint64_t svc_pc) {
    const arm64emu::HostFloatCall host_float(*cpu);
    uint64_t return_pc = svc_pc + 4;
    cpu->pc = return_pc;
    uint64_t num = cpu->regs[8];
    if (emu->in_vdso_range(return_pc) &&
        (num == 113 || num == 114 || num == 169)) {
        emu->vdso_clock(*cpu, num);
    } else {
        emu->syscall(*cpu);
    }
}
// ── jit_native_libc — host-native memcpy/memmove/memset/inflate ────────
// Called from the top of the block that starts a registered guest routine, for a memory call of kNativeLibcMinBytes or more
// and for every inflate(). The context does the whole routine and sets cpu->pc to the return address, or declines (any byte
// of a range not accessible, an overlapping memcpy) and leaves the CPU alone, and the guest routine runs. inflate() may
// call the guest's allocator on the way.
extern "C" uint32_t jit_native_libc(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu, uint32_t kind) {
    const arm64emu::HostFloatCall host_float(*cpu);
    return emu->run_native_libc(*cpu, static_cast<arm64emu::NativeLibcKind>(kind)) ? 1u : 0u;
}
// ── jit_native_svc — JIT native syscall dispatch ───────────────────────
// Emitted by the JIT for every non-vDSO SVC (see IROp::SVC in
// Branch.cpp). Replaces the old emit_call_interp round-trip,
// which stepped the whole interpreter (decode-cache lookup, dispatch
// switch, execute_branch SVC_IMM case) just to reach Emulator::syscall().
// The game's syscall-heavy loops (~2M svc #0 per run) measured ~6.3% of
// wall time in the interpreter; this cuts the decode/dispatch overhead
// entirely.
//
// Semantics mirror the interpreter's SVC_IMM case (BranchSystem.cpp):
// advance cpu.pc to the return address (svc_pc+4) BEFORE the call so
// blocking syscalls returning EINTR save that return PC. The shared
// signal path can save the SVC PC for a Linux restartable syscall. The
// syscall may change cpu.pc (execve, rt_sigreturn, signal delivery) —
// the caller reloads PC from cpu.pc after the call, which the vDSO
// clock / emit_call_interp paths already do.
static void native_svc(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu, uint64_t svc_pc) {
    cpu->pc = svc_pc + 4;
    // Thunk SVCs (num==0x1000, the GraphicThunk/AudioThunk/DisplayThunk
    // trampolines) take the direct thunk path. The guest trampolines load
    // 0x1000 into x8 right before the SVC, and no real Linux syscall number
    // is anywhere near 4096, so this test is unambiguous.
    if (cpu->regs[8] == arm64emu::FrostJIT::THUNK_SVC_NUMBER) {
        emu->thunk_syscall(*cpu, static_cast<uint32_t>(cpu->regs[9]));
        return;
    }
    emu->syscall(*cpu);
}
extern "C" void jit_native_svc(arm64emu::ExecutionContext* emu, arm64emu::CPU* cpu, uint64_t svc_pc) {
    const arm64emu::HostFloatCall host_float(*cpu);
    native_svc(emu, cpu, svc_pc);
}
namespace arm64emu {
bool FrostJIT::run_pending_svc(CPU& cpu, ExecutionContext& emu) {
    const uint64_t svc_pc = cpu.jit_svc_pc;
    cpu.jit_svc_pc = 0;  // before the syscall: clone copies this CPU
    if (cpu.pc != svc_pc) return false;
    // With no native frame below, a thread blocked in the syscall does not hold this
    // instance's code (see Generations.hpp); the next dispatch boundary leaves the park.
    if (!cpu.jit_call_depth) jit_generations::park();
    native_svc(&emu, &cpu, svc_pc);
    return true;
}
} // namespace arm64emu
