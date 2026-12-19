// A loop whose early-out is an fcmp and a conditional branch, for every ARM condition and every outcome (greater,
// equal, less, unordered, +-0, infinities, subnormals), in single and double precision.
//
// The branch leaves the loop, so the loop stays one block and the branch becomes a mid-block exit: the compare then
// leaves SUB-convention host flags instead of the raw ucomis flags it fuses with a block-ending branch. Twenty-six nops
// before the loop make the block that starts at the function run into the loop and stop inside it (at the cap or the branch),
// so the loop head is translated where another block already starts (the split-point loop merge).
// Each run checks the index at which the loop left and the exact NZCV at the exit (mrs right after the target).
// The expected outcome comes from an integer model of the bit patterns, not from a C comparison, which the compiler
// would turn into an fcmp.
#include <stdint.h>
#include <stdio.h>

enum { GT, EQ, LT, UN };
static const uint32_t NZCV_OF[4] = {0x2, 0x6, 0x8, 0x3};  // N=8 Z=4 C=2 V=1

static int cond_holds(int cc, uint32_t f) {
    const int n = !!(f & 8), z = !!(f & 4), c = !!(f & 2), v = !!(f & 1);
    switch (cc) {
        case 0: return z;             case 1: return !z;
        case 2: return c;             case 3: return !c;
        case 4: return n;             case 5: return !n;
        case 6: return v;             case 7: return !v;
        case 8: return c && !z;       case 9: return !c || z;
        case 10: return n == v;       case 11: return n != v;
        case 12: return !z && n == v; default: return z || n != v;
    }
}

static int classify(uint64_t x, uint64_t y, int dbl) {
    const uint64_t sign = dbl ? 1ULL << 63 : 1ULL << 31;
    const uint64_t expm = dbl ? 0x7FF0000000000000ULL : 0x7F800000ULL;
    const uint64_t frac = dbl ? 0x000FFFFFFFFFFFFFULL : 0x007FFFFFULL;
    const uint64_t all = dbl ? ~0ULL : 0xFFFFFFFFULL;
    if (((x & expm) == expm && (x & frac)) || ((y & expm) == expm && (y & frac))) return UN;
    if (((x | y) & ~sign) == 0) return EQ;
    const uint64_t kx = (x & sign) ? (~x & all) : (x | sign);
    const uint64_t ky = (y & sign) ? (~y & all) : (y | sign);
    return kx == ky ? EQ : kx > ky ? GT : LT;
}

#define NOPS10 "nop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\t"
#define NOPS6 "nop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\t"

// x0 = pairs left, x1 = first operand stream, x2 = second, x3 counts the iterations that did not leave.
// Returns the count; *nzcv gets the flags at the exit (0xFF when the loop ran out).
#define LOOP(NAME, CC, R, LDR, STEP)                                                                  \
    static __attribute__((noinline)) uint64_t NAME(const void* a, const void* b, uint64_t n,          \
                                                   uint32_t* nzcv) {                                  \
        uint64_t count, flags;                                                                         \
        __asm__ volatile(NOPS10 NOPS10 NOPS6                                                         \
                         "mov x3, #0\n\t"                                                             \
                         "cbz %2, 3f\n"                                                               \
                         "1:\n\t"                                                                     \
                         LDR " " R "0, [%3], #" STEP "\n\t"                                           \
                         LDR " " R "1, [%4], #" STEP "\n\t"                                           \
                         "fcmp " R "0, " R "1\n\t"                                                     \
                         "b." #CC " 2f\n\t"                                                           \
                         "add x3, x3, #1\n\t"                                                         \
                         "subs %2, %2, #1\n\t"                                                        \
                         "b.ne 1b\n"                                                                  \
                         "3:\n\t"                                                                     \
                         "mov %1, #0xFF\n\t"                                                          \
                         "b 4f\n"                                                                     \
                         "2:\n\t"                                                                     \
                         "mrs %1, nzcv\n\t"                                                           \
                         "lsr %1, %1, #28\n"                                                          \
                         "4:\n\t"                                                                     \
                         "mov %0, x3\n"                                                               \
                         : "=r"(count), "=&r"(flags), "+r"(n), "+r"(a), "+r"(b)                       \
                         :                                                                            \
                         : "x3", "v0", "v1", "cc", "memory");                                         \
        *nzcv = (uint32_t)flags;                                                                       \
        return count;                                                                                 \
    }

#define CONDS(X)                                                                                       \
    X(eq, 0) X(ne, 1) X(cs, 2) X(cc, 3) X(mi, 4) X(pl, 5) X(vs, 6) X(vc, 7)                            \
    X(hi, 8) X(ls, 9) X(ge, 10) X(lt, 11) X(gt, 12) X(le, 13)
#define DEF(CC, N) LOOP(loop_s_##CC, CC, "s", "ldr", "4") LOOP(loop_d_##CC, CC, "d", "ldr", "8")
CONDS(DEF)
typedef uint64_t (*loop_fn)(const void*, const void*, uint64_t, uint32_t*);
#define ROW_S(CC, N) loop_s_##CC,
#define ROW_D(CC, N) loop_d_##CC,
static const loop_fn LOOPS_S[14] = {CONDS(ROW_S)};
static const loop_fn LOOPS_D[14] = {CONDS(ROW_D)};

// Operand pairs: every outcome, both zero signs, infinities, a quiet and a signalling NaN, subnormals.
static const uint32_t SX[] = {0x3F800000, 0x40000000, 0x3F800000, 0x7FC00000, 0x00000000, 0x80000000, 0x7F800000,
                              0xFF800000, 0x00000001, 0x80000001, 0x7F800001, 0xC0000000, 0x3F800000};
static const uint32_t SY[] = {0x40000000, 0x3F800000, 0x3F800000, 0x3F800000, 0x80000000, 0x00000000, 0x7F800000,
                              0x7F800000, 0x00000002, 0x00000001, 0x00000000, 0xC0400000, 0x7FC00000};
static const uint64_t DX[] = {0x3FF0000000000000, 0x4000000000000000, 0x3FF0000000000000, 0x7FF8000000000000,
                              0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
                              0x0000000000000001, 0x8000000000000001, 0x7FF0000000000001, 0xC000000000000000,
                              0x3FF0000000000000};
static const uint64_t DY[] = {0x4000000000000000, 0x3FF0000000000000, 0x3FF0000000000000, 0x3FF0000000000000,
                              0x8000000000000000, 0x0000000000000000, 0x7FF0000000000000, 0x7FF0000000000000,
                              0x0000000000000002, 0x0000000000000001, 0x0000000000000000, 0xC008000000000000,
                              0x7FF8000000000000};
#define NPAIRS (sizeof SX / sizeof SX[0])

int main(void) {
    int fails = 0, runs = 0;
    for (int dbl = 0; dbl < 2; dbl++) {
        for (int cc = 0; cc < 14; cc++) {
            // Repeat so the loop is translated, chained and run warm, from every start offset.
            for (int rep = 0; rep < 3; rep++) {
                for (unsigned start = 0; start < NPAIRS; start++) {
                    unsigned want_count = NPAIRS - start;
                    uint32_t want_nzcv = 0xFF;
                    for (unsigned i = start; i < NPAIRS; i++) {
                        const int k = dbl ? classify(DX[i], DY[i], 1) : classify(SX[i], SY[i], 0);
                        if (cond_holds(cc, NZCV_OF[k])) { want_count = i - start; want_nzcv = NZCV_OF[k]; break; }
                    }
                    uint32_t nzcv = 0;
                    const uint64_t got = dbl ? LOOPS_D[cc](&DX[start], &DY[start], NPAIRS - start, &nzcv)
                                             : LOOPS_S[cc](&SX[start], &SY[start], NPAIRS - start, &nzcv);
                    runs++;
                    if (got != want_count || nzcv != want_nzcv) {
                        if (fails < 20)
                            printf("FAIL %s cond %d start %u: left after %llu (want %u), nzcv %#x (want %#x)\n",
                                   dbl ? "d" : "s", cc, start, (unsigned long long)got, want_count, nzcv, want_nzcv);
                        fails++;
                    }
                }
            }
        }
    }
    if (fails) {
        printf("fcmp_loop_exit: %d of %d runs FAILED\n", fails, runs);
        return 1;
    }
    printf("fcmp_loop_exit: %d runs, PASS\n", runs);
    return 0;
}
