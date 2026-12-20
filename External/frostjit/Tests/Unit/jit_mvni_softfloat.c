// jit_mvni_softfloat.c — MVNI/MOVI/ORR/BIC modified-immediate + soft-float.
//
// Regression for the AdvSIMD modified-immediate rewrite: correct MVNI
// inversion (all-ones masks), LSL amounts, MSL, ORR/BIC, and 64-bit MOVI
// (cmode=0xE,op=1) must coexist with musl soft-float (__muldf3) paths.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); failures++; } \
    else { printf("OK:   %s\n", msg); } \
} while(0)

static void test_mvni_4s_zero(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "mvni v0.4s, #0\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == 0xFFFFFFFFu && out[1] == 0xFFFFFFFFu
          && out[2] == 0xFFFFFFFFu && out[3] == 0xFFFFFFFFu,
          "mvni v.4s #0 → all-ones");
}

static void test_mvni_4s_lsl8(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "mvni v0.4s, #0, lsl #8\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    // ~ (0 << 8) = 0xFFFFFFFF still (imm8 was 0)
    CHECK(out[0] == 0xFFFFFFFFu, "mvni v.4s #0 lsl#8 → all-ones");
}

static void test_mvni_4s_imm(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "mvni v0.4s, #0xab\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == ~0xabu && out[1] == ~0xabu, "mvni v.4s #0xab");
}

static void test_movi_16b(void) {
    uint8_t out[16] = {0};
    __asm__ volatile (
        "movi v0.16b, #0xff\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    int ok = 1;
    for (int i = 0; i < 16; i++) if (out[i] != 0xff) ok = 0;
    CHECK(ok, "movi v.16b #0xff");
}

static void test_movi_2d_zero(void) {
    // cmode=0xE op=1 — must NOT invert; produces zeros
    uint64_t out[2] = {0xdeadbeefULL, 0xdeadbeefULL};
    __asm__ volatile (
        "movi v0.2d, #0\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == 0 && out[1] == 0, "movi v.2d #0 (64-bit form)");
}

static void test_movi_msl(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "movi v0.4s, #0x12, msl #8\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    // 0x12 << 8 | 0xFF = 0x12FF
    CHECK(out[0] == 0x12FFu && out[1] == 0x12FFu, "movi v.4s #0x12 msl#8");
}

static void test_mvni_msl(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "mvni v0.4s, #0, msl #8\n"
        "str q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    // ~(0 << 8 | 0xFF) = ~0xFF = 0xFFFFFF00
    CHECK(out[0] == 0xFFFFFF00u, "mvni v.4s #0 msl#8");
}

static void test_orr_bic(void) {
    uint32_t out[4] = {0};
    __asm__ volatile (
        "movi v0.4s, #0\n"
        "orr  v0.4s, #0xff\n"
        "bic  v0.4s, #0x0f\n"
        "str  q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == 0xF0u && out[1] == 0xF0u, "orr then bic v.4s");
}

// Keep a full-width sum live across two scratch users. The first
// reader uses the same temporary twice. Without the vector cache the
// immediates also borrow RCX.
static void test_live_sum(void) {
    uint64_t sum = 7, n = 8192, lane, expected = sum;
    for (uint64_t i = n; i; --i) {
        uint64_t a = expected + i, b = (a ^ i) + a;
        uint64_t c = b + expected, d = c ^ i;
        expected = (2 * (d + b) + d) ^ c;
    }
    __asm__ volatile (
        "movi v0.4s,#0\n"
        "1: add x8,%0,%1\n eor x9,x8,%1\n add x10,x9,x8\n"
        "add x11,x10,%0\n eor x12,x11,%1\n add x13,x12,x10\n"
        "orr v0.4s,#128\n bic v0.4s,#1\n add x14,x13,x13\n"
        "add %0,x14,x12\n eor %0,%0,x11\n sub %1,%1,#1\n cbnz %1,1b\n"
        "umov %2,v0.d[0]"
        : "+&r"(sum), "+&r"(n), "=r"(lane)
        :: "v0", "x8", "x9", "x10", "x11", "x12", "x13", "x14");
    CHECK(sum == expected && lane == 0x8000000080ULL, "live sum across ORR and BIC");
}

// Both the cached VEX path and the integer memory path must keep the
// comparison and its live inputs intact. The narrow EOR aliases a source.
static void test_live_flags(void) {
    for (uint64_t x = 1; x <= 3; ++x) {
        uint64_t selected, out[2];
        __asm__ volatile (
            "add x9, %[x], #7\n add x10, %[x], #13\n cmp %[x], #2\n"
            "movi v0.4s, #0x11\n movi v1.4s, #0x20\n"
            "orr v0.4s, #0x80\n bic v0.4s, #1\n eor v0.8b, v0.8b, v1.8b\n"
            "csel %[s], x9, x10, lo\n str q0, [%[out]]"
            : [s] "=&r"(selected) : [x] "r"(x), [out] "r"(out)
            : "x9", "x10", "v0", "v1", "memory", "cc");
        CHECK(selected == x + (x < 2 ? 7 : 13), "live NZCV and GPRs across vector logic");
        CHECK(out[0] == 0xb0000000b0ULL && out[1] == 0, "aliased vector logic clears high half");
    }
}

static void test_fmov_2d_imm(void) {
    // cmode=0xF op=1 FMOV (vector, immediate): 64-bit double constant.
    // imm8=0x34 → 0x4034000000000000 = 20.0, replicated to both lanes.
    // Regression: previously silently NOP'd, leaving stale v0 bytes that
    // produced NaN QRectF inputs in Qt paintEvent code.
    uint64_t out[2] = {0xdeadbeefULL, 0xdeadbeefULL};
    __asm__ volatile (
        "fmov v0.2d, #20.0\n"
        "str  q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    uint64_t exp = 0x4034000000000000ULL;
    CHECK(out[0] == exp && out[1] == exp, "fmov v.2d #20.0 → 0x4034000000000000");
}

static void test_fmov_2d_neg(void) {
    // imm8 sign bit: #-1.0 → sign set, exp 0x3ff, mantissa 0
    uint64_t out[2] = {0};
    __asm__ volatile (
        "fmov v0.2d, #-1.0\n"
        "str  q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == 0xBFF0000000000000ULL && out[1] == 0xBFF0000000000000ULL,
          "fmov v.2d #-1.0 → 0xBFF0000000000000");
}

static void test_fmov_4s_imm(void) {
    // cmode=0xF op=0 FMOV: 32-bit single constant replicated 4x.
    // imm8=0x34 → 0x41a00000 = 20.0f
    uint32_t out[4] = {0};
    __asm__ volatile (
        "fmov v0.4s, #20.0\n"
        "str  q0, [%[out]]\n"
        :: [out]"r"(out) : "v0", "memory"
    );
    CHECK(out[0] == 0x41A00000u && out[1] == 0x41A00000u
          && out[2] == 0x41A00000u && out[3] == 0x41A00000u,
          "fmov v.4s #20.0 → 0x41a00000");
}

static void test_fmov_2s_imm(void) {
    // FMOV .2S (Q=0) replicates into the low half and zeroes the high half;
    // #0.5 (imm8=0x60) takes the b=1 exponent form 0x3F000000. Repeated so
    // the JIT compiles it (it used to fall back to the interpreter).
    for (int i = 0; i < 64; i++) {
        uint32_t out[4] = {0};
        __asm__ volatile (
            "movi v0.16b, #0xab\n"
            "fmov v0.2s, #0.5\n"
            "str  q0, [%[out]]\n"
            :: [out]"r"(out) : "v0", "memory"
        );
        if (i == 63)
            CHECK(out[0] == 0x3F000000u && out[1] == 0x3F000000u
                  && out[2] == 0 && out[3] == 0,
                  "fmov v.2s #0.5 → 0x3f000000, high half zero");
    }
}

static void test_softfloat_mul(void) {
    // Force soft-float-style multiplies via volatile doubles so libc
    // printf/math paths exercise __muldf3 under the emulator.
    volatile double a = 3.141592653589793;
    volatile double b = 2.718281828459045;
    volatile double c = a * b;
    volatile double d = a * a * b * b;
    CHECK(c > 8.53 && c < 8.54, "soft-float a*b in range");
    CHECK(d > 72.8 && d < 73.0, "soft-float chained mul in range");

    // Mask idiom used by SIMD soft-float helpers: mvni → and
    uint64_t mask[2] = {0};
    __asm__ volatile (
        "mvni v1.4s, #0\n"
        "str  q1, [%[m]]\n"
        :: [m]"r"(mask) : "v1", "memory"
    );
    CHECK(mask[0] == ~0ULL && mask[1] == ~0ULL, "mvni mask for soft-float");

    volatile double e = 1.0;
    for (int i = 0; i < 64; i++) e = e * 1.01;
    CHECK(e > 1.8 && e < 2.0, "soft-float iterative mul converges");
}

int main(void) {
    printf("=== jit_mvni_softfloat ===\n");
    test_mvni_4s_zero();
    test_mvni_4s_lsl8();
    test_mvni_4s_imm();
    test_movi_16b();
    test_movi_2d_zero();
    test_movi_msl();
    test_mvni_msl();
    test_orr_bic();
    test_live_flags();
    test_live_sum();
    test_fmov_2d_imm();
    test_fmov_2d_neg();
    test_fmov_4s_imm();
    test_fmov_2s_imm();
    test_softfloat_mul();
    printf("=== Results: %d/%d checks passed, %d failures ===\n",
           checks - failures, checks, failures);
    return failures ? 1 : 0;
}
