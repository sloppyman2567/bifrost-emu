/*
 * jit_int_fp_conv.c — JIT native int↔FP conversion tests.
 *
 * Background (beta.3):
 *   The JIT and interpreter both had a critical bug where `scvtf s0, w0`
 *   (32-bit GPR → single-precision FP) was misdecoded as `fmov w0, s0`
 *   (FP→GPR bit copy) because the FMOV (32-bit) check used mask
 *   0xFFE0FC00 with value 0x1E200000, which also matches SCVTF
 *   (0x1E220000) and UCVTF (0x1E230000). The 64-bit FMOV check had a
 *   `(op & (1u << 18))` guard, but the 32-bit check was missing it.
 *
 *   This broke musl's __floatscan inf/nan detection: strtod("-inf")
 *   returned -nan because the sign computation does `scvtf s1, w23`
 *   with w23=-1 and expects s1=-1.0f, but the misdecoded FMOV copied
 *   the old s0 (zero) into w23 instead.
 *
 *   Additionally, UCVTF (0x1E230000) and FCVTZU (0x1E390000) did not
 *   match their respective SCVTF/FCVTZS checks because the mask
 *   0x7F3F0000 included bit 16 (the U/S selector). The fix is to use
 *   mask 0x7F3E0000 which excludes bit 16.
 *
 *   The JIT's FP_I2F also had two bugs:
 *     1. Always used 64-bit CVTSI2SD/SS (didn't handle 32-bit GPR source)
 *     2. Used 0x43E0000000000000 (double 2^63) even for single-precision
 *        unsigned path (should be 0x5F000000)
 *
 * This test exercises all 8 variants of int↔FP conversion:
 *   SCVTF/UCVTF × (32-bit/64-bit GPR) × (single/double FP)
 *   FCVTZS/FCVTZU × (32-bit/64-bit GPR) × (single/double FP)
 *
 * The noinline fixtures use explicit AArch64 instructions for operand
 * widths, fixed scales and complete vector results.
 */
#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static int fails = 0;
#define CHECK(expr, tag) do { \
    if (expr) { printf("ok %s\n", tag); } \
    else      { printf("NG %s\n", tag); fails++; } \
} while (0)

/* ── Vector UCVTF (u32 lanes → f32), one rounding ─────────────────
 * The JIT's (float)(x>>1)*2 + (float)(x&1) rounded twice: odd inputs whose
 * half is a tie came out one ULP low (0x324500a1 gave 0x4e491402). The
 * expected bits are host round-to-nearest conversions. */
__attribute__((noinline)) void ucvtf_4s(const uint32_t in[4], uint32_t out[4]) {
    asm volatile("ld1 {v0.4s}, [%0]\n ucvtf v0.4s, v0.4s\n st1 {v0.4s}, [%1]"
                 :: "r"(in), "r"(out) : "v0", "memory");
}
__attribute__((noinline)) void ucvtf_2s(const uint32_t in[2], uint32_t out[4]) {
    asm volatile("movi v0.2d, #0xffffffffffffffff\n ld1 {v0.d}[0], [%0]\n"
                 " ucvtf v0.2s, v0.2s\n st1 {v0.4s}, [%1]"
                 :: "r"(in), "r"(out) : "v0", "memory");
}
static const uint32_t ucvtf_cases[][2] = {
    {0x324500a1, 0x4e491403}, {0x80000081, 0x4f000001}, {0x80000181, 0x4f000002},
    {0x01000001, 0x4b800000}, {0x01000003, 0x4b800002}, {0xffffffff, 0x4f800000},
    {0x7fffffc1, 0x4f000000}, {0x00ffffff, 0x4b7fffff}, {0xfffffe81, 0x4f7fffff},
    {0x40000041, 0x4e800001},
};

/* ── SCVTF/UCVTF from WZR/XZR: +0.0 with the rest of Vd cleared ──────
 * Plain and fixed-point forms. The JIT read register 31 as SP (found by
 * Scripts/Testing/sequence_fuzz.py: ucvtf d23, xzr, #30 gave 2^34). */
#define ZERO_FORM(insn) "movi v0.2d, #0xffffffffffffffff\n " insn "\n st1 {v0.2d}, [%0], #16\n"
__attribute__((noinline)) void convert_zero_register(uint64_t *out) {
    asm volatile(ZERO_FORM("scvtf s0, wzr") ZERO_FORM("scvtf d0, xzr") ZERO_FORM("ucvtf s0, xzr")
                 ZERO_FORM("ucvtf d0, wzr") ZERO_FORM("scvtf s0, xzr, #1") ZERO_FORM("ucvtf d0, xzr, #30")
                 ZERO_FORM("ucvtf s0, wzr, #15") ZERO_FORM("scvtf d0, wzr, #32")
                 : "+r"(out) :: "v0", "memory");
}

/* Full-vector stores expose stale upper lanes. Mix W/X source widths and
 * S/D destinations while the loop keeps vectors live. The W source has
 * nonzero high GPR bits and the X source cannot be narrowed. */
static __attribute__((noinline)) void convert_signed_fixed(uint64_t out[8],
                                                           uint64_t narrow, int64_t wide) {
    __asm__ volatile(
        "mov x9,#17\n"
        "1: movi v16.16b,#0xff\n movi v17.16b,#0xff\n"
        "movi v18.16b,#0xff\n movi v19.16b,#0xff\n"
        "scvtf s16,%w1,#31\n scvtf d17,%x2,#64\n"
        "scvtf s18,%x2,#63\n scvtf d19,%w1,#32\n"
        "stp q16,q17,[%0]\n stp q18,q19,[%0,#32]\n"
        "subs x9,x9,#1\n b.ne 1b"
        :: "r"(out), "r"(narrow), "r"(wide)
        : "x9", "v16", "v17", "v18", "v19", "cc", "memory");
}

/* ── SCVTF (signed int → FP) ─────────────────────────────────────── */
__attribute__((noinline)) float scvtf_w(int32_t i) {
    float f;
    asm volatile("scvtf %s0, %w1" : "=w"(f) : "r"(i));
    return f;
}
__attribute__((noinline)) double scvtf_w_d(int32_t i) {
    double d;
    asm volatile("scvtf %d0, %w1" : "=w"(d) : "r"(i));
    return d;
}
__attribute__((noinline)) float scvtf_x(int64_t i) {
    float f;
    asm volatile("scvtf %s0, %x1" : "=w"(f) : "r"(i));
    return f;
}
__attribute__((noinline)) double scvtf_x_d(int64_t i) {
    double d;
    asm volatile("scvtf %d0, %x1" : "=w"(d) : "r"(i));
    return d;
}

/* ── UCVTF (unsigned int → FP) ───────────────────────────────────── */
__attribute__((noinline)) float ucvtf_w(uint32_t i) {
    float f;
    asm volatile("ucvtf %s0, %w1" : "=w"(f) : "r"(i));
    return f;
}
__attribute__((noinline)) double ucvtf_w_d(uint32_t i) {
    double d;
    asm volatile("ucvtf %d0, %w1" : "=w"(d) : "r"(i));
    return d;
}
__attribute__((noinline)) float ucvtf_x(uint64_t i) {
    float f;
    asm volatile("ucvtf %s0, %x1" : "=w"(f) : "r"(i));
    return f;
}
__attribute__((noinline)) double ucvtf_x_d(uint64_t i) {
    double d;
    asm volatile("ucvtf %d0, %x1" : "=w"(d) : "r"(i));
    return d;
}

/* ── FCVTZS (FP → signed int, toward zero) ───────────────────────── */
__attribute__((noinline)) int32_t fcvtzs_w_s(float f) {
    int32_t i;
    asm volatile("fcvtzs %w0, %s1" : "=r"(i) : "w"(f));
    return i;
}
__attribute__((noinline)) int64_t fcvtzs_x_s(float f) {
    int64_t i;
    asm volatile("fcvtzs %x0, %s1" : "=r"(i) : "w"(f));
    return i;
}
__attribute__((noinline)) int32_t fcvtzs_w_d(double d) {
    int32_t i;
    asm volatile("fcvtzs %w0, %d1" : "=r"(i) : "w"(d));
    return i;
}
__attribute__((noinline)) int64_t fcvtzs_x_d(double d) {
    int64_t i;
    asm volatile("fcvtzs %x0, %d1" : "=r"(i) : "w"(d));
    return i;
}

/* ── FCVTZU (FP → unsigned int, toward zero) ─────────────────────── */
__attribute__((noinline)) uint32_t fcvtzu_w_s(float f) {
    uint32_t i;
    asm volatile("fcvtzu %w0, %s1" : "=r"(i) : "w"(f));
    return i;
}
__attribute__((noinline)) uint64_t fcvtzu_x_s(float f) {
    uint64_t i;
    asm volatile("fcvtzu %x0, %s1" : "=r"(i) : "w"(f));
    return i;
}
__attribute__((noinline)) uint32_t fcvtzu_w_d(double d) {
    uint32_t i;
    asm volatile("fcvtzu %w0, %d1" : "=r"(i) : "w"(d));
    return i;
}
__attribute__((noinline)) uint64_t fcvtzu_x_d(double d) {
    uint64_t i;
    asm volatile("fcvtzu %x0, %d1" : "=r"(i) : "w"(d));
    return i;
}

/* Bit-pattern helpers for exact FP comparison */
static uint32_t fbits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static uint64_t dbits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }

/* ── FCVTZS/FCVTZU with an FP destination write Vn, not Xn ──────
 * The optimizer took `fcvtzs s0, s5, #4` and `fcvtzu d0, d5` for direct
 * writes of x0. The read of x0 that follows then skipped the `mov x0`
 * before it, dead-store elimination dropped that store, and x0 kept its
 * value from block entry (here `junk`). `bits` also returns V0's low lane. */
__attribute__((noinline)) uint64_t fcvtzs_fixed_s0_keeps_x0(uint64_t junk, uint64_t x, float f, uint64_t* bits) {
    uint64_t out, v;
    (void)junk;
    asm volatile("fmov s5, %s3\n mov x0, %2\n fcvtzs s0, s5, #4\n"
                 " movk x0, #0x1234, lsl #48\n mov %0, x0\n fmov %1, d0"
                 : "=r"(out), "=r"(v) : "r"(x), "w"(f) : "x0", "v0", "v5");
    *bits = v;
    return out;
}
__attribute__((noinline)) uint64_t fcvtzu_d0_keeps_x0(uint64_t junk, uint64_t x, double d, uint64_t* bits) {
    uint64_t out, v;
    (void)junk;
    asm volatile("fmov d5, %d3\n mov x0, %2\n fcvtzu d0, d5\n"
                 " movk x0, #0x1234, lsl #48\n mov %0, x0\n fmov %1, d0"
                 : "=r"(out), "=r"(v) : "r"(x), "w"(d) : "x0", "v0", "v5");
    *bits = v;
    return out;
}

int main(void) {
    /* ── FP-destination conversions keep the same-numbered GPR ──── */
    {
        uint64_t bits = 0;
        const uint64_t x = UINT64_C(0x0000111122223333), junk = UINT64_C(0xdeadbeefcafef00d);
        const uint64_t want = UINT64_C(0x1234111122223333);
        CHECK(fcvtzs_fixed_s0_keeps_x0(junk, x, 2.5f, &bits) == want && bits == 40,
              "fcvtzs s0, s5, #4 keeps x0");
        CHECK(fcvtzu_d0_keeps_x0(junk, x, 7.75, &bits) == want && bits == 7, "fcvtzu d0, d5 keeps x0");
    }
    /* ── SCVTF (signed) ─────────────────────────────────────────── */
    CHECK(fbits(scvtf_w(-1))    == 0xBF800000ULL, "scvtf_w(-1)");
    CHECK(fbits(scvtf_w(0))     == 0x00000000ULL, "scvtf_w(0)");
    CHECK(fbits(scvtf_w(1))     == 0x3F800000ULL, "scvtf_w(1)");
    CHECK(fbits(scvtf_w(42))    == 0x42280000ULL, "scvtf_w(42)");
    CHECK(fbits(scvtf_w(-42))   == 0xC2280000ULL, "scvtf_w(-42)");
    CHECK(fbits(scvtf_w(0x7FFFFFFF)) == 0x4F000000ULL, "scvtf_w(INT32_MAX)");

    CHECK(dbits(scvtf_w_d(-1))  == 0xBFF0000000000000ULL, "scvtf_w_d(-1)");
    CHECK(dbits(scvtf_w_d(42))  == 0x4045000000000000ULL, "scvtf_w_d(42)");

    CHECK(fbits(scvtf_x(-1))    == 0xBF800000ULL, "scvtf_x(-1)");
    CHECK(fbits(scvtf_x(42))    == 0x42280000ULL, "scvtf_x(42)");

    CHECK(dbits(scvtf_x_d(-1))  == 0xBFF0000000000000ULL, "scvtf_x_d(-1)");
    CHECK(dbits(scvtf_x_d(42))  == 0x4045000000000000ULL, "scvtf_x_d(42)");

    /* ── UCVTF (unsigned) ───────────────────────────────────────── */
    CHECK(fbits(ucvtf_w(0u))         == 0x00000000ULL, "ucvtf_w(0)");
    CHECK(fbits(ucvtf_w(1u))         == 0x3F800000ULL, "ucvtf_w(1)");
    CHECK(fbits(ucvtf_w(0xFFFFFFFFu))== 0x4F800000ULL, "ucvtf_w(UINT32_MAX)");

    CHECK(dbits(ucvtf_w_d(0xFFFFFFFFu)) == 0x41EFFFFFFFE00000ULL, "ucvtf_w_d(UINT32_MAX)");

    CHECK(fbits(ucvtf_x(0xFFFFFFFFFFFFFFFFULL)) == 0x5F800000ULL, "ucvtf_x(UINT64_MAX)");

    CHECK(dbits(ucvtf_x_d(0xFFFFFFFFFFFFFFFFULL)) == 0x43F0000000000000ULL, "ucvtf_x_d(UINT64_MAX)");

    /* ── FCVTZS (FP → signed, toward zero) ─────────────────────── */
    CHECK(fcvtzs_w_s(3.14f)   == 3,  "fcvtzs_w_s(3.14)");
    CHECK(fcvtzs_w_s(-3.14f)  == -3, "fcvtzs_w_s(-3.14)");
    CHECK(fcvtzs_w_s(0.0f)    == 0,  "fcvtzs_w_s(0)");
    CHECK(fcvtzs_w_s(42.99f)  == 42, "fcvtzs_w_s(42.99)");
    CHECK(fcvtzs_w_s(-42.99f) == -42,"fcvtzs_w_s(-42.99)");

    CHECK(fcvtzs_x_s(3.14f)   == 3,  "fcvtzs_x_s(3.14)");
    CHECK(fcvtzs_x_s(-3.14f)  == -3, "fcvtzs_x_s(-3.14)");

    CHECK(fcvtzs_w_d(3.14)    == 3,  "fcvtzs_w_d(3.14)");
    CHECK(fcvtzs_w_d(-3.14)   == -3, "fcvtzs_w_d(-3.14)");

    CHECK(fcvtzs_x_d(3.14)    == 3,  "fcvtzs_x_d(3.14)");
    CHECK(fcvtzs_x_d(-3.14)   == -3, "fcvtzs_x_d(-3.14)");
    CHECK(fcvtzs_x_d(1e10)    == 10000000000LL, "fcvtzs_x_d(1e10)");

    /* ── FCVTZU (FP → unsigned, toward zero) ───────────────────── */
    CHECK(fcvtzu_w_s(3.14f)   == 3u,  "fcvtzu_w_s(3.14)");
    CHECK(fcvtzu_w_s(0.0f)    == 0u,  "fcvtzu_w_s(0)");
    CHECK(fcvtzu_w_s(42.99f)  == 42u, "fcvtzu_w_s(42.99)");

    CHECK(fcvtzu_x_s(3.14f)   == 3u,  "fcvtzu_x_s(3.14)");

    CHECK(fcvtzu_w_d(3.14)    == 3u,  "fcvtzu_w_d(3.14)");

    CHECK(fcvtzu_x_d(3.14)    == 3u,  "fcvtzu_x_d(3.14)");
    CHECK(fcvtzu_x_d(1e10)    == 10000000000ULL, "fcvtzu_x_d(1e10)");
    CHECK(fcvtzu_x_d(1e19)    == 10000000000000000000ULL, "fcvtzu_x_d(1e19)");

    /* Every case in each lane; the loop warms the block into the JIT. */
    enum { NCASES = sizeof(ucvtf_cases) / sizeof(ucvtf_cases[0]) };
    int vector_ok = 1;
    for (int repeat = 0; repeat < 64; repeat++)
        for (int c = 0; c < NCASES; c++) {
            uint32_t in[4], out[4];
            for (int lane = 0; lane < 4; lane++) in[lane] = ucvtf_cases[(c + lane) % NCASES][0];
            ucvtf_4s(in, out);
            for (int lane = 0; lane < 4; lane++)
                if (out[lane] != ucvtf_cases[(c + lane) % NCASES][1]) {
                    if (vector_ok) printf("ucvtf 4s %08x -> %08x\n", in[lane], out[lane]);
                    vector_ok = 0;
                }
            ucvtf_2s(in, out);
            for (int lane = 0; lane < 2; lane++)
                if (out[lane] != ucvtf_cases[(c + lane) % NCASES][1]) {
                    if (vector_ok) printf("ucvtf 2s %08x -> %08x\n", in[lane], out[lane]);
                    vector_ok = 0;
                }
            if (out[2] || out[3]) {  // a 64-bit vector result clears the upper half
                if (vector_ok) printf("ucvtf 2s upper %08x %08x\n", out[2], out[3]);
                vector_ok = 0;
            }
        }
    CHECK(vector_ok, "ucvtf v.4s/v.2s ties");

    {
        uint64_t zero_out[16];
        memset(zero_out, 0xa5, sizeof(zero_out));
        convert_zero_register(zero_out);
        int zero_ok = 1;
        for (int k = 0; k < 16; k++)
            if (zero_out[k]) {
                printf("cvtf from zero register, form %d half %d: %016llx\n", k / 2, k & 1,
                       (unsigned long long)zero_out[k]);
                zero_ok = 0;
            }
        CHECK(zero_ok, "scvtf/ucvtf from wzr/xzr, plain and #fbits");
    }

    {
        uint64_t out[8] = {0};
        const uint64_t want[8] = {
            UINT64_C(0xbf800000), 0, UINT64_C(0xbfe0000000000000), 0,
            UINT64_C(0xbf800000), 0, UINT64_C(0xbfe0000000000000), 0,
        };
        convert_signed_fixed(out, UINT64_C(0x1234567880000000), INT64_MIN);
        CHECK(memcmp(out, want, sizeof(out)) == 0, "scvtf signed fixed W/X -> S/D, full vector");
    }

    /* ── Summary ────────────────────────────────────────────────── */
    if (fails == 0) printf("\nALL TESTS PASSED\n");
    else            printf("\n%d TESTS FAILED\n", fails);
    return fails ? 1 : 0;
}
