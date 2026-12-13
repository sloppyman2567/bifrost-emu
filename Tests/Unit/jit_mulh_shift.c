// Keep both inputs and NZCV live across MULH and variable shifts. Exercise
// equal sources, in-place destinations, count aliases and upper W bits.
#include <stdint.h>
#include <stdio.h>

typedef uint64_t U;

// Avoid using a 128-bit multiply that compiles to the instruction under test.
static __attribute__((noinline)) U high(U a, U b) {
    U lo = 0, hi = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if (!(b & (UINT64_C(1) << i))) continue;
        U next = lo + (a << i);
        hi += (next < lo);
        if (i) hi += a >> (64 - i);
        lo = next;
    }
    return hi;
}

static int check(U a, U b) {
    U u, s, square, selected, w, x, y;
    __asm__ volatile(
        "cmp %7, %8\n"
        "umulh %0, %7, %8\n"
        "smulh %1, %8, %7\n"
        "mov %2, %7\n"
        "umulh %2, %2, %2\n"
        "mov %4, %8\n"
        "lsr %w4, %w7, %w4\n"
        "mov %5, %7\n"
        "lsl %5, %5, %8\n"
        "mov %6, %8\n"
        "asr %6, %6, %6\n"
        "csel %3, %7, %8, lo"
        : "=&r"(u), "=&r"(s), "=&r"(square), "=&r"(selected),
          "=&r"(w), "=&r"(x), "=&r"(y)
        : "r"(a), "r"(b) : "cc");
    U h = high(a, b);
    U sh = h - (a >> 63 ? b : 0) - (b >> 63 ? a : 0);
    return u == h && s == sh && square == high(a, a) &&
           selected == (a < b ? a : b) && w == ((uint32_t)a >> (b & 31)) &&
           x == (a << (b & 63)) && y == (U)((int64_t)b >> (b & 63));
}

int main(void) {
    U edge[] = {0, 1, UINT32_MAX, UINT64_MAX, UINT64_C(1) << 63, INT64_MAX};
    for (unsigned i = 0; i < sizeof(edge)/sizeof(*edge); ++i)
        for (unsigned j = 0; j < sizeof(edge)/sizeof(*edge); ++j)
            if (!check(edge[i], edge[j])) return 1;
    U a = 0x735a;
    for (U i = 0; i < 8192; ++i) {
        a ^= a << 13; a ^= a >> 7; a ^= a << 17;
        if (!check(a, (~a & ~UINT64_C(255)) | (i & 255))) {
            printf("FAIL iteration %lu\n", (unsigned long)i);
            return 1;
        }
    }
    puts("jit_mulh_shift: PASS");
    return 0;
}
