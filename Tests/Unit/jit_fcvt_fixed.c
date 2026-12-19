/* FCVTZU/FCVTZS with fraction bits (W and X from S and D) and into a SIMD register (scalar S and D, with and
 * without fraction bits): scaled values around 2^31, 2^32, 2^63 and 2^64, negatives, NaN, infinity, subnormals
 * and random bit patterns, in a hot loop. The oracle works on the input's bits with integer arithmetic only.
 * A 32-bit unsigned result for a scaled input in [2^63, 2^64) must be 0xffffffff, not 0.
 */
#include <stdint.h>
#include <stdio.h>

/* The expected result for the IEEE value `bits` (frac_bits = 23 or 52) scaled by 2^fbits. */
static uint64_t expect(uint64_t bits, int frac_bits, int fbits, int dest_bits, int is_signed) {
    const int exp_bits = frac_bits == 23 ? 8 : 11, bias = (1 << (exp_bits - 1)) - 1;
    const int negative = (bits >> (frac_bits + exp_bits)) & 1;
    const int field = (bits >> frac_bits) & ((1 << exp_bits) - 1);
    const uint64_t frac = bits & ((1ull << frac_bits) - 1);
    const uint64_t mask = dest_bits == 64 ? ~0ull : 0xffffffffull;
    const uint64_t limit = 1ull << (dest_bits - 1);
    if (field == (1 << exp_bits) - 1 && frac) return 0; /* NaN */
    int big = field == (1 << exp_bits) - 1;             /* infinity, or too large for 64 bits */
    uint64_t whole = 0;
    if (!big) {
        const uint64_t mantissa = field ? frac | (1ull << frac_bits) : frac;
        const int shift = frac_bits - ((field ? field : 1) - bias) - fbits; /* |v * 2^fbits| = mantissa >> shift */
        if (shift <= 0) {
            if (frac_bits - shift >= 64) big = 1;
            else whole = mantissa << -shift;
        } else if (shift <= 63) {
            whole = mantissa >> shift;
        }
    }
    if (!is_signed) return negative ? 0 : (big || whole > mask) ? mask : whole;
    if (negative) return (big || whole >= limit) ? limit : (0 - whole) & mask;
    return (big || whole >= limit) ? limit - 1 : whole;
}

#define SLOAD "fmov s0, %w1"
#define DLOAD "fmov d0, %1"
#define SSTORE "fmov %w0, s1"
#define DSTORE "fmov %0, d1"

/* Into a general register. */
#define GPR(insn, dst, src, fb, load) \
    static uint64_t insn##_##dst##src##_##fb(uint64_t bits) { \
        uint64_t out; \
        __asm__ volatile(load "\n" #insn " " #dst "1, " #src "0, #" #fb "\n mov %0, x1" \
                         : "=r"(out) : "r"(bits) : "v0", "x1"); \
        return out; \
    }
/* Into a SIMD register that held all ones, with fraction bits and without (fb 0). */
#define SIMD(insn, reg, fb, load, store) \
    static uint64_t insn##_##reg##reg##_##fb(uint64_t bits) { \
        uint64_t out; \
        __asm__ volatile("movi v1.2d, #0xffffffffffffffff\n" load "\n" #insn " " #reg "1, " #reg "0, #" #fb "\n" store \
                         : "=r"(out) : "r"(bits) : "v0", "v1"); \
        return out; \
    }
#define SIMD0(insn, reg, load, store) \
    static uint64_t insn##_##reg##reg##_0(uint64_t bits) { \
        uint64_t out; \
        __asm__ volatile("movi v1.2d, #0xffffffffffffffff\n" load "\n" #insn " " #reg "1, " #reg "0\n" store \
                         : "=r"(out) : "r"(bits) : "v0", "v1"); \
        return out; \
    }
#define WRAPS(insn) \
    GPR(insn, w, s, 1, SLOAD) GPR(insn, w, s, 8, SLOAD) GPR(insn, w, s, 31, SLOAD) GPR(insn, w, s, 32, SLOAD) \
    GPR(insn, w, d, 1, DLOAD) GPR(insn, w, d, 8, DLOAD) GPR(insn, w, d, 31, DLOAD) GPR(insn, w, d, 32, DLOAD) \
    GPR(insn, x, s, 1, SLOAD) GPR(insn, x, s, 8, SLOAD) GPR(insn, x, s, 32, SLOAD) GPR(insn, x, s, 63, SLOAD) \
    GPR(insn, x, s, 64, SLOAD) \
    GPR(insn, x, d, 1, DLOAD) GPR(insn, x, d, 8, DLOAD) GPR(insn, x, d, 32, DLOAD) GPR(insn, x, d, 63, DLOAD) \
    GPR(insn, x, d, 64, DLOAD) \
    SIMD0(insn, s, SLOAD, SSTORE) SIMD(insn, s, 1, SLOAD, SSTORE) SIMD(insn, s, 16, SLOAD, SSTORE) \
    SIMD(insn, s, 32, SLOAD, SSTORE) \
    SIMD0(insn, d, DLOAD, DSTORE) SIMD(insn, d, 1, DLOAD, DSTORE) SIMD(insn, d, 32, DLOAD, DSTORE) \
    SIMD(insn, d, 64, DLOAD, DSTORE)
WRAPS(fcvtzu)
WRAPS(fcvtzs)

struct Form { const char *name; uint64_t (*fn)(uint64_t); int frac_bits, fbits, dest_bits, is_signed; };
#define GPR_FORM(insn, dst, src, fb, frac, dest, sgn) \
    {#insn " " #dst "," #src ",#" #fb, insn##_##dst##src##_##fb, frac, fb, dest, sgn}
#define SIMD_FORM(insn, reg, fb, frac, dest, sgn) {#insn " " #reg "," #reg ",#" #fb, insn##_##reg##reg##_##fb, frac, fb, dest, sgn}
#define FORMS(insn, sgn) \
    GPR_FORM(insn, w, s, 1, 23, 32, sgn), GPR_FORM(insn, w, s, 8, 23, 32, sgn), GPR_FORM(insn, w, s, 31, 23, 32, sgn), \
    GPR_FORM(insn, w, s, 32, 23, 32, sgn), \
    GPR_FORM(insn, w, d, 1, 52, 32, sgn), GPR_FORM(insn, w, d, 8, 52, 32, sgn), GPR_FORM(insn, w, d, 31, 52, 32, sgn), \
    GPR_FORM(insn, w, d, 32, 52, 32, sgn), \
    GPR_FORM(insn, x, s, 1, 23, 64, sgn), GPR_FORM(insn, x, s, 8, 23, 64, sgn), GPR_FORM(insn, x, s, 32, 23, 64, sgn), \
    GPR_FORM(insn, x, s, 63, 23, 64, sgn), GPR_FORM(insn, x, s, 64, 23, 64, sgn), \
    GPR_FORM(insn, x, d, 1, 52, 64, sgn), GPR_FORM(insn, x, d, 8, 52, 64, sgn), GPR_FORM(insn, x, d, 32, 52, 64, sgn), \
    GPR_FORM(insn, x, d, 63, 52, 64, sgn), GPR_FORM(insn, x, d, 64, 52, 64, sgn), \
    SIMD_FORM(insn, s, 0, 23, 32, sgn), SIMD_FORM(insn, s, 1, 23, 32, sgn), SIMD_FORM(insn, s, 16, 23, 32, sgn), \
    SIMD_FORM(insn, s, 32, 23, 32, sgn), \
    SIMD_FORM(insn, d, 0, 52, 64, sgn), SIMD_FORM(insn, d, 1, 52, 64, sgn), SIMD_FORM(insn, d, 32, 52, 64, sgn), \
    SIMD_FORM(insn, d, 64, 52, 64, sgn)
static const struct Form forms[] = { FORMS(fcvtzu, 0), FORMS(fcvtzs, 1) };

static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint64_t next(void) { return seed = seed * 6364136223846793005ull + 1442695040888963407ull; }

static unsigned cases, fails;
static void run(const struct Form *form, uint64_t bits) {
    const uint64_t got = form->fn(bits), want = expect(bits, form->frac_bits, form->fbits, form->dest_bits, form->is_signed);
    ++cases;
    if (got != want && ++fails <= 10)
        printf("FAIL %s bits=%016llx got=%llx want=%llx\n", form->name, (unsigned long long)bits,
               (unsigned long long)got, (unsigned long long)want);
}

int main(void) {
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); ++f) {
        const struct Form *form = &forms[f];
        const int exp_bits = form->frac_bits == 23 ? 8 : 11, bias = (1 << (exp_bits - 1)) - 1, top = (1 << exp_bits) - 1;
        const uint64_t frac_mask = (1ull << form->frac_bits) - 1, sign = 1ull << (form->frac_bits + exp_bits);
        /* Infinity, NaN, zero, the smallest and largest subnormal, both signs. */
        const uint64_t odd[] = {0, 1, frac_mask, (uint64_t)top << form->frac_bits,
                                ((uint64_t)top << form->frac_bits) | 1ull << (form->frac_bits - 1)};
        for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); ++i) { run(form, odd[i]); run(form, odd[i] | sign); }
        /* A scaled value from 2^28 to 2^67 with the first, the second and the last fractions, both signs. */
        for (int t = 28; t <= 67; ++t) {
            const int field = bias + t - form->fbits;
            if (field < 1 || field >= top) continue;
            const uint64_t fracs[] = {0, 1, frac_mask >> 1, frac_mask};
            for (unsigned i = 0; i < 4; ++i) {
                run(form, (uint64_t)field << form->frac_bits | fracs[i]);
                run(form, (uint64_t)field << form->frac_bits | fracs[i] | sign);
            }
        }
        /* Random sign and fraction, a scaled exponent from below 2^-3 to past 2^68; every fourth fraction is short. */
        for (unsigned i = 0; i < 2000; ++i) {
            const uint64_t r = next();
            int field = bias - form->fbits - 4 + (int)((r >> 33) % 76);
            field = field < 0 ? 0 : field > top - 1 ? top - 1 : field;
            uint64_t frac = (r >> 3) & frac_mask;
            if (!(i & 3)) frac &= ~0ull << (form->frac_bits - 1 - (int)((r >> 50) % 6));
            run(form, ((r >> 63) ? sign : 0) | (uint64_t)field << form->frac_bits | (frac & frac_mask));
        }
    }
    if (fails) { printf("jit_fcvt_fixed: %u of %u FAILED\n", fails, cases); return 1; }
    printf("jit_fcvt_fixed: ALL PASS (%u cases)\n", cases);
    return 0;
}
