// jit_simd_fp_nan.c — vector FP special cases follow the ARM ARM
// (FPCR.DN=0): with two NaN operands the first signalling NaN wins, else
// the first quiet NaN, quietened; invalid operations give +qNaN; FMAX/FMIN
// order +0 above -0; FMAXNM/FMINNM prefer a number over a lone quiet NaN;
// FMLA/FMLS are fused and FMLS negates its multiplicand (NaNs included);
// FMULX makes inf*0 = ±2; FABD clears the NaN sign; FADDP pairs in order.
//
// The interpreter used host C++ arithmetic, so the NaN it returned depended
// on how GCC ordered the operands. Expected values match qemu-aarch64.
// Native JIT exceptional paths must preserve operands, aliases and loop state.
// FADD, FSUB, FMUL and FDIV correct most NaN lanes natively (emit_packed_nan_fix); nan_pairs checks every kind of pair, and
// nan_triples every three operands of FMLA and FMLS.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

static int failures, checks;

#define OP_S(insn, d, a, b)                                                   \
    __asm__ volatile("b 1f\n 1: ldr q0, [%1]\n ldr q1, [%2]\n ldr q2, [%0]\n" insn       \
                     " v2.4s, v0.4s, v1.4s\n str q2, [%0]\n b 2f\n 2:"                   \
                     :: "r"(d), "r"(a), "r"(b) : "v0", "v1", "v2", "memory")
#define OP_D(insn, d, a, b)                                                   \
    __asm__ volatile("b 1f\n 1: ldr q0, [%1]\n ldr q1, [%2]\n ldr q2, [%0]\n" insn       \
                     " v2.2d, v0.2d, v1.2d\n str q2, [%0]\n b 2f\n 2:"                   \
                     :: "r"(d), "r"(a), "r"(b) : "v0", "v1", "v2", "memory")

static void expect_s(const char* what, const uint32_t* got, const uint32_t* want) {
    checks++;
    if (memcmp(got, want, 16) != 0) {
        failures++;
        printf("FAIL %s: got %08x %08x %08x %08x want %08x %08x %08x %08x\n", what,
               got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    }
}
static void expect_d(const char* what, const uint64_t* got, const uint64_t* want) {
    checks++;
    if (memcmp(got, want, 16) != 0) {
        failures++;
        printf("FAIL %s: got %016llx %016llx want %016llx %016llx\n", what,
               (unsigned long long)got[0], (unsigned long long)got[1],
               (unsigned long long)want[0], (unsigned long long)want[1]);
    }
}

#define QN1 0x7FC00001u   // quiet NaNs with distinct payloads
#define QN2 0x7FC00002u
#define SN3 0x7F800003u   // signalling NaN (quietens to 0x7FC00003)
#define NQN 0xFFC00007u   // negative quiet NaN
#define ONE 0x3F800000u
#define INF 0x7F800000u
#define NZ  0x80000000u
#define DN  0x7FC00000u   // ARM default NaN

// Every pair of special values through FADD, FSUB, FMUL and FDIV, with either source as the destination, by element, on
// .4s and .2s, and with FPCR.DN clear and set. The expected lanes come from FPProcessNaNs on the bits; where neither operand
// is a NaN only the kind of result is known here: +qNaN, or the scalar instruction's number.
static uint32_t arm_lane(char op, uint32_t a, uint32_t b, int dn) {
    const uint32_t quiet = 0x00400000u;
    #define IS_NAN(v) (((v) & 0x7fffffffu) > INF)
    if (IS_NAN(a) || IS_NAN(b)) {
        if (dn) return DN;
        if (IS_NAN(a) && !(a & quiet)) return a | quiet;
        if (IS_NAN(b) && !(b & quiet)) return b | quiet;
        return IS_NAN(a) ? a : b;
    }
    uint32_t r;
    #define SCALAR(insn) __asm__ volatile("fmov s0,%w1\n fmov s1,%w2\n " insn " s0,s0,s1\n fmov %w0,s0" : "=r"(r) : "r"(a), "r"(b) : "v0", "v1")
    if (op == '+') SCALAR("fadd"); else if (op == '-') SCALAR("fsub"); else if (op == '*') SCALAR("fmul"); else SCALAR("fdiv");
    #undef SCALAR
    return IS_NAN(r) ? DN : r;
    #undef IS_NAN
}
static void nan_pairs(void) {
    static const uint32_t v[] = {0, NZ, ONE, 0xC0000000u, INF, 0xFF800000u, QN1, 0xFFC00002u, SN3, 0xFF800004u, DN};
    enum { N = sizeof v / sizeof *v };
    for (int i = 0; i < 2 * N * N; ++i) {
        const int dn = i >= N * N;
        const uint64_t fpcr = (uint64_t)dn << 25, zero = 0;
        uint32_t a[4], b[4], first[4], second[4], element[4], half[4], w[4];
        for (int l = 0; l < 4; ++l) { const int k = (i + l * 37) % (N * N); a[l] = v[k % N]; b[l] = v[k / N]; }
        #define PAIRS(insn, op, lane) do { \
            __asm__ volatile("msr fpcr,%6\n ldr q0,[%0]\n ldr q31,[%1]\n b 1f\n 1: mov v1.16b,v0.16b\n mov v2.16b,v31.16b\n" \
                             insn " v1.4s,v1.4s,v31.4s\n " insn " v2.4s,v0.4s,v2.4s\n " insn " v3.4s,v0.4s,v31." lane "\n" \
                             insn " v4.2s,v0.2s,v31.2s\n str q1,[%2]\n str q2,[%3]\n str q3,[%4]\n str q4,[%5]\n msr fpcr,%7" \
                             :: "r"(a), "r"(b), "r"(first), "r"(second), "r"(element), "r"(half), "r"(fpcr), "r"(zero) \
                             : "v0", "v1", "v2", "v3", "v4", "v31", "memory"); \
            for (int l = 0; l < 4; ++l) w[l] = arm_lane(op, a[l], b[l], dn); \
            expect_s(insn " pair, Vd = Vn", first, w); expect_s(insn " pair, Vd = Vm", second, w); \
            if (lane[0] == 's') { uint32_t e[4]; for (int l = 0; l < 4; ++l) e[l] = arm_lane(op, a[l], b[2], dn); expect_s(insn " pair by element", element, e); } \
            w[2] = w[3] = 0; expect_s(insn " pair .2s", half, w); } while (0)
        PAIRS("fadd", '+', "4s"); PAIRS("fsub", '-', "4s"); PAIRS("fmul", '*', "s[2]"); PAIRS("fdiv", '/', "4s");
        #undef PAIRS
    }
}
// The same for d + a * b (FMLA) and d - a * b (FMLS), as FPMulAdd has it: the addend's NaN first, a new NaN for infinity times zero
// even then, and FMLS negates `a` with its NaN. In S and D; the values are the same ones in both widths.
#define SIGN64 0x8000000000000000u
#define INF64 0x7FF0000000000000u
#define QUIET64 0x0008000000000000u
static uint64_t arm_fma(uint64_t d, uint64_t a, uint64_t b, int minus, int dbl, int dn) {
    const uint64_t sign = dbl ? SIGN64 : NZ, inf = dbl ? INF64 : INF, quiet = dbl ? QUIET64 : 0x00400000u, none = inf | quiet;
    if (minus) a ^= sign;
    const uint64_t v[] = {d, a, b};
    #define IS_NAN(x) (((x) & ~sign) > inf)
    const int invalid = ((a & ~sign) == inf && !(b & ~sign)) || ((b & ~sign) == inf && !(a & ~sign));
    for (int i = 0; i < 3; ++i) if (IS_NAN(v[i]) && !(v[i] & quiet)) return dn ? none : v[i] | quiet;
    for (int i = 0; i < 3; ++i) if (IS_NAN(v[i])) return dn || invalid ? none : v[i];
    uint64_t r = 0;
    if (dbl) __asm__("fmov d0,%1\n fmov d1,%2\n fmov d2,%3\n fmadd d0,d1,d2,d0\n fmov %0,d0" : "=r"(r) : "r"(d), "r"(a), "r"(b) : "v0", "v1", "v2");
    else __asm__("fmov s0,%w1\n fmov s1,%w2\n fmov s2,%w3\n fmadd s0,s1,s2,s0\n fmov %w0,s0" : "=r"(r) : "r"(d), "r"(a), "r"(b) : "v0", "v1", "v2");
    return IS_NAN(r) ? none : r;
    #undef IS_NAN
}
// `pad` holds extra code: with more operations around it the one that is checked shares its NaN test.
#define TRIPLE(name, insn, r, e, pad) \
    __attribute__((noinline)) static void name(const void* d, const void* a, const void* b, void* out, uint64_t fpcr) { \
        __asm__ volatile("msr fpcr,%4\n ldr q0,[%0]\n ldr q1,[%1]\n ldr q2,[%2]\n movi v5.2d,#0\n b 1f\n 1: mov v3.16b,v0.16b\n mov v4.16b,v0.16b\n" \
                         insn " v3." r ",v1." r ",v2." r "\n" pad insn " v4." r ",v1." r ",v2." e "[1]\n b 2f\n 2: stp q3,q4,[%3]\n msr fpcr,xzr" \
                         :: "r"(d), "r"(a), "r"(b), "r"(out), "r"(fpcr) : "v0", "v1", "v2", "v3", "v4", "v5", "memory"); }
#define ALONE "b 3f\n 3:"
#define TWICE "fadd v5.4s,v5.4s,v5.4s\n"
TRIPLE(fmla_s, "fmla", "4s", "s", ALONE) TRIPLE(fmls_s, "fmls", "4s", "s", ALONE) TRIPLE(fmla_d, "fmla", "2d", "d", ALONE) TRIPLE(fmls_d, "fmls", "2d", "d", ALONE)
TRIPLE(fmla_s2, "fmla", "4s", "s", TWICE) TRIPLE(fmls_s2, "fmls", "4s", "s", TWICE) TRIPLE(fmla_d2, "fmla", "2d", "d", "") TRIPLE(fmls_d2, "fmls", "2d", "d", "")
TRIPLE(fmla_h, "fmla", "2s", "s", ALONE) TRIPLE(fmls_h, "fmls", "2s", "s", ALONE)
static void nan_triples(void) {
    static void (*const forms[2][5])(const void*, const void*, const void*, void*, uint64_t) =
        {{fmla_s, fmla_s2, fmla_d, fmla_d2, fmla_h}, {fmls_s, fmls_s2, fmls_d, fmls_d2, fmls_h}};
    static const uint32_t s[] = {0, NZ, ONE, 0xC0000000u, INF, 0xFF800000u, QN1, 0xFFC00002u, SN3, 0xFF800004u, DN};
    static const uint64_t w[] = {0, SIGN64, 0x3FF0000000000000u, 0xC000000000000000u, INF64, INF64 | SIGN64, INF64 | QUIET64 | 1,
                                 INF64 | SIGN64 | QUIET64 | 2, INF64 | 3, INF64 | SIGN64 | 4, INF64 | QUIET64};
    enum { N = sizeof s / sizeof *s, ALL = N * N * N };
    for (int i = 0; i < 2 * ALL; ++i)
        for (int minus = 0; minus < 2; ++minus)
            for (int form = 0; form < 5; ++form) {
                const int dbl = form == 2 || form == 3, half = form == 4, lanes = dbl ? 2 : 4, dn = i >= ALL;
                union { uint32_t s[4]; uint64_t d[2]; } d, a, b, got[2], want[2];
                memset(want, 0, sizeof want);
                for (int l = 0; l < lanes; ++l) {
                    // one lane takes the triple, the others a number or another triple
                    const int k = l == i % lanes ? i % ALL : i % 3 ? 2 + 2 * N + 2 * N * N : (i + l * 487) % ALL;
                    if (dbl) d.d[l] = w[k % N], a.d[l] = w[k / N % N], b.d[l] = w[k / N / N];
                    else d.s[l] = s[k % N], a.s[l] = s[k / N % N], b.s[l] = s[k / N / N];
                }
                for (int l = 0; l < (half ? 2 : lanes); ++l)
                    if (dbl) for (int e = 0; e < 2; ++e) want[e].d[l] = arm_fma(d.d[l], a.d[l], b.d[e ? 1 : l], minus, 1, dn);
                    else for (int e = 0; e < 2; ++e) want[e].s[l] = (uint32_t)arm_fma(d.s[l], a.s[l], b.s[e ? 1 : l], minus, 0, dn);
                forms[minus][form](&d, &a, &b, got, (uint64_t)dn << 25);
                ++checks;
                if (memcmp(got, want, sizeof got) && failures++ < 20)
                    printf("FAIL %s form %d triple %d dn %d: %016lx%016lx %016lx%016lx want %016lx%016lx %016lx%016lx\n", minus ? "fmls" : "fmla", form, i % ALL, dn,
                           got[0].d[1], got[0].d[0], got[1].d[1], got[1].d[0], want[0].d[1], want[0].d[0], want[1].d[1], want[1].d[0]);
            }
}
static void *worker(void *arg) { return arg; }
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--mt")) {
        pthread_t thread;
        if (pthread_create(&thread, 0, worker, 0) || pthread_join(thread, 0)) return 2;
    }
    uint32_t a[4], b[4], d[4];
    #define S4(x0, x1, x2, x3, arr) do { arr[0] = x0; arr[1] = x1; arr[2] = x2; arr[3] = x3; } while (0)

    // FADD: two quiet NaNs → first; quiet vs signalling → signalling;
    // inf + -inf → default NaN.
    S4(QN1, QN1, INF, ONE, a); S4(QN2, SN3, 0xFF800000u, ONE, b); S4(0, 0, 0, 0, d);
    OP_S("fadd", d, a, b);
    { uint32_t w[4] = {QN1, 0x7FC00003u, DN, 0x40000000u}; expect_s("fadd", d, w); }
    // FSUB with NaN in the second operand only: that NaN, quietened.
    S4(ONE, ONE, INF, 0, a); S4(QN2, SN3, INF, 0, b);
    OP_S("fsub", d, a, b);
    { uint32_t w[4] = {QN2, 0x7FC00003u, DN, 0}; expect_s("fsub", d, w); }
    // FMUL 0 * inf → default NaN.
    S4(0, NZ, ONE, ONE, a); S4(INF, INF, ONE, QN1, b);
    OP_S("fmul", d, a, b);
    { uint32_t w[4] = {DN, DN, ONE, QN1}; expect_s("fmul", d, w); }
    // FMAX/FMIN signed zeros and NaN propagation.
    S4(0, NZ, NZ, QN1, a); S4(NZ, 0, NZ, ONE, b);
    OP_S("fmax", d, a, b);
    { uint32_t w[4] = {0, 0, NZ, QN1}; expect_s("fmax", d, w); }
    OP_S("fmin", d, a, b);
    { uint32_t w[4] = {NZ, NZ, NZ, QN1}; expect_s("fmin", d, w); }
    // FMAXNM/FMINNM: a lone quiet NaN loses; a signalling NaN propagates.
    S4(QN1, ONE, SN3, QN1, a); S4(ONE, QN2, ONE, QN2, b);
    OP_S("fmaxnm", d, a, b);
    { uint32_t w[4] = {ONE, ONE, 0x7FC00003u, QN1}; expect_s("fmaxnm", d, w); }
    OP_S("fminnm", d, a, b);
    { uint32_t w[4] = {ONE, ONE, 0x7FC00003u, QN1}; expect_s("fminnm", d, w); }
    // FMLA: fused (exact (1+2^-23)^2 - (1+2^-22) = 2^-46), a quiet-NaN
    // addend with inf*0 → default NaN, NaN choice addend first.
    S4(0x3F800001u, 0, ONE, QN1, a); S4(0x3F800001u, INF, ONE, QN2, b);
    S4(0xBF800002u, 0x7FC00005u, QN2, 0x7FC00006u, d);
    OP_S("fmla", d, a, b);
    { uint32_t w[4] = {0x28800000u, DN, QN2, 0x7FC00006u}; expect_s("fmla", d, w); }
    // FMLS negates the multiplicand before FPMulAdd, so its NaN flips sign.
    S4(QN1, ONE, 0x3F800001u, ONE, a); S4(ONE, ONE, 0x3F800001u, ONE, b);
    S4(ONE, ONE, 0x3F800002u, 0x40000000u, d);
    OP_S("fmls", d, a, b);
    { uint32_t w[4] = {0xFFC00001u, 0, 0xA8800000u, ONE}; expect_s("fmls", d, w); }
    // FMULX: inf * 0 = 2 with the XOR of the signs.
    S4(INF, INF, 0xFF800000u, ONE, a); S4(0, NZ, NZ, 0x40000000u, b);
    OP_S("fmulx", d, a, b);
    { uint32_t w[4] = {0x40000000u, 0xC0000000u, 0x40000000u, 0x40000000u}; expect_s("fmulx", d, w); }
    // FABD clears the sign of a NaN result.
    S4(NQN, ONE, 0, 0, a); S4(ONE, NQN, ONE, 0, b);
    OP_S("fabd", d, a, b);
    { uint32_t w[4] = {0x7FC00007u, 0x7FC00007u, ONE, 0}; expect_s("fabd", d, w); }
    // FADDP: pairs of Vn then Vm, first NaN of each pair.
    S4(QN1, QN2, ONE, ONE, a); S4(SN3, QN1, INF, 0xFF800000u, b);
    OP_S("faddp", d, a, b);
    { uint32_t w[4] = {QN1, 0x40000000u, 0x7FC00003u, DN}; expect_s("faddp", d, w); }

    // Double precision: same NaN choice and +qNaN default.
    uint64_t da[2] = {0x7FF8000000000001ull, 0x7FF0000000000000ull};
    uint64_t db[2] = {0x7FF8000000000002ull, 0xFFF0000000000000ull};
    uint64_t dd[2] = {0, 0};
    OP_D("fadd", dd, da, db);
    { uint64_t w[2] = {0x7FF8000000000001ull, 0x7FF8000000000000ull}; expect_d("fadd.2d", dd, w); }
    uint64_t ea[2] = {0x7FF0000000000003ull, 0x8000000000000000ull};
    uint64_t eb[2] = {0x7FF8000000000004ull, 0x0000000000000000ull};
    OP_D("fmax", dd, ea, eb);
    { uint64_t w[2] = {0x7FF8000000000003ull, 0}; expect_d("fmax.2d", dd, w); }

    // Pin high guest registers, force cached blocks, and hit the cold path
    // with Vd == Vn / Vd == Vm. Q=0 must discard high NaNs and clear v_hi.
    #define ALIAS(insn, rd, rn, rm, form, suffix, w0, w1, w2, w3) do { \
        uint32_t x[4] = {QN1, SN3, INF, NZ}, y[4] = {QN2, ONE, 0, 0}; \
        uint32_t acc[4] = {SN3, QN2, INF, NZ}, out[4] = {0}; \
        uint32_t want[4] = {w0, w1, w2, w3}; \
        __asm__ volatile("b 1f\n 1: ldr q26,[%0]\n ldr q31,[%1]\n ldr q27,[%2]\n" \
                         insn " v" #rd "." form ",v" #rn "." form ",v" #rm suffix \
                         "\n str q" #rd ",[%3]\n b 2f\n 2:" \
                         :: "r"(x), "r"(y), "r"(acc), "r"(out) \
                         : "v26", "v27", "v31", "memory"); \
        expect_s(insn " alias " #rd " " form suffix, out, want); \
    } while (0)
    ALIAS("fadd",26,26,31,"4s",".4s", QN1,0x7FC00003u,INF,0);
    ALIAS("fadd",31,26,31,"4s",".4s", QN1,0x7FC00003u,INF,0);
    ALIAS("fadd",31,31,31,"2s",".2s", QN2,0x40000000u,0,0);
    ALIAS("fmul",31,26,31,"4s",".4s", QN1,0x7FC00003u,DN,NZ);
    ALIAS("fmla",26,26,31,"4s",".4s", QN1,0x7FC00003u,DN,NZ);
    ALIAS("fmls",31,26,31,"4s",".4s", QN2,0xFFC00003u,DN,0);
    ALIAS("fmul",31,26,31,"4s",".s[1]", QN1,0x7FC00003u,INF,NZ);
    ALIAS("fmulx",31,26,31,"4s",".s[2]", QN1,0x7FC00003u,0x40000000u,NZ);
    ALIAS("fmla",27,26,31,"4s",".s[2]", 0x7FC00003u,0x7FC00003u,DN,NZ);
    ALIAS("fmls",27,26,31,"4s",".s[1]", 0x7FC00003u,0xFFC00003u,DN,0);
    #undef ALIAS

    // Both numeric zero orders, and inactive high NaNs, on the native path.
    S4(0,NZ,QN1,SN3,a); S4(NZ,0,SN3,QN2,b);
    OP_S("fmaxnm",d,a,b);
    { uint32_t w[4]={0,0,0x7FC00003u,0x7FC00003u}; expect_s("maxnm zeros",d,w); }
    OP_S("fminnm",d,a,b);
    { uint32_t w[4]={NZ,NZ,0x7FC00003u,0x7FC00003u}; expect_s("minnm zeros",d,w); }
    S4(ONE,ONE,QN1,SN3,a); S4(ONE,ONE,SN3,QN2,b);
    __asm__ volatile("b 1f\n 1: ldr q26,[%0]\n ldr q31,[%1]\n fadd v26.2s,v26.2s,v31.2s\n str q26,[%2]\n b 2f\n 2:"
                     ::"r"(a),"r"(b),"r"(d):"v26","v31","memory");
    { uint32_t w[4]={0x40000000u,0x40000000u,0,0}; expect_s("Q0 inactive NaNs",d,w); }

    // A source written AFTER the guard is dirty on the next self-loop trip.
    // The slow path must commit that carried value and live GPR/NZCV state.
    S4(QN1,SN3,INF,0,a); S4(ONE,ONE,ONE,ONE,b);
    uint64_t flags = 0;
    #define LOOP(backedge) do { \
        __asm__ volatile("ldr q0,[%0]\n ldr q1,[%1]\n mov v2.16b,v1.16b\n mov x9,#2\n b 1f\n" \
                         "1: cmp x9,#1\n fadd v3.4s,v2.4s,v1.4s\n cset x10,eq\n mov v2.16b,v0.16b\n" \
                         "sub x9,x9,#1\n" backedge "\n str q3,[%2]\n str x10,[%3]" \
                         ::"r"(a),"r"(b),"r"(d),"r"(&flags) \
                         :"v0","v1","v2","v3","x9","x10","cc","memory"); \
        uint32_t w[4]={QN1,0x7FC00003u,INF,ONE}; \
        expect_s("loop carried " backedge,d,w); \
        ++checks; if (flags != 1) { ++failures; puts("FAIL cold-path NZCV"); } \
    } while (0)
    LOOP("cbnz x9,1b");
    LOOP("tbnz x9,#0,1b");
    LOOP("b.ne 1b");
    #undef LOOP

    // A NaN in the second result must not roll back or double-apply the
    // first. V31 aliases its multiplicand, and NZCV stays live past replay.
    S4(ONE,ONE,ONE,ONE,a); S4(QN2,SN3,INF,ONE,b);
    uint32_t second[4];
    __asm__ volatile("ldr q16,[%0]\n ldr q31,[%1]\n mov v30.16b,v16.16b\n"
                     "b 1f\n 1: cmp xzr,xzr\n fmla v30.4s,v16.4s,v16.4s\n"
                     "fmla v31.4s,v31.4s,v16.4s\n cset x9,eq\n str x9,[%4]\n"
                     "str q30,[%2]\n str q31,[%3]\n"
                     ::"r"(a),"r"(b),"r"(d),"r"(second),"r"(&flags)
                     :"v16","v30","v31","x9","cc","memory");
    { uint32_t w[4]={0x40000000u,0x40000000u,0x40000000u,0x40000000u};
      expect_s("FMA pair finite",d,w); }
    { uint32_t w[4]={QN2,0x7FC00003u,INF,0x40000000u};
      expect_s("FMA pair exceptional",second,w); }
    ++checks; if (flags != 1) { ++failures; puts("FAIL FMA pair NZCV"); }

    // Indexed FMA213 pair: first reads the second destination before
    // the second updates itself. A signaling NaN input to the first FMA forces replay.
    S4(ONE,SN3,ONE,ONE,a); S4(ONE,ONE,ONE,ONE,b);
    __asm__ volatile("ldr q30,[%0]\n ldr q31,[%1]\n b 1f\n"
                     "1: fmla v30.4s,v30.4s,v31.s[3]\n fmls v31.4s,v31.4s,v31.s[2]\n"
                     "str q30,[%2]\n str q31,[%3]\n"
                     ::"r"(a),"r"(b),"r"(d),"r"(second):"v30","v31","memory");
    { uint32_t w[4]={0x40000000u,0x7FC00003u,0x40000000u,0x40000000u};
      expect_s("indexed FMA pair alias",d,w); }
    { uint32_t w[4]={0,0,0,0};
      expect_s("indexed FMLS pair alias",second,w); }
    S4(ONE,ONE,ONE,ONE,a);

    // A signalling NaN partway through an indexed chain must see the
    // preceding accumulator and win over a quiet NaN in the last operation.
    S4(ONE,ONE,SN3,ONE,b);
    uint32_t c[4]={ONE,ONE,QN2,ONE};
    __asm__ volatile("ldr q16,[%0]\n ldr q17,[%1]\n ldr q18,[%2]\n mov v30.16b,v16.16b\n"
                     "b 1f\n 1: fmla v30.4s,v16.4s,v16.s[0]\n fmla v30.4s,v17.4s,v16.s[1]\n"
                     "fmla v30.4s,v16.4s,v16.s[2]\n fmla v30.4s,v18.4s,v16.s[3]\n str q30,[%3]\n"
                     ::"r"(a),"r"(b),"r"(c),"r"(d):"v16","v17","v18","v30","memory");
    { uint32_t w[4]={0x40A00000u,0x40A00000u,0x7FC00003u,0x40A00000u};
      expect_s("indexed FMA chain",d,w); }

    // Enter the same reduction with finite inputs, an invalid product,
    // a signaling NaN and finite inputs again. Overflow on the first
    // fused update must not become inf - inf on the second.
    for (int pass = 0; pass < 4; ++pass) {
        S4(0x7f7fffffu, ONE, pass == 1 ? INF : ONE, pass == 2 ? SN3 : ONE, a);
        S4(0x7f7fffffu, ONE, 0, ONE, b);
        __asm__ volatile("ldr q16,[%0]\n ldr q17,[%1]\n movi v30.4s,#0\n movi v31.4s,#0\n"
                         "mov x9,#7\n b 1f\n"
                         "1: fmla v30.4s,v16.4s,v17.4s\n fmla v31.4s,v16.4s,v17.4s\n"
                         "fmls v30.4s,v16.4s,v17.4s\n fmla v31.4s,v16.4s,v17.4s\n"
                         "subs x9,x9,#1\n b.ne 1b\n str q30,[%2]\n str q31,[%3]\n"
                         ::"r"(a),"r"(b),"r"(d),"r"(second):"v16","v17","v30","v31","x9","cc","memory");
        uint32_t w[4] = {INF, 0, pass == 1 ? DN : 0, pass == 2 ? 0xffc00003u : 0};
        expect_s("FMA reduction subtract", d, w);
        w[1] = 0x41600000u; // 14
        w[3] = pass == 2 ? 0x7fc00003u : w[1];
        expect_s("FMA reduction add", second, w);
    }

    // Only the first or the last group needs replay. In between,
    // independent clean updates must not clear an earlier failure.
    // Exercise stable infinities, 0 * infinity, signaling NaN and
    // opposite infinities (FMLA then FMLS in lane 2 of pass 3).
    for (int pass = 0; pass < 4; ++pass) {
        S4(INF, ONE, INF, INF, a);
        S4(pass == 1 ? 0 : ONE, ONE, pass == 3 ? INF : ONE, ONE, b);
        S4(ONE, ONE, pass == 2 ? SN3 : ONE, ONE, c);
        __asm__ volatile(
                         "ldr q16,[%1]\n ldr q17,[%2]\n ldr q18,[%3]\n"
                         "movi v0.4s,#0\n movi v1.4s,#0\n movi v2.4s,#0\n movi v3.4s,#0\n"
                         "mov x9,#5\n b 1f\n"
                         "1: fmla v0.4s,v16.4s,v17.4s\n fmla v1.4s,v17.4s,v17.4s\n"
                         "fmla v2.4s,v17.4s,v17.4s\n fmla v3.4s,v17.4s,v17.4s\n"
                         "fmls v1.4s,v18.4s,v16.s[0]\n"
                         "subs x9,x9,#1\n b.ne 1b\n str q0,[%0]\n str q1,[%4]\n"
                         ::"r"(d),"r"(a),"r"(b),"r"(c),"r"(second)
                         :"v0","v1","v2","v3","v16","v17","v18","x9","cc","memory");
        uint32_t w[4] = {pass == 1 ? DN : INF, 0x40a00000u, INF, INF};
        expect_s("guarded first pair", d, w);
        uint32_t z[4] = {0xff800000u, 0xff800000u, pass == 2 ? 0xffc00003u : pass == 3 ? DN : 0xff800000u, 0xff800000u};
        expect_s("guarded last single", second, z);
    }

    // Promote a non-loop block with 12 GPR results and NZCV live across
    // a pair and a chain. Enter through both a direct and an indirect
    // edge, and let either half take the out-of-line NaN replay.
    for (uint64_t i = 0; i < 4096; ++i) {
        uint64_t live[13];
        S4(ONE, ONE, ONE, ONE, a);
        S4((i & 2) ? SN3 : ONE, ONE, ONE, (i & 4) ? SN3 : ONE, b);
        __asm__ volatile(
            "ldr q0,[%0]\n ldr q1,[%0]\n ldr q2,[%1]\n ldr q3,[%0]\n"
            "tbz %2,#0,1f\n adr x16,1f\n br x16\n"
            "1: .irp r,4,5,6,7,8,9,10,11,12,13,14,15\n add x\\r,%2,#\\r\n .endr\n"
            "cmp %2,#3072\n fmla v0.4s,v2.4s,v3.s[1]\n fmla v1.4s,v3.4s,v2.s[3]\n"
            "fmla v0.4s,v3.4s,v3.s[2]\n fmla v0.4s,v3.4s,v3.s[1]\n"
            "cset x16,hs\n str x16,[%3,#96]\n stp x4,x5,[%3]\n stp x6,x7,[%3,#16]\n"
            "stp x8,x9,[%3,#32]\n stp x10,x11,[%3,#48]\n stp x12,x13,[%3,#64]\n"
            "stp x14,x15,[%3,#80]\n str q0,[%4]\n str q1,[%5]\n"
            :: "r"(a), "r"(b), "r"(i), "r"(live), "r"(d), "r"(second)
            : "x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16",
              "v0","v1","v2","v3","cc","memory");
        int bad = live[12] != (i >= 3072);
        for (unsigned r = 0; r < 12; ++r) bad |= live[r] != i + r + 4;
        for (unsigned r = 0; r < 4; ++r) {
            bad |= d[r] != (b[r] == SN3 ? 0x7FC00003u : 0x40800000u);
            bad |= second[r] != (b[3] == SN3 ? 0x7FC00003u : 0x40000000u);
        }
        ++checks;
        if (bad) { ++failures; printf("FAIL FMA live GPRs at %lu\n", (unsigned long)i); break; }
    }

    nan_pairs();
    nan_triples();

    if (failures) {
        printf("%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d/%d checks passed\n", checks, checks);
    return 0;
}
