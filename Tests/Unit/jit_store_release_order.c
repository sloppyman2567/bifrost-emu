// jit_store_release_order.c — a load-acquire after a store-release in program order.
// Arm orders the two (aarch64.cat, bob: [W & L]; po; [R & A]), so when two CPUs each store to their own cell with STLR and
// then read the other's with LDAR, at least one sees the other's store. x86 lets a load pass an earlier store, so the JIT
// needs a locked instruction between them. Every width, with the cells in different buckets of the exclusive monitor.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>

enum { ROUNDS = 20000 };
static struct { _Alignas(256) volatile uint64_t value; } cell[2], turn[2];
static uint8_t missed[2][ROUNDS];

// Both CPUs start each round together. The values alternate, so a cell needs no reset.
#define ROUNDS_OF(name, stlr, ldar, r) static void name(int me) { \
    for (int i = 0; i < ROUNDS; ++i) { \
        const uint64_t now = 1 + (i & 1); uint64_t got; \
        __atomic_store_n(&turn[me].value, i + 1, __ATOMIC_SEQ_CST); \
        __asm__ volatile("dmb ish" ::: "memory"); \
        for (int spins = 0; __atomic_load_n(&turn[!me].value, __ATOMIC_ACQUIRE) < (uint64_t)i + 1; ++spins) \
            if (spins > 2000) sched_yield(); \
        __asm__ volatile(stlr " %" r "1, [%2]\n " ldar " %" r "0, [%3]" : "=&r"(got) \
                         : "r"(now), "r"(&cell[me].value), "r"(&cell[!me].value) : "memory"); \
        missed[me][i] = got != now; \
    } }
ROUNDS_OF(rounds_b, "stlrb", "ldarb", "w")
ROUNDS_OF(rounds_h, "stlrh", "ldarh", "w")
ROUNDS_OF(rounds_w, "stlr", "ldar", "w")
ROUNDS_OF(rounds_x, "stlr", "ldar", "x")
static void (*const forms[])(int) = {rounds_b, rounds_h, rounds_w, rounds_x};

static void* other_cpu(void* form) { forms[(intptr_t)form](1); return 0; }

int main(void) {
    int fails = 0;
    for (intptr_t f = 0; f < 4; ++f) {
        cell[0].value = cell[1].value = turn[0].value = turn[1].value = 0;
        pthread_t t;
        pthread_create(&t, 0, other_cpu, (void*)f);
        forms[f](0);
        pthread_join(t, 0);
        int both = 0;
        for (int i = 0; i < ROUNDS; ++i) both += missed[0][i] & missed[1][i];
        if (both) { ++fails; printf("NG %d-byte form: both CPUs missed the other's store in %d of %d rounds\n", 1 << f, both, ROUNDS); }
    }
    printf("jit_store_release_order: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails != 0;
}
