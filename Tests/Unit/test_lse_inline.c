// test_lse_inline.c — LSE atomic instruction test via inline assembly.
//
// Forces the compiler to emit LSE atomic instructions (CAS, LDADD, LDSET,
// LDCLR, LDEOR, SWP) using inline asm with -march=armv8.1-a+lse. This
// exercises the JIT's native LSE codegen paths directly, catching bugs
// that __sync_* builtins (which compile to LDXR/STXR loops) miss.
//
// Build: make cross SRC=Tests/Unit/test_lse_inline.c OUT=Tests/Unit/test_lse_inline.elf
//        (Makefile's cross target adds -march=armv8.1-a+lse via CFLAGS)
// Run:   ./bifrost-emu Tests/Unit/test_lse_inline.elf
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

// IL2CPP's Boehm GC lock: SWPAB acquire, 64-bit STLR release. A release
// written twice by the host reopened a lock another thread had just taken.
#define LOCK_THREADS 4
#define LOCK_ITERS 2000000
static volatile uint64_t lock_word;
static volatile uint64_t locked_count;

// CASP family: one atomic access of a register pair (Rs at the lower
// address); Rs/Rs+1 always receive the old memory value. Roblox's BLAKE3
// patch check runs CASPL, which used to be undecodable.
static void caspl_x(uint64_t* mem, uint64_t s[2], uint64_t t0, uint64_t t1) {
    register uint64_t s0 __asm__("x4") = s[0], s1 __asm__("x5") = s[1];
    register uint64_t n0 __asm__("x6") = t0, n1 __asm__("x7") = t1;
    __asm__ volatile("caspl x4, x5, x6, x7, [%2]"
                     : "+r"(s0), "+r"(s1) : "r"(mem), "r"(n0), "r"(n1) : "memory");
    s[0] = s0; s[1] = s1;
}
static void casp_x(uint64_t* mem, uint64_t s[2], uint64_t t0, uint64_t t1) {
    register uint64_t s0 __asm__("x4") = s[0], s1 __asm__("x5") = s[1];
    register uint64_t n0 __asm__("x6") = t0, n1 __asm__("x7") = t1;
    __asm__ volatile("casp x4, x5, x6, x7, [%2]"
                     : "+r"(s0), "+r"(s1) : "r"(mem), "r"(n0), "r"(n1) : "memory");
    s[0] = s0; s[1] = s1;
}
static void caspa_w(uint32_t* mem, uint64_t s[2], uint64_t t0, uint64_t t1) {
    register uint64_t s0 __asm__("x4") = s[0], s1 __asm__("x5") = s[1];
    register uint64_t n0 __asm__("x6") = t0, n1 __asm__("x7") = t1;
    __asm__ volatile("caspa w4, w5, w6, w7, [%2]"
                     : "+r"(s0), "+r"(s1) : "r"(mem), "r"(n0), "r"(n1) : "memory");
    s[0] = s0; s[1] = s1;
}

#define CASP_THREADS 4
#define CASP_ITERS 100000
static _Alignas(16) uint64_t casp_counter[2];
static void* casp_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < CASP_ITERS; i++) {
        uint64_t s[2] = {casp_counter[0], casp_counter[1]};
        for (;;) {
            const uint64_t want0 = s[0], want1 = s[1];
            register uint64_t s0 __asm__("x4") = want0, s1 __asm__("x5") = want1;
            register uint64_t n0 __asm__("x6") = want0 + 1, n1 __asm__("x7") = want1 + 1;
            __asm__ volatile("caspal x4, x5, x6, x7, [%2]"
                             : "+r"(s0), "+r"(s1) : "r"(casp_counter), "r"(n0), "r"(n1)
                             : "memory");
            if (s0 == want0 && s1 == want1) break;
            s[0] = s0; s[1] = s1;
        }
    }
    return NULL;
}

static void* lock_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < LOCK_ITERS; i++) {
        uint32_t old;
        do {
            __asm__ volatile("swpab %w1, %w0, [%2]"
                             : "=&r"(old) : "r"(1u), "r"(&lock_word) : "memory");
        } while (old);
        locked_count = locked_count + 1;
        __asm__ volatile("stlr xzr, [%0]" :: "r"(&lock_word) : "memory");
    }
    return NULL;
}

int main(void) {
    int failures = 0;

    // A retry loop writes Rs in a pin; the CPU slot still has the earlier 5.
    // Using the stale expected value would skip the store but report 41 as
    // the old value, fooling the following comparison into accepting it.
    {
        uint64_t val = 41, old;
        __asm__ volatile(
            "mov x1, #5\n"
            "b 1f\n"
            "1: ldr x0, [%1]\n"
            "add x4, x0, #1\n"
            "mov x1, x0\n"
            "casal x1, x4, [%1]\n"
            "cmp x1, x0\n"
            "b.ne 1b\n"
            "mov %0, x1"
            : "=&r"(old) : "r"(&val) : "x0", "x1", "x4", "cc", "memory");
        if (old != 41 || val != 42) {
            printf("CASAL retry: old=%llu val=%llu FAIL\n",
                   (unsigned long long)old, (unsigned long long)val);
            failures++;
        }
        val = 0;
        __asm__ volatile("cas xzr, %1, [%0]" : : "r"(&val), "r"(old) : "memory");
        if (val != 41) {
            printf("CAS XZR: val=%llu FAIL\n", (unsigned long long)val);
            failures++;
        }
    }

    {
        pthread_t t[LOCK_THREADS];
        for (int i = 0; i < LOCK_THREADS; i++) pthread_create(&t[i], NULL, lock_worker, NULL);
        for (int i = 0; i < LOCK_THREADS; i++) pthread_join(t[i], NULL);
        uint64_t expected = (uint64_t)LOCK_THREADS * LOCK_ITERS;
        if (locked_count != expected) {
            printf("SWPAB lock/STLR unlock: %llu (exp %llu) FAIL\n",
                   (unsigned long long)locked_count, (unsigned long long)expected);
            failures++;
        } else {
            printf("SWPAB lock/STLR unlock: %llu OK\n", (unsigned long long)expected);
        }
    }

    // Chromium's renderer uses LDSETH for 16-bit flags. Check the complete
    // X result, a dirty upper operand, and both neighboring halfwords.
#define CHECK_HALFWORD(op, initial, operand, expected) do { \
        uint16_t words[] = {0x1234, (initial), 0xabcd}; \
        uint64_t old = UINT64_MAX, source = UINT64_C(0xdeadbeef98760000) | (operand); \
        __asm__ volatile(".arch_extension lse\n\t" #op " %w1, %w0, [%2]" \
                : "=&r"(old) : "r"(source), "r"(&words[1]) : "memory"); \
        if (old != (initial) || words[1] != (expected) || \
                words[0] != 0x1234 || words[2] != 0xabcd) { \
            printf(#op ": old=0x%llx memory=%04x:%04x:%04x FAIL\n", \
                    (unsigned long long)old, words[0], words[1], words[2]); \
            failures++; \
        } \
    } while (0)
    CHECK_HALFWORD(ldseth, 4, 2, 6);
    CHECK_HALFWORD(ldclrh, 0xff81, 0x0081, 0xff00);
    CHECK_HALFWORD(ldeorh, 0x81f0, 0x00ff, 0x810f);
    CHECK_HALFWORD(ldaddh, 0xfffe, 3, 1);
    CHECK_HALFWORD(swph, 0x8001, 0x7f23, 0x7f23);
#undef CHECK_HALFWORD

    // ── CAS (compare-and-swap) ──
    {
        uint64_t val = 42;
        uint64_t expected = 42, desired = 99;
        uint64_t old;
        __asm__ volatile ("cas %0, %1, [%2]"
                          : "+r"(expected) : "r"(desired), "r"(&val) : "memory");
        old = expected;
        if (val != 99 || old != 42) {
            printf("CAS: val=%llu old=%llu (exp val=99 old=42) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("CAS: val=99 old=42 OK\n");
        }
    }

    // ── LDADD (load-add, returns old value) ──
    {
        uint64_t val = 10;
        uint64_t old = 0;
        __asm__ volatile ("ldadd %1, %0, [%2]"
                          : "=r"(old) : "r"((uint64_t)5), "r"(&val) : "memory");
        if (val != 15 || old != 10) {
            printf("LDADD: val=%llu old=%llu (exp val=15 old=10) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("LDADD: val=15 old=10 OK\n");
        }
    }

    // ── STADD (store-add, no return value) ──
    {
        uint64_t val = 100;
        __asm__ volatile ("stadd %0, [%1]"
                          :: "r"((uint64_t)7), "r"(&val) : "memory");
        if (val != 107) {
            printf("STADD: val=%llu (exp 107) FAIL\n", (unsigned long long)val);
            failures++;
        } else {
            printf("STADD: val=107 OK\n");
        }
    }

    // ── LDSET (load-set, returns old, ORs in new) ──
    {
        uint64_t val = 0xF0;
        uint64_t old = 0;
        __asm__ volatile ("ldset %1, %0, [%2]"
                          : "=r"(old) : "r"((uint64_t)0x0F), "r"(&val) : "memory");
        if (val != 0xFF || old != 0xF0) {
            printf("LDSET: val=0x%llx old=0x%llx (exp val=0xff old=0xf0) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("LDSET: val=0xff old=0xf0 OK\n");
        }
    }

    // ── LDCLR (load-clear, returns old, ANDs in ~new) ──
    {
        uint64_t val = 0xFF;
        uint64_t old = 0;
        __asm__ volatile ("ldclr %1, %0, [%2]"
                          : "=r"(old) : "r"((uint64_t)0x0F), "r"(&val) : "memory");
        if (val != 0xF0 || old != 0xFF) {
            printf("LDCLR: val=0x%llx old=0x%llx (exp val=0xf0 old=0xff) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("LDCLR: val=0xf0 old=0xff OK\n");
        }
    }

    // ── LDEOR (load-eor, returns old, XORs in new) ──
    {
        uint64_t val = 0xAA;
        uint64_t old = 0;
        __asm__ volatile ("ldeor %1, %0, [%2]"
                          : "=r"(old) : "r"((uint64_t)0xFF), "r"(&val) : "memory");
        if (val != 0x55 || old != 0xAA) {
            printf("LDEOR: val=0x%llx old=0x%llx (exp val=0x55 old=0xaa) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("LDEOR: val=0x55 old=0xaa OK\n");
        }
    }

    // ── SWP (swap, returns old) ──
    {
        uint64_t val = 77;
        uint64_t old = 0;
        __asm__ volatile ("swp %1, %0, [%2]"
                          : "=r"(old) : "r"((uint64_t)88), "r"(&val) : "memory");
        if (val != 88 || old != 77) {
            printf("SWP: val=%llu old=%llu (exp val=88 old=77) FAIL\n",
                   (unsigned long long)val, (unsigned long long)old);
            failures++;
        } else {
            printf("SWP: val=88 old=77 OK\n");
        }
    }

    // ── 32-bit variants ──
    {
        uint32_t val = 10;
        uint32_t old = 0;
        __asm__ volatile ("ldadd %w1, %w0, [%2]"
                          : "=r"(old) : "r"((uint32_t)5), "r"(&val) : "memory");
        if (val != 15 || old != 10) {
            printf("LDADD(32): val=%u old=%u (exp val=15 old=10) FAIL\n", val, old);
            failures++;
        } else {
            printf("LDADD(32): val=15 old=10 OK\n");
        }
    }

    // ── CASP family ──
    {
        _Alignas(16) uint64_t mem[2] = {1, 2};
        uint64_t s[2] = {1, 2};
        caspl_x(mem, s, 3, 4);  // match: stores, returns the old pair
        int ok = mem[0] == 3 && mem[1] == 4 && s[0] == 1 && s[1] == 2;
        uint64_t miss[2] = {1, 2};
        casp_x(mem, miss, 7, 8);  // mismatch: memory kept, old pair returned
        ok = ok && mem[0] == 3 && mem[1] == 4 && miss[0] == 3 && miss[1] == 4;
        _Alignas(8) uint32_t wmem[2] = {0x11, 0x22};
        uint64_t ws[2] = {0xdead000000000011ULL, 0xbeef000000000022ULL};
        caspa_w(wmem, ws, 0x33, 0x44);  // compares the low words only
        ok = ok && wmem[0] == 0x33 && wmem[1] == 0x44 && ws[0] == 0x11 && ws[1] == 0x22;
        pthread_t threads[CASP_THREADS];
        for (int i = 0; i < CASP_THREADS; i++) pthread_create(&threads[i], NULL, casp_worker, NULL);
        for (int i = 0; i < CASP_THREADS; i++) pthread_join(threads[i], NULL);
        const uint64_t want = (uint64_t)CASP_THREADS * CASP_ITERS;
        ok = ok && casp_counter[0] == want && casp_counter[1] == want;
        if (!ok) {
            printf("CASP: mem=%llx:%llx miss=%llx:%llx w=%x:%x ws=%llx:%llx counter=%llu:%llu FAIL\n",
                   (unsigned long long)mem[0], (unsigned long long)mem[1],
                   (unsigned long long)miss[0], (unsigned long long)miss[1], wmem[0], wmem[1],
                   (unsigned long long)ws[0], (unsigned long long)ws[1],
                   (unsigned long long)casp_counter[0], (unsigned long long)casp_counter[1]);
            failures++;
        } else {
            printf("CASP/CASPA/CASPL/CASPAL: OK\n");
        }
    }

    if (failures == 0) {
        printf("test_lse_inline: ALL PASS\n");
        return 0;
    } else {
        printf("test_lse_inline: %d FAILURES\n", failures);
        return 1;
    }
}
