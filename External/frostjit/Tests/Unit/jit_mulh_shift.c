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

// Check full X results, including a W shift whose count masks to zero.
// MVN must clear bits 63:32, even when it consumes its own destination.
static __attribute__((noinline)) int check_w_shift(U a, U b) {
    U l, r, inv, selected;
    __asm__ volatile(
        "cmp %4, %5\n"
        "lsl %w0, %w4, %w5\n"
        "asr %w1, %w4, %w5\n"
        "mov %2, %5\n"
        "lsl %w2, %w4, %w2\n"
        "mvn %w2, %w2\n"
        "csel %3, %4, %5, lo"
        : "=&r"(l), "=&r"(r), "=&r"(inv), "=&r"(selected)
        : "r"(a), "r"(b) : "cc");
    uint32_t shifted = (uint32_t)a << (b & 31);
    return l == shifted && r == (uint32_t)((int32_t)a >> (b & 31)) &&
           inv == (uint32_t)~shifted && selected == (a < b ? a : b);
}

// A folded count of 32 skips the host shift, not the W write. Force
// dirty high halves on every trip and read all three results as X values.
static __attribute__((noinline)) int check_masked_zero(U a) {
    U l = a, r = a, s = a, n = 16384;
    __asm__ volatile(
        "1: subs %3, %3, #1\n"
        "orr %0, %0, #0xffffffff00000000\n"
        "orr %1, %1, #0xffffffff00000000\n"
        "orr %2, %2, #0xffffffff00000000\n"
        "mov w7, #32\n"
        "lsl %w0, %w0, w7\n"
        "lsr %w1, %w1, w7\n"
        "asr %w2, %w2, w7\n"
        "b.ne 1b"
        : "+&r"(l), "+&r"(r), "+&r"(s), "+&r"(n) : : "x7", "cc");
    return l == (uint32_t)a && r == (uint32_t)a && s == (uint32_t)a;
}

static int check(U a, U b) {
    // A variable shift followed by a bitfield alias must preserve the
    // carry produced by the addition.
    U index, carry;
    __asm__ volatile(
        "cmn %2, %3\n lsr %0, %2, %3\n lsl %0, %0, #2\n cset %1, cs"
        : "=&r"(index), "=r"(carry) : "r"(a), "r"(b) : "cc");
    if (index != ((a >> (b & 63)) << 2) || carry != (a + b < a)) return 0;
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
    return check_w_shift(a, b) && u == h && s == sh && square == high(a, a) &&
           selected == (a < b ? a : b) && w == ((uint32_t)a >> (b & 31)) &&
           x == (a << (b & 63)) && y == (U)((int64_t)b >> (b & 63));
}

// Keep a flag consumer after an ADD with a shifted register. The shifted
// operand is a last-use temporary, not necessarily a free host register.
static __attribute__((noinline)) int check_shift(U a, U b, unsigned shift) {
    U index, sum, flags, next;
    float selected;
#define CASE(N) case (N):                                                       \
    __asm__ volatile(                                                            \
        "and %0, %5, #0x3ff\n"                                                   \
        "tst %5, #0x8000\n"                                                     \
        "add %1, %6, %0, lsl #%c9\n"                                             \
        "fcsel %s4, %s7, %s8, eq\n"                                             \
        "mrs %2, nzcv\n"                                                        \
        "cmp %1, %6\n"                                                          \
        "mrs %3, nzcv"                                                          \
        : "=&r"(index), "=&r"(sum), "=&r"(flags), "=r"(next), "=w"(selected)      \
        : "r"(a), "r"(b), "w"(1.0f), "w"(-1.0f), "i"(N) : "cc");                 \
    break
#define EIGHT(N) CASE(N); CASE(N+1); CASE(N+2); CASE(N+3); \
                 CASE(N+4); CASE(N+5); CASE(N+6); CASE(N+7)
    switch (shift) {
        EIGHT(0); EIGHT(8); EIGHT(16); EIGHT(24);
        EIGHT(32); EIGHT(40); EIGHT(48); EIGHT(56);
        default: return 0;
    }
#undef EIGHT
#undef CASE
    U expected = b + ((a & 0x3ff) << shift);
    U result = expected - b;
    U nzcv = ((result >> 63) << 31) | ((result == 0) << 30) | ((expected >= b) << 29) |
             (((expected ^ b) & (expected ^ result)) >> 63 << 28);
    return sum == expected && selected == ((a & 0x8000) ? -1.0f : 1.0f) &&
           flags == ((a & 0x8000) ? 0 : UINT64_C(1) << 30) && next == nzcv;
}

// Keep twelve other results live. A backend short on registers must
// preserve both the shift input and the compare's carry and overflow.
static __attribute__((noinline)) int pressure(U a, U b) {
    U sum, flags;
    __asm__ volatile(
        ".irp n, 3,4,5,6,7,8,9,10,11,12,13,14\n"
        "add x\\n, %2, #\\n\n.endr\n"
        "and x15, %3, #0x3ff\n"
        "cmp %2, #1\n"
        "add %0, %3, x15, lsl #6\n"
        "mrs %1, nzcv\n"
        ".irp n, 3,4,5,6,7,8,9,10,11,12,13,14\n"
        "add %0, %0, x\\n\n.endr"
        : "=&r"(sum), "=r"(flags) : "r"(a), "r"(b)
        : "cc", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
          "x11", "x12", "x13", "x14", "x15");
    return sum == b + ((b & 0x3ff) << 6) + 12 * a + 102 && flags == 0x30000000;
}

int main(void) {
    if (!check_masked_zero(0xc001d00d)) return 1;
    U edge[] = {0, 1, UINT32_MAX, UINT64_MAX, UINT64_C(1) << 63, INT64_MAX};
    for (unsigned i = 0; i < sizeof(edge)/sizeof(*edge); ++i)
        for (unsigned j = 0; j < sizeof(edge)/sizeof(*edge); ++j)
            if (!check(edge[i], edge[j])) return 1;
    volatile U left = UINT64_C(1) << 63, right = 0xf345;
    if (!pressure(left, right)) return 1;
    for (unsigned n = 0; n < 64; ++n)
        for (unsigned i = 0; i < sizeof(edge)/sizeof(*edge); ++i)
            if (!check_shift(edge[i] ^ 0x155, edge[i], n)) {
                printf("FAIL shifted ADD: shift %u, input %u\n", n, i);
                return 1;
            }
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
