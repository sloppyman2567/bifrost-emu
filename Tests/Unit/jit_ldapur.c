// jit_ldapur.c — LDAPUR, LDAPURB, LDAPURH, LDAPURSB, LDAPURSH, LDAPURSW, STLUR, STLURB and STLURH (FEAT_LRCPC2).
//
// Every form at offsets over the whole signed 9-bit range, aligned and not (within 16 bytes: beyond that Arm raises an
// alignment fault), against plain C; SP as the base, XZR, a load
// into its own base; a fault that a handler repairs, with the registers unchanged; and a message passed between two threads.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#define ARCH ".arch armv8.4-a\n\t"
static int fails;
static void check(const char *what, int offset, uint64_t got, uint64_t want) {
    if (got == want) return;
    if (++fails < 16) printf("NG %s %d: %016llx, want %016llx\n", what, offset, (unsigned long long)got, (unsigned long long)want);
}

static uint8_t memory[1024] __attribute__((aligned(64)));
static uint8_t *const middle = memory + 512;

static uint64_t raw(int offset, int bytes) {
    uint64_t v = 0;
    memcpy(&v, middle + offset, (size_t)bytes);
    return v;
}
#define WITHIN_16(offset, bytes) (((unsigned)(offset) & 15) + (bytes) <= 16)
#define LOAD(insn, r, offset, bytes, want) do { \
    if (!WITHIN_16(offset, bytes)) break; \
    uint64_t v = ~0ull; \
    __asm__ volatile(ARCH insn " %" r "0, [%1, #" #offset "]" : "=r"(v) : "r"(middle) : "memory"); \
    check(insn " " r, offset, v, want); \
} while (0)
// The bytes around the store must survive, so the whole buffer is compared.
#define STORE(insn, r, offset, bytes) do { \
    if (!WITHIN_16(offset, bytes)) break; \
    static uint8_t want[sizeof(memory)]; \
    const uint64_t v = 0x8192a3b4c5d6e7f8ull ^ (uint64_t)(offset * 0x0101); \
    memcpy(want, memory, sizeof(memory)); \
    memcpy(want + 512 + (offset), &v, bytes); \
    __asm__ volatile(ARCH insn " %" r "0, [%1, #" #offset "]" : : "r"(v), "r"(middle) : "memory"); \
    check(insn, offset, (uint64_t)memcmp(want, memory, sizeof(memory)), 0); \
} while (0)
#define EVERY_FORM(o) do { \
    LOAD("ldapurb", "w", o, 1, raw(o, 1)); \
    LOAD("ldapurh", "w", o, 2, raw(o, 2)); \
    LOAD("ldapur", "w", o, 4, raw(o, 4)); \
    LOAD("ldapur", "x", o, 8, raw(o, 8)); \
    LOAD("ldapursb", "w", o, 1, (uint32_t)(int8_t)raw(o, 1)); \
    LOAD("ldapursb", "x", o, 1, (uint64_t)(int8_t)raw(o, 1)); \
    LOAD("ldapursh", "w", o, 2, (uint32_t)(int16_t)raw(o, 2)); \
    LOAD("ldapursh", "x", o, 2, (uint64_t)(int16_t)raw(o, 2)); \
    LOAD("ldapursw", "x", o, 4, (uint64_t)(int32_t)raw(o, 4)); \
    STORE("stlurb", "w", o, 1); STORE("stlurh", "w", o, 2); STORE("stlur", "w", o, 4); STORE("stlur", "x", o, 8); \
} while (0)

static void registers(void) {
    uint64_t v, saved, base = (uint64_t)middle;
    __asm__ volatile(ARCH "mov %1, sp\n\tsub sp, sp, #32\n\tstlur %2, [sp, #8]\n\tldapur %0, [sp, #8]\n\tmov sp, %1"
                     : "=&r"(v), "=&r"(saved) : "r"(0x1122334455667788ull) : "memory");
    check("sp base", 8, v, 0x1122334455667788ull);
    __asm__ volatile(ARCH "ldapur %0, [%0, #16]" : "+r"(base) : : "memory");
    check("load into the base", 16, base, raw(16, 8));
    __asm__ volatile(ARCH "ldapur xzr, [%0, #24]\n\tstlur xzr, [%0, #24]" : : "r"(middle) : "memory");
    check("stlur xzr", 24, raw(24, 8), 0);
}

// The handler opens the page; the instruction runs again and must find its base and value unchanged.
static uint8_t *page;
static volatile int faults;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    const uint64_t at = ((ucontext_t *)context)->uc_mcontext.regs[9];
    if ((uint8_t *)info->si_addr != page + 40 || at != (uint64_t)page + 56) ++fails;
    ++faults;
    mprotect(page, 4096, PROT_READ | PROT_WRITE);
}
static void fault(void) {
    page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    for (int i = 0; i < 100; ++i) {  // cold at first, translated code later
        const uint64_t value = 0xfedcba9876543210ull + (uint64_t)i;
        uint64_t base = (uint64_t)page + 56, loaded;
        mprotect(page, 4096, PROT_READ);
        __asm__ volatile(ARCH "mov x9, %0\n\tmov x10, %1\n\tstlur x10, [x9, #-16]\n\tmov %0, x9"
                         : "+r"(base) : "r"(value) : "x9", "x10", "memory");
        check("base after a store fault", i, base, (uint64_t)page + 56);
        mprotect(page, 4096, PROT_NONE);
        __asm__ volatile(ARCH "mov x9, %1\n\tldapur x10, [x9, #-16]\n\tmov %0, x10"
                         : "=r"(loaded) : "r"(base) : "x9", "x10", "memory");
        check("value after faults", i, loaded, value);
    }
    check("faults", 0, (uint64_t)faults, 200);
}

// Release and acquire: a reader that sees the flag also sees the data written before it.
enum { ROUNDS = 200000 };
static struct { uint64_t data, pad[15], flag, ack; } shared __attribute__((aligned(128)));
static void *writer(void *unused) {
    (void)unused;
    for (uint64_t i = 1; i <= ROUNDS; ++i) {
        uint64_t seen;
        *(volatile uint64_t *)&shared.data = i * 3;
        __asm__ volatile(ARCH "stlur %0, [%1, #-8]" : : "r"(i), "r"(&shared.ack) : "memory");
        do __asm__ volatile(ARCH "ldapur %0, [%1, #8]" : "=r"(seen) : "r"(&shared.flag) : "memory"); while (seen != i);
    }
    return 0;
}
static void messages(void) {
    pthread_t thread;
    pthread_create(&thread, 0, writer, 0);
    for (uint64_t i = 1; i <= ROUNDS; ++i) {
        uint64_t seen;
        do __asm__ volatile(ARCH "ldapur %0, [%1, #-8]" : "=r"(seen) : "r"(&shared.ack) : "memory"); while (seen != i);
        check("message", (int)i, *(volatile uint64_t *)&shared.data, i * 3);
        __asm__ volatile(ARCH "stlur %0, [%1, #8]" : : "r"(i), "r"(&shared.flag) : "memory");
    }
    pthread_join(thread, 0);
}

int main(void) {
    for (int round = 0; round < 300; ++round) {  // often enough for every stage of the JIT
        for (unsigned i = 0; i < sizeof(memory); ++i) memory[i] = (uint8_t)(i * 167 + round * 59 + (i >> 3));
        EVERY_FORM(-256); EVERY_FORM(-255); EVERY_FORM(-8); EVERY_FORM(-1); EVERY_FORM(0); EVERY_FORM(1); EVERY_FORM(2);
        EVERY_FORM(4); EVERY_FORM(8); EVERY_FORM(16); EVERY_FORM(61); EVERY_FORM(248); EVERY_FORM(255);
        registers();
    }
    fault();
    messages();
    if (fails) { printf("jit_ldapur: FAILED (%d)\n", fails); return 1; }
    printf("jit_ldapur: ALL PASS\n");
    return 0;
}
