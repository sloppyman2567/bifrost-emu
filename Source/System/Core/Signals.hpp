// Signals.hpp — guest signal delivery for bifrost-emu.
//
// Provides production-quality signal delivery for guest programs.
// The full Linux signal semantics (siginfo_t, ucontext_t, signal stacks,
// SA_RESTART, real-time signals, etc.) are very complex; we implement a
// substantial subset that covers the common cases real programs use:
//
//   1. rt_sigaction(signo, new_act, old_act) — stores the guest's
//      handler address, flags, and per-signal mask in a table.
//      Supported flags: SA_SIGINFO, SA_RESTART, SA_NODEFER, SA_RESETHAND,
//      SA_ONSTACK (honored by sigaltstack), SA_NOMASK (alias for SA_NODEFER).
//   2. rt_sigprocmask(how, new, old, sigsetsize) — per-CPU signal mask.
//      Supported `how`: SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK.
//   3. sigaltstack(new, old) — alternate signal stack (SS_ONSTACK / SS_DISABLE).
//   4. When the emulator detects a fault that the guest has registered
//      a handler for (currently SIGSEGV from unmapped memory accesses,
//      and synchronous SIGFPE/SIGILL/SIGBUS from interpreter detection),
//      it pushes a signal frame and jumps to the handler.
//   5. The handler runs with:
//        X0 = signal number
//        X1 = siginfo_t pointer (with si_signo, si_code, si_addr, si_pid)
//        X2 = ucontext_t pointer (with uc_mcontext.regs, uc_mcontext.pc,
//              uc_mcontext.pstate, uc_sigmask)
//        X30 = address of the sigreturn trampoline
//   6. When the handler returns, it returns to the trampoline, which
//      is a small piece of AArch64 code (mapped at a fixed guest
//      address) that does:
//        mov x8, #__NR_rt_sigreturn
//        svc #0
//   7. The rt_sigreturn syscall restores CPU state and the signal mask
//      from the guest stack's ucontext, including edits made by the handler.
//
// Limitations (clearly documented for the user):
//   - Signals 1..31 (classic) and 32..64 (real-time) are supported.
//   - SA_RESTART is recorded but only honored for a small set of
//     blocking syscalls (read, write, poll, ppoll, futex). Other
//     syscalls return -EINTR when interrupted.
//   - rt_sigqueueinfo()/rt_tgsigqueueinfo() keep siginfo bytes 0..31 of
//     the caller's siginfo (CPU::PendingSig::caller_siginfo); a signal
//     forwarded to another process arrives there as SI_USER.
//   - Nested signal delivery: a handler can be interrupted by another
//     signal, but per-signal masking during handler execution is
//     best-effort (we add the signal's sa_mask + the signo itself to
//     the mask while the handler runs, then restore on rt_sigreturn).
//
// The trampoline lives at TRAMPOLINE_ADDR (a fixed high address that
// doesn't collide with the guest's stack, heap, or mmap region).
//
// This is a private header — only Emulator and the syscalls layer
// include it. The public surface is the SignalTable class itself.
#pragma once
#include "Bifrost/Types.hpp"
#include "System/Core/CPU.hpp"
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
namespace arm64emu {
// Linux signal numbers (asm-generic/signal.h).
constexpr int BIFROST_SIGHUP    = 1;
constexpr int BIFROST_SIGINT    = 2;
constexpr int BIFROST_SIGQUIT   = 3;
constexpr int BIFROST_SIGILL    = 4;
constexpr int BIFROST_SIGTRAP   = 5;
constexpr int BIFROST_SIGABRT   = 6;
constexpr int BIFROST_SIGBUS    = 7;
constexpr int BIFROST_SIGFPE    = 8;
constexpr int BIFROST_SIGKILL   = 9;
constexpr int BIFROST_SIGUSR1   = 10;
constexpr int BIFROST_SIGSEGV   = 11;
constexpr int BIFROST_SIGUSR2   = 12;
constexpr int BIFROST_SIGPIPE   = 13;
constexpr int BIFROST_SIGALRM   = 14;
constexpr int BIFROST_SIGTERM   = 15;
constexpr int BIFROST_SIGCHLD   = 17;
constexpr int BIFROST_SIGCONT   = 18;
constexpr int BIFROST_SIGSTOP   = 19;
constexpr int BIFROST_SIGTSTP   = 20;
constexpr int BIFROST_SIGTTIN   = 21;
constexpr int BIFROST_SIGTTOU   = 22;
constexpr int BIFROST_SIGURG    = 23;
constexpr int BIFROST_SIGXCPU   = 24;
constexpr int BIFROST_SIGXFSZ   = 25;
constexpr int BIFROST_SIGVTALRM = 26;
constexpr int BIFROST_SIGPROF   = 27;
constexpr int BIFROST_SIGWINCH  = 28;
constexpr int BIFROST_SIGIO     = 29;
constexpr int BIFROST_SIGSYS    = 31;
// Real-time signal range (Linux SIGRTMIN..SIGRTMAX).
// SIGRTMIN is 32 on AArch64 Linux (glibc reserves 32-35 internally, but
// the kernel's SIGRTMIN is 32). SIGRTMAX is 64. We support all 33 RT
// signals (32..64) so glibc's pthread_cancel, timer_create, setxid,
// and musl's timer delivery all work.
constexpr int BIFROST_SIGRTMIN  = 32;
constexpr int BIFROST_SIGRTMAX  = 64;
// Maximum signal number supported (covers classic 1..31 + RT 32..64).
constexpr int MAX_SIGNAL = 64;
// Signal mask is 64-bit (covers signals 1..64, including RT signals).
using sigset_t_emu = uint64_t;
// sigprocmask `how` values.
constexpr int SIG_BLOCK_EMU   = 0;  // SIG_BLOCK
constexpr int SIG_UNBLOCK_EMU = 1;  // SIG_UNBLOCK
constexpr int SIG_SETMASK_EMU = 2;  // SIG_SETMASK
// sa_flags bits (Linux).
constexpr uint64_t SA_SIGINFO_EMU   = 0x00000004;
constexpr uint64_t SA_RESTART_EMU   = 0x10000000;
constexpr uint64_t SA_NODEFER_EMU   = 0x40000000;
constexpr uint64_t SA_RESETHAND_EMU = 0x80000000;
constexpr uint64_t SA_ONSTACK_EMU   = 0x08000000;
constexpr uint64_t SA_NOCLDWAIT_EMU = 0x00000002;
constexpr uint64_t SA_NOCLDSTOP_EMU = 0x00000001;
// siginfo_t si_code values (subset).
constexpr int SI_USER_EMU     = 0;
constexpr int SI_KERNEL_EMU   = 0x80;
constexpr int SI_TIMER_EMU    = -2;
constexpr int SI_TKILL_EMU    = -6;
constexpr int SEGV_MAPERR_EMU = 1;
constexpr int SEGV_ACCERR_EMU = 2;
constexpr int ILL_ILLOPC_EMU  = 1;
constexpr int FPE_INTDIV_EMU  = 1;
constexpr int TRAP_BRKPT_EMU  = 1;
// Fixed guest address where we map the sigreturn trampoline.
// Chosen to be far from the stack (Memory::STACK_TOP) and heap mmap
// region (MMAP_BASE_MIN+) so it never collides. It is unmapped until
// map_sigreturn_trampoline maps it, so that function's is_mapped
// short-circuit cannot fire before the code is written.
constexpr uint64_t TRAMPOLINE_ADDR = 0x7000000000ULL;
// Linux struct k_sigaction (AArch64 layout, simplified):
//   void  (*sa_handler)(int)         — at offset 0
//   unsigned long sa_flags           — at offset 8
//   void  (*sa_restorer)(void)       — at offset 16  (unused on AArch64)
//   sigset_t sa_mask                 — at offset 24  (8 bytes on AArch64)
//
// Total size: 32 bytes. Matches the kernel's struct k_sigaction.
constexpr size_t KSIGACTION_SIZE = 32;
// SignalFrame is per-thread and lives in CPU (core/cpu.h) — see that
// header for the definition.
// Per-signal action recorded by rt_sigaction.
struct SigAction {
    uint64_t handler    = 0;       // 0 = SIG_DFL, 1 = SIG_IGN, else handler addr
    uint64_t flags      = 0;
    uint64_t mask       = 0;       // additional signals to block during handler
    bool     installed  = false;   // has the guest set a handler?
};
// Alternate signal stack (sigaltstack).
// Kept as a free struct for backwards compat with code that constructs
// one directly. The per-CPU state lives in CPU::altstack.
struct AltStack {
    uint64_t sp       = 0;   // base address of stack
    uint64_t size     = 0;   // size in bytes
    uint32_t flags    = 0;   // SS_ONSTACK / SS_DISABLE
    static constexpr uint32_t SS_ONSTACK_EMU  = 1;
    static constexpr uint32_t SS_DISABLE_EMU  = 2;
    bool active() const { return (flags & SS_ONSTACK_EMU) != 0; }
    bool disabled() const { return (flags & SS_DISABLE_EMU) != 0 || size == 0; }
    uint64_t top() const { return sp + size; }
};
class SignalTable {
public:
    std::mutex& mutex_for_fork() { return mu_; }
    SignalTable() = default;
    // Install a handler for `signo` from a guest-side struct k_sigaction
    // at address `act_addr`. If `old_act_addr` is non-zero, write the
    // previous action there. Returns 0 on success, -errno on failure.
    int install(Memory& mem, int signo, uint64_t act_addr, uint64_t old_act_addr);
    // Look up the installed action for `signo`. Returns std::nullopt if no
    // handler is installed (caller should apply default behavior). The
    // action is returned by value so a concurrent rt_sigaction/SA_RESETHAND
    // cannot invalidate the caller's view (the table is process-wide and
    // shared by all vCPUs).
    std::optional<SigAction> lookup(int signo) const;
    // Push a signal frame onto this CPU's handler-call stack. Frames are
    // per-thread (owned by the CPU), so no lock is involved.
    SignalFrame& push_frame(CPU& cpu, int signo);
    // Pop the most recent signal frame for this CPU.
    bool pop_frame(CPU& cpu, SignalFrame& out);
    // ── Per-CPU signal mask & altstack ──────────────────────────────
    // The signal mask and altstack are per-CPU state (in CPU::sigmask
    // and CPU::altstack). These helpers take a CPU& and operate on the
    // per-CPU state.
    //
    // Bit numbering: matches the Linux kernel ABI — bit `signo-1` (1-based
    // signal numbers). So SIGUSR1 (signo=10) is bit 9 in the sigset,
    // SIGKILL (signo=9) is bit 8, etc. This matches what
    // rt_sigprocmask/rt_sigpending read/write in guest memory.
    static bool is_blocked(const CPU& cpu, int signo) {
        if (signo < 1 || signo > 64) return false;
        return (cpu.sigmask >> (signo - 1)) & 1;
    }
    // Apply a rt_sigprocmask `how` operation to `cpu.sigmask`. Returns 0
    // on success, -EINVAL for an invalid `how`. If `old_set_addr` is
    // non-zero, writes the previous mask there.
    static int procmask(Memory& mem, CPU& cpu, int how, uint64_t new_set_addr,
                        uint64_t old_set_addr, size_t sigsetsize);
    // Set/query `cpu.altstack`. Returns 0 on success, -errno on failure.
    static int set_altstack(Memory& mem, CPU& cpu, uint64_t new_addr, uint64_t old_addr);
    // Linux on_sig_stack/sas_ss_flags (include/linux/sched/signal.h): whether `sp` is on the alternate stack, from
    // the stack pointer alone. A handler that leaves through siglongjmp never calls rt_sigreturn, so no marker set at
    // delivery could tell that it left.
    static bool on_altstack(const CPU& cpu, uint64_t sp) {
        return !cpu.altstack.disabled() && sp > cpu.altstack.sp && sp - cpu.altstack.sp <= cpu.altstack.size;
    }
    // ss_flags as sigaltstack(2) and a signal frame's uc_stack report them.
    static uint32_t altstack_flags(const CPU& cpu, uint64_t sp) {
        if (cpu.altstack.disabled()) return CPU::AltStack::SS_DISABLE_EMU;
        return on_altstack(cpu, sp) ? CPU::AltStack::SS_ONSTACK_EMU : 0;
    }
    // Clear a handler (SA_RESETHAND one-shot behavior).
    void clear_handler(int signo) {
        if (signo < 1 || signo > MAX_SIGNAL) return;
        std::lock_guard<std::mutex> g(mu_);
        actions_[signo] = SigAction{};
    }
    // execve: caught handlers reset to default, this thread's pending
    // frames dropped. SIG_IGN dispositions stay ignored per POSIX (only
    // installed non-ignored handlers are cleared). Other threads are
    // killed by execve, so their frames go away with them.
    void reset_exec(CPU& cpu) {
        {
            std::lock_guard<std::mutex> g(mu_);
            for (int i = 1; i <= MAX_SIGNAL; i++) {
                if (actions_[i].installed && actions_[i].handler == 1) continue;
                actions_[i] = SigAction{};
            }
        }
        cpu.sig_frames.clear();
        // A new image cannot be inside a sigsuspend(2) call.
        cpu.sigsuspend_active = false;
        cpu.sigsuspend_saved_mask = 0;
    }
private:
    // Process-wide dispositions, shared by all vCPUs. Guarded by mu_:
    // rt_sigaction writes while deliver_signal reads, and a stale pointer
    // into this array (the old lookup() contract) could dangle across a
    // concurrent SA_RESETHAND reset.
    mutable std::mutex mu_;
    SigAction actions_[MAX_SIGNAL + 1];  // indexed by signo (1..64)
};
// Map the sigreturn trampoline into the guest's address space.
// Writes the 8-byte AArch64 sequence:
//   mov x8, #139      // __NR_rt_sigreturn
//   svc #0
// at TRAMPOLINE_ADDR. Idempotent — safe to call multiple times.
// Returns TRAMPOLINE_ADDR on success, 0 on failure.
uint64_t map_sigreturn_trampoline(Memory& mem);
// Build a guest-side siginfo_t at address `info_addr` for `signo` with
// the supplied si_code and fault address. The layout matches the AArch64
// struct siginfo_t (128 bytes): si_signo, si_errno, si_code, then a
// union containing si_addr/si_pid/si_uid/etc.
void build_siginfo(Memory& mem, uint64_t info_addr, int signo,
                   int si_code, uint64_t fault_addr, const CPU::PendingSig* queued = nullptr);
// Build a guest-side ucontext_t at address `uc_addr`. The layout is
// simplified but covers the fields real handlers (glibc/musl/bionic)
// actually read:
//   uc_flags     (8 bytes) — UC_FP_ALL etc., we set 0
//   uc_link      (8 bytes) — 0
//   uc_stack     (24 bytes) — ss_sp, ss_flags, ss_size (altstack state)
//   uc_sigmask   (8 bytes) — saved mask (current mask before signal)
//   uc_mcontext  — see below
//   uc_mcontext.regs[31] (248 bytes)
//   uc_mcontext.sp   (8 bytes)
//   uc_mcontext.pc   (8 bytes)
//   uc_mcontext.pstate (8 bytes)
//   uc_mcontext.fault_address (8 bytes) — for SIGSEGV
//
// Returns the address just past the ucontext_t (for the caller to use
// as the next signal frame's stack pointer if needed).
uint64_t build_ucontext(Memory& mem, uint64_t uc_addr, CPU& cpu,
                        uint64_t saved_mask, uint64_t fault_addr,
                        uint64_t saved_x0, uint64_t saved_pc);
// Restore a guest ucontext after validating its FP/SIMD context records.
// Returns false for an unreadable or malformed context, without changing CPU.
bool restore_ucontext(Memory& mem, CPU& cpu, uint64_t uc_addr);
// Deliver a signal to the guest. If a handler is installed, saves
// the current CPU state, sets up X0=signo / X1=siginfo / X2=ucontext /
// X30=trampoline / PC=handler, and returns true. If no handler is
// installed (SIG_DFL), applies the default disposition:
//   - SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGSYS → terminate
//     the guest with exit code 128 + signo (matching shell convention).
//   - SIGINT, SIGTERM, SIGHUP, SIGQUIT → terminate with 128 + signo.
//   - SIGPIPE, SIGCHLD, SIGURG, SIGWINCH, SIGCONT → ignored by default.
//   - Other signals → terminate with 128 + signo (safe default).
//
// `fault_addr` is the address that caused the fault (for SIGSEGV/SIGBUS),
// or 0 for signals raised by kill/raise. `si_code` is one of the
// SI_* / SEGV_* / ILL_* / FPE_* constants above.
//
// Returns true if the signal was delivered (handler invoked), false
// if the default disposition was applied.
// "path+0xfileoffset" of the guest mapping holding `addr` (or [anon lo-hi rwx]), for diagnostics.
std::string describe_guest_address(Emulator& emu, uint64_t addr);

bool deliver_signal(Emulator& emu, CPU& cpu, SignalTable& sigtab, int signo,
                    int si_code = SI_USER_EMU, uint64_t fault_addr = 0);
// A synchronous trap the thread cannot block or ignore (Linux
// force_sig_info_to_task): a blocked or ignored `signo` reverts to SIG_DFL
// and is unblocked before delivery, so it terminates instead of re-trapping.
bool force_signal(Emulator& emu, CPU& cpu, SignalTable& sigtab, int signo,
                  int si_code, uint64_t fault_addr);
// BIFROST_FAULT_TRACE: start pc of the JIT block whose memory guard is
// interpreting the current instruction on this thread (0 otherwise), so a
// fault line can name the block that was left mid-way.
uint64_t& fault_trace_block_pc();
// BIFROST_FAULT_TRACE: log a returning fault frame's resume pc and every
// general register the handler (or ucontext) changed. `restored` is the CPU
// after restore_ucontext; `frame` is the delivery-time snapshot.
void fault_trace_sigreturn(const CPU& restored, const SignalFrame& frame);
// Linux complete_signal(): SIGKILL, or a SIG_DFL signal whose default
// action terminates and that `target` does not block, ends the whole
// process at send time. Cross-thread senders check this instead of
// queueing: a target sitting in a blocking host syscall would not drain
// the queue. (Linux limits this to non-core-dump signals; Bifrost writes
// no core, so it applies to all terminating defaults.)
bool signal_kills_process(Emulator& emu, const CPU& target, int signo);
// Deliver the first pending signal that is no longer blocked and has a
// handler; ignored ones on the way are consumed. Returns 1 when a handler
// frame was pushed, else 0 (a waiting call keeps waiting).
int deliver_pending_signals(Emulator& emu, CPU& cpu, SignalTable& sigtab);
} // namespace arm64emu
