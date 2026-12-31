/* FCVTN/P/M/A/Z, signed and unsigned, from S and D into W and X: ties, negatives, NaN,
 * saturation, signed zero and random bit patterns, in a hot loop. The oracle
 * works on the input's bits with integer arithmetic only. A second loop has four
 * conversions in one block, with values that fit and values that don't, and other
 * registers live across them.
 */
#include <stdint.h>
#include <stdio.h>

enum { MODE_N, MODE_P, MODE_M, MODE_A, MODE_Z };

/* The expected result for the IEEE value `bits` (frac_bits = 23 or 52). */
static uint64_t expect(uint64_t bits, int frac_bits, int mode, int dest_bits, int is_signed) {
    const int exp_bits = frac_bits == 23 ? 8 : 11, bias = (1 << (exp_bits - 1)) - 1;
    const int negative = (bits >> (frac_bits + exp_bits)) & 1;
    const int field = (bits >> frac_bits) & ((1 << exp_bits) - 1);
    const uint64_t frac = bits & ((1ull << frac_bits) - 1);
    const uint64_t all = dest_bits == 64 ? ~0ull : 0xffffffffull, max = is_signed ? all >> 1 : all;
    const uint64_t most = !negative ? max : is_signed ? max + 1 : 0; /* the largest magnitude on this side of zero */
    if (field == (1 << exp_bits) - 1) return frac ? 0 : most;
    const uint64_t mantissa = field ? frac | (1ull << frac_bits) : frac;
    const int shift = frac_bits - ((field ? field : 1) - bias); /* |v| = mantissa >> shift */
    uint64_t whole;
    int rest = 0; /* the part below the point: 0 none, 1 under half, 2 half, 3 over half */
    if (shift <= 0) {
        if (frac_bits - shift >= 64) return most;
        whole = mantissa << -shift;
    } else if (shift > 63) {
        whole = 0;
        rest = mantissa ? 1 : 0;
    } else {
        const uint64_t below = mantissa & ((1ull << shift) - 1), half = 1ull << (shift - 1);
        whole = mantissa >> shift;
        rest = !below ? 0 : below < half ? 1 : below == half ? 2 : 3;
    }
    const int up = mode == MODE_N ? rest == 3 || (rest == 2 && (whole & 1))
                 : mode == MODE_A ? rest >= 2
                 : mode == MODE_P ? rest && !negative
                 : mode == MODE_M ? rest && negative
                 : 0;
    whole += up;
    if (whole > most) whole = most;
    return negative ? -whole & all : whole;
}

#define CONVERT(insn, dest, src, load) \
    static uint64_t insn##_##dest##src(uint64_t bits) { \
        uint64_t out; \
        __asm__ volatile(load "\n" #insn " " #dest "1, " #src "0\n mov %0, x1" \
                         : "=r"(out) : "r"(bits) : "v0", "x1"); \
        return out; \
    }
#define ALL(insn) \
    CONVERT(insn, w, s, "fmov s0, %w1") CONVERT(insn, x, s, "fmov s0, %w1") \
    CONVERT(insn, w, d, "fmov d0, %1") CONVERT(insn, x, d, "fmov d0, %1")
ALL(fcvtnu) ALL(fcvtpu) ALL(fcvtmu) ALL(fcvtau) ALL(fcvtzu)
ALL(fcvtns) ALL(fcvtps) ALL(fcvtms) ALL(fcvtas) ALL(fcvtzs)

struct Form { const char *name; uint64_t (*fn)(uint64_t); int frac_bits, mode, dest_bits, is_signed; };
#define FORMS(insn, mode, is_signed) \
    {#insn " w,s", insn##_ws, 23, mode, 32, is_signed}, {#insn " x,s", insn##_xs, 23, mode, 64, is_signed}, \
    {#insn " w,d", insn##_wd, 52, mode, 32, is_signed}, {#insn " x,d", insn##_xd, 52, mode, 64, is_signed}
static const struct Form forms[] = {
    FORMS(fcvtnu, MODE_N, 0), FORMS(fcvtpu, MODE_P, 0), FORMS(fcvtmu, MODE_M, 0), FORMS(fcvtau, MODE_A, 0), FORMS(fcvtzu, MODE_Z, 0),
    FORMS(fcvtns, MODE_N, 1), FORMS(fcvtps, MODE_P, 1), FORMS(fcvtms, MODE_M, 1), FORMS(fcvtas, MODE_A, 1), FORMS(fcvtzs, MODE_Z, 1),
};

static const double specials[] = {
    0.0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.5, 3.5, 1e-40, 2147483520.0, 2147483646.5, 2147483647.0, 2147483647.5, 2147483648.0,
    2147483648.5, 2147483649.0, 2147483904.0, 9223371487098961920.0, 9223372036854774784.0, 9223373136366403584.0, 4294967294.5, 4294967295.0, 4294967295.5, 4294967296.0,
    4503599627370495.5, 9223372036854775808.0, 18446744073709549568.0, 18446744073709551616.0, 1e30,
    1.0 / 0.0, 0.0 / 0.0,
};

/* The loop's own registers and a vector stay live over conversions that take the slow way in some passes. */
static unsigned mixed_loop(void) {
    static const float in[8] = {1.75f, -3e9f, 5e9f, -2.5f, 0.0f / 0.0f, 3e10f, -2147483648.0f, 77.0f};
    unsigned wrong = 0;
    for (int round = 0; round < 2000; ++round) {
        uint64_t sum_ws = 0, sum_xs = 0, sum_wu = 0, sum_xu = 0, want[4] = {0, 0, 0, 0}, keep = 0;
        float total = 0;
        const float *p = in;
        long n = 8;
        __asm__ volatile("movi v5.2d, #0\n mov x9, #3\n"
                         "1: ldr s0, [%[p]], #4\n fcvtzs w10, s0\n fcvtzs x11, s0\n add %[ws], %[ws], x10\n"
                         "fcvtzu w12, s0\n fmov s1, #1.0\n fadd s5, s5, s1\n fcvtzu x13, s0\n add %[xs], %[xs], x11\n"
                         "add %[wu], %[wu], x12\n add %[xu], %[xu], x13\n add x9, x9, x9\n subs %[n], %[n], #1\n b.ne 1b\n"
                         "mov %[keep], x9\n fmov %w[total], s5\n"
                         : [p] "+r"(p), [n] "+r"(n), [ws] "+r"(sum_ws), [xs] "+r"(sum_xs), [wu] "+r"(sum_wu), [xu] "+r"(sum_xu),
                           [keep] "=r"(keep), [total] "=r"(*(uint32_t *)&total)
                         : : "x9", "x10", "x11", "x12", "x13", "v0", "v1", "v5", "cc", "memory");
        for (int i = 0; i < 8; ++i) {
            union { float f; uint32_t u; } c = {in[i]};
            for (int form = 0; form < 4; ++form) want[form] += expect(c.u, 23, MODE_Z, form & 1 ? 64 : 32, form < 2);
        }
        wrong += sum_ws != want[0] || sum_xs != want[1] || sum_wu != want[2] || sum_xu != want[3] || keep != 3 << 8 || total != 8.0f;
    }
    if (wrong) printf("FAIL mixed loop: %u of 2000 rounds\n", wrong);
    return wrong;
}

int main(void) {
    unsigned cases = 0, fails = 0;
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); ++f) {
        const struct Form *form = &forms[f];
        const int single = form->frac_bits == 23;
        uint64_t seed = 0x9e3779b97f4a7c15ull;
        for (unsigned i = 0; i < 6000; ++i) {
            uint64_t bits;
            if (i < 2 * sizeof(specials) / sizeof(specials[0])) {
                const double v = (i & 1) ? -specials[i / 2] : specials[i / 2];
                if (single) { union { float f; uint32_t u; } c = {(float)v}; bits = c.u; }
                else { union { double d; uint64_t u; } c = {v}; bits = c.u; }
            } else {
                /* Random sign and fraction, an exponent from below one half to past 2^65;
                 * every fourth one has a short fraction, so ties and integers are common. */
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                const int exp_bits = single ? 8 : 11, bias = (1 << (exp_bits - 1)) - 1;
                const uint64_t field = (uint64_t)(bias - 3 + (int)((seed >> 33) % 70));
                uint64_t frac = (seed >> 3) & ((1ull << form->frac_bits) - 1);
                if (!(i & 3)) frac &= ~0ull << (form->frac_bits - 1 - (int)((seed >> 50) % 6));
                frac &= (1ull << form->frac_bits) - 1;
                bits = ((seed >> 63) && !(i % 5) ? 1ull << (form->frac_bits + exp_bits) : 0)
                     | field << form->frac_bits | frac;
            }
            const uint64_t got = form->fn(bits), want = expect(bits, form->frac_bits, form->mode, form->dest_bits, form->is_signed);
            ++cases;
            if (got != want && ++fails <= 10)
                printf("FAIL %s bits=%016llx got=%llx want=%llx\n", form->name, (unsigned long long)bits,
                       (unsigned long long)got, (unsigned long long)want);
        }
    }
    fails += mixed_loop();
    if (fails) { printf("jit_fcvt_int: %u of %u FAILED\n", fails, cases); return 1; }
    printf("jit_fcvt_int: %u cases, ALL PASS\n", cases);
    return 0;
}
