// SignalAbi.hpp — Linux signal ABI values as an AArch64 guest sees them: signal numbers, sigprocmask modes, sa_flags bits
// and si_code values. Shared by the CPU core (fault and trap signals) and Bifrost's signal delivery (Signals.hpp).
#pragma once
#include <cstdint>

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
}  // namespace arm64emu
