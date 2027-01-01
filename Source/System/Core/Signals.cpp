// Signals.cpp — Guest signal delivery for bifrost-emu.
//
// Implements the SignalTable and signal delivery logic declared in
// signal.h. See that header for the high-level design.
//
// Lifecycle of a delivered signal:
//   1. drain_host_signals() / deliver_pending_signals() / syscall-based
//      raise()/kill()/tkill()/tgkill() call deliver_signal().
//   2. If the signal is blocked (and not SIGKILL/SIGSTOP) it is queued
//      in cpu.sigpending; otherwise:
//   3. The currently installed SigAction is looked up. SIG_IGN drops the
//      signal. SIG_DFL applies the default disposition (terminate or
//      ignore, depending on the signal).
//   4. For a real handler, the full CPU state (X0..X30, SP, PC, PSTATE,
//      V0..V31, FPCR, FPSR, sigmask) is captured into a SignalFrame on
//      an internal stack, and a guest-visible siginfo_t + ucontext_t
//      (with fpsimd_context) is written to the guest stack (or altstack
//      if SA_ONSTACK is set).
//   5. CPU is set up to enter the handler: X0=signo, X1=siginfo_t*,
//      X2=ucontext_t*, X30=trampoline, PC=handler, SP=new_sp.
//   6. The handler runs. When it returns via `ret` (X30), it lands at
//      the trampoline (mapped at TRAMPOLINE_ADDR), which does
//      `mov x8, #139; svc #0` to invoke rt_sigreturn.
//   7. rt_sigreturn reads the guest stack's ucontext, honoring handler
//      edits to registers and the signal mask, and pops SignalFrame metadata. If
//      SA_RESETHAND was set, the handler has already been cleared in
//      step 4 (one-shot semantics).
//
// Host-to-guest signal forwarding:
//   Host signals (SIGINT, SIGTERM, SIGHUP, SIGCHLD, SIGWINCH, SIGALRM, ...)
//   are caught by a host signal handler, queued in a HostSignalQueue
//   (async-signal-safe), and drained between instructions in the run loop
//   and at syscall boundaries. This unbreaks guest programs that poll a
//   signal-pending flag (e.g., toybox sh's `sig_process_pending()`).
#include "System/Core/BlockingSyscall.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/Emulator.hpp"
#include "System/VFS/Nodes/SignalFdNode.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/DebugFlags.hpp"
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <exception>
#include <execinfo.h>
#include <fcntl.h>
#include <cstdio>
#include <ucontext.h>

namespace {
// A host abort says why on stderr ("Assertion ... failed"), which an Android
// app's logd socket swallows, and the core is usually truncated. Keep the host
// stack in a file: BIFROST_ABORT_LOG, default /tmp/bifrost-abort-<pid>.log.
int g_abort_log_fd = -1;
void report_host_abort(int) {
    static const char heading[] = "[bifrost-emu] host abort (SIGABRT); host stack:\n";
    if (g_abort_log_fd >= 0) {
        (void)!::write(g_abort_log_fd, heading, sizeof(heading) - 1);
        void* frames[48];
        const int count = backtrace(frames, 48);
        backtrace_symbols_fd(frames, count, g_abort_log_fd);
        (void)!::write(g_abort_log_fd, "-- end --\n", 10);
    }
    ::signal(SIGABRT, SIG_DFL);
    ::raise(SIGABRT);
}
}  // namespace
namespace arm64emu {
// Static instance pointer for the host signal handler. Only one Emulator
// can be "active" for host signal forwarding at a time — bifrost-emu runs
// one guest process per host process.
Emulator* Emulator::g_active_emu_ = nullptr;
namespace {
// One outstanding interrupt on this worker's C++ stack. Only delivery on
// the interrupted CPU may use it. No restart state survives into guest code.
struct InterruptedSyscall {
    const CPU& cpu;
    uint64_t return_pc;
    uint64_t arg0;
};
thread_local const InterruptedSyscall* interrupted_syscall = nullptr;

// ── Trace helper ───────────────────────────────────────────────────────
// Signal tracing is opt-in via the BIFROST_SIGNAL_TRACE env var. Stored
// in a std::atomic<bool> so it's safe to read from a host signal handler
// (getenv() itself is NOT async-signal-safe due to its internal mutex).
static std::atomic<bool> g_signal_trace{false};
static void init_signal_trace_flag() {
    static bool inited = false;
    if (!inited) {
        g_signal_trace.store(getenv("BIFROST_SIGNAL_TRACE") != nullptr,
                             std::memory_order_relaxed);
        inited = true;
    }
}
inline bool signal_trace_enabled() {
    return g_signal_trace.load(std::memory_order_relaxed);
}
// ── Default signal dispositions ────────────────────────────────────────
// Per Linux's signal(7): signals whose default action is "terminate" vs
// "ignore". SIGKILL/SIGSTOP are always terminate/stop and cannot be
// caught, but they're still listed here for completeness.
//
// Default "terminate" set: HUP, INT, QUIT, ILL, TRAP, ABRT, BUS, FPE,
// KILL, USR1, SEGV, USR2, PIPE, ALRM, TERM, XCPU, XFSZ, VTALRM, PROF,
// IO, SYS.
bool default_terminates(int signo) {
    switch (signo) {
        case BIFROST_SIGHUP:    case BIFROST_SIGINT:  case BIFROST_SIGQUIT:
        case BIFROST_SIGILL:    case BIFROST_SIGTRAP: case BIFROST_SIGABRT:
        case BIFROST_SIGBUS:    case BIFROST_SIGFPE:  case BIFROST_SIGKILL:
        case BIFROST_SIGUSR1:   case BIFROST_SIGSEGV: case BIFROST_SIGUSR2:
        case BIFROST_SIGPIPE:   case BIFROST_SIGALRM: case BIFROST_SIGTERM:
        case BIFROST_SIGXCPU:   case BIFROST_SIGXFSZ: case BIFROST_SIGVTALRM:
        case BIFROST_SIGPROF:   case BIFROST_SIGIO:   case BIFROST_SIGSYS:
            return true;
        default:
            // SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG,
            // SIGWINCH — default is ignore (or stop, for SIGSTOP/SIGTSTP).
            // Real-time signals (SIGRTMIN..SIGRTMAX, 32..64) default to
            // terminate per Linux signal(7).
            if (signo >= BIFROST_SIGRTMIN && signo <= BIFROST_SIGRTMAX) {
                return true;
            }
            return false;
    }
}
// Default "core dump" set: QUIT, ILL, ABRT, BUS, FPE, SEGV, SYS, TRAP,
// XCPU, XFSZ. We don't actually write a core file; this just controls
// whether we log the fault address on termination.
bool default_dumps_core(int signo) {
    switch (signo) {
        case BIFROST_SIGQUIT: case BIFROST_SIGILL:  case BIFROST_SIGABRT:
        case BIFROST_SIGBUS:  case BIFROST_SIGFPE:  case BIFROST_SIGSEGV:
        case BIFROST_SIGSYS:  case BIFROST_SIGTRAP: case BIFROST_SIGXCPU:
        case BIFROST_SIGXFSZ:
            return true;
        default:
            return false;
    }
}
// SIGKILL and SIGSTOP cannot be blocked, caught, or ignored.
bool is_uncatchable(int signo) {
    return signo == BIFROST_SIGKILL || signo == BIFROST_SIGSTOP;
}
// Mask of all currently-supported sa_flags bits. Reserved/unsupported
// bits are masked off when reading a guest k_sigaction so internal state
// stays sane.
constexpr uint64_t SA_SUPPORTED_FLAGS =
    SA_SIGINFO_EMU | SA_RESTART_EMU | SA_NODEFER_EMU |
    SA_RESETHAND_EMU | SA_ONSTACK_EMU | SA_NOCLDWAIT_EMU |
    SA_NOCLDSTOP_EMU;
// SIGKILL (signo=9) and SIGSTOP (signo=19) bits in a kernel sigset_t
// (1-based: bit `signo-1`). Used to mask them out of user-provided
// sigsets — they cannot be blocked.
constexpr uint64_t UNBLOCKABLE_MASK = (1ULL << (BIFROST_SIGKILL - 1)) |
                                       (1ULL << (BIFROST_SIGSTOP - 1));
// Build the pending-set bit for a signal number (1-based kernel ABI).
constexpr uint64_t sig_bit(int signo) { return 1ULL << (signo - 1); }
// Reserved stack space for siginfo + ucontext + handler frame on the
// guest stack at signal delivery time. siginfo_t is 128 bytes, ucontext_t
// includes the full 4 KiB sigcontext reserved area and its null terminator.
constexpr size_t SIGINFO_SIZE     = 128;
constexpr size_t CONTEXT_RECORDS  = 464;
constexpr size_t UCONTEXT_SIZE    = CONTEXT_RECORDS + 4096;
constexpr size_t FRAME_RESERVE    = SIGINFO_SIZE + UCONTEXT_SIZE + 16;
// fpsimd_context header (arch/arm64/include/uapi/asm/sigcontext.h).
constexpr uint32_t FPSIMD_MAGIC = 0x46508001;
constexpr uint32_t FPSIMD_SIZE  = 528;  // 8 (head) + 8 (fpsr+fpcr) + 512 (vregs)
} // namespace
// ── SignalTable::install ───────────────────────────────────────────────
// rt_sigaction(signo, new_act, old_act, sigsetsize) syscall handler.
// Reads the new action from `act_addr` (if non-null) and writes the
// previous action to `old_act_addr` (if non-null). Returns 0 on success,
// -errno on failure.
int SignalTable::install(Memory& mem, int signo, uint64_t act_addr,
                         uint64_t old_act_addr) {
    if (signo < 1 || signo > MAX_SIGNAL) {
        return -EINVAL;
    }
    // Linux do_sigaction permits querying these dispositions; only a
    // non-null new action is forbidden (Bionic's spawn queries every signal).
    if (act_addr != 0 && is_uncatchable(signo)) {
        return -EINVAL;
    }
    // Read the NEW action first. `act` and `oldact` are allowed to alias
    // (POSIX swap pattern, e.g. sigaction(sig, &sa, &sa)); reading after
    // writing the old action would return the old action and turn the
    // swap into a no-op. This mirrors the rt_sigprocmask aliasing fix.
    // Layout of struct k_sigaction on AArch64 (32 bytes total):
    //   +0   sa_handler  (8 bytes)
    //   +8   sa_flags    (8 bytes)
    //   +16  sa_restorer (8 bytes)  — always 0 on AArch64 (no restorer)
    //   +24  sa_mask     (8 bytes)
    SigAction na;
    bool have_new = false;
    if (act_addr != 0) {
        uint8_t buf[KSIGACTION_SIZE] = {0};
        try {
            mem.read(act_addr, buf, KSIGACTION_SIZE);
        } catch (...) {
            return -EFAULT;
        }
        memcpy(&na.handler, buf + 0,  8);
        memcpy(&na.flags,   buf + 8,  8);
        memcpy(&na.mask,    buf + 24, 8);
        na.flags &= SA_SUPPORTED_FLAGS;
        na.installed = true;
        have_new = true;
    }
    // Commit the table update under the lock, then write the old action to
    // guest memory OUTSIDE it (guest memory has its own lock; keep the
    // critical section minimal so no lock ordering can invert).
    SigAction old;
    {
        std::lock_guard<std::mutex> g(mu_);
        old = actions_[signo];
        if (have_new) actions_[signo] = na;
    }
    if (old_act_addr != 0) {
        uint8_t buf[KSIGACTION_SIZE] = {0};
        memcpy(buf + 0,  &old.handler, 8);
        memcpy(buf + 8,  &old.flags,   8);
        const uint64_t zero_restorer = 0;
        memcpy(buf + 16, &zero_restorer, 8);
        memcpy(buf + 24, &old.mask,      8);
        try {
            mem.write(old_act_addr, buf, KSIGACTION_SIZE);
        } catch (...) {
            return -EFAULT;
        }
    }
    return 0;
}
std::optional<SigAction> SignalTable::lookup(int signo) const {
    if (signo < 1 || signo > MAX_SIGNAL) return std::nullopt;
    std::lock_guard<std::mutex> g(mu_);
    if (!actions_[signo].installed) return std::nullopt;
    return actions_[signo];
}
SignalFrame& SignalTable::push_frame(CPU& cpu, int signo) {
    cpu.sig_frames.emplace_back();
    cpu.sig_frames.back().signo = signo;
    return cpu.sig_frames.back();
}
bool SignalTable::pop_frame(CPU& cpu, SignalFrame& out) {
    if (cpu.sig_frames.empty()) return false;
    out = cpu.sig_frames.back();
    cpu.sig_frames.pop_back();
    return true;
}
// ── rt_sigprocmask ─────────────────────────────────────────────────────
// Per-CPU signal mask. SIG_BLOCK/SIG_UNBLOCK/SIG_SETMASK. SIGKILL and
// SIGSTOP cannot be blocked.
//
// The new mask is read BEFORE the old mask is written to old_set_addr: a caller may pass the same pointer for both
// (a "swap" that POSIX allows), and writing first would make the read return the old mask, turning the swap into a
// no-op. This is also what the Linux kernel does (see kernel/signal.c:sigprocmask()).
int SignalTable::procmask(Memory& mem, CPU& cpu, int how, uint64_t new_set_addr,
                          uint64_t old_set_addr, size_t sigsetsize) {
    if (sigsetsize != 8 && sigsetsize != 4) return -EINVAL;
    // Read the new mask FIRST (before writing the old mask), so the
    // aliasing case (old_set_addr == new_set_addr) works as a swap.
    uint64_t new_mask = 0;
    if (new_set_addr != 0) {
        try {
            if (sigsetsize == 8) {
                new_mask = mem.load<uint64_t>(new_set_addr);
            } else {
                new_mask = mem.load<uint32_t>(new_set_addr);
            }
        } catch (...) {
            return -EFAULT;
        }
        new_mask &= ~UNBLOCKABLE_MASK;
    }
    // Now write the old mask (the previous cpu.sigmask value).
    if (old_set_addr != 0) {
        try {
            if (sigsetsize == 8) {
                mem.store<uint64_t>(old_set_addr, cpu.sigmask);
            } else {
                mem.store<uint32_t>(old_set_addr, static_cast<uint32_t>(cpu.sigmask));
            }
        } catch (...) {
            return -EFAULT;
        }
    }
    if (new_set_addr == 0) {
        return 0;  // query only
    }
    switch (how) {
        case SIG_BLOCK_EMU:   cpu.sigmask |= new_mask;            break;
        case SIG_UNBLOCK_EMU: cpu.sigmask &= ~new_mask;           break;
        case SIG_SETMASK_EMU: cpu.sigmask  = new_mask;            break;
        default:              return -EINVAL;
    }
    return 0;
}
// ── sigaltstack ────────────────────────────────────────────────────────
// Set/query the per-CPU alternate signal stack. struct sigaltstack
// (24 bytes): ss_sp (8) + ss_flags (4 + 4 pad) + ss_size (8).
int SignalTable::set_altstack(Memory& mem, CPU& cpu, uint64_t new_addr, uint64_t old_addr) {
    constexpr size_t SS_SIZE = 24;
    constexpr uint64_t AARCH64_MINSIGSTKSZ = 5120;
    uint64_t new_sp = 0, new_size = 0;
    uint32_t new_flags = 0;
    // Read before writing the old stack: new_addr and old_addr may alias.
    if (new_addr != 0) {
        uint8_t buf[SS_SIZE] = {0};
        try {
            mem.read(new_addr, buf, SS_SIZE);
        } catch (...) {
            return -EFAULT;
        }
        memcpy(&new_sp, buf, 8);
        memcpy(&new_flags, buf + 8, 4);
        memcpy(&new_size, buf + 16, 8);
    }
    // Linux derives SS_ONSTACK from the current SP, rather than trusting
    // the caller's flags or a cached signal-delivery marker.
    const bool on_stack = SignalTable::on_altstack(cpu, cpu.sp);
    const uint64_t old_sp = cpu.altstack.sp;
    const uint64_t old_size = cpu.altstack.size;
    const uint32_t old_flags = SignalTable::altstack_flags(cpu, cpu.sp);
    if (new_addr != 0) {
        if (on_stack) return -EPERM;
        if (new_flags != 0 && new_flags != CPU::AltStack::SS_ONSTACK_EMU &&
            new_flags != CPU::AltStack::SS_DISABLE_EMU) return -EINVAL;
        if (new_flags == CPU::AltStack::SS_DISABLE_EMU) {
            new_sp = 0;
            new_size = 0;
        } else if (new_size < AARCH64_MINSIGSTKSZ) {
            return -ENOMEM;
        }
        cpu.altstack.sp = new_sp;
        cpu.altstack.size = new_size;
        cpu.altstack.flags = new_flags & CPU::AltStack::SS_DISABLE_EMU;
    }
    if (old_addr != 0) {
        uint8_t buf[SS_SIZE] = {0};
        memcpy(buf, &old_sp, 8);
        memcpy(buf + 8, &old_flags, 4);
        memcpy(buf + 16, &old_size, 8);
        try {
            mem.write(old_addr, buf, SS_SIZE);
        } catch (...) {
            return -EFAULT;
        }
    }
    return 0;
}
// ── Sigreturn trampoline ──────────────────────────────────────────────
// Two AArch64 instructions mapped at TRAMPOLINE_ADDR:
//   0xD2801168  mov x8, #139   (rt_sigreturn syscall number)
//   0xD4000001  svc #0
uint64_t map_sigreturn_trampoline(Memory& mem) {
    // Idempotent: detect via Memory::is_mapped so a forked child (with
    // its own Memory) correctly re-maps the trampoline.
    if (mem.is_mapped(TRAMPOLINE_ADDR, 8)) return TRAMPOLINE_ADDR;
    if (!mem.map_range(TRAMPOLINE_ADDR, 4096)) return 0;
    static const uint32_t code[2] = { 0xD2801168u, 0xD4000001u };
    mem.write(TRAMPOLINE_ADDR, code, sizeof(code));
    if (!mem.mprotect_guest(TRAMPOLINE_ADDR, Memory::PAGE_SIZE,
                            Memory::GUEST_PROT_READ | Memory::GUEST_PROT_EXEC))
        return 0;
    return TRAMPOLINE_ADDR;
}
// ── siginfo_t construction ─────────────────────────────────────────────
// AArch64 siginfo_t (128 bytes): si_signo (4) + si_errno (4) + si_code (4)
// + 4 pad + union (16..) — _kill.{pid,uid}, _sigfault.addr,
// _sigchld.{pid,uid,status,utime,stime}.
void fill_siginfo(uint8_t (&buf)[128], int signo, int si_code, uint64_t fault_addr, const CPU::PendingSig* queued) {
    memset(buf, 0, sizeof(buf));
    const int32_t signo32 = signo;
    const int32_t code32  = si_code;
    const int32_t errno32 = 0;
    memcpy(buf + 0, &signo32, 4);
    memcpy(buf + 4, &errno32, 4);
    memcpy(buf + 8, &code32,  4);
    if (queued && queued->caller_siginfo) {
        // A sigqueueinfo call's own siginfo, whatever its layout (Linux __copy_siginfo_from_user).
        memcpy(buf + 4,  &queued->child_status, 4);
        memcpy(buf + 16, &queued->fault_addr, 8);
        memcpy(buf + 24, &queued->sender_pid, 4);
        memcpy(buf + 28, &queued->sender_uid, 4);
        return;
    }
    if (si_code == SI_USER_EMU || si_code == SI_KERNEL_EMU) {
        const int32_t pid = static_cast<int32_t>(::getpid());
        const int32_t uid = 0;
        memcpy(buf + 16, &pid, 4);
        memcpy(buf + 20, &uid, 4);
    }
    // _sigfault._addr lives at offset 16 for SIGSEGV/SIGBUS/SIGILL/
    // SIGFPE/SIGTRAP. (Note: for SIGSEGV the kernel also sets si_addr
    // to the faulting instruction's address for SIGILL/SIGTRAP, but the
    // fault_addr we receive here is already the right value.)
    if (signo == BIFROST_SIGSEGV || signo == BIFROST_SIGBUS ||
        signo == BIFROST_SIGILL  || signo == BIFROST_SIGFPE ||
        signo == BIFROST_SIGTRAP) {
        memcpy(buf + 16, &fault_addr, 8);
    }
    if (queued && si_code == SI_TIMER_EMU) {
        // _timer: si_timerid, si_overrun, si_value.
        memcpy(buf + 16, &queued->timer_id, 4);
        memcpy(buf + 20, &queued->timer_overrun, 4);
        memcpy(buf + 24, &queued->fault_addr, 8);
    }
    if (queued && queued->sender_pid) {
        memcpy(buf + 16, &queued->sender_pid, 4);
        memcpy(buf + 20, &queued->sender_uid, 4);
        if (signo == BIFROST_SIGCHLD) memcpy(buf + 24, &queued->child_status, 4);
    }
}
void build_siginfo(Memory& mem, uint64_t info_addr, int signo,
                   int si_code, uint64_t fault_addr, const CPU::PendingSig* queued) {
    if (info_addr == 0) return;
    uint8_t buf[128];
    fill_siginfo(buf, signo, si_code, fault_addr, queued);
    try { mem.write(info_addr, buf, sizeof(buf)); } catch (...) {}
}
// ── ucontext_t construction ────────────────────────────────────────────
// Writes a guest-visible ucontext_t including the 4 KiB reserved area.
// Layout (arch/arm64/include/uapi/asm/ucontext.h
// + sigcontext.h):
//   +0   uc_flags        (8)
//   +8   uc_link         (8)  — 0
//   +16  uc_stack        (24) — ss_sp, ss_flags, ss_size
//   +40  uc_sigmask      (8)
//   +48  __unused        (120), then 8 bytes of alignment padding
//   +176 uc_mcontext.fault_address  (8)
//   +184 uc_mcontext.regs[31]       (248)
//   +432 uc_mcontext.sp             (8)
//   +440 uc_mcontext.pc             (8)
//   +448 uc_mcontext.pstate         (8), then 8 bytes of alignment padding
//   +464 fpsimd_context             (528)
//          +0  head { magic:4, size:4 }
//          +8  fpsr (4) + fpcr (4)
//          +16 vregs[32] (512 = 32 × 16)
uint64_t build_ucontext(Memory& mem, uint64_t uc_addr, CPU& cpu,
                        uint64_t saved_mask, uint64_t fault_addr,
                        uint64_t saved_x0, uint64_t saved_pc) {
    if (uc_addr == 0) return 0;
    uint8_t buf[UCONTEXT_SIZE] = {0};
    // uc_stack as Linux's __save_altstack writes it: ss_flags from the interrupted SP.
    const uint32_t stack_flags = SignalTable::altstack_flags(cpu, cpu.sp);
    memcpy(buf + 16, &cpu.altstack.sp, 8);
    memcpy(buf + 24, &stack_flags, 4);
    memcpy(buf + 32, &cpu.altstack.size, 8);
    memcpy(buf + 40,  &saved_mask, 8);
    // sigcontext is 16-byte aligned after the 128-byte signal mask.
    memcpy(buf + 176, &fault_addr, 8);
    // The AArch64 ucontext_t has uc_mcontext.regs[31] (X0..X30) at offset 184, followed by sp at offset 432.
    uint64_t x[31];
    cpu.regs.copy_to(x);
    memcpy(buf + 184, x, sizeof(x));
    memcpy(buf + 184, &saved_x0,   8);
    memcpy(buf + 432, &cpu.sp,     8);
    memcpy(buf + 440, &saved_pc,   8);
    const uint64_t pstate = cpu.nzcv();
    memcpy(buf + 448, &pstate, 8);
    // The reserved FPSIMD context is also 16-byte aligned.
    memcpy(buf + 464 + 0, &FPSIMD_MAGIC, 4);
    memcpy(buf + 464 + 4, &FPSIMD_SIZE,  4);
    memcpy(buf + 464 + 8, &cpu.fpsr,     4);
    memcpy(buf + 464 + 12, &cpu.fpcr,    4);
    // Interleave (v_lo, v_hi) into 16-byte vregs[] entries.
    for (int i = 0; i < 32; i++) {
        memcpy(buf + 464 + 16 + i * 16,     &cpu.v[i].lo, 8);
        memcpy(buf + 464 + 16 + i * 16 + 8, &cpu.v[i].hi, 8);
    }
    mem.write(uc_addr, buf, sizeof(buf));
    return uc_addr + sizeof(buf);
}
// Read and validate everything before changing CPU state. In particular,
// malformed context records must not leave a partially restored register file.
bool restore_ucontext(Memory& mem, CPU& cpu, uint64_t uc_addr) {
    uint8_t buf[UCONTEXT_SIZE];
    try { mem.read(uc_addr, buf, sizeof(buf)); }
    catch (const UnmappedMemory&) { return false; }
    const auto read64 = [&](size_t off) {
        uint64_t value; memcpy(&value, buf + off, sizeof(value)); return value;
    };
    const auto read32 = [&](size_t off) {
        uint32_t value; memcpy(&value, buf + off, sizeof(value)); return value;
    };
    size_t fpsimd = 0;
    bool terminated = false;
    for (size_t off = CONTEXT_RECORDS; off + 8 <= sizeof(buf);) {
        const uint32_t magic = read32(off), size = read32(off + 4);
        if (magic == 0 && size == 0) { terminated = true; break; }
        if (size < 16 || (size & 15) || size > sizeof(buf) - off) return false;
        if (magic == FPSIMD_MAGIC) {
            if (fpsimd || size != FPSIMD_SIZE) return false;
            fpsimd = off;
        } else if (magic != 0x45535201 || size != 16) { // ESR context
            return false;
        }
        off += size;
    }
    if (!terminated || !fpsimd) return false;
    // Only EL0 AArch64 state is supported; NZCV is the emulated PSTATE.
    const uint64_t pstate = read64(448);
    if (pstate & 0x1f) return false;
    const uint32_t stack_flags = read32(24);
    if (stack_flags & ~(CPU::AltStack::SS_ONSTACK_EMU |
                        CPU::AltStack::SS_DISABLE_EMU)) return false;
    uint64_t x[31];
    memcpy(x, buf + 184, sizeof(x));
    cpu.regs.copy_from(x);
    cpu.regs[31] = 0;
    cpu.sp = read64(432);
    cpu.pc = Memory::untagged_address(read64(440));
    cpu.set_nzcv(static_cast<uint32_t>(pstate) & 0xF0000000u);
    cpu.sigmask = read64(40) & ~UNBLOCKABLE_MASK;
    cpu.fpsr = read32(fpsimd + 8);
    cpu.fpcr = read32(fpsimd + 12);
    for (int i = 0; i < 32; ++i) {
        cpu.v[i].lo = read64(fpsimd + 16 + i * 16);
        cpu.v[i].hi = read64(fpsimd + 24 + i * 16);
    }
    cpu.altstack.sp = read64(16);
    cpu.altstack.size = read64(32);
    cpu.altstack.flags = stack_flags & CPU::AltStack::SS_DISABLE_EMU;
    cpu.excl_clear();
    return true;
}
// ── deliver_signal ─────────────────────────────────────────────────────
// Deliver a signal to the guest. If a real handler is installed, set up
// the signal frame and switch PC to the handler. Otherwise apply the
// default disposition (terminate or ignore). Returns true if a handler
// was set up to run (caller must NOT overwrite cpu.regs[0]); false if
// the signal was dropped, queued, or terminated the process.
bool signal_kills_process(Emulator& emu, const CPU& target, int signo) {
    if (signo == BIFROST_SIGKILL) return true;
    if (!default_terminates(signo) || SignalTable::is_blocked(target, signo)) return false;
    const std::optional<SigAction> act = emu.signals().lookup(signo);
    // A tracer sees the signal first, on the thread it was sent to, and may drop it.
    return (!act || act->handler == 0) && !emu.debugger().traced(target);
}
uint64_t& fault_trace_block_pc() {
    thread_local uint64_t block_pc = 0;
    return block_pc;
}
static bool is_fault_signal(int signo) {
    return signo == BIFROST_SIGSEGV || signo == BIFROST_SIGBUS || signo == BIFROST_SIGILL ||
           signo == BIFROST_SIGFPE || signo == BIFROST_SIGTRAP;
}
// Trace lines are built in one buffer and written by a single fprintf, so
// lines from concurrent guest threads never interleave.
void fault_trace_sigreturn(const CPU& restored, const SignalFrame& frame) {
    if (!is_fault_signal(frame.signo)) return;
    char line[1536];
    size_t n = 0;
    auto add = [&](const char* fmt, auto... args) {
        if (n < sizeof(line)) n += snprintf(line + n, sizeof(line) - n, fmt, args...);
    };
    add("[fault] tid=%d return sig=%d pc=0x%llx", restored.tid, frame.signo,
        static_cast<unsigned long long>(restored.pc));
    if (restored.pc != frame.pc)
        add(" (fault pc=0x%llx)", static_cast<unsigned long long>(frame.pc));
    for (int i = 0; i < 31; ++i) {
        if (restored.regs[i] != frame.regs[i])
            add(" x%d:0x%llx->0x%llx", i, static_cast<unsigned long long>(frame.regs[i]),
                static_cast<unsigned long long>(restored.regs[i]));
    }
    if (restored.sp != frame.sp)
        add(" sp:0x%llx->0x%llx", static_cast<unsigned long long>(frame.sp),
            static_cast<unsigned long long>(restored.sp));
    fprintf(stderr, "%s\n", line);
}
void Emulator::unblock_host_wakeup(sigset_t& mask) {
    sigdelset(&mask, KICK_SIGNAL);
}
bool force_signal(Emulator& emu, CPU& cpu, SignalTable& sigtab, int signo,
                  int si_code, uint64_t fault_addr) {
    const std::optional<SigAction> act = sigtab.lookup(signo);
    const bool blocked = SignalTable::is_blocked(cpu, signo);
    if (blocked || (act && act->handler == 1)) {
        sigtab.clear_handler(signo);
        if (blocked) cpu.sigmask.fetch_and(~sig_bit(signo));
    }
    // A fault that the tracer suppressed is dealt with: the instruction runs again.
    bool suppressed = false;
    return deliver_signal(emu, cpu, sigtab, signo, si_code, fault_addr, &suppressed) || suppressed;
}

// "path+0xfileoffset" of the mapping holding `addr`, for fault traces, or "?" when it is unmapped
// or anonymous. Loader-copied ELF images are named like kernel mappings.
std::string describe_guest_address(Emulator& emu, uint64_t addr) {
    for (const auto& view : emu.mem().mappings_snapshot()) {
        if (addr < view.start || addr >= view.end) continue;
        if (!view.file) {
            char range[96];
            snprintf(range, sizeof(range), "[anon 0x%llx-0x%llx %c%c%c]", static_cast<unsigned long long>(view.start),
                     static_cast<unsigned long long>(view.end), view.prot & 1 ? 'r' : '-', view.prot & 2 ? 'w' : '-',
                     view.prot & 4 ? 'x' : '-');
            return range;
        }
        char offset[32];
        snprintf(offset, sizeof(offset), "+0x%llx", static_cast<unsigned long long>(view.offset + (addr - view.start)));
        return view.file->path + offset;
    }
    return "?";
}

bool deliver_signal(Emulator& emu, CPU& cpu, SignalTable& sigtab, int signo,
                    int si_code, uint64_t fault_addr, bool* suppressed) {
    if (dbg().fault_trace && is_fault_signal(signo)) {
        char block[40] = "";
        if (uint64_t block_pc = fault_trace_block_pc())
            snprintf(block, sizeof(block), " jit-block=0x%llx",
                     static_cast<unsigned long long>(block_pc));
        uint64_t code = 0;
        try { code = emu.mem().load<uint64_t>(cpu.pc); } catch (...) {}
        fprintf(stderr, "[fault] tid=%d sig=%d code=%d addr=0x%llx pc=0x%llx%s sp=0x%llx lr=0x%llx insns=%016llx x0=%llx x1=%llx x2=%llx x3=%llx\n",
                cpu.tid, signo, si_code, static_cast<unsigned long long>(fault_addr),
                static_cast<unsigned long long>(cpu.pc), block,
                static_cast<unsigned long long>(cpu.sp),
                static_cast<unsigned long long>(cpu.regs[30]),
                static_cast<unsigned long long>(code),
                static_cast<unsigned long long>(cpu.regs[0]),
                static_cast<unsigned long long>(cpu.regs[1]),
                static_cast<unsigned long long>(cpu.regs[2]),
                static_cast<unsigned long long>(cpu.regs[3]));
        // A fault at pc 0 is a call through a null function pointer: the caller is what matters.
        fprintf(stderr, "[fault] tid=%d at pc=%s lr=%s\n", cpu.tid, describe_guest_address(emu, cpu.pc).c_str(),
                describe_guest_address(emu, cpu.regs[30]).c_str());
        if (cpu.pc == 0) {
            // The eight instructions before the return address: the call that jumped to null.
            char words[160] = "";
            for (int i = -8; i < 0; ++i) {
                uint32_t word = 0;
                try { word = emu.mem().load<uint32_t>(cpu.regs[30] + static_cast<int64_t>(i) * 4); } catch (...) {}
                char one[16];
                snprintf(one, sizeof(one), "%08x ", word);
                strncat(words, one, sizeof(words) - strlen(words) - 1);
            }
            fprintf(stderr, "[fault] tid=%d code before lr: %s\n", cpu.tid, words);
            // `ldr x9,[x19]; blr x9` calls through the first slot of a table;
            // name the neighbouring slots so the missing entry is identified
            // rather than guessed.
            fprintf(stderr, "[fault] tid=%d call table x19=0x%llx(%s)", cpu.tid,
                    static_cast<unsigned long long>(cpu.regs[19]),
                    describe_guest_address(emu, cpu.regs[19]).c_str());
            for (int i = 0; i < 16; ++i) {
                uint64_t slot = 0;
                try {
                    slot = emu.mem().load<uint64_t>(
                        cpu.regs[19] + static_cast<uint64_t>(i) * 8);
                } catch (...) { break; }
                fprintf(stderr, " [%d]=0x%llx(%s)", i,
                        static_cast<unsigned long long>(slot),
                        describe_guest_address(emu, slot).c_str());
            }
            fprintf(stderr, "\n");
        }
    }
    const bool trace = signal_trace_enabled();
    if (trace) {
        fprintf(stderr, "[signal] deliver_signal: signo=%d si_code=%d "
                "fault_addr=0x%llx cpu.tid=%d cpu.sigmask=0x%llx "
                "pc=0x%llx lr=0x%llx\n",
                signo, si_code,
                static_cast<unsigned long long>(fault_addr),
                cpu.tid,
                static_cast<unsigned long long>(cpu.sigmask),
                static_cast<unsigned long long>(cpu.pc),
                static_cast<unsigned long long>(cpu.regs[30]));
    }
    if (trace && (signo == BIFROST_SIGSEGV || signo == BIFROST_SIGBUS)) {
        for (int i = 0; i < 31; ++i)
            fprintf(stderr, "[signal] fault x%d=0x%llx\n", i,
                    static_cast<unsigned long long>(cpu.regs[i]));
    }
    if (signo < 1 || signo > MAX_SIGNAL) {
        return false;
    }
    // Blocked signals are queued as pending (not dropped). They will be
    // delivered when rt_sigprocmask unblocks them. SIGKILL/SIGSTOP are
    // always delivered immediately.
    if (SignalTable::is_blocked(cpu, signo) && !is_uncatchable(signo)) {
        cpu.sigpending.fetch_or(sig_bit(signo), std::memory_order_relaxed);
        if (trace) {
            fprintf(stderr, "[signal] signo=%d is blocked — queued as "
                    "pending (sigpending=0x%llx)\n",
                    signo,
                    static_cast<unsigned long long>(
                        cpu.sigpending.load(std::memory_order_relaxed)));
        }
        return false;
    }
    // A tracer sees the signal first. It can drop it, which is no delivery: a wait goes on. What it passes on instead comes with its
    // own siginfo, and waits like any other signal if the thread blocks it.
    CPU::PendingSig passed;
    struct RestoreInfo {
        CPU& cpu;
        const CPU::PendingSig* previous;
        ~RestoreInfo() { cpu.active_siginfo = previous; }
    } restore_info{cpu, cpu.active_siginfo};
    switch (emu.debugger().signal(cpu, signo, si_code, fault_addr, passed)) {
        case GuestDebugger::Signal::Unchanged: break;
        case GuestDebugger::Signal::Dropped:
            if (suppressed) *suppressed = true;
            return false;
        case GuestDebugger::Signal::Changed:
            signo = passed.signo; si_code = passed.si_code; fault_addr = passed.caller_siginfo ? passed.fault_addr : 0;
            cpu.active_siginfo = &passed;
            if (SignalTable::is_blocked(cpu, signo) && !is_uncatchable(signo)) {
                if (!cpu.push_pending(passed, true)) cpu.sigpending.fetch_or(sig_bit(signo));
                return false;
            }
            break;
    }
    std::optional<SigAction> act = sigtab.lookup(signo);
    if (trace) {
        fprintf(stderr, "[signal] signo=%d: act=%s", signo,
                act ? "installed" : "none");
        if (act) {
            fprintf(stderr, " handler=0x%llx installed=%d",
                    static_cast<unsigned long long>(act->handler),
                    act->installed);
        }
        fprintf(stderr, "\n");
    }
    // SIG_IGN (handler == 1): drop the signal silently.
    if (act && act->handler == 1) {
        return false;
    }
    // SIG_DFL: apply the default disposition.
    if (!act || act->handler == 0) {
        if (default_terminates(signo)) {
            emu.signal_exit(cpu, signo);
            if (default_dumps_core(signo)) {
                fprintf(stderr, "[%s] signal %d (default core dump): "
                        "fault_addr=0x%llx pc=0x%llx\n",
                        CODENAME, signo,
                        static_cast<unsigned long long>(fault_addr),
                        static_cast<unsigned long long>(cpu.pc));
                report_crash(cpu, emu.mem(), "fatal signal", fault_addr, nullptr, nullptr, 0);
            }
        }
        // Non-terminating defaults (ignore) → just drop the signal.
        return false;
    }
    // A real handler is installed. Snapshot the fields we need BEFORE
    // any further mutation of `actions_[signo]` — SA_RESETHAND clears
    // the slot, which would invalidate `act` (a pointer into that slot)
    // and cause cpu.pc = act->handler to read 0 (decode error at pc=0x0).
    const uint64_t handler_addr = act->handler;
    const uint64_t act_flags    = act->flags;
    const uint64_t act_mask     = act->mask;
    // AArch64 instructions must be 4-byte aligned. If a buggy guest
    // installs a handler at an unaligned address (e.g., due to a
    // corrupted function pointer), setting cpu.pc to that address
    // would raise SIGBUS at the handler itself, again and again, with
    // no useful diagnostic. We treat this as a fatal guest
    // bug and apply the default disposition instead.
    if ((handler_addr & 0x3ULL) != 0 || handler_addr < 0x1000) {
        fprintf(stderr,
            "[%s] signal %d: refusing to jump to invalid handler 0x%llx "
            "(must be 4-byte aligned and >= 0x1000); applying default "
            "disposition; tid=%d fault_addr=0x%llx pc=0x%llx (%s) lr=0x%llx (%s)\n",
            CODENAME, signo,
            static_cast<unsigned long long>(handler_addr), cpu.tid,
            static_cast<unsigned long long>(fault_addr),
            static_cast<unsigned long long>(cpu.pc), describe_guest_address(emu, cpu.pc).c_str(),
            static_cast<unsigned long long>(cpu.regs[30]), describe_guest_address(emu, cpu.regs[30]).c_str());
        if (default_terminates(signo)) {
            emu.signal_exit(cpu, signo);
        }
        return false;
    }
    // Make sure the trampoline is mapped. This is also pre-mapped at
    // install_host_signal_handlers() time, but the call is idempotent
    // and cheap (single is_mapped check) so we keep it as a safety net.
    const uint64_t tramp = map_sigreturn_trampoline(emu.mem());
    if (tramp == 0) {
        if (default_terminates(signo)) {
            emu.signal_exit(cpu, signo);
        }
        return false;
    }
    // Pick the stack (Linux sigsp): the altstack if SA_ONSTACK is set, it is
    // configured and SP is not already on it.
    uint64_t target_sp = cpu.sp;
    bool on_altstack = false;
    if ((act_flags & SA_ONSTACK_EMU) &&
        !cpu.altstack.disabled() && !SignalTable::on_altstack(cpu, cpu.sp)) {
        target_sp = cpu.altstack.top();
        on_altstack = true;
    }
    // Lay out siginfo_t and ucontext_t on the guest stack.
    const uint64_t info_addr = (target_sp - FRAME_RESERVE) & ~0xFULL;
    const uint64_t uc_addr   = info_addr + SIGINFO_SIZE;
    const uint64_t new_sp    = info_addr;
    // Snapshot the mask so rt_sigreturn can restore it. During
    // sigsuspend(2) the kernel restores the mask that was in effect
    // BEFORE the call, not the temporary mask the guest passed.
    const uint64_t saved_mask = cpu.sigsuspend_active
                                    ? cpu.sigsuspend_saved_mask
                                    : cpu.sigmask.load();
    // Linux arm64 restarts eligible syscalls by saving the SVC PC and its
    // original X0. The handler may edit that state or leave via siglongjmp.
    const auto* interrupted = interrupted_syscall;
    const bool restart = (act_flags & SA_RESTART_EMU) && interrupted &&
                         &interrupted->cpu == &cpu && interrupted->return_pc == cpu.pc;
    const uint64_t saved_x0 = restart ? interrupted->arg0 : cpu.regs[0];
    const uint64_t saved_pc = restart ? cpu.pc - 4 : cpu.pc;
    // Build the guest-visible siginfo_t and ucontext_t.
    build_siginfo(emu.mem(), info_addr, signo, si_code, fault_addr, cpu.active_siginfo);
    try {
        build_ucontext(emu.mem(), uc_addr, cpu, saved_mask, fault_addr, saved_x0, saved_pc);
    } catch (const UnmappedMemory&) {
        emu.signal_exit(cpu, BIFROST_SIGSEGV);  // Linux force_sigsegv
        return false;
    }
    // Save full CPU state in our internal frame for rt_sigreturn.
    SignalFrame& frame = sigtab.push_frame(cpu, signo);
    // The pending sigsuspend (if any) has now been satisfied: its saved
    // mask is captured in this frame.
    cpu.sigsuspend_active = false;
    cpu.regs.copy_to(frame.regs);
    frame.regs[0]     = saved_x0;
    frame.sp          = cpu.sp;
    frame.pc          = saved_pc;
    frame.pstate      = cpu.nzcv();
    frame.saved_mask  = saved_mask;
    frame.fault_addr  = fault_addr;
    frame.si_code     = si_code;
    frame.on_altstack = on_altstack;
    memcpy(frame.v, cpu.v, sizeof(frame.v));
    frame.fpcr = cpu.fpcr;
    frame.fpsr = cpu.fpsr;
    frame.tpidr_el0 = cpu.tpidr_el0;
    frame.tpidrro_el0 = cpu.tpidrro_el0;
    // Hardware clears the exclusive monitor on exception entry: a stale
    // LDXR reservation must not succeed across handler execution.
    cpu.excl_clear();
    // Compute the new mask: current mask | sa_mask | signo (unless
    // SA_NODEFER is set, which allows the handler to be re-entered).
    // During a wait with a mask, that mask is the current one.
    uint64_t new_mask = (cpu.sigmask.load() & ~cpu.sigwait_held_mask) | act_mask;
    cpu.sigwait_held_mask = 0;
    if (!(act_flags & SA_NODEFER_EMU)) {
        new_mask |= sig_bit(signo);
    }
    new_mask &= ~UNBLOCKABLE_MASK;
    cpu.sigmask = new_mask;
    // SA_RESETHAND: clear the handler now (one-shot semantics). Safe to
    // do this AFTER we've snapshotted handler_addr/flags/mask above.
    if (act_flags & SA_RESETHAND_EMU) {
        sigtab.clear_handler(signo);
    }
    // Set up the handler call: X0=signo, X1=siginfo_t*, X2=ucontext_t*,
    // X30=trampoline, PC=handler, SP=new_sp.
    cpu.regs[0]  = static_cast<uint64_t>(signo);
    cpu.regs[1]  = info_addr;
    cpu.regs[2]  = uc_addr;
    cpu.regs[30] = tramp;
    cpu.pc       = Memory::untagged_address(handler_addr);
    cpu.sp       = new_sp;
    if (trace) {
        fprintf(stderr, "[signal] delivered sig %d: handler=0x%llx "
                "sp=0x%llx x30=0x%llx info=0x%llx uc=0x%llx\n",
                signo,
                static_cast<unsigned long long>(handler_addr),
                static_cast<unsigned long long>(new_sp),
                static_cast<unsigned long long>(tramp),
                static_cast<unsigned long long>(info_addr),
                static_cast<unsigned long long>(uc_addr));
    }
    return true;
}
// ── deliver_pending_signals ────────────────────────────────────────────
// Drain signals that were queued as pending (because they were blocked at
// delivery time) and are now unblocked. Called after rt_sigprocmask
// changes the mask. Only delivers one handler per call — the handler will
// modify cpu.pc, and we need to return so the run loop picks up the new
// PC. Multiple pending signals are delivered one at a time as the run
// loop calls us again. Ignored signals are consumed without counting.
int deliver_pending_signals(Emulator& emu, CPU& cpu, SignalTable& sigtab) {
    uint64_t pending = cpu.sigpending.load(std::memory_order_relaxed);
    while (pending) {
        // sigpending uses 1-based bit numbering (bit `signo-1`), so the
        // 0-based ctzll result IS `signo - 1`. Add 1 to recover signo.
        const int signo = __builtin_ctzll(pending) + 1;
        pending &= pending - 1;  // clear lowest set bit
        // Skip if still blocked (defensive — only unblocked pending
        // signals should be queued, but the mask can change between
        // queueing and delivery).
        if (SignalTable::is_blocked(cpu, signo) && !is_uncatchable(signo)) {
            continue;
        }
        cpu.sigpending.fetch_and(~sig_bit(signo), std::memory_order_relaxed);
        if (signal_trace_enabled()) {
            fprintf(stderr, "[signal] delivering pending signal %d "
                    "(unblocked)\n", signo);
        }
        // One handler frame at a time: it changed cpu.pc. An ignored signal is only consumed, and
        // counts as nothing delivered: rt_sigsuspend and rt_sigtimedwait keep waiting through it,
        // as Linux does, instead of returning with their temporary mask still in place.
        if (deliver_signal(emu, cpu, sigtab, signo)) return 1;
        if (!cpu.running) return 0;  // the default action ended the process
    }
    // Then process-directed signals that every thread blocked when sent.
    uint64_t shared = emu.shared_sigpending() & ~cpu.sigmask.load();
    while (shared) {
        const int signo = __builtin_ctzll(shared) + 1;
        shared &= shared - 1;
        CPU::PendingSig info;
        // Every one of them: several queued ones that are ignored all go at once.
        while (emu.take_shared_signal(signo, &info)) {
            const CPU::PendingSig* previous = cpu.active_siginfo;
            if (info.caller_siginfo || info.sender_pid || info.si_code == SI_TIMER_EMU) cpu.active_siginfo = &info;
            const bool delivered = deliver_signal(emu, cpu, sigtab, signo, info.si_code, info.fault_addr);
            cpu.active_siginfo = previous;
            if (delivered) return 1;
            if (!cpu.running) return 0;
        }
    }
    return 0;
}
// A signal that is ignored from now on is no longer pending in any thread (Linux do_sigaction).
void Emulator::discard_pending_signal(int signo) {
    const uint64_t bit = sig_bit(signo);
    while (take_shared_signal(signo)) {}
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        const auto discard = [&](CPU& cpu) {
            CPU::PendingSig dropped;
            while (cpu.pop_pending(dropped, bit, true)) {}
            cpu.sigpending.fetch_and(~bit);
        };
        discard(main_cpu_);
        for (const auto& thread : threads_)
            if (thread) discard(thread->cpu);
    }
    refresh_signalfds();
}
bool Emulator::take_shared_signal(int signo, CPU::PendingSig* info) {
    const uint64_t bit = sig_bit(signo);
    if (!(shared_sigpending_.load(std::memory_order_acquire) & bit)) return false;
    std::lock_guard<std::mutex> g(threads_mu_);
    if (!(shared_sigpending_.load(std::memory_order_acquire) & bit)) return false;
    if (signo >= BIFROST_SIGRTMIN && !shared_linux_realtime_.empty()) {
        const auto matches = [signo](const auto& event) { return event.signo == signo; };
        auto first = std::find_if(shared_linux_realtime_.begin(), shared_linux_realtime_.end(), matches);
        if (first != shared_linux_realtime_.end()) {
            if (info) *info = *first;
            shared_linux_realtime_.erase(first);
            if (std::none_of(shared_linux_realtime_.begin(), shared_linux_realtime_.end(), matches) &&
                !(shared_siginfo_valid_ & bit))
                shared_sigpending_.fetch_and(~bit, std::memory_order_acq_rel);
            return true;
        }
    }
    shared_sigpending_.fetch_and(~bit, std::memory_order_acq_rel);
    const bool has_info = (shared_siginfo_valid_ & bit) != 0;
    shared_siginfo_valid_ &= ~bit;
    if (info) {
        *info = CPU::PendingSig{signo, SI_USER_EMU, 0};
        if (has_info) *info = shared_siginfo_[signo];
    }
    return true;
}
void Emulator::register_signalfd(const std::shared_ptr<yggdrasil::SignalFdNode>& node) {
    {
        std::lock_guard<std::mutex> lk(threads_mu_);
        linux_signalfds_.push_back(node);
        linux_signalfds_active_.store(true, std::memory_order_release);
    }
    refresh_signalfds();
}

void Emulator::refresh_signalfds() {
    if (!has_linux_signalfds()) return;
    std::lock_guard<std::mutex> lk(threads_mu_);
    uint64_t pending = shared_sigpending() | main_cpu_.pending_signal_mask();
    for (const auto& thread : threads_)
        if (thread && thread->cpu.running) pending |= thread->cpu.pending_signal_mask();
    std::erase_if(linux_signalfds_, [pending](const auto& entry) {
        if (auto node = entry.lock()) { node->refresh(pending); return false; }
        return true;
    });
    if (linux_signalfds_.empty()) linux_signalfds_active_.store(false, std::memory_order_release);
}

bool Emulator::take_signalfd_signal(CPU& cpu, uint64_t mask, CPU::PendingSig& out) {
    if (cpu.has_pending_signals() && cpu.pop_pending(out, mask, true)) return true;
    const uint64_t own = cpu.sigpending.load() & mask;
    if (own) {
        const int signo = __builtin_ctzll(own) + 1;
        cpu.sigpending.fetch_and(~sig_bit(signo));
        out = CPU::PendingSig{signo, SI_TKILL_EMU, 0};
        return true;
    }
    for (uint64_t bits = shared_sigpending() & mask; bits; bits &= bits - 1)
        if (take_shared_signal(__builtin_ctzll(bits) + 1, &out)) return true;
    return false;
}

// ── Host-to-guest signal forwarding ───────────────────────────────────
void Emulator::kick_signal_handler(int, siginfo_t*, void* context) {
    // The only effect: the host syscall this guest vCPU is blocked in, or is
    // about to enter, returns EINTR and the run loop can observe cpu.running==false.
    (void)interrupt_blocking_syscall(context);
}
void Emulator::host_signal_handler(int signo) {
    // Called from the host kernel in a signal context. We can't call
    // deliver_signal() from here (it would touch guest memory and mutexes
    // — not async-signal-safe). Instead enqueue the signal number in the
    // lock-free HostSignalQueue; every vCPU's run loop drains it, and
    // queue_host_signal moves the JIT's preemption epoch so a loop in
    // generated code returns to that run loop.
    if (g_active_emu_) {
        g_active_emu_->queue_host_signal(CPU::PendingSig{signo, SI_USER_EMU, 0});
    }
}
void Emulator::host_linux_signal_handler(int signo, siginfo_t* info, void* context) {
    if (!g_active_emu_) return;
    const int saved_errno = errno;
    CPU::PendingSig signal{signo, SI_USER_EMU, 0};
    if (info) {
        signal.si_code = info->si_code;
        if (signo == BIFROST_SIGCHLD && info->si_code > 0) {
            signal.sender_pid = info->si_pid;
            signal.sender_uid = info->si_uid;
            signal.child_status = info->si_status;
        } else if (info->si_code == SI_USER || info->si_code == SI_TKILL) {
            signal.sender_pid = info->si_pid;
            signal.sender_uid = info->si_uid;
        } else if (info->si_code == SI_QUEUE) {
            signal.caller_siginfo = true;
            signal.fault_addr = static_cast<uint32_t>(info->si_pid) |
                               (static_cast<uint64_t>(info->si_uid) << 32);
            uint64_t raw_value;
            static_assert(sizeof(raw_value) == sizeof(info->si_value));
            memcpy(&raw_value, &info->si_value, sizeof(raw_value));
            signal.sender_pid = static_cast<int32_t>(raw_value);
            signal.sender_uid = static_cast<uint32_t>(raw_value >> 32);
            signal.child_status = info->si_errno;
        }
    }
    if (signo == BIFROST_SIGCHLD)
        g_active_emu_->linux_child_exit_pending_.store(true, std::memory_order_release);
    // For one thread, which the kernel has run this handler on. Its id is the guest's too.
    g_active_emu_->queue_host_signal(signal, signal.si_code == SI_TKILL ? static_cast<int>(::syscall(SYS_gettid)) : 0);
    // Linux may pick any thread that doesn't block the signal. If it isn't one of the guest's, wake the main one: it may be
    // waiting in the kernel. A forked child's only guest thread is the process's first.
    if (!interrupt_blocking_syscall(context)) {
        if (g_active_emu_->main_host_thread_set_.load(std::memory_order_acquire))
            ::pthread_kill(g_active_emu_->main_host_thread_, KICK_SIGNAL);
        else
            ::syscall(SYS_tgkill, ::getpid(), ::getpid(), KICK_SIGNAL);
    }
    errno = saved_errno;
}
void Emulator::queue_host_signal(const CPU::PendingSig& signal, int thread) {
    if (!host_signal_queue_.push({signal, thread})) {
        if (signal_trace_enabled()) {  // write() is async-signal-safe
            const char msg[] = "[signal] no room for a real-time host signal: dropped\n";
            write(2, msg, sizeof(msg) - 1);
        }
        return;
    }
    // A single-thread guest may be spinning in a JIT self-loop, which leaves
    // only on such a request; the run loop drains the queue then.
    jit_request_preemption();
}
// ── Guard-page fault reporter (BIFROST_GUARD_ALLOCS=1) ─────────────────
// A guest OOB store past a guarded allocation lands on a PROT_NONE page
// inside the direct window; the host takes SIGSEGV/SIGBUS. Report the
// guest address + current guest pc and die loudly. Writes are hand-rolled
// (no snprintf) so the handler stays async-signal-safe. Anything outside
// the window is a genuine host fault — restore the default disposition
// and re-raise so nothing is masked.
static void guard_sig_write(const char* s, size_t n) { (void)!::write(2, s, n); }
static char* guard_sig_str(char* p, const char* s) { while (*s) *p++ = *s++; return p; }
static char* guard_sig_hex(char* p, uint64_t v) {
    *p++ = '0'; *p++ = 'x';
    char tmp[16]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v) {
        int d = static_cast<int>(v & 0xf);
        tmp[i++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    while (i) *p++ = tmp[--i];
    return p;
}
static void guard_fault_handler(int signo, siginfo_t* info, void* ctx) {
    Emulator* emu = Emulator::active_emulator();
    uint8_t* win = emu ? emu->mem().direct_window() : nullptr;
    uintptr_t a = reinterpret_cast<uintptr_t>(info->si_addr);
    if (win && a >= reinterpret_cast<uintptr_t>(win) &&
        a < reinterpret_cast<uintptr_t>(win) + emu->mem().window_size()) {
        const CPU& cpu = emu->main_cpu();
        // x86-64 error code bit 1 = write access (host-only tool).
        bool is_write = false;
        if (ctx) {
            ucontext_t* uc = static_cast<ucontext_t*>(ctx);
            is_write = (uc->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;
        }
        char buf[1200]; char* p = buf;
        p = guard_sig_str(p, "[guard] OOB guest ");
        p = guard_sig_str(p, is_write ? "WRITE at " : "READ at ");
        p = guard_sig_hex(p, static_cast<uint64_t>(a - reinterpret_cast<uintptr_t>(win)));
        p = guard_sig_str(p, " pc=");
        p = guard_sig_hex(p, cpu.pc);
        p = guard_sig_str(p, " tid=");
        p = guard_sig_hex(p, static_cast<uint64_t>(static_cast<uint32_t>(cpu.tid)));
        *p++ = '\n';
        for (int i = 0; i < 31; ++i) {
            p = guard_sig_str(p, "  x");
            if (i >= 10) *p++ = static_cast<char>('0' + i / 10);
            *p++ = static_cast<char>('0' + i % 10);
            *p++ = '=';
            p = guard_sig_hex(p, cpu.regs[i]);
            *p++ = (i % 4 == 3) ? '\n' : ' ';
        }
        p = guard_sig_str(p, "  sp=");   p = guard_sig_hex(p, cpu.sp);
        p = guard_sig_str(p, " lr=");    p = guard_sig_hex(p, cpu.regs[30]);
        p = guard_sig_str(p, " tp=");    p = guard_sig_hex(p, cpu.tpidr_el0);
        *p++ = '\n';
        guard_sig_write(buf, static_cast<size_t>(p - buf));
        ::_exit(139);
    }
    // Not a window guard fault: real host fault. Preserve prior behavior.
    ::signal(signo, SIG_DFL);
    ::raise(signo);
}
// Without the JIT: a page past the end of a mapped file, read or written by Memory itself (Memory::check_file_pages).
static void file_page_fault_handler(int signo, siginfo_t* info, void* context) {
    auto& rip = static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP];
    const uintptr_t resume = info->si_code == BUS_ADRERR ? Memory::host_access_recovery(static_cast<uintptr_t>(rip)) : 0;
    if (resume) { rip = static_cast<greg_t>(resume); return; }
    ::signal(signo, SIG_DFL);
    ::raise(signo);
}
void Emulator::install_host_signal_handlers() {
    g_active_emu_ = this;
    init_signal_trace_flag();
    // Shells set certain signals to SIG_IGN when launching background
    // processes (e.g. `cmd &`). When a signal is SIG_IGN'd at the host
    // kernel level, our handler is NEVER called — the kernel silently
    // drops the signal before we see it. This breaks guest programs
    // that install handlers for those signals.
    //
    // POSIX signals that shells commonly set to SIG_IGN:
    //   SIGINT  — background processes (`cmd &`)
    //   SIGQUIT — background processes
    //   SIGTSTP — background processes (some shells)
    //   SIGTTIN — background processes reading from terminal
    //   SIGTTOU — background processes writing to terminal
    //   SIGPIPE — pipelines whose reader has exited (some shells)
    //   SIGCHLD — `disown` or non-monitoring shells
    //
    // Reset ALL of these to SIG_DFL first so our handler actually
    // receives them. This is a SUBTLE BUG FIX: previously only SIGINT
    // and SIGQUIT were reset, which meant SIGPIPE from a closed pipe
    // (e.g., `yes | head -1`) and SIGCHLD from `wait()` could be
    // silently lost when the parent shell set them to SIG_IGN.
    static const int kResetToDefault[] = {
        SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU,
        SIGPIPE, SIGCHLD, SIGURG, SIGWINCH,
    };
    for (int sig : kResetToDefault) {
        ::signal(sig, SIG_DFL);
    }
    // Install one host handler that forwards to the guest through
    // host_signal_queue_. SA_RESTART is intentionally NOT set — we want blocking
    // syscalls to be interrupted so the run loop can drain signals.
    //
    // Every signal is blocked while the handler runs, so handlers on one
    // thread don't nest.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = &Emulator::host_signal_handler;
    sa.sa_flags = 0;
    sigfillset(&sa.sa_mask);  // block ALL signals during handler execution
    // Forwardable signals. SIGKILL (9) and SIGSTOP (19) cannot be caught
    // — the host kernel handles them directly, which is correct.
    // Includes real-time signals SIGRTMIN..SIGRTMAX so glibc's
    // pthread_cancel/timer_create/setxid mechanisms work.
    static constexpr int forwarded[] = {
        BIFROST_SIGHUP,    BIFROST_SIGINT,  BIFROST_SIGQUIT, BIFROST_SIGUSR1,
        BIFROST_SIGUSR2,   BIFROST_SIGPIPE, BIFROST_SIGALRM, BIFROST_SIGTERM,
        BIFROST_SIGCHLD,   BIFROST_SIGCONT, BIFROST_SIGTSTP, BIFROST_SIGTTIN,
        BIFROST_SIGTTOU,   BIFROST_SIGURG,  BIFROST_SIGXCPU, BIFROST_SIGXFSZ,
        BIFROST_SIGVTALRM, BIFROST_SIGPROF, BIFROST_SIGWINCH, BIFROST_SIGIO,
        // Real-time signals. glibc's libpthread uses SIGRTMIN (32) for
        // pthread_cancel and setxid; musl uses SIGRTMIN for timer
        // delivery. Forwarding them lets the guest's signal handlers
        // see them. (SIGRTMIN is the kernel's 32; glibc's user-visible
        // SIGRTMIN is 35 because glibc reserves 32-34, but the kernel
        // signal number is what we forward.)
        32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
        48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63,
    };
    for (int sig : forwarded) {
        // Retain kernel sender info without installing any guest
        // disposition on the host.
        struct sigaction detailed = sa;
        detailed.sa_sigaction = &Emulator::host_linux_signal_handler;
        detailed.sa_flags = SA_SIGINFO;
        ::sigaction(sig, &detailed, nullptr);
    }
    // Internal kick: a handler whose only job is to make a host
    // syscall blocked on this thread return EINTR, so kill_other_threads /
    // join_threads / ~Emulator can't hang on a vCPU parked in read(),
    // nanosleep(), poll(), wait4(), etc. SA_RESTART is NOT set (we WANT the
    // EINTR). Never queued/forwarded — the guest cannot observe it.
    struct sigaction ka;
    memset(&ka, 0, sizeof(ka));
    ka.sa_sigaction = &Emulator::kick_signal_handler;
    ka.sa_flags = SA_SIGINFO;
    sigfillset(&ka.sa_mask);
    ::sigaction(KICK_SIGNAL, &ka, nullptr);
    // Synchronous faults do not enter the forwarding queue. FrostJIT installs
    // its SIGSEGV/SIGBUS handler for registered native access sites; generated
    // recovery code delivers those faults synchronously. Guard-allocation mode
    // keeps software checks and uses this reporter for unchecked host accesses.
    if (getenv("BIFROST_GUARD_ALLOCS")) {
        struct sigaction ga;
        memset(&ga, 0, sizeof(ga));
        ga.sa_sigaction = &guard_fault_handler;
        ga.sa_flags = SA_SIGINFO;
        sigemptyset(&ga.sa_mask);
        ::sigaction(SIGSEGV, &ga, nullptr);
        ::sigaction(SIGBUS, &ga, nullptr);
    } else if (struct sigaction now; ::sigaction(SIGBUS, nullptr, &now) == 0 && now.sa_handler == SIG_DFL) {
        // No FrostJIT handler: Memory's checks of file pages still need somebody to recover them.
        struct sigaction fa;
        memset(&fa, 0, sizeof(fa));
        fa.sa_sigaction = &file_page_fault_handler;
        fa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&fa.sa_mask);
        ::sigaction(SIGBUS, &fa, nullptr);
    }
    // Pre-map the sigreturn trampoline so the first signal delivery
    // doesn't pay a map_range cost on the hot path. Idempotent.
    map_sigreturn_trampoline(mem_);
    // std::terminate is host C++ misuse — a joinable std::thread destroyed, or
    // a noexcept function throwing — never a guest fault, and the abort only
    // says "terminate called without an active exception" while the core is
    // often truncated. Print the host stack that got there.
    std::set_terminate([] {
        static const char heading[] =
            "[bifrost-emu] std::terminate: host C++ error, not a guest fault; host stack:\n";
        void* frames[48];
        const int count = backtrace(frames, 48);
        (void)!::write(2, heading, sizeof(heading) - 1);
        backtrace_symbols_fd(frames, count, 2);
        if (g_abort_log_fd >= 0) {  // an app's stderr is a logd socket: keep a copy
            (void)!::write(g_abort_log_fd, heading, sizeof(heading) - 1);
            backtrace_symbols_fd(frames, count, g_abort_log_fd);
        }
        std::abort();
    });
    // The same for a plain abort(): a failed assert or a library giving up.
    char abort_path[96];
    const char* configured = ::getenv("BIFROST_ABORT_LOG");
    if (!configured || !*configured) {
        snprintf(abort_path, sizeof(abort_path), "/tmp/bifrost-abort-%d.log", static_cast<int>(::getpid()));
        configured = abort_path;
    }
    g_abort_log_fd = ::open(configured, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_abort_log_fd >= 0) {
        struct sigaction ab;
        memset(&ab, 0, sizeof(ab));
        ab.sa_handler = &report_host_abort;
        ab.sa_flags = SA_RESETHAND;  // one report, then the default action
        sigfillset(&ab.sa_mask);
        ::sigaction(SIGABRT, &ab, nullptr);
    }
}
bool Emulator::drain_host_signals(CPU& cpu) {
    begin_signal_check();
    const bool trace = signal_trace_enabled();
    bool any_delivered = false;
    if (linux_child_exit_pending_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lk(linux_children_mu_);
        if (linux_autoreaps_children()) sweep_linux_children_locked(true);
    }
    HostSignal sent{};
    while (host_signal_queue_.pop(sent)) {
        const CPU::PendingSig& signal = sent.signal;
        const int sig = signal.signo;
        if (trace) {
            // fprintf is safe here — we're in the run loop, not a signal handler.
            fprintf(stderr, "[signal] drain_host_signals: sig=%d\n", sig);
        }
        // Drop signals that have no handler and a non-terminating
        // default (SIGCHLD, SIGURG, SIGWINCH, SIGCONT). This matches
        // the kernel behavior of "ignore by default" for these.
        const std::optional<SigAction> act = signals_.lookup(sig);
        const bool linux_child = sig == BIFROST_SIGCHLD;
        if (linux_child && signal.si_code > 0) {
            if (!is_linux_guest_child(signal.sender_pid) || (act && act->handler == 1))
                continue;
            if (act && (act->flags & SA_NOCLDSTOP_EMU) &&
                (signal.si_code == CLD_STOPPED || signal.si_code == CLD_CONTINUED))
                continue;
        }
        if (!act && ((sig == BIFROST_SIGCHLD && !linux_child) || sig == BIFROST_SIGURG ||
                     sig == BIFROST_SIGWINCH || sig == BIFROST_SIGCONT)) {
            continue;
        }
        // Check if SIGINT is SIG_IGN. If so, set the sigint_ignored flag
        // so the read() handler can inject a newline (mimicking bash/dash
        // behavior of printing a new prompt after Ctrl+C). Without this,
        // Ctrl+C at an empty prompt would do nothing visible — the signal
        // is silently dropped and the shell stays blocked on read().
        if (sig == BIFROST_SIGINT && act && act->handler == 1) {
            cpu.sigint_ignored = true;
        }
        if (sent.thread && sent.thread != cpu.tid) {
            if (const auto target = find_cpu_by_tid(sent.thread)) {
                queue_thread_signal(cpu, *target, signal);
                continue;
            }
        } else if (sent.thread && SignalTable::is_blocked(cpu, sig)) {
            if (!cpu.push_pending(signal, true)) cpu.sigpending.fetch_or(sig_bit(sig));
            refresh_signalfds();
            continue;
        }
        // A host kill is process-directed: the draining thread may block
        // it while another thread, or a sigwait, should receive it.
        if (send_process_signal(cpu, sig, &signal)) {
            any_delivered = true;
            // Handler frame set up, pc changed — stop here and let the
            // handler run. Further queued signals wait for the next
            // drain after sigreturn (mirrors drain_pending_signals).
            break;
        }
    }
    return any_delivered;
}
bool Emulator::send_process_signal(CPU& current, int signo, const CPU::PendingSig* info) {
    // kill() of the guest's own process is SI_USER with the sender's pid and uid (Linux prepare_kill_siginfo).
    CPU::PendingSig kill_info;
    if (!info) {
        kill_info = CPU::PendingSig{signo, SI_USER_EMU, 0, vfs_.process_ids().pid, vfs_.process_uid()};
        info = &kill_info;
    }
    if (!SignalTable::is_blocked(current, signo) || is_uncatchable(signo)) {
        const CPU::PendingSig* previous = current.active_siginfo;
        current.active_siginfo = info;
        const bool delivered = deliver_signal(*this, current, signals_, signo, info->si_code, info->fault_addr);
        current.active_siginfo = previous;
        return delivered;
    }
    std::shared_ptr<CPU> target;
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        if (&current != &main_cpu_ && main_cpu_.running &&
            !SignalTable::is_blocked(main_cpu_, signo))
            target = std::shared_ptr<CPU>(&main_cpu_, [](CPU*) {});
        for (auto& gt : threads_) {
            if (target) break;
            if (gt && &gt->cpu != &current && gt->cpu.running &&
                !SignalTable::is_blocked(gt->cpu, signo))
                target = std::shared_ptr<CPU>(gt, &gt->cpu);
        }
        if (!target) {
            // Ordinary signals coalesce. Linux realtime signals keep every
            // queued payload, up to the kernel's own limit.
            const uint64_t bit = sig_bit(signo);
            if (signo >= BIFROST_SIGRTMIN &&
                shared_linux_realtime_.size() < CPU::pending_limit()) {
                shared_linux_realtime_.push_back(*info);
            } else if (!(shared_sigpending_.load(std::memory_order_acquire) & bit)) {
                shared_siginfo_[signo] = *info;
                shared_siginfo_valid_ |= bit;
            }
            shared_sigpending_.fetch_or(bit, std::memory_order_acq_rel);
        }
    }
    if (target) queue_thread_signal(current, *target, *info);
    else refresh_signalfds();
    return false;
}
// For another thread of this process, which takes it at its next check: only a CPU's own thread may change its state.
bool Emulator::queue_thread_signal(CPU& current, CPU& target, const CPU::PendingSig& info) {
    if (signal_kills_process(*this, target, info.signo)) {
        signal_exit(current, info.signo);
        return true;
    }
    const bool queued = target.push_pending(info, true);
    if (!queued) {
        // A real-time signal that was queued on purpose is the sender's to try again (Linux __send_signal_locked). Any other is
        // still recorded, but loses its siginfo.
        if (info.signo >= BIFROST_SIGRTMIN && info.si_code != SI_USER_EMU) return false;
        target.sigpending.fetch_or(sig_bit(info.signo));
    }
    refresh_signalfds();
    if (!SignalTable::is_blocked(target, info.signo)) kick_cpu_wait(target);
    return true;
}
// ── handle_eintr ───────────────────────────────────────────────────────
// Called by blocking syscall handlers after a host syscall returns -EINTR.
// The caller MUST pre-set cpu.regs[0] = -EINTR before calling this, so
// that if a signal is delivered, the signal frame saves -EINTR. After
// sigreturn, cpu.regs[0] will be restored to -EINTR.
//
// Returns true if a signal was delivered to a real guest handler (the
// handler is now set up to run; cpu.pc = handler, cpu.regs[0] = signo).
// The caller should return immediately WITHOUT overwriting cpu.regs[0].
//
// Returns false if no signal was delivered (queue was empty, or all
// pending signals were SIG_IGN). cpu.regs[0] is still -EINTR (as pre-set
// by the caller). The guest must not see it: the call is made again
// (restart_unless_signalled), or waits for the rest of its timeout, as
// Linux does when the interrupting signal was a host-only one
// (group_exit's kick).
//
// Also returns true, without delivering anything, when the CPU has been
// told to stop (exit_group, a fatal signal, exec): a caller that waited
// again would swallow group_exit's kick, and joining that thread kept the
// process alive (a thread in pause(), which musl implements as ppoll).
// The guest never runs again, so the result it would see does not matter.
bool Emulator::handle_eintr(CPU& cpu) {
    if (!cpu.running) return true;
    const uint64_t pc = cpu.pc;
    debugger_poll(cpu);
    if (cpu.pc != pc) return true;  // the tracer passed on a signal that has a handler, or moved the thread
    // A signal whose default action ends the program runs no handler, but it stops the CPU.
    return drain_host_signals(cpu) || drain_pending_signals(cpu) || !cpu.running;
}

bool Emulator::handle_restartable_eintr(CPU& cpu, uint64_t original_arg0) {
    cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINTR));
    if (cpu.pc < 4) return handle_eintr(cpu);
    const InterruptedSyscall interrupted{cpu, cpu.pc, original_arg0};
    struct Restore {
        const InterruptedSyscall* previous;
        ~Restore() { interrupted_syscall = previous; }
    } restore{interrupted_syscall};
    interrupted_syscall = &interrupted;
    return handle_eintr(cpu);
}
// Whether the host socket behind a guest descriptor has a timeout for this direction. Other descriptors have none.
static bool has_socket_timeout(Emulator& emu, uint64_t fd, int option) {
    const auto node = emu.fds().get(static_cast<int>(fd));
    timeval timeout{};
    socklen_t size = sizeof(timeout);
    return node && node->host_fd() >= 0 && ::getsockopt(node->host_fd(), SOL_SOCKET, option, &timeout, &size) == 0 &&
           (timeout.tv_sec || timeout.tv_usec);
}
// Whether Linux issues the call again after a handler with SA_RESTART: signal(7), "Interruption of system calls and library
// functions by signal handlers". The others return EINTR whatever the flag says, and so do sockets with a timeout. Waits for a
// child, futexes, fcntl and signalfd decide where they wait.
static bool restarts_after_handler(Emulator& emu, uint64_t num, uint64_t arg0) {
    switch (num) {
        case 63: case 65:                          // read, readv
        case 202: case 242:                        // accept, accept4
        case 207: case 212: case 243:              // recvfrom, recvmsg, recvmmsg
            return !has_socket_timeout(emu, arg0, SO_RCVTIMEO);
        case 64: case 66:                          // write, writev
        case 203: case 206: case 211: case 269:    // connect, sendto, sendmsg, sendmmsg
            return !has_socket_timeout(emu, arg0, SO_SNDTIMEO);
        case 32: case 56:                          // flock, openat (a FIFO)
        case 71: case 75: case 76: case 77:        // sendfile, vmsplice, splice, tee
            return true;
        default:
            return false;
    }
}
bool Emulator::handle_interrupted_call(CPU& cpu, uint64_t num, uint64_t original_arg0) {
    return restarts_after_handler(*this, num, original_arg0) ? handle_restartable_eintr(cpu, original_arg0) : handle_eintr(cpu);
}
void Emulator::restart_unless_signalled(CPU& cpu, uint64_t num, uint64_t original_arg0) {
    if (handle_interrupted_call(cpu, num, original_arg0)) return;
    cpu.regs[0] = original_arg0;
    cpu.pc -= 4;
}
// ── drain_pending_signals ─────────────────────────────────────────────
// Drains per-CPU pending signals queued by cross-thread tgkill/tkill/kill
// and by rt_tgsigqueueinfo. Called by every CPU's run loop at the
// 4K-instruction boundary (same point as drain_host_signals), and by
// rt_sigreturn, rt_sigprocmask and rt_sigsuspend, which can unblock one.
// Each CPU drains its OWN queue — no cross-thread mutation, which is the
// whole point of the per-CPU queue.
//
// Signals blocked by cpu.sigmask are left in the queue (we don't pop
// them) until a call that unblocks them drains the queue. This matches
// kernel semantics: blocked signals stay pending until unblocked.
//
// Returns true if any signal was actually delivered to a handler.
bool Emulator::drain_pending_signals(CPU& cpu) {
    bool any_delivered = false;
    CPU::PendingSig sig;
    // Only the target CPU consumes its queue. An acquire read of the
    // producer's published tail can prove it empty without taking pending_mu.
    // An enqueue after that read belongs to the next check, as after a locked
    // empty pop. Dequeues and the process-wide pending test below are unchanged.
    while (cpu.has_pending_signals() && cpu.pop_pending(sig)) {
        // If the signal is blocked, re-queue it (push back) and stop
        // draining — kernel preserves order within pending signals,
        // and we shouldn't deliver a later signal before an earlier
        // blocked one. In practice this means we leave it in the
        // queue. Since we already popped it, we have to push it back.
        // To avoid reordering, we stop draining on the first blocked
        // signal we encounter.
        if (sig.signo >= 1 && sig.signo <= 64 &&
            SignalTable::is_blocked(cpu, sig.signo)) {
            // Re-push and stop.
            cpu.push_pending(sig);
            break;
        }
        struct QueuedInfoScope {
            CPU& cpu;
            const CPU::PendingSig* previous;
            ~QueuedInfoScope() { cpu.active_siginfo = previous; }
        } info_scope{cpu, cpu.active_siginfo};
        cpu.active_siginfo = &sig;
        bool delivered = deliver_signal(*this, cpu, signals_, sig.signo, sig.si_code, sig.fault_addr);
        if (delivered) {
            any_delivered = true;
            // deliver_signal sets up the handler frame and changes
            // cpu.pc. Don't drain more — let the handler run first.
            // The next drain pass (after the handler returns via
            // rt_sigreturn) will pick up any further pending signals.
            break;
        }
    }
    if (!any_delivered && (shared_sigpending() & ~cpu.sigmask.load()))
        any_delivered = deliver_pending_signals(*this, cpu, signals_) > 0;
    refresh_signalfds();
    return any_delivered;
}
} // namespace arm64emu
