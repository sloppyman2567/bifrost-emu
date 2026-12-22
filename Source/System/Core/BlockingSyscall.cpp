// BlockingSyscall.cpp — see BlockingSyscall.hpp.
#include "System/Core/BlockingSyscall.hpp"
#include <cerrno>
#include <csignal>
#include <ucontext.h>
extern "C" {
__attribute__((visibility("hidden"))) long bifrost_blocking_syscall(volatile sig_atomic_t* interrupted, long number, const long* args);
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_check[];
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_end[];
__attribute__((visibility("hidden"))) extern const char bifrost_blocking_syscall_cancel[];
}
// From the check up to and including the syscall instruction, a signal handler moves the program counter to _cancel. Once
// the instruction has completed (or was interrupted by the kernel itself) it is at _end and the result stands.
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
    mov $-4, %rax
    ret
    .cfi_endproc
    .size bifrost_blocking_syscall, .-bifrost_blocking_syscall
    .popsection
)");
namespace arm64emu {
// Written by handlers on this thread, so it must not need an allocation there.
static thread_local volatile sig_atomic_t signal_seen __attribute__((tls_model("initial-exec"))) = 0;
static thread_local volatile sig_atomic_t checks_signals __attribute__((tls_model("initial-exec"))) = 0;
long blocking_syscall_raw(long number, long a, long b, long c, long d, long e, long f) {
    static_assert(EINTR == 4);
    const long args[6] = {a, b, c, d, e, f};
    const long result = bifrost_blocking_syscall(&signal_seen, number, args);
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
