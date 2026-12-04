/* FCVTNU/PU/MU/AU/ZU from S and D into W and X: ties, negatives, NaN,
 * saturation, signed zero and random bit patterns, in a hot loop. The oracle
 * works on the input's bits with integer arithmetic only.
 */
#include <stdint.h>
#include <stdio.h>

enum { MODE_N, MODE_P, MODE_M, MODE_A, MODE_Z };

/* The expected result for the IEEE value `bits` (frac_bits = 23 or 52). */
static uint64_t expect(uint64_t bits, int frac_bits, int mode, int dest_bits) {
    const int exp_bits = frac_bits == 23 ? 8 : 11, bias = (1 << (exp_bits - 1)) - 1;
    const int negative = (bits >> (frac_bits + exp_bits)) & 1;
    const int field = (bits >> frac_bits) & ((1 << exp_bits) - 1);
    const uint64_t frac = bits & ((1ull << frac_bits) - 1);
    const uint64_t max = dest_bits == 64 ? ~0ull : 0xffffffffull;
    if (field == (1 << exp_bits) - 1) return frac || negative ? 0 : max;
    const uint64_t mantissa = field ? frac | (1ull << frac_bits) : frac;
    const int shift = frac_bits - ((field ? field : 1) - bias); /* |v| = mantissa >> shift */
    uint64_t whole;
    int rest = 0; /* the part below the point: 0 none, 1 under half, 2 half, 3 over half */
    if (shift <= 0) {
        if (frac_bits - shift >= 64) return negative ? 0 : max;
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
    if (negative) return 0; /* every negative value is zero or saturates to it */
    return whole > max ? max : whole;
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

struct Form { const char *name; uint64_t (*fn)(uint64_t); int frac_bits, mode, dest_bits; };
#define FORMS(insn, mode) \
    {#insn " w,s", insn##_ws, 23, mode, 32}, {#insn " x,s", insn##_xs, 23, mode, 64}, \
    {#insn " w,d", insn##_wd, 52, mode, 32}, {#insn " x,d", insn##_xd, 52, mode, 64}
static const struct Form forms[] = {
    FORMS(fcvtnu, MODE_N), FORMS(fcvtpu, MODE_P), FORMS(fcvtmu, MODE_M),
    FORMS(fcvtau, MODE_A), FORMS(fcvtzu, MODE_Z),
};

static const double specials[] = {
    0.0, 0.25, 0.5, 0.75, 1.0, 1.5, 2.5, 3.5, 1e-40, 4294967294.5, 4294967295.0, 4294967295.5, 4294967296.0,
    4503599627370495.5, 9223372036854775808.0, 18446744073709549568.0, 18446744073709551616.0, 1e30,
    1.0 / 0.0, 0.0 / 0.0,
};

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
            const uint64_t got = form->fn(bits), want = expect(bits, form->frac_bits, form->mode, form->dest_bits);
            ++cases;
            if (got != want && ++fails <= 10)
                printf("FAIL %s bits=%016llx got=%llx want=%llx\n", form->name, (unsigned long long)bits,
                       (unsigned long long)got, (unsigned long long)want);
        }
    }
    if (fails) { printf("jit_fcvt_unsigned: %u of %u FAILED\n", fails, cases); return 1; }
    printf("jit_fcvt_unsigned: %u cases, ALL PASS\n", cases);
    return 0;
}
