// jit_fcvt_fpsr.c — vector FCVT* (round to integer): lane results and FPSR
// against QEMU.
//
// The eight encodings, the three arrangements that exist (.4s, .2s, .2d), and
// FPCR.FZ clear and set, over inputs that cover the boundaries: +-0, +-0.5,
// ties, +-2^31, just past them, +-inf, qNaN, sNaN and a subnormal. QEMU is the
// reference; the emulator must print the same file.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FPCR_FZ (1ull << 24)

typedef void (*run_fn)(const void *in, void *out, uint64_t fpcr, uint32_t *fpsr);

#define RUN(name, mnemonic, arr)                                                          \
    static void name(const void *in, void *out, uint64_t fpcr, uint32_t *fpsr) {           \
        uint64_t status;                                                                  \
        __asm__ volatile("msr fpcr, %[f]\n\t"                                             \
                         "msr fpsr, xzr\n\t"                                              \
                         "ldr q1, [%[i]]\n\t"                                             \
                         mnemonic " v0." arr ", v1." arr "\n\t"                           \
                         "str q0, [%[o]]\n\t"                                             \
                         "mrs %[s], fpsr"                                                 \
                         : [s] "=r"(status)                                               \
                         : [f] "r"(fpcr), [i] "r"(in), [o] "r"(out)                       \
                         : "v0", "v1", "memory");                                         \
        *fpsr = (uint32_t)status;                                                         \
    }

#define ENCODINGS(X, arr)                                                                 \
    X(fcvtns, "fcvtns", arr) X(fcvtnu, "fcvtnu", arr)                                     \
    X(fcvtps, "fcvtps", arr) X(fcvtpu, "fcvtpu", arr)                                     \
    X(fcvtms, "fcvtms", arr) X(fcvtmu, "fcvtmu", arr)                                     \
    X(fcvtas, "fcvtas", arr) X(fcvtau, "fcvtau", arr)

#define DECL4(n, m, a) RUN(n##_4s, m, "4s")
ENCODINGS(DECL4, "")
#define DECL2(n, m, a) RUN(n##_2s, m, "2s")
ENCODINGS(DECL2, "")
#define DECLD(n, m, a) RUN(n##_2d, m, "2d")
ENCODINGS(DECLD, "")

struct Case { const char *name; uint64_t bits; };

// float32 bit patterns, and the same numbers as float64.
static const struct Case f32_cases[] = {
    {"+0", 0x00000000ull},      {"-0", 0x80000000ull},        {"0.5", 0x3F000000ull},
    {"-0.5", 0xBF000000ull},    {"1.5", 0x3FC00000ull},       {"-1.5", 0xBFC00000ull},
    {"2.5", 0x40200000ull},     {"-2.5", 0xC0200000ull},      {"2^31", 0x4F000000ull},
    {"2^31+256", 0x4F000080ull}, {"-2^31", 0xCF000000ull},    {"-2^31-256", 0xCF000080ull},
    {"+inf", 0x7F800000ull},    {"-inf", 0xFF800000ull},      {"qNaN", 0x7FC00000ull},
    {"sNaN", 0x7F800001ull},    {"subnormal", 0x00000001ull},
};
static const struct Case f64_cases[] = {
    {"+0", 0x0000000000000000ull}, {"-0", 0x8000000000000000ull},
    {"0.5", 0x3FE0000000000000ull}, {"-0.5", 0xBFE0000000000000ull},
    {"1.5", 0x3FF8000000000000ull}, {"-1.5", 0xBFF8000000000000ull},
    {"2.5", 0x4004000000000000ull}, {"-2.5", 0xC004000000000000ull},
    {"2^63", 0x43E0000000000000ull}, {"-2^63", 0xC3E0000000000000ull},
    {"+inf", 0x7FF0000000000000ull}, {"-inf", 0xFFF0000000000000ull},
    {"qNaN", 0x7FF8000000000000ull}, {"sNaN", 0x7FF0000000000001ull},
    {"subnormal", 0x0000000000000001ull},
};

static uint64_t h = 1469598103934665603ull;
static int cases_run;

// Every printed line is hashed, so the suite asserts the whole table against
// the value recorded under QEMU (`make cross ... && qemu-aarch64 ...`).
static void emit_line(const char *line) {
    fputs(line, stdout);
    for (const char *p = line; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    h ^= '\n'; h *= 1099511628211ull;
    ++cases_run;
}

static void emit(const char *enc, const char *arr, run_fn fn, int fz, const struct Case *cases,
                 int n, int wide) {
    for (int i = 0; i < n; ++i) {
        uint8_t in[16] = {0}, out[16] = {0};
        const int bytes = wide ? 8 : 4;
        for (int lane = 0; lane < (wide ? 2 : 4); ++lane)
            memcpy(in + lane * bytes, &cases[i].bits, bytes);
        uint32_t fpsr = 0;
        fn(in, out, fz ? FPCR_FZ : 0, &fpsr);
        char line[192];
        int used = snprintf(line, sizeof line, "%-7s %-3s fz=%d %-12s out=", enc, arr, fz, cases[i].name);
        for (int lane = 0; lane < (wide ? 2 : 4); ++lane) {
            uint64_t v = 0;
            memcpy(&v, out + lane * bytes, bytes);
            used += snprintf(line + used, sizeof line - (size_t)used, wide ? "%016llx " : "%08llx ",
                             (unsigned long long)v);
        }
        snprintf(line + used, sizeof line - (size_t)used, "fpsr=%08x\n", fpsr);
        emit_line(line);
    }
}

int main(void) {
    for (int fz = 0; fz <= 1; ++fz) {
        const int n32 = (int)(sizeof f32_cases / sizeof *f32_cases);
        const int n64 = (int)(sizeof f64_cases / sizeof *f64_cases);
        emit("fcvtns", "4s", fcvtns_4s, fz, f32_cases, n32, 0);
        emit("fcvtnu", "4s", fcvtnu_4s, fz, f32_cases, n32, 0);
        emit("fcvtps", "4s", fcvtps_4s, fz, f32_cases, n32, 0);
        emit("fcvtpu", "4s", fcvtpu_4s, fz, f32_cases, n32, 0);
        emit("fcvtms", "4s", fcvtms_4s, fz, f32_cases, n32, 0);
        emit("fcvtmu", "4s", fcvtmu_4s, fz, f32_cases, n32, 0);
        emit("fcvtas", "4s", fcvtas_4s, fz, f32_cases, n32, 0);
        emit("fcvtau", "4s", fcvtau_4s, fz, f32_cases, n32, 0);
        emit("fcvtns", "2s", fcvtns_2s, fz, f32_cases, n32, 0);
        emit("fcvtpu", "2s", fcvtpu_2s, fz, f32_cases, n32, 0);
        emit("fcvtms", "2s", fcvtms_2s, fz, f32_cases, n32, 0);
        emit("fcvtau", "2s", fcvtau_2s, fz, f32_cases, n32, 0);
        emit("fcvtns", "2d", fcvtns_2d, fz, f64_cases, n64, 1);
        emit("fcvtnu", "2d", fcvtnu_2d, fz, f64_cases, n64, 1);
        emit("fcvtps", "2d", fcvtps_2d, fz, f64_cases, n64, 1);
        emit("fcvtpu", "2d", fcvtpu_2d, fz, f64_cases, n64, 1);
        emit("fcvtms", "2d", fcvtms_2d, fz, f64_cases, n64, 1);
        emit("fcvtmu", "2d", fcvtmu_2d, fz, f64_cases, n64, 1);
        emit("fcvtas", "2d", fcvtas_2d, fz, f64_cases, n64, 1);
        emit("fcvtau", "2d", fcvtau_2d, fz, f64_cases, n64, 1);
    }
    // Recorded under qemu-aarch64 (Tools/CodeGen has no generator for this one).
    static const uint64_t want = 0x050eb08392beff19ull;
    if (h != want) {
        printf("FAIL: hash %016llx, want %016llx\n", (unsigned long long)h, (unsigned long long)want);
        return 1;
    }
    printf("jit_fcvt_fpsr: %d cases passed\n", cases_run);
    return 0;
}
