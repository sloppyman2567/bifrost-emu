// Loops that add up in one scalar float register (s += x, s += x * y). FrostJIT updates that register in place when the bits
// above it are zero, and checks them where the loop is entered (CodeGen/FloatSIMD/VectorCache.cpp). Each loop runs with zeros and
// with a leftover vector there, with NaN results on the way, and with a fault on the first or a later pass, whose handler must
// see all 128 bits as Arm leaves them. Inputs are small integers and powers of two, so every expected value is exact.
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

typedef struct { uint64_t lo, hi; } Q;
enum { N = 16 };
static const Q kZero = {0, 0};
static const Q kLeftover = {UINT64_C(0xa5a5a5a500000000), UINT64_C(0x5a5a5a5a5a5a5a5a)};
static const Q kLowLeftover = {UINT64_C(0xa5a5a5a500000000), 0};  // only a single has bits above it here
static __thread int checks, failures;
// A loop keeps its copies once it met a leftover, so everything runs without any first, on threads too. That makes the loops hot, and
// a hot caller runs the first pass itself: with the argument "leftovers" they come first, while a loop is still entered at its head.
static int leftovers;

static void expect(const char* what, Q got, uint64_t lo, uint64_t hi) {
    checks++;
    if (got.lo == lo && got.hi == hi) return;
    if (failures++ < 20)
        printf("FAIL %s: %016llx:%016llx, expected %016llx:%016llx\n", what, (unsigned long long)got.hi,
               (unsigned long long)got.lo, (unsigned long long)hi, (unsigned long long)lo);
}
static uint64_t bits_s(double v) { float f = (float)v; uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t bits_d(double v) { uint64_t u; memcpy(&u, &v, 8); return u; }

// The branch in front of the loop ends a block, so the loop is entered at its own head with v0 as `acc` left it.
#define LOOP(name, load, body) \
    static __attribute__((noinline)) Q name(Q acc, const void* x, const void* y, long n) { \
        __asm__ volatile("ldr q0, %[acc]\n cbz %[n], 2f\n1:\n" load body "\n subs %[n], %[n], #1\n b.ne 1b\n2: str q0, %[acc]\n" \
            : [acc]"+m"(acc), [x]"+r"(x), [y]"+r"(y), [n]"+r"(n) : : "v0", "v1", "v2", "v3", "cc", "memory"); \
        return acc; \
    }
#define LOAD_S "ldr s1, [%[x]], #4\n ldr s2, [%[y]], #4\n"
#define LOAD_D "ldr d1, [%[x]], #8\n ldr d2, [%[y]], #8\n"
#define BOTH(op, body_s, body_d) LOOP(op##_s, LOAD_S, body_s) LOOP(op##_d, LOAD_D, body_d)
BOTH(fmadd, "fmadd s0, s1, s2, s0", "fmadd d0, d1, d2, d0")
BOTH(fmsub, "fmsub s0, s1, s2, s0", "fmsub d0, d1, d2, d0")
BOTH(fadd, "fadd s0, s0, s1", "fadd d0, d0, d1")
BOTH(fadd_second, "fadd s0, s1, s0", "fadd d0, d1, d0")
BOTH(fsub, "fsub s0, s0, s1", "fsub d0, d0, d1")
BOTH(fsub_second, "fsub s0, s1, s0", "fsub d0, d1, d0")
BOTH(fmul, "fmul s0, s0, s1", "fmul d0, d0, d1")
BOTH(fmul_second, "fmul s0, s1, s0", "fmul d0, d1, d0")
BOTH(fdiv, "fdiv s0, s0, s1", "fdiv d0, d0, d1")
BOTH(fmla_lane, "ins v3.s[1], v2.s[0]\n fmla s0, s1, v3.s[1]", "ins v3.d[1], v2.d[0]\n fmla d0, d1, v3.d[1]")
BOTH(twice, "fadd s0, s0, s1\n fmadd s0, s1, s2, s0", "fadd d0, d0, d1\n fmadd d0, d1, d2, d0")
// The double leaves bits above the single: the next pass has to clear them.
LOOP(narrow_then_wide, "ldr s1, [%[x]], #4\n fmov d2, #1.0\n", "fadd s0, s0, s1\n fadd d0, d0, d2")
// Two sums. The second one starts from a copy of the first.
static __attribute__((noinline)) void pair(Q acc[2], const float* x, const double* y, long n) {
    __asm__ volatile("ldp q0, q3, [%[acc]]\n cbz %[n], 2f\n1: ldr s1, [%[x]], #4\n ldr d2, [%[y]], #8\n"
        "fadd s0, s0, s1\n fmadd d3, d2, d2, d3\n subs %[n], %[n], #1\n b.ne 1b\n2: stp q0, q3, [%[acc]]\n"
        : [x]"+r"(x), [y]"+r"(y), [n]"+r"(n) : [acc]"r"(acc) : "v0", "v1", "v2", "v3", "cc", "memory");
}

typedef Q (*Loop)(Q, const void*, const void*, long);
static Q start(Q above, uint64_t value, int dbl) {
    return dbl ? (Q){value, above.hi} : (Q){(above.lo & ~UINT64_C(0xffffffff)) | value, above.hi};
}

static void values(void) {
    float xs[N], ys[N], ps[N];
    double xd[N], yd[N], pd[N];
    long sum = 0, products = 0, alternating = 1;
    int exponent = 0;
    for (int i = 0; i < N; i++) {
        const int k = i % 5 - 1;
        xs[i] = xd[i] = i + 1; ys[i] = yd[i] = 3 * i - 7;
        ps[i] = pd[i] = k < 0 ? 0.5 : 1 << k;
        sum += i + 1; products += (long)(i + 1) * (3 * i - 7); alternating = i + 1 - alternating; exponent += k;
    }
    double scale = 1;
    for (int e = exponent; e > 0; e--) scale *= 2;
    const struct { const char* name; Loop s, d; const void *x, *xd; double result; } loops[] = {
        {"fmadd", fmadd_s, fmadd_d, xs, xd, 1 + products}, {"fmsub", fmsub_s, fmsub_d, xs, xd, 1 - products},
        {"fadd", fadd_s, fadd_d, xs, xd, 1 + sum}, {"fadd second", fadd_second_s, fadd_second_d, xs, xd, 1 + sum},
        {"fsub", fsub_s, fsub_d, xs, xd, 1 - sum}, {"fsub second", fsub_second_s, fsub_second_d, xs, xd, alternating},
        {"fmul", fmul_s, fmul_d, ps, pd, scale}, {"fmul second", fmul_second_s, fmul_second_d, ps, pd, scale},
        {"fdiv", fdiv_s, fdiv_d, ps, pd, 1 / scale}, {"fmla lane", fmla_lane_s, fmla_lane_d, xs, xd, 1 + products},
        {"twice", twice_s, twice_d, xs, xd, 1 + sum + products},
    };
    // Clean, then with a leftover vector, then clean again: the loop is translated once more in between.
    for (unsigned i = 0; i < sizeof loops / sizeof *loops; i++) {
        const Q above[] = {kZero, i & 1 ? kLeftover : kLowLeftover, kLeftover, kZero};
        for (int j = 0; j < (leftovers ? 4 : 1); j++) {
            expect(loops[i].name, loops[i].s(start(above[j], bits_s(1), 0), loops[i].x, ys, N), bits_s(loops[i].result), 0);
            expect(loops[i].name, loops[i].d(start(above[j], bits_d(1), 1), loops[i].xd, yd, N), bits_d(loops[i].result), 0);
            expect("no pass", loops[i].s(start(above[j], bits_s(1), 0), loops[i].x, ys, 0),
                   start(above[j], bits_s(1), 0).lo, above[j].hi);
        }
    }
    const Q above[] = {kZero, kLeftover, kZero};
    for (int j = 0; j < (leftovers ? 3 : 1); j++) {
        expect("narrow then wide", narrow_then_wide(start(above[j], bits_s(1), 0), xs, ys, N), bits_d(1), 0);
        // Either sum alone can hold the leftover.
        for (int second = 0; second < 2; second++) {
            Q acc[2] = {start(second ? kZero : above[j], bits_s(1), 0), start(second ? above[j] : kZero, bits_d(1), 1)};
            pair(acc, xs, xd, N);
            expect("pair single", acc[0], bits_s(1 + sum), 0);
            expect("pair double", acc[1], bits_d(1 + N * (N + 1) * (2 * N + 1) / 6), 0);
        }
    }
}

// A NaN result takes the interpreter's step, which needs the sum from before the update.
static void nans(void) {
    const uint32_t inf = 0x7f800000u, minus_inf = 0xff800000u, one = 0x3f800000u, payload = 0x7fc12345u, zero = 0;
    const uint32_t cancel[] = {one, inf, one, minus_inf, one}, quiet[] = {one, one, payload, one, inf};
    const uint32_t ones[] = {one, one, one, one, one}, zeros[] = {one, one, zero, one, one};
    const Q above[] = {kZero, kLeftover};
    for (int j = 0; j < 1 + leftovers; j++) {
        const Q s = start(above[j], one, 0);
        expect("inf - inf", fadd_s(s, cancel, ones, 5), 0x7fc00000u, 0);
        expect("inf - inf, second", fadd_second_s(s, cancel, ones, 5), 0x7fc00000u, 0);
        expect("inf - inf, fused", fmadd_s(s, cancel, ones, 5), 0x7fc00000u, 0);
        expect("before inf - inf", fadd_s(s, cancel, ones, 3), inf, 0);
        expect("payload", fadd_s(s, quiet, ones, 5), payload, 0);
        expect("payload, fused", fmadd_s(s, quiet, ones, 5), payload, 0);
        expect("inf * 0", fmul_s(start(above[j], inf, 0), zeros, ones, 5), 0x7fc00000u, 0);
        expect("0 / 0", fdiv_s(start(above[j], zero, 0), zeros, ones, 5), 0x7fc00000u, 0);
    }
    const uint64_t dinf = UINT64_C(0x7ff0000000000000), done = UINT64_C(0x3ff0000000000000);
    const uint64_t dcancel[] = {done, dinf, dinf | UINT64_C(1) << 63, done}, dones[] = {done, done, done, done};
    for (int j = 0; j < 1 + leftovers; j++) {
        expect("inf - inf, double", fadd_d(start(above[j], done, 1), dcancel, dones, 4), UINT64_C(0x7ff8000000000000), 0);
        expect("inf - inf, fused double", fmadd_d(start(above[j], done, 1), dcancel, dones, 4), UINT64_C(0x7ff8000000000000), 0);
    }
}

static __thread Q seen;
static __thread volatile int faults;
static __thread void* volatile closed_page;
static void on_fault(int sig, siginfo_t* info, void* context) {
    (void)sig; (void)info;
    const ucontext_t* uc = context;
    const unsigned char* record = (const unsigned char*)uc->uc_mcontext.__reserved;
    for (uint32_t head[2]; memcpy(head, record, 8), head[0]; record += head[1])
        if (head[0] == 0x46508001u) memcpy(&seen, record + 16, 16);  // FPSIMD_MAGIC: v0
    faults++;
    mprotect(closed_page, 4096, PROT_READ | PROT_WRITE);
}
// The page opens on the first fault, so the load runs again and the loop goes on to the right sum.
static void fault_at(unsigned char* pages, int pass, Q above, int dbl, Loop loop, int fused) {
    const int size = dbl ? 8 : 4;
    unsigned char y[N * 8], *x = pages + 4096 - pass * size;
    long sum = 1, before = 1;
    for (int i = 0; i < N; i++) {
        const float s = i + 1, s2 = 2;
        const double d = i + 1, d2 = 2;
        memcpy(x + i * size, dbl ? (const void*)&d : &s, size);
        memcpy(y + i * size, dbl ? (const void*)&d2 : &s2, size);
        if (i == pass) before = sum;
        sum += (fused ? 2 : 1) * (i + 1);
    }
    closed_page = pages + 4096;
    faults = 0;
    mprotect(closed_page, 4096, PROT_NONE);
    const Q acc = start(above, dbl ? bits_d(1) : bits_s(1), dbl), end = loop(acc, x, y, N);
    expect("one fault", (Q){(uint64_t)faults, 0}, 1, 0);
    if (pass) expect("the handler sees the sum so far", seen, dbl ? bits_d(before) : bits_s(before), 0);
    else expect("the handler sees the first value", seen, acc.lo, acc.hi);
    expect("the sum after a fault", end, dbl ? bits_d(sum) : bits_s(sum), 0);
}
static void fault_passes(void) {
    unsigned char* pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const Q above[] = {kZero, kLeftover, kZero};
    for (int j = 0; j < (leftovers ? 3 : 1); j++)
        for (int pass = 0; pass < 4; pass++) {
            fault_at(pages, pass, above[j], 0, fmadd_s, 1);
            fault_at(pages, pass, above[j], 1, fmadd_d, 1);
            fault_at(pages, pass, above[j], 0, fadd_s, 0);
            fault_at(pages, pass, above[j], 1, fadd_second_d, 0);
        }
    munmap(pages, 8192);
}

static void* everything(void* faulting) {
    if (faulting) fault_passes();
    for (int i = 0; i < 2500; i++) { values(); nans(); }  // past the count that makes a loop hot
    if (faulting) fault_passes();
    return (void*)(intptr_t)failures;
}
int main(int argc, char** argv) {
    int faulting = 1, threaded = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "no-fault")) faulting = 0;
        if (!strcmp(argv[i], "single")) threaded = 0;
        if (!strcmp(argv[i], "leftovers")) leftovers = 1;
    }
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    if (faulting) sigaction(SIGSEGV, &action, NULL);
    void* const arg = faulting ? &action : NULL;
    for (; leftovers < 2; leftovers++) {
        everything(arg);
        pthread_t threads[3];
        for (int i = 0; i < 3 * threaded; i++) pthread_create(&threads[i], NULL, everything, arg);
        for (int i = 0; i < 3 * threaded; i++) {
            void* failed;
            pthread_join(threads[i], &failed);
            failures += (int)(intptr_t)failed;
        }
    }
    printf("%d checks failed, %d made on the main thread\n", failures, checks);
    puts(failures ? "jit_fp_accumulator: FAIL" : "jit_fp_accumulator: ALL PASS");
    return failures != 0;
}
