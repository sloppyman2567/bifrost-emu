// BlockingSyscall.hpp — host system calls made for the guest that may wait.
//
// A host signal is queued by its handler and delivered to the guest at the next check of the queue. One handled after a
// guest system call has checked, but before the kernel starts to wait, would only be noticed when the wait ends: a
// program in pause() slept through its SIGTERM. blocking_syscall() closes that gap the way musl's __syscall_cp and
// QEMU's safe_syscall do, by noticing such a signal at the syscall instruction. It then does what Linux does with a signal
// that is pending when a call starts: the call runs, and fails with EINTR only if it has to wait. A write to a file, or a
// read with data at hand, succeeds.
#pragma once
#include <csignal>
namespace arm64emu {
// Internal host signal that only interrupts a host call a guest thread waits in: at shutdown, for a guest signal another
// thread queued, and for the calls below. It is never forwarded to the guest (QEMU's per-vCPU "kick" is the same thing).
// SIGPWR is chosen because it is not in the forwarded set; fall back to the raw number if the header lacks it.
#ifdef SIGPWR
inline constexpr int HOST_KICK_SIGNAL = SIGPWR;
#else
inline constexpr int HOST_KICK_SIGNAL = 30;
#endif
// Returns -1 with errno set on failure, like the libc functions.
long blocking_syscall_raw(long number, long a, long b, long c, long d, long e, long f);
template <typename T> long syscall_argument(T value) { return (long)value; }  // pointers and integers alike
template <typename... Args> long blocking_syscall(long number, Args... args) {
    static_assert(sizeof...(Args) <= 6);
    const long x[6] = {syscall_argument(args)...};
    return blocking_syscall_raw(number, x[0], x[1], x[2], x[3], x[4], x[5]);
}
// For the host signal handlers (async-signal-safe), with the handler's ucontext. False on a thread that never looks at the
// signal queues (a helper of the emulator or of a host library): one that does has to be interrupted instead.
bool interrupt_blocking_syscall(void* ucontext);
// The caller is about to look at the signal queues: only later signals interrupt this thread's next blocking call.
void begin_signal_check();
// A handler has run on this thread since then. For a wait that no signal can end (a condition variable's, or one that polls).
bool signal_since_check();
}  // namespace arm64emu
