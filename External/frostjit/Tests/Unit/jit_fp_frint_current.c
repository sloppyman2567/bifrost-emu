// FRINTI uses FPCR.RMode; FRINTX also accumulates inexact (IXC).
// Expectations are hand-written and checked with qemu-aarch64.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { IOC = 1, DZC = 2, IXC = 16, IDC = 128, QC = 1 << 27 };
enum { FZ = 1 << 24, DN = 1 << 25 };
enum { S, D, V2S, V4S, V2D };

static int failures, checks;

#define RUN(insn, dst, src, outreg)                                                                    \
    __asm__ volatile("mrs %[save], fpcr\n msr fpcr, %[control]\n msr fpsr, %[initial]\n"               \
                     "ldr q0, [%[in]]\n movi v1.16b, #255\n " insn " " dst ", " src "\n"               \
                     "mrs %[flags], fpsr\n str " outreg ", [%[out]]\n msr fpcr, %[save]\n msr fpsr, xzr"\
                     : [flags] "=&r"(flags), [save] "=&r"(saved)                                       \
                     : [in] "r"(input), [out] "r"(output), [control] "r"(fpcr),                        \
                       [initial] "r"(prior) : "v0", "v1", "memory")
#define RUN_FORM(dst, src, outreg) do {                                                                \
    if (exact) RUN("frintx", dst, src, outreg); else RUN("frinti", dst, src, outreg);                  \
} while (0)

static void check(int form, int alias, int exact, uint64_t fpcr, uint64_t prior,
                  const void* input, const void* expected, uint64_t expected_flags) {
    uint64_t flags, saved, output[2];
    switch (form) {
        case S:
            if (alias) RUN_FORM("s0", "s0", "q0"); else RUN_FORM("s1", "s0", "q1");
            break;
        case D:
            if (alias) RUN_FORM("d0", "d0", "q0"); else RUN_FORM("d1", "d0", "q1");
            break;
        case V2S:
            if (alias) RUN_FORM("v0.2s", "v0.2s", "q0"); else RUN_FORM("v1.2s", "v0.2s", "q1");
            break;
        case V4S:
            if (alias) RUN_FORM("v0.4s", "v0.4s", "q0"); else RUN_FORM("v1.4s", "v0.4s", "q1");
            break;
        default:
            if (alias) RUN_FORM("v0.2d", "v0.2d", "q0"); else RUN_FORM("v1.2d", "v0.2d", "q1");
            break;
    }
    ++checks;
    if (flags != expected_flags || memcmp(output, expected, sizeof(output))) {
        if (failures++ < 10) {
            uint64_t want[2];
            memcpy(want, expected, sizeof(want));
            printf("FAIL form=%d alias=%d exact=%d fpcr=%llx prior=%llx: "
                   "%016llx:%016llx fpsr=%llx, expected %016llx:%016llx fpsr=%llx\n",
                   form, alias, exact, (unsigned long long)fpcr, (unsigned long long)prior,
                   (unsigned long long)output[1], (unsigned long long)output[0], (unsigned long long)flags,
                   (unsigned long long)want[1], (unsigned long long)want[0],
                   (unsigned long long)expected_flags);
        }
    }
}

static void numbers(void) {
    // Columns: input, nearest-even, up, down, toward zero. Include ties of
    // both parities and signs, exactly integral values and signed zeros.
    static const double cases[][5] = {
        { 0.0,  0.0,  0.0,  0.0,  0.0},
        {-0.0, -0.0, -0.0, -0.0, -0.0},
        { 0.5,  0.0,  1.0,  0.0,  0.0},
        {-0.5, -0.0, -0.0, -1.0, -0.0},
        { 1.5,  2.0,  2.0,  1.0,  1.0},
        {-1.5, -2.0, -1.0, -2.0, -1.0},
        { 2.5,  2.0,  3.0,  2.0,  2.0},
        {-2.5, -2.0, -2.0, -3.0, -2.0},
        { 3.75, 4.0,  4.0,  3.0,  3.0},
        {-3.75,-4.0, -3.0, -4.0, -3.0},
        { 3.0,  3.0,  3.0,  3.0,  3.0},
        {-3.0, -3.0, -3.0, -3.0, -3.0},
        { 0x1p52,  0x1p52,  0x1p52,  0x1p52,  0x1p52},
        {-0x1p52, -0x1p52, -0x1p52, -0x1p52, -0x1p52},
    };
    static const int lanes[] = {1, 1, 2, 4, 2};
    const unsigned n = sizeof(cases) / sizeof(cases[0]);
    for (int form = S; form <= V2D; ++form) for (int alias = 0; alias <= 1; ++alias)
      for (int exact = 0; exact <= 1; ++exact)
        for (int mode = 0; mode < 4; ++mode) for (int sticky = 0; sticky <= 1; ++sticky)
            for (unsigned i = 0; i < n; ++i) {
                // Unused upper lanes must be ignored even if they would
                // raise an exception. 7.5 is never one of the inputs above.
                float input_s[] = {7.5f, 7.5f, 7.5f, 7.5f}, output_s[4] = {0};
                double input_d[] = {7.5, 7.5}, output_d[2] = {0};
                const uint64_t prior = sticky ? QC | DZC | IXC : 0;
                uint64_t flags = prior;
                for (int lane = 0; lane < lanes[form]; ++lane) {
                    const double* src = cases[(i + lane) % n];
                    if (exact && src[0] != src[mode + 1]) flags |= IXC;
                    if (form == D || form == V2D) {
                        input_d[lane] = src[0]; output_d[lane] = src[mode + 1];
                    } else {
                        input_s[lane] = (float)src[0]; output_s[lane] = (float)src[mode + 1];
                    }
                }
                if (form == D || form == V2D)
                    check(form, alias, exact, (uint64_t)mode << 22, prior, input_d, output_d, flags);
                else
                    check(form, alias, exact, (uint64_t)mode << 22, prior, input_s, output_s, flags);
            }
}

static void specials(void) {
    // Infinity, a quiet NaN, a signaling NaN, and the smallest negative
    // subnormal. Inspect raw bits so NaN payloads and the zero sign count.
    static const uint64_t input_d[] = {0x7ff0000000000000ull, 0xfff8000000000005ull,
                                       0x7ff0000000000007ull, 0x8000000000000001ull};
    static const uint32_t input_s[] = {0x7f800000u, 0xffc00005u, 0x7f800007u, 0x80000001u};
    static const int lanes[] = {1, 1, 2, 4, 2};
    for (int form = S; form <= V2D; ++form) for (int alias = 0; alias <= 1; ++alias)
      for (int exact = 0; exact <= 1; ++exact)
        for (int mode = 0; mode < 4; ++mode) for (int dn = 0; dn <= 1; ++dn)
            for (int fz = 0; fz <= 1; ++fz) for (int i = 0; i < 4; ++i) {
                uint64_t d[2] = {0, 0}, want_d[2] = {0, 0};
                uint32_t s[4] = {0, 0, 0, 0}, want_s[4] = {0, 0, 0, 0};
                uint64_t flags = QC;
                for (int lane = 0; lane < lanes[form]; ++lane) {
                    const int k = (i + lane) % 4;
                    if (k == 2) flags |= IOC;
                    if (k == 3) flags |= fz ? IDC : exact ? IXC : 0;
                    if (form == D || form == V2D) {
                        d[lane] = input_d[k];
                        want_d[lane] = k == 0 ? d[lane] : k == 3 ?
                            (!fz && mode == 2 ? 0xbff0000000000000ull : 0x8000000000000000ull) :
                            (dn ? 0x7ff8000000000000ull : d[lane] | 0x0008000000000000ull);
                    } else {
                        s[lane] = input_s[k];
                        want_s[lane] = k == 0 ? s[lane] : k == 3 ?
                            (!fz && mode == 2 ? 0xbf800000u : 0x80000000u) :
                            (dn ? 0x7fc00000u : s[lane] | 0x00400000u);
                    }
                }
                const uint64_t fpcr = ((uint64_t)mode << 22) | (dn ? DN : 0) | (fz ? FZ : 0);
                if (form == D || form == V2D) check(form, alias, exact, fpcr, QC, d, want_d, flags);
                else check(form, alias, exact, fpcr, QC, s, want_s, flags);
            }
}

// Keep integer results and flags live across a vector rounding helper.
static void live_integers(void) {
    uint64_t result, bits;
    __asm__ volatile(
        "mov x1,#1\n mov x2,#3\n mov x6,#64\n fmov v0.4s,#1.5\n"
        "1: add x3,x1,x2\n sub x4,x2,x1\n eor x5,x1,x2\n cmp x3,x4\n"
        "frinta v1.4s,v0.4s\n csel x1,x3,x5,hi\n add x2,x4,x5\n"
        "subs x6,x6,#1\n b.ne 1b\n eor %0,x1,x2\n fmov %1,d1"
        : "=r"(result), "=r"(bits) : : "x1","x2","x3","x4","x5","x6","v0","v1","cc");
    uint64_t a = 1, b = 3;
    for (int i = 0; i < 64; ++i) {
        uint64_t sum = a + b, diff = b - a, mix = a ^ b;
        a = sum > diff ? sum : mix;
        b = diff + mix;
    }
    ++checks;
    if (result != (a ^ b) || bits != UINT64_C(0x4000000040000000)) ++failures;
}

int main(void) {
    live_integers();
    numbers();
    specials();
    printf("jit_fp_frint_current: %d/%d passed%s\n", checks - failures, checks, failures ? "" : " (ALL PASS)");
    return failures != 0;
}
