// A load or store through a wild pointer far past any guest mapping still raises the guest's SIGSEGV with that address, now that a Linux
// guest's plain accesses have no bound check (FrostJIT::access_unguarded): window base plus an address above the 48-bit user range is
// non-canonical and faults on the host,
// redirect_memory_fault takes it at the registered site, and the interpreter replays the access. The handler checks the address and pc
// and skips the access. The top byte stays zero: Linux strips a tag byte from si_addr, which the emulator models only for Android. Repeated
// so the accesses are translated (and with Carry, retranslated) before they fault. QEMU user mode agrees on the faults and pcs but reports
// si_addr 0: it passes on the host's non-canonical fault, while an arm64 kernel reports the faulting address (not checked on hardware).
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

static uintptr_t expected_pc, expected_addr;
static volatile sig_atomic_t faults;
static int bad;

static void handler(int signo, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    if (signo != SIGSEGV || !expected_pc) _exit(90);
    if ((uintptr_t)info->si_addr != expected_addr || uc->uc_mcontext.pc != expected_pc) {
        if (bad < 8)
            printf("FAIL: si_addr %llx (want %llx) pc %llx (want %llx)\n", (unsigned long long)(uintptr_t)info->si_addr,
                   (unsigned long long)expected_addr, (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)expected_pc);
        ++bad;
    }
    ++faults;
    uc->uc_mcontext.pc += 4;
}

// `address` is the base register's value, `at` the address the access faults at (base plus offset).
#define WILD(ACCESS, address, at) do { \
    expected_addr = (uintptr_t)(at); \
    const int before = faults; \
    uint64_t kept = 0; \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\tmov x11, #0x5a5a\n\t" \
        "1: " ACCESS "\n\t" \
        "str x11, [%[kept]]\n\t" \
        : : [epc] "r"(&expected_pc), [addr] "r"(address), [kept] "r"(&kept) : "x9", "x10", "x11", "cc", "memory"); \
    if (faults != before + 1 || kept != 0x5a5a) { if (bad < 8) printf("FAIL: %s at %llx\n", ACCESS, (unsigned long long)expected_addr); ++bad; } \
} while (0)

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    for (int i = 0; i < 3000 && !bad; ++i) {
        WILD("ldr x10, [%[addr]]", 0x00ff000000000000ull, 0x00ff000000000000ull);
        WILD("ldr w10, [%[addr], #8]", 0x0080000000001230ull, 0x0080000000001238ull);
        WILD("ldrb w10, [%[addr]]", 0x0001000000000040ull, 0x0001000000000040ull);
        WILD("str x11, [%[addr]]", 0x00ff000000000000ull, 0x00ff000000000000ull);
        WILD("strh w11, [%[addr], #2]", 0x0010000000000000ull, 0x0010000000000002ull);
    }
    printf("jit_wild_pointer: %d faults\n", (int)faults);
    if (bad) { printf("jit_wild_pointer: %d FAIL\n", bad); return 1; }
    printf("jit_wild_pointer: ALL PASS\n");
    return 0;
}
