// jit_flagm_jscvt.c — RMIF, SETF8 and SETF16 (FEAT_FlagM), FJCVTZS (FEAT_JSCVT), and what FRINT32 and FRINT64
// (FEAT_FRINTTS) leave in FPSR.
//
// Results, NZCV and FPSR over corner values, every incoming NZCV, every rounding mode and FPCR.FZ clear and set are hashed
// per instruction and compared with hashes recorded under QEMU 11 (run with the argument "gen" to print them).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARCH ".arch armv8.5-a\n\t"
static uint64_t hash;
static void add(uint64_t v) { hash = (hash ^ v) * 0x100000001b3ull; hash ^= hash >> 29; }

static const uint64_t integers[] = {
    0, 1, 0x7f, 0x80, 0xff, 0x100, 0x17f, 0x180, 0x7fff, 0x8000, 0xffff, 0x10000, 0x17fff, 0x18000, ~0ull,
    0x8000000000000000ull, 0x5555555555555555ull, 0xaaaaaaaaaaaaaaaaull, 0x0123456789abcdefull,
};
static const uint64_t doubles[] = {
    0, 0x8000000000000000ull,                                             // +0, -0
    1, 0x8000000000000001ull, 0x000fffffffffffffull,                      // subnormals
    0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,  // +-0.5, +-1
    0x3ff8000000000000ull, 0xc004000000000000ull, 0x41dfffffffc00000ull,  // 1.5, -2.5, 2^31 - 1
    0x41dfffffffe00000ull, 0x41e0000000000000ull, 0xc1e0000000000000ull,  // 2^31 - 0.5, 2^31, -2^31
    0xc1e0000000100000ull, 0xc1e0000000200000ull, 0x41efffffffe00000ull,  // -2^31 - 0.5, -2^31 - 1, 2^32 - 1
    0x41f0000000100000ull, 0x4330000000000001ull, 0xc340000000000001ull,  // 2^32 + 1, 2^52 + 1, about -2^53
    0x43dfffffffffffffull, 0x43e0000000000000ull, 0xc3e0000000000000ull, 0xc3e0000000000001ull,  // around +-2^63
    0x4520000000000001ull, 0x4530000000000001ull, 0x4540000000000001ull,  // around 2^84, where the low 32 bits become 0
    0x7fefffffffffffffull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x7ff8000000000000ull, 0x7ff0000000000001ull, 0xfff8000000000123ull,
};
static const uint32_t singles[] = {
    0, 0x80000000, 1, 0x80000001, 0x007fffff, 0x3f000000, 0xbf000000, 0x3fc00000, 0xc0200000, 0x4affffff, 0x4effffff, 0x4f000000,
    0xcf000000, 0xcf000001, 0x5effffff, 0x5f000000, 0xdf000000, 0xdf000001, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000,
    0x7f800001,
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

#define EACH_FLAGS(insn) do { \
    for (unsigned i = 0; i < COUNT(integers); ++i) \
        for (uint64_t flags = 0; flags < 16; ++flags) { \
            uint64_t out; \
            __asm__ volatile(ARCH "msr nzcv, %1\n\t" insn "\n\tmrs %0, nzcv" \
                             : "=r"(out) : "r"(flags << 28), "r"(integers[i]) : "cc"); \
            add(out); \
        } \
} while (0)
#define FPCR_EACH for (uint64_t mode = 0; mode < 8; ++mode)  /* RMode, and FZ */
#define SET_FPCR __asm__ volatile("msr fpcr, %0" : : "r"((mode & 3) << 22 | (mode >> 2) << 24))
#define CLEAR_FPCR __asm__ volatile("msr fpcr, xzr")
#define EACH_ROUND(insn, r, table) do { \
    FPCR_EACH for (unsigned i = 0; i < COUNT(table); ++i) { \
        uint64_t out, fpsr; \
        SET_FPCR; \
        __asm__ volatile(ARCH "fmov d1, %2\n\tmsr fpsr, xzr\n\t" insn " " r "0, " r "1\n\tmrs %1, fpsr\n\tfmov %0, d0" \
                         : "=r"(out), "=r"(fpsr) : "r"((uint64_t)table[i]) : "v0", "v1"); \
        CLEAR_FPCR; \
        add(out); add(fpsr & 0x9f); \
    } \
} while (0)

static void fjcvtzs(void) {
    FPCR_EACH for (unsigned i = 0; i < COUNT(doubles); ++i) {
        uint64_t out, fpsr, flags;
        SET_FPCR;
        __asm__ volatile(ARCH "fmov d1, %3\n\tmsr fpsr, xzr\n\tmsr nzcv, %4\n\tfjcvtzs %w0, d1\n\tmrs %1, fpsr\n\tmrs %2, nzcv"
                         : "=r"(out), "=&r"(fpsr), "=&r"(flags) : "r"(doubles[i]), "r"(0xb0000000ull) : "cc", "v1");
        CLEAR_FPCR;
        add(out); add(fpsr & 0x9f); add(flags);
    }
}

static const struct { const char *name; uint64_t want; } cases[] = {
    {"setf8", 0xf523c3b852da50acull},
    {"setf16", 0x0653568e1a8520b6ull},
    {"rmif all", 0xf0391aa2336b5c16ull},
    {"rmif 63", 0x2abeff9333d49b9aull},
    {"rmif n", 0x0dc611e25ea51d51ull},
    {"rmif zc", 0xb187c25f8b697b96ull},
    {"rmif v", 0x4fe0d8927621bb04ull},
    {"rmif none", 0x48d53c06be0be5f0ull},
    {"rmif xzr", 0x58adcb637544037aull},
    {"fjcvtzs", 0xdbbbc581ab94029full},
    {"frint32z d", 0x538845faae0abc64ull},
    {"frint32x d", 0xf33885885e008d0dull},
    {"frint64z d", 0xf7e8f9c31cc6ec8full},
    {"frint64x d", 0x3201bbef3640cca4ull},
    {"frint32z s", 0x182f36834e70de27ull},
    {"frint32x s", 0x611437db418969abull},
    {"frint64z s", 0x788bc740eced3dfaull},
    {"frint64x s", 0x9b916802c13a13e8ull},
};
static int fails;
static void report(int generate, unsigned index, const char *name) {
    if (generate) printf("    {\"%s\", 0x%016llxull},\n", name, (unsigned long long)hash);
    else if (index >= COUNT(cases) || cases[index].want != hash) { printf("NG %s: %016llx\n", name, (unsigned long long)hash); ++fails; }
    hash = 0xcbf29ce484222325ull;
}

int main(int argc, char **argv) {
    const int generate = argc > 1 && !strcmp(argv[1], "gen");
    for (int round = 0; round < (generate ? 1 : 20); ++round) {
        unsigned n = 0;
        hash = 0xcbf29ce484222325ull;
#define CASE(name, body) do { body; report(generate, n++, name); } while (0)
        CASE("setf8", EACH_FLAGS("setf8 %w2"));
        CASE("setf16", EACH_FLAGS("setf16 %w2"));
        CASE("rmif all", EACH_FLAGS("rmif %2, #0, #15"));
        CASE("rmif 63", EACH_FLAGS("rmif %2, #63, #15"));
        CASE("rmif n", EACH_FLAGS("rmif %2, #4, #8"));
        CASE("rmif zc", EACH_FLAGS("rmif %2, #7, #6"));
        CASE("rmif v", EACH_FLAGS("rmif %2, #12, #1"));
        CASE("rmif none", EACH_FLAGS("rmif %2, #1, #0"));
        CASE("rmif xzr", EACH_FLAGS("rmif xzr, #1, #10"));
        CASE("fjcvtzs", fjcvtzs());
        CASE("frint32z d", EACH_ROUND("frint32z", "d", doubles));
        CASE("frint32x d", EACH_ROUND("frint32x", "d", doubles));
        CASE("frint64z d", EACH_ROUND("frint64z", "d", doubles));
        CASE("frint64x d", EACH_ROUND("frint64x", "d", doubles));
        CASE("frint32z s", EACH_ROUND("frint32z", "s", singles));
        CASE("frint32x s", EACH_ROUND("frint32x", "s", singles));
        CASE("frint64z s", EACH_ROUND("frint64z", "s", singles));
        CASE("frint64x s", EACH_ROUND("frint64x", "s", singles));
    }
    if (generate) return 0;
    if (fails) { printf("jit_flagm_jscvt: FAILED (%d)\n", fails); return 1; }
    printf("jit_flagm_jscvt: ALL PASS\n");
    return 0;
}
