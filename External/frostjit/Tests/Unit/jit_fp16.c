// jit_fp16.c — half-precision arithmetic (FEAT_FP16, FEAT_FHM) in every rounding mode, with FPCR.FZ16 and DN clear and set.
//
// jit_native_simd_gen runs every vector form with the default rounding; this adds the modes, and the scalar forms that use
// general registers or NZCV, and FCADD and FCMLA (FEAT_FCMA). A second pass runs the multiply-adds, which the JIT works out in
// single, over random numbers: a sum that single rounds onto the midpoint of two halves must still be rounded once. Results and flags are hashed per instruction and compared with hashes that QEMU 11 and an
// Exynos 2400e gave (run with the argument "gen" to print them).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARCH ".arch armv8.3-a+fp16+fp16fml\n\t"
static const uint16_t halves[] = {
    0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x83ff, 0x0200, 0x0400, 0x8400, 0x0401, 0x3c00, 0xbc00, 0x3c01, 0x3bff, 0x3800,
    0xb800, 0x3801, 0x3e00, 0xc100, 0x3555, 0xb555, 0x5640, 0x63ff, 0xe3ff, 0x6400, 0x7800, 0xf800, 0x7bff, 0xfbff, 0x7c00,
    0xfc00, 0x7e00, 0x7e01, 0xfe55, 0x7c01, 0xfd23, 0x1400, 0x13ff, 0x9000, 0x4248, 0x0fff, 0x4bff, 0x7001,
};
static const uint64_t integers[] = {
    0, 1, ~0ull, 2047, 2048, 2049, 2051, 4098, 65503, 65504, 65519, 65520, 65535, 65536, 0x7fffffff, 0x80000000, 0xffffffff,
    0x7fffffffffffffffull, 0x8000000000000000ull, 0x8010000000000000ull, 0x8010000000000001ull, 0x802fffffffffffffull,
    0xffefffffffffffffull, 0xffe0000000000000ull, 0xffe0000000000001ull, 0x0100200000000000ull, 0x0100200000000001ull,
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { INPUTS = COUNT(halves) * 8 };

static uint64_t hash;
static void add(uint64_t v) { hash = (hash ^ v) * 0x100000001b3ull; hash ^= hash >> 29; }

// v0 and v1 are the operands, v2 the accumulator, v3 the result; x0 is an integer operand, x3 an integer result.
#define RUN(insn) do { \
    for (unsigned mode = 0; mode < 16; ++mode) \
        for (unsigned i = 0; i < INPUTS; ++i) { \
            uint16_t in[3][8]; \
            uint64_t out[2], general = 0, flags; \
            for (unsigned k = 0; k < 8; ++k) { \
                in[0][k] = halves[(i + 5 * k) % COUNT(halves)]; \
                in[1][k] = halves[(i / COUNT(halves) * 5 + i + 11 * k + 3) % COUNT(halves)]; \
                in[2][k] = halves[(i * 7 + 3 * k) % COUNT(halves)]; \
            } \
            const uint64_t fpcr = (uint64_t)(mode & 3) << 22 | (mode & 4 ? 1u << 19 : 0) | (mode & 8 ? 1u << 25 : 0); \
            __asm__ volatile(ARCH "ldp q0, q1, [%3]\n\tldr q2, [%3, #32]\n\tmov v3.16b, v2.16b\n\tmov x0, %4\n\tmov x3, xzr\n\t" \
                             "msr nzcv, %6\n\tmsr fpcr, %5\n\t" insn "\n\tmsr fpcr, xzr\n\tmrs %1, nzcv\n\tmov %0, x3\n\tstr q3, [%2]" \
                             : "=&r"(general), "=&r"(flags) : "r"(out), "r"(in), "r"(integers[i % COUNT(integers)]), "r"(fpcr), \
                               "r"((uint64_t)(i & 15) << 28) \
                             : "x0", "x3", "v0", "v1", "v2", "v3", "cc", "memory"); \
            add(out[0]); add(out[1]); add(general); add(flags); \
        } \
} while (0)

#define TESTS(X) \
    X("fadd h3, h0, h1") X("fsub h3, h0, h1") X("fmul h3, h0, h1") X("fdiv h3, h0, h1") X("fnmul h3, h0, h1") \
    X("fmax h3, h0, h1") X("fmin h3, h0, h1") X("fmaxnm h3, h0, h1") X("fminnm h3, h0, h1") \
    X("fmadd h3, h0, h1, h2") X("fmsub h3, h0, h1, h2") X("fnmadd h3, h0, h1, h2") X("fnmsub h3, h0, h1, h2") \
    X("fsqrt h3, h0") X("fabs h3, h0") X("fneg h3, h0") X("fmov h3, h0") X("fmov h3, #-1.5") X("frinti h3, h0") X("frintx h3, h0") \
    X("frintn h3, h0") X("frinta h3, h0") X("frintp h3, h0") X("frintm h3, h0") X("frintz h3, h0") \
    X("fcmp h0, h1") X("fcmpe h0, h1") X("fcmp h0, #0.0") X("fccmp h0, h1, #5, ne") X("fccmpe h0, h1, #9, lt") X("fcsel h3, h0, h1, gt") \
    X("fmov w3, h0") X("fmov x3, h0") X("fmov h3, w0") X("fmov h3, x0") \
    X("fcvtzs w3, h0") X("fcvtzs x3, h0") X("fcvtzu w3, h0") X("fcvtzu x3, h0") X("fcvtns w3, h0") X("fcvtnu x3, h0") X("fcvtas x3, h0") \
    X("fcvtau w3, h0") X("fcvtps w3, h0") X("fcvtpu x3, h0") X("fcvtms x3, h0") X("fcvtmu w3, h0") \
    X("fcvtzs w3, h0, #7") X("fcvtzs x3, h0, #64") X("fcvtzu w3, h0, #32") X("fcvtzu x3, h0, #50") \
    X("scvtf h3, w0") X("scvtf h3, x0") X("ucvtf h3, w0") X("ucvtf h3, x0") \
    X("scvtf h3, w0, #20") X("scvtf h3, x0, #48") X("ucvtf h3, w0, #32") X("ucvtf h3, x0, #64") X("ucvtf h3, x0, #50") \
    X("fadd v3.8h, v0.8h, v1.8h") X("fmul v3.4h, v0.4h, v1.4h") X("fdiv v3.8h, v0.8h, v1.8h") X("fabd v3.8h, v0.8h, v1.8h") \
    X("fmla v3.8h, v0.8h, v1.8h") X("fmls v3.8h, v0.8h, v1.8h") X("fmla v3.8h, v0.8h, v1.h[7]") X("fmulx v3.8h, v0.8h, v1.h[2]") \
    X("faddp v3.8h, v0.8h, v1.8h") X("fmaxnmp v3.8h, v0.8h, v1.8h") X("fmaxv h3, v0.8h") X("fminnmv h3, v0.8h") X("faddp h3, v0.2h") \
    X("frecpe v3.8h, v0.8h") X("frsqrte v3.8h, v0.8h") X("frecps v3.8h, v0.8h, v1.8h") X("frsqrts v3.8h, v0.8h, v1.8h") \
    X("frecpx h3, h0") X("fsqrt v3.8h, v0.8h") X("frintx v3.8h, v0.8h") X("fcmge v3.8h, v0.8h, v1.8h") X("facgt v3.8h, v0.8h, v1.8h") \
    X("fcmlt v3.8h, v0.8h, #0.0") X("scvtf v3.8h, v0.8h") X("ucvtf v3.8h, v0.8h, #13") X("fcvtzs v3.8h, v0.8h, #4") X("fcvtpu v3.8h, v0.8h") \
    X("fmlal v3.4s, v0.4h, v1.4h") X("fmlsl2 v3.4s, v0.4h, v1.4h") X("fmlal2 v3.2s, v0.2h, v1.h[5]") \
    X("fmax v3.8h, v0.8h, v1.8h") X("fminnm v3.4h, v0.4h, v1.4h") X("frintp v3.4h, v0.4h") X("fcvtmu v3.4h, v0.4h") X("ucvtf v3.8h, v0.8h") \
    X("fcmeq v3.4h, v0.4h, v1.4h") X("facge h3, h0, h1") X("fcmgt v3.8h, v0.8h, #0.0") X("fmul v3.4h, v0.4h, v1.h[6]") X("fmls h3, h0, v1.h[3]") \
    X("fcadd v3.8h, v0.8h, v1.8h, #90") X("fcadd v3.4s, v0.4s, v1.4s, #270") X("fcadd v3.2d, v0.2d, v1.2d, #90") \
    X("fcmla v3.8h, v0.8h, v1.8h, #90") X("fcmla v3.4h, v0.4h, v1.h[1], #270") X("fcmla v3.4s, v0.4s, v1.4s, #0") \
    X("fcmla v3.4s, v0.4s, v1.4s, #180") X("fcmla v3.2s, v0.2s, v1.2s, #270") X("fcmla v3.4s, v0.4s, v1.s[1], #90") \
    X("fcmla v3.2d, v0.2d, v1.2d, #90") X("fcmla v3.2d, v0.2d, v1.2d, #270")

// Random halves near 1, so that most sums keep more bits than single has.
#define RUN_RANDOM(insn) do { \
    uint64_t state = 0x9e3779b97f4a7c15ull; \
    for (unsigned i = 0; i < 40000; ++i) { \
        uint64_t in[6], out[2]; \
        for (unsigned k = 0; k < 6; ++k) { \
            state ^= state << 13; state ^= state >> 7; state ^= state << 17; \
            in[k] = (state & 0x9fff9fff9fff9fffull) | (k < 4 ? 0x2000200020002000ull : i & 1 ? 0x2000200020002000ull : 0); \
        } \
        __asm__ volatile(ARCH "msr fpcr, %2\n\tldp q0, q1, [%1]\n\tldr q3, [%1, #32]\n\tmov v2.16b, v3.16b\n\t" insn "\n\tstr q3, [%0]\n\tmsr fpcr, xzr" \
                         : : "r"(out), "r"(in), "r"((uint64_t)(i >> 1 & 3) << 22) : "v0", "v1", "v2", "v3", "memory"); \
        add(out[0]); add(out[1]); \
    } \
} while (0)
#define RANDOM_TESTS(X) \
    X("fmla v3.8h, v0.8h, v1.8h") X("fmls v3.4h, v0.4h, v1.h[5]") X("fnmsub h3, h0, h1, h2") X("fmlal v3.4s, v0.4h, v1.4h") \
    X("fdiv v3.8h, v0.8h, v1.8h") X("fsqrt v3.8h, v0.8h") X("fcmla v3.8h, v0.8h, v1.8h, #0")

static const uint64_t expected[] = {
    0x26c06feca15b037cull,  // fadd h3, h0, h1
    0x3bca96525fdff0a3ull,  // fsub h3, h0, h1
    0x58bd94c05397f6eeull,  // fmul h3, h0, h1
    0xd097ca19f7d23b94ull,  // fdiv h3, h0, h1
    0xf1c429c1fb8d34b9ull,  // fnmul h3, h0, h1
    0xf25a70c74ef57585ull,  // fmax h3, h0, h1
    0x303d938dd0c4f465ull,  // fmin h3, h0, h1
    0x1a31b7b0b252acc3ull,  // fmaxnm h3, h0, h1
    0xc6e46d26116bb191ull,  // fminnm h3, h0, h1
    0x58d5b50c975fd0eeull,  // fmadd h3, h0, h1, h2
    0x83497b228fa13af7ull,  // fmsub h3, h0, h1, h2
    0xfdaeb99564925370ull,  // fnmadd h3, h0, h1, h2
    0xb035b95e2932fcaaull,  // fnmsub h3, h0, h1, h2
    0x9d05b391bf593a59ull,  // fsqrt h3, h0
    0x42725bf747a488c3ull,  // fabs h3, h0
    0x6062091e1ae665f6ull,  // fneg h3, h0
    0xe3f902396f8282b9ull,  // fmov h3, h0
    0x0e9cc76ac0e446e8ull,  // fmov h3, #-1.5
    0xf9e889c67ac5df20ull,  // frinti h3, h0
    0xf9e889c67ac5df20ull,  // frintx h3, h0
    0x6e2b469af7660f9bull,  // frintn h3, h0
    0x30cf500ede15dbb2ull,  // frinta h3, h0
    0x2260770dcb43f44eull,  // frintp h3, h0
    0x4c7b88a3504c8485ull,  // frintm h3, h0
    0x4b360264787dcd30ull,  // frintz h3, h0
    0xd2f3e5cecb418f9bull,  // fcmp h0, h1
    0xd2f3e5cecb418f9bull,  // fcmpe h0, h1
    0x67f7bd937ee33ce5ull,  // fcmp h0, #0.0
    0xb6a340098068b0f6ull,  // fccmp h0, h1, #5, ne
    0xa6e7f140131fbc85ull,  // fccmpe h0, h1, #9, lt
    0xb33dfee7cb20a19bull,  // fcsel h3, h0, h1, gt
    0xa2761f4f19a936bcull,  // fmov w3, h0
    0xa2761f4f19a936bcull,  // fmov x3, h0
    0xb497654c304e6f50ull,  // fmov h3, w0
    0xb497654c304e6f50ull,  // fmov h3, x0
    0x4280801fe2fc0a40ull,  // fcvtzs w3, h0
    0xa3030dc50ca0dadcull,  // fcvtzs x3, h0
    0x55f33238e87ba8f9ull,  // fcvtzu w3, h0
    0xf84423a9629d2e3aull,  // fcvtzu x3, h0
    0x4a269894e7a424fbull,  // fcvtns w3, h0
    0xd2ab634fdc3230d3ull,  // fcvtnu x3, h0
    0x6e98c0ed7e744f2dull,  // fcvtas x3, h0
    0xbee0f9f90291bc30ull,  // fcvtau w3, h0
    0xf211ba29d505d66aull,  // fcvtps w3, h0
    0xddfc8157ce25088eull,  // fcvtpu x3, h0
    0x39768ba0e62c1f31ull,  // fcvtms x3, h0
    0x55f33238e87ba8f9ull,  // fcvtmu w3, h0
    0xa2faf83935636e9dull,  // fcvtzs w3, h0, #7
    0xa4cd289c4a9956b9ull,  // fcvtzs x3, h0, #64
    0xb1823d7cc74cd44cull,  // fcvtzu w3, h0, #32
    0x35f16d4ad831b511ull,  // fcvtzu x3, h0, #50
    0xe8aeca755b6bba6eull,  // scvtf h3, w0
    0xa23bad51342beeb9ull,  // scvtf h3, x0
    0xde0e59fcd39ddb2dull,  // ucvtf h3, w0
    0x78f92b782cf22da9ull,  // ucvtf h3, x0
    0xdd833d45410ff7e2ull,  // scvtf h3, w0, #20
    0x5b2cc28eeabc92d1ull,  // scvtf h3, x0, #48
    0x72c9fe267a3d334eull,  // ucvtf h3, w0, #32
    0x060ffaf5a2d48f46ull,  // ucvtf h3, x0, #64
    0xca8e29af114c94eeull,  // ucvtf h3, x0, #50
    0x75124148cef48d8cull,  // fadd v3.8h, v0.8h, v1.8h
    0x939b2e98d6a69b96ull,  // fmul v3.4h, v0.4h, v1.4h
    0x684af0b8112a269aull,  // fdiv v3.8h, v0.8h, v1.8h
    0xe8a25a166ebdc35bull,  // fabd v3.8h, v0.8h, v1.8h
    0xc66d37e6ccf51adaull,  // fmla v3.8h, v0.8h, v1.8h
    0x24b1afc57c6a41d7ull,  // fmls v3.8h, v0.8h, v1.8h
    0xb486b43518f96775ull,  // fmla v3.8h, v0.8h, v1.h[7]
    0x4fc2ea0892459cb9ull,  // fmulx v3.8h, v0.8h, v1.h[2]
    0x84f53ac1c4183f0bull,  // faddp v3.8h, v0.8h, v1.8h
    0x0c1e2799cbaaa985ull,  // fmaxnmp v3.8h, v0.8h, v1.8h
    0x9b5145b43fb6fb80ull,  // fmaxv h3, v0.8h
    0xb9c8a541795fd15eull,  // fminnmv h3, v0.8h
    0xe7793f447a225d7eull,  // faddp h3, v0.2h
    0x08935b094b4e7d9cull,  // frecpe v3.8h, v0.8h
    0x14843f2d8ba30127ull,  // frsqrte v3.8h, v0.8h
    0x1ab11b2bd62d08c7ull,  // frecps v3.8h, v0.8h, v1.8h
    0x172903cc3b015ba6ull,  // frsqrts v3.8h, v0.8h, v1.8h
    0x93d8820bc1fa3157ull,  // frecpx h3, h0
    0x2f964958db6342bfull,  // fsqrt v3.8h, v0.8h
    0xa1b905073b84604eull,  // frintx v3.8h, v0.8h
    0xb0039b23dee3e358ull,  // fcmge v3.8h, v0.8h, v1.8h
    0x600f7df1a5fe88d2ull,  // facgt v3.8h, v0.8h, v1.8h
    0x99c8279082ed5596ull,  // fcmlt v3.8h, v0.8h, #0.0
    0xd33feadc09cc785full,  // scvtf v3.8h, v0.8h
    0x7586b3a84cd015baull,  // ucvtf v3.8h, v0.8h, #13
    0x45401cc1a702fcf5ull,  // fcvtzs v3.8h, v0.8h, #4
    0xea693cfe37727d3full,  // fcvtpu v3.8h, v0.8h
    0xd5cbd86c7c7cc0c5ull,  // fmlal v3.4s, v0.4h, v1.4h
    0x6301df1a67943c25ull,  // fmlsl2 v3.4s, v0.4h, v1.4h
    0x5ab166082f92905dull,  // fmlal2 v3.2s, v0.2h, v1.h[5]
    0x9385f23fafed42dcull,  // fmax v3.8h, v0.8h, v1.8h
    0xe144b373600f2f62ull,  // fminnm v3.4h, v0.4h, v1.4h
    0x688dd80f375f1ff2ull,  // frintp v3.4h, v0.4h
    0x794e27a5cb30a7e1ull,  // fcvtmu v3.4h, v0.4h
    0x36130eb4ce14e40bull,  // ucvtf v3.8h, v0.8h
    0x8ee91966ba905b21ull,  // fcmeq v3.4h, v0.4h, v1.4h
    0xf505f06081bc88c7ull,  // facge h3, h0, h1
    0xc5888a4d5e8b8511ull,  // fcmgt v3.8h, v0.8h, #0.0
    0xd5694b58c7d1392cull,  // fmul v3.4h, v0.4h, v1.h[6]
    0x3b5bd19d36557500ull,  // fmls h3, h0, v1.h[3]
    0x7663f446cfa95ce5ull,  // fcadd v3.8h, v0.8h, v1.8h, #90
    0x0c329dbe79d763ccull,  // fcadd v3.4s, v0.4s, v1.4s, #270
    0xb9f1744ab9e8ddecull,  // fcadd v3.2d, v0.2d, v1.2d, #90
    0x4809ac47bb8ba7c2ull,  // fcmla v3.8h, v0.8h, v1.8h, #90
    0xdc715340a18fd8c8ull,  // fcmla v3.4h, v0.4h, v1.h[1], #270
    0xa08fc6291be151beull,  // fcmla v3.4s, v0.4s, v1.4s, #0
    0x128ea175a9cc857aull,  // fcmla v3.4s, v0.4s, v1.4s, #180
    0x1487a708628ceef9ull,  // fcmla v3.2s, v0.2s, v1.2s, #270
    0x16f8292dcca5705cull,  // fcmla v3.4s, v0.4s, v1.s[1], #90
    0xa29a5ae37960c0dcull,  // fcmla v3.2d, v0.2d, v1.2d, #90
    0x11f4261ebf8c6131ull,  // fcmla v3.2d, v0.2d, v1.2d, #270
    0x5e33477ccbfc9ca4ull,  // fmla v3.8h, v0.8h, v1.8h
    0x71f91ca9299f0c65ull,  // fmls v3.4h, v0.4h, v1.h[5]
    0x65ef4e41292b494full,  // fnmsub h3, h0, h1, h2
    0x5a3dba34177038deull,  // fmlal v3.4s, v0.4h, v1.4h
    0xaae97331c0efebfeull,  // fdiv v3.8h, v0.8h, v1.8h
    0xd7aa0a0f9dec90b8ull,  // fsqrt v3.8h, v0.8h
    0x248e8b2a8ce911f1ull,  // fcmla v3.8h, v0.8h, v1.8h, #0
};

int main(int argc, char **argv) {
    const int generate = argc > 1 && !strcmp(argv[1], "gen");
    unsigned n = 0, fails = 0;
#define CASE(insn) ONE(RUN, insn)
#define RANDOM_CASE(insn) ONE(RUN_RANDOM, insn)
#define ONE(RUNNER, insn) do { \
        hash = 0xcbf29ce484222325ull; \
        RUNNER(insn); \
        if (generate) printf("    0x%016llxull,  // %s\n", (unsigned long long)hash, insn); \
        else if (n >= COUNT(expected) || expected[n] != hash) { printf("NG %s: %016llx\n", insn, (unsigned long long)hash); ++fails; } \
        ++n; \
    } while (0);
    TESTS(CASE)
    RANDOM_TESTS(RANDOM_CASE)
    if (generate) return 0;
    if (fails) { printf("jit_fp16: FAILED (%u of %u)\n", fails, n); return 1; }
    printf("jit_fp16: ALL PASS (%u instructions)\n", n);
    return 0;
}
