// BlockingSyscall.cpp — see BlockingSyscall.hpp.
#include "System/Core/BlockingSyscall.hpp"
#include <cerrno>
#include <csignal>
#include <ctime>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
extern "C" {
__attribute__((visibility("hidden"))) long bifrost_blocking_syscall(volatile sig_atomic_t* interrupted, long number, const long* args);
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_check[];
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_end[];
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_cancel[];
}
// From the check up to and including the syscall instruction, a signal handler moves the program counter to _cancel. Once
// the instruction has completed (or was interrupted by the kernel itself) it is at _end and the result stands. The result of
// _cancel, kNotCalled, is ERESTARTSYS, which the kernel keeps to itself.
__asm__(R"(
    .pushsection .text
    .p2align 4
    .globl bifrost_blocking_syscall
    .hidden bifrost_blocking_syscall
    .type bifrost_blocking_syscall, @function
bifrost_blocking_syscall:
    .cfi_startproc
    mov %rdi, %r11
    mov %rsi, %rax
    mov %rdx, %rcx
    mov (%rcx), %rdi
    mov 8(%rcx), %rsi
    mov 16(%rcx), %rdx
    mov 24(%rcx), %r10
    mov 32(%rcx), %r8
    mov 40(%rcx), %r9
    .globl bifrost_blocking_syscall_check
    .hidden bifrost_blocking_syscall_check
bifrost_blocking_syscall_check:
    cmpl $0, (%r11)
    jne bifrost_blocking_syscall_cancel
    syscall
    .globl bifrost_blocking_syscall_end
    .hidden bifrost_blocking_syscall_end
bifrost_blocking_syscall_end:
    ret
    .globl bifrost_blocking_syscall_cancel
    .hidden bifrost_blocking_syscall_cancel
bifrost_blocking_syscall_cancel:
    mov $-512, %rax
    ret
    .cfi_endproc
    .size bifrost_blocking_syscall, .-bifrost_blocking_syscall
    .popsection
)");
namespace arm64emu {
// Written by handlers on this thread, so it must not need an allocation there.
static thread_local volatile sig_atomic_t signal_seen __attribute__((tls_model("initial-exec"))) = 0;
static thread_local volatile sig_atomic_t checks_signals __attribute__((tls_model("initial-exec"))) = 0;
static constexpr long kNotCalled = -512;
// The signal came first, and the kernel no longer knows of it. A timer that kicks this thread until the call returns stands
// in for it: a call that need not wait is long done by the first kick, and one that waits ends with EINTR.
static long call_with_signal_pending(long number, const long* args) {
    constexpr timespec kKick{0, 100'000};
    sigevent event{};
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = HOST_KICK_SIGNAL;
    event._sigev_un._tid = static_cast<pid_t>(::syscall(SYS_gettid));
    timer_t timer;
    if (::timer_create(CLOCK_MONOTONIC, &event, &timer) != 0) return -EINTR;
    const itimerspec kicks{kKick, kKick};
    ::timer_settime(timer, 0, &kicks, nullptr);
    long result = ::syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (result < 0) result = -errno;
    ::timer_delete(timer);
    return result;
}
long blocking_syscall_raw(long number, long a, long b, long c, long d, long e, long f) {
    const long args[6] = {a, b, c, d, e, f};
    long result = bifrost_blocking_syscall(&signal_seen, number, args);
    if (result == kNotCalled) result = call_with_signal_pending(number, args);
    if (result < 0 && result > -4096) {
        errno = static_cast<int>(-result);
        return -1;
    }
    return result;
}
bool interrupt_blocking_syscall(void* context) {
    if (!checks_signals) return false;
    signal_seen = 1;
    if (!context) return true;
    auto& pc = static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP];
    if (pc >= reinterpret_cast<greg_t>(bifrost_blocking_syscall_check) && pc < reinterpret_cast<greg_t>(bifrost_blocking_syscall_end))
        pc = reinterpret_cast<greg_t>(bifrost_blocking_syscall_cancel);
    return true;
}
void begin_signal_check() {
    checks_signals = 1;
    signal_seen = 0;
}
bool signal_since_check() { return signal_seen != 0; }
}  // namespace arm64emu
