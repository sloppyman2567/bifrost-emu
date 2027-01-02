// jit_memory_order.c — orders between two CPUs that Arm promises and x86 or a shortcut in the JIT could break (aarch64.cat).
// 1. A load-acquire after a store-release (bob: [W & L]; po; [R & A]): when two CPUs each store to their own cell with STLR
//    and then read the other's with LDAR, at least one sees the other's store. x86 lets a load pass an earlier store, so
//    the JIT needs a locked instruction between them. Every width, with the cells in different buckets of the monitor, and
//    with the store made by a loop that the JIT compiles as one operation (LDXR/STLXR/CBNZ, with and without an ADD).
// 2. A write after DMB ISHST, made by an LDXR/ORR/STXR/CBNZ loop whose bits are already set (bob: [W]; po; [dmb.st]; po;
//    [W]): a CPU that clears the word after it must see the store before the barrier, whether it clears with a plain store
//    or between LDAXR and STXR, whose reservation the loop's write must end.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>

enum { ROUNDS = 40960, CELLS = 512 };  // more cells than the L1 cache holds, so that stores wait
typedef struct { _Alignas(256) volatile uint64_t value; } Cell;
static Cell turn[2], data[CELLS], word[CELLS];
static uint8_t missed[2][ROUNDS];
static int fails;

static void meet(int me, uint64_t round) {
    __atomic_store_n(&turn[me].value, round, __ATOMIC_SEQ_CST);
    __asm__ volatile("dmb ish" ::: "memory");
    for (int spins = 0; __atomic_load_n(&turn[!me].value, __ATOMIC_ACQUIRE) < round; ++spins)
        if (spins > 2000) sched_yield();
    static _Thread_local uint32_t random;
    random = random * 1664525u + 1013904223u + me;
    for (uint32_t delay = random >> 29; delay; --delay) __asm__ volatile("nop");  // neither CPU is always first
}

// ── 1. STLR, then LDAR ───────────────────────────────────────────────────
// The values alternate, so a cell needs no reset.
#define RELEASE_THEN_ACQUIRE(name, stlr, ldar, r) static void name(int me) { \
    for (int i = 0; i < ROUNDS; ++i) { \
        const uint64_t now = 1 + (i & 1); uint64_t got; \
        meet(me, i + 1); \
        __asm__ volatile(stlr " %" r "1, [%2]\n " ldar " %" r "0, [%3]" : "=&r"(got) \
                         : "r"(now), "r"(&data[me].value), "r"(&data[!me].value) : "memory"); \
        missed[me][i] = got != now; \
    } }
RELEASE_THEN_ACQUIRE(release_b, "stlrb", "ldarb", "w")
RELEASE_THEN_ACQUIRE(release_h, "stlrh", "ldarh", "w")
RELEASE_THEN_ACQUIRE(release_w, "stlr", "ldar", "w")
RELEASE_THEN_ACQUIRE(release_x, "stlr", "ldar", "x")
// The loops reset the cell by themselves: they store the round's value whatever was there.
#define LOOP_THEN_ACQUIRE(name, loop) static void name(int me) { \
    for (int i = 0; i < ROUNDS; ++i) { \
        const uint64_t now = 1 + (i & 1), step = i ? (i & 1 ? 1 : -1ull) : 1; uint64_t got; \
        meet(me, i + 1); \
        __asm__ volatile("1: ldxr x9, [%2]\n" loop "cbnz w10, 1b\n ldar %0, [%3]" : "=&r"(got) \
                         : "r"(now), "r"(&data[me].value), "r"(&data[!me].value), "r"(step) : "x9", "x10", "memory"); \
        missed[me][i] = got != now; \
    } }
LOOP_THEN_ACQUIRE(release_swap, "stlxr w10, %1, [%2]\n ")
LOOP_THEN_ACQUIRE(release_add, "add x9, x9, %4\n stlxr w10, x9, [%2]\n ")

// ── 2. DMB ISHST, then a loop that sets bits ─────────────────────────────
// CPU 0 stores and sets the bits, CPU 1 clears them and reads. If the word ends up clear, the clearing write came after the
// loop's, so CPU 1 must have read the new data. The cells are used in batches, and CPU 0 resets them in between.
// The four instructions must directly follow each other, or the JIT does not compile them as one operation.
#define SET_BITS(name, ldxr, r) static void name(volatile uint64_t* d, volatile uint64_t* w) { \
    __asm__ volatile("mov x11, #1\n str x11, [%0]\n dmb ishst\n" \
                     " 1: " ldxr " " r "9, [%1]\n orr " r "9, " r "9, " r "11\n stxr w10, " r "9, [%1]\n cbnz w10, 1b" \
                     :: "r"(d), "r"(w) : "x9", "x10", "x11", "memory"); }
SET_BITS(set_w, "ldxr", "w")
SET_BITS(set_x, "ldxr", "x")
SET_BITS(set_acquire_w, "ldaxr", "w")
static uint64_t clear_plain(volatile uint64_t* d, volatile uint64_t* w) {
    uint64_t got;
    __asm__ volatile("str xzr, [%1]\n dmb ish\n ldr %0, [%2]" : "=&r"(got) : "r"(w), "r"(d) : "memory");
    return got;
}
static uint64_t clear_exclusive(volatile uint64_t* d, volatile uint64_t* w) {
    uint64_t got;
    __asm__ volatile("1: ldaxr x9, [%1]\n ldr %0, [%2]\n stxr w10, xzr, [%1]\n cbnz w10, 1b" : "=&r"(got) : "r"(w), "r"(d)
                     : "x9", "x10", "memory");
    return got;
}
#define BARRIER_THEN_BITS(name, set, clear) static void name(int me) { \
    uint64_t round = 0; \
    for (int i = 0; i < ROUNDS; ++i) { \
        const int c = i % CELLS; \
        if (!c && !me) for (int k = 0; k < CELLS; ++k) { data[k].value = 0; word[k].value = 1; } \
        if (!c) meet(me, ++round); \
        meet(me, ++round); \
        if (!me) set(&data[c].value, &word[c].value); \
        else missed[1][i] = !clear(&data[c].value, &word[c].value); \
        if (c == CELLS - 1 || i == ROUNDS - 1) { \
            meet(me, ++round); \
            if (!me) for (int k = 0; k <= c; ++k) missed[0][i - c + k] = !word[k].value; \
            meet(me, ++round); \
        } \
    } }
BARRIER_THEN_BITS(bits_w_plain, set_w, clear_plain)
BARRIER_THEN_BITS(bits_x_plain, set_x, clear_plain)
BARRIER_THEN_BITS(bits_acquire_w_plain, set_acquire_w, clear_plain)
BARRIER_THEN_BITS(bits_w_exclusive, set_w, clear_exclusive)
BARRIER_THEN_BITS(bits_x_exclusive, set_x, clear_exclusive)
BARRIER_THEN_BITS(bits_acquire_w_exclusive, set_acquire_w, clear_exclusive)

typedef struct { const char* name; void (*run)(int); } Case;
static const Case cases[] = {
    {"STLRB, LDARB", release_b}, {"STLRH, LDARH", release_h}, {"STLR, LDAR of W", release_w}, {"STLR, LDAR of X", release_x},
    {"swap loop with STLXR, LDAR", release_swap}, {"add loop with STLXR, LDAR", release_add},
    {"bits of W, plain clear", bits_w_plain}, {"bits of X, plain clear", bits_x_plain},
    {"bits of W by LDAXR, plain clear", bits_acquire_w_plain}, {"bits of W, exclusive clear", bits_w_exclusive},
    {"bits of X, exclusive clear", bits_x_exclusive}, {"bits of W by LDAXR, exclusive clear", bits_acquire_w_exclusive},
};
static void* other_cpu(void* c) { ((const Case*)c)->run(1); return 0; }

int main(void) {
    for (const Case* c = cases; c < cases + sizeof cases / sizeof *cases; ++c) {
        data[0].value = data[1].value = turn[0].value = turn[1].value = 0;
        pthread_t t;
        pthread_create(&t, 0, other_cpu, (void*)c);
        c->run(0);
        pthread_join(t, 0);
        int both = 0;
        for (int i = 0; i < ROUNDS; ++i) both += missed[0][i] & missed[1][i];
        if (both) { ++fails; printf("NG %s: order lost in %d of %d rounds\n", c->name, both, ROUNDS); }
    }
    printf("jit_memory_order: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails != 0;
}
