/* jit_fp_runs.c — scalar float operations that share one NaN test, compares that feed selects, and LDP of S registers.
 *
 * FrostJIT tests only the last results of a run of operations for a NaN and repeats the whole run when it finds one (ScalarRuns.cpp).
 * Here each run executes once as a whole and once with every operation in a block of its own; all 128 bits of every register must
 * agree, for numbers, zeros, infinities and quiet and signalling NaNs, with bits left above the inputs, and with FPCR.DN.
 * The selects are checked against the condition worked out in C, with NZCV read afterwards and with NZCV overwritten.
 * A run with a guest load or store in it is done with a good and with a bad address: the signal handler must find the same registers
 * in both forms, whatever NaNs the operations before the fault made.
 * A pair load whose second half faults must leave both registers alone. (Arm leaves them undefined; QEMU writes the first and fails that check.)
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

typedef struct { uint64_t lo, hi; } V;
static int failures;

#define LOAD "ldp q0, q1, [%0]\n ldp q2, q3, [%0, #32]\n ldp q4, q5, [%0, #64]\n ldp q6, q7, [%0, #96]\n"
#define STORE "stp q0, q1, [%0]\n stp q2, q3, [%0, #32]\n stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]\n"
#define ASM(code) __asm__ volatile(LOAD code STORE : : "r"(v) : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "memory", "cc")
/* A branch to the next instruction ends the block. */
#define ALONE "b 9f\n 9:\n"

/* Each run in S and D: O(op) is one operation, S or D goes in for the letter r. */
#define ROTATE(O, r) /* two products and a sum, twice; both products overwrite a factor */ \
    O("fmul " r "4, " r "2, " r "0\n") O("fmul " r "5, " r "3, " r "1\n") O("fsub " r "4, " r "4, " r "5\n") \
    O("fmul " r "0, " r "3, " r "0\n") O("fmul " r "1, " r "2, " r "1\n") O("fadd " r "0, " r "0, " r "1\n")
#define CHAIN(O, r)  /* one result at the end, through every kind of operation */ \
    O("fnmul " r "0, " r "0, " r "1\n") O("fneg " r "4, " r "0\n") O("fmadd " r "4, " r "4, " r "2, " r "3\n") \
    O("fabs " r "4, " r "4\n") O("fsqrt " r "5, " r "4\n") O("fdiv " r "5, " r "5, " r "1\n") \
    O("fabd " r "5, " r "5, " r "3\n") O("fmov " r "6, " r "5\n")
#define FUSED(O, r)  /* the four fused forms, in place and with the result over a factor */ \
    O("fmadd " r "0, " r "1, " r "2, " r "0\n") O("fmsub " r "1, " r "1, " r "2, " r "0\n") \
    O("fnmadd " r "2, " r "2, " r "3, " r "1\n") O("fnmsub " r "4, " r "2, " r "3, " r "0\n")
#define WIDE(O, r)   /* four results nothing uses: more than one test covers */ \
    O("fadd " r "4, " r "0, " r "1\n") O("fsub " r "5, " r "1, " r "2\n") O("fmul " r "6, " r "2, " r "3\n") \
    O("fdiv " r "7, " r "3, " r "0\n")
#define BETWEEN(O, r) /* integer work between the operations stays out of it */ \
    O("fmul " r "4, " r "0, " r "1\n") O("mov x9, #7\n add x9, x9, #1\n") O("fadd " r "4, " r "4, " r "2\n") \
    O("fsub " r "0, " r "4, " r "3\n")
#define WHOLE(op) op
#define SPLIT(op) op ALONE

#define RUN(name) \
    __attribute__((noinline)) static void name##_s(V* v) { ASM(name(WHOLE, "s")); } \
    __attribute__((noinline)) static void name##_d(V* v) { ASM(name(WHOLE, "d")); } \
    __attribute__((noinline)) static void name##_s1(V* v) { ASM(name(SPLIT, "s")); } \
    __attribute__((noinline)) static void name##_d1(V* v) { ASM(name(SPLIT, "d")); }
RUN(ROTATE) RUN(CHAIN) RUN(FUSED) RUN(WIDE) RUN(BETWEEN)

static const struct { const char* name; void (*whole[2])(V*); void (*split[2])(V*); } kRuns[] = {
#define ROW(name) {#name, {name##_s, name##_d}, {name##_s1, name##_d1}}
    ROW(ROTATE), ROW(CHAIN), ROW(FUSED), ROW(WIDE), ROW(BETWEEN),
};
static const uint32_t kSingle[] = {0x3fc00000, 0xc0200000, 0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc12345, 0xffc54321, 0x7f812345};
static const uint64_t kDouble[] = {0x3ff8000000000000, 0xc004000000000000, 0, 0x8000000000000000, 0x7ff0000000000000, 0xfff0000000000000,
                                   0x7ff8000012345678, 0xfff8000087654321, 0x7ff0000012345678};
enum { kValues = 9 };

static void runs(void) {
    for (unsigned dn = 0; dn < 2; ++dn) {
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"((uint64_t)dn << 25));
        for (unsigned r = 0; r < sizeof kRuns / sizeof *kRuns; ++r)
            for (int dbl = 0; dbl < 2; ++dbl)
                for (int pick = 0; pick < kValues * kValues * kValues * kValues; ++pick) {
                    V a[8], b[8];
                    for (int i = 0, p = pick; i < 8; ++i, p /= kValues) {
                        const int at = i < 4 ? p % kValues : i;
                        /* half of the inputs have something above the value */
                        const uint64_t above = (pick + i) & 1 ? 0xdeadbeef00000000 : 0;
                        a[i].lo = dbl ? kDouble[at] : kSingle[at] | above;
                        a[i].hi = above;
                    }
                    memcpy(b, a, sizeof a);
                    kRuns[r].whole[dbl](a);
                    kRuns[r].split[dbl](b);
                    if (memcmp(a, b, sizeof a) && failures++ < 10)
                        for (int i = 0; i < 8; ++i)
                            if (memcmp(&a[i], &b[i], sizeof *a))
                                printf("FAIL: %s %c case %d dn %u v%d: %016lx%016lx, alone %016lx%016lx\n", kRuns[r].name, dbl ? 'd' : 's',
                                       pick, dn, i, a[i].hi, a[i].lo, b[i].hi, b[i].lo);
                }
    }
    __asm__ volatile("msr fpcr, xzr\n isb");
}

/* What `cc` says after NZCV. */
static int holds(int cc, unsigned nzcv) {
    const int n = nzcv >> 3 & 1, z = nzcv >> 2 & 1, c = nzcv >> 1 & 1, v = nzcv & 1;
    const int even[] = {z, c, n, v, c && !z, n == v, n == v && !z};
    return even[cc >> 1] ^ (cc & 1);
}
typedef struct { float value, second; uint64_t index, nzcv; } Pick;
/* fcmp, two selects that also overwrite the compare's operands, an index and, in `live`, the flags; `dead` overwrites them. */
#define SELECT(cc) \
    __attribute__((noinline)) static Pick live_##cc(float a, float b) { \
        Pick p; \
        __asm__("fcmp %s4, %s5\n fcsel %s0, %s4, %s5, " #cc "\n csel %2, %6, %7, " #cc "\n fcsel %s1, %s5, %s4, " #cc "\n mrs %3, nzcv" \
                : "=&w"(p.value), "=&w"(p.second), "=&r"(p.index), "=&r"(p.nzcv) : "w"(a), "w"(b), "r"(11L), "r"(22L) : "cc"); \
        return p; \
    } \
    __attribute__((noinline)) static Pick dead_##cc(float a, float b) { \
        Pick p; \
        register float x __asm__("s16") = a, y __asm__("s17") = b; \
        __asm__("fcmp s16, s17\n fcsel s16, s16, s17, " #cc "\n csel %w2, %w4, %w5, " #cc "\n cmp %w2, #11\n cset %w3, eq" \
                : "+w"(x), "+w"(y), "=&r"(p.index), "=r"(p.nzcv) : "r"(11L), "r"(22L) : "cc"); \
        p.value = x; p.second = y; \
        return p; \
    } \
    __attribute__((noinline)) static Pick zero_##cc(float a, float b) { \
        Pick p = {0, 0, 0, 0}; \
        __asm__("fcmp %s2, #0.0\n fcsel %s0, %s2, %s3, " #cc "\n mrs %1, nzcv" : "=&w"(p.value), "=r"(p.nzcv) : "w"(a), "w"(b) : "cc"); \
        return p; \
    }
#define ALL(X) X(eq) X(ne) X(cs) X(cc) X(mi) X(pl) X(vs) X(vc) X(hi) X(ls) X(ge) X(lt) X(gt) X(le)
ALL(SELECT)
#define LIVE(cc) live_##cc,
#define DEAD(cc) dead_##cc,
#define ZERO(cc) zero_##cc,
static Pick (*const kLive[])(float, float) = {ALL(LIVE)};
static Pick (*const kDead[])(float, float) = {ALL(DEAD)};
static Pick (*const kZero[])(float, float) = {ALL(ZERO)};

static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static unsigned compare(float a, float b) { return a != a || b != b ? 3 : a < b ? 8 : a == b ? 6 : 2; }
static void selects(void) {
    for (int cc = 0; cc < 14; ++cc)
        for (int i = 0; i < kValues; ++i)
            for (int j = 0; j < kValues; ++j) {
                float a, b;
                memcpy(&a, &kSingle[i], 4);
                memcpy(&b, &kSingle[j], 4);
                const unsigned f = compare(a, b);
                const int yes = holds(cc, f);
                const Pick l = kLive[cc](a, b), d = kDead[cc](a, b), z = kZero[cc](a, b);
                if ((bits(l.value) != bits(yes ? a : b) || bits(l.second) != bits(yes ? b : a) || l.index != (yes ? 11 : 22) ||
                     l.nzcv != (uint64_t)f << 28) && failures++ < 10)
                    printf("FAIL: select, flags read, cond %d values %d %d\n", cc, i, j);
                if ((bits(d.value) != bits(yes ? a : b) || bits(d.second) != bits(b) || d.index != (yes ? 11 : 22) ||
                     d.nzcv != (uint64_t)yes) && failures++ < 10)
                    printf("FAIL: select, flags overwritten, cond %d values %d %d\n", cc, i, j);
                const unsigned f0 = compare(a, 0);
                if ((bits(z.value) != bits(holds(cc, f0) ? a : b) || z.nzcv != (uint64_t)f0 << 28) && failures++ < 10)
                    printf("FAIL: select after a compare with zero, cond %d values %d %d\n", cc, i, j);
            }
}

static volatile sig_atomic_t faults;
static V at_fault[8];
static void on_fault(int sig, siginfo_t* info, void* context) {
    (void)sig; (void)info;
    ++faults;
    struct fpsimd_context* fp = (struct fpsimd_context*)((ucontext_t*)context)->uc_mcontext.__reserved;
    if (fp->head.magic == FPSIMD_MAGIC) memcpy(at_fault, fp->vregs, sizeof at_fault);
    ((ucontext_t*)context)->uc_mcontext.pc += 4;
}
__attribute__((noinline)) static void load_pair(const float* from, float out[2]) {
    __asm__ volatile("fmov s0, #1.0\n fmov s1, #2.0\n ldp s0, s1, [%0]\n stp s0, s1, [%1]" : : "r"(from), "r"(out) : "v0", "v1", "memory");
}
static void pairs(void) {
    const long page = sysconf(_SC_PAGESIZE);
    char* at = mmap(0, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    float* last = (float*)(at + page) - 2;
    float out[2];
    last[0] = 5; last[1] = 6;
    munmap(at + page, page);
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    load_pair(last, out);
    if (faults || out[0] != 5 || out[1] != 6) { ++failures; printf("FAIL: pair load\n"); }
    load_pair(last + 1, out);  /* the second half is behind the end */
    if (faults != 1 || out[0] != 1 || out[1] != 2) { ++failures; printf("FAIL: faulting pair load: %d faults, %g %g\n", (int)faults, out[0], out[1]); }
}

/* An access in the middle of a run. The product before it overwrites a factor, so the run keeps the old value somewhere. */
#define ACCESS(O, r, access) \
    O("fmul " r "4, " r "0, " r "1\n") O("fmul " r "0, " r "2, " r "0\n") O("fsub " r "1, " r "4, " r "3\n") access "\n" ALONE_##O \
    O("fadd " r "5, " r "4, " r "0\n") O("fadd " r "5, " r "5, " r "1\n") O("fadd " r "5, " r "5, " r "6\n")
#define ALONE_WHOLE
#define ALONE_SPLIT ALONE
#define ACCESS_FN(name, r, access) \
    __attribute__((noinline)) static void name##_whole(V* v, void* at) { \
        __asm__ volatile(LOAD ACCESS(WHOLE, r, access) STORE : : "r"(v), "r"(at) \
                         : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "x9", "memory", "cc"); } \
    __attribute__((noinline)) static void name##_split(V* v, void* at) { \
        __asm__ volatile(LOAD ACCESS(SPLIT, r, access) STORE : : "r"(v), "r"(at) \
                         : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "x9", "memory", "cc"); }
ACCESS_FN(load_s, "s", "ldr s6, [%1]")
ACCESS_FN(load_d, "d", "ldr d6, [%1]")
ACCESS_FN(load_pair_s, "s", "ldp s6, s7, [%1]")
ACCESS_FN(load_x, "d", "ldr x9, [%1]")
ACCESS_FN(store_input, "s", "str s2, [%1]")
ACCESS_FN(store_result, "s", "str s1, [%1]")
ACCESS_FN(store_x, "d", "str xzr, [%1]")
static void (*const kAccess[][2])(V*, void*) = {{load_s_whole, load_s_split}, {load_d_whole, load_d_split}, {load_pair_s_whole, load_pair_s_split},
    {load_x_whole, load_x_split}, {store_input_whole, store_input_split}, {store_result_whole, store_result_split}, {store_x_whole, store_x_split}};
static void accesses(int faulting) {
    void* bad = mmap(0, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (unsigned f = 0; f < sizeof kAccess / sizeof *kAccess; ++f)
        for (int dbl = 0; dbl < 2; ++dbl)
            for (int fault = 0; fault <= faulting; ++fault)
                for (int pick = 0; pick < kValues * kValues * kValues * kValues; pick += fault ? 7 : 1) {
                    V start[8], end[2][8], seen[2][8];
                    uint64_t memory[2][2];
                    for (int i = 0, p = pick; i < 8; ++i, p /= kValues) {
                        const int at = i < 4 ? p % kValues : i;
                        start[i].lo = dbl ? kDouble[at] : kSingle[at];
                        start[i].hi = i & 1 ? 0x1234567800000000 : 0;
                    }
                    for (int form = 0; form < 2; ++form) {
                        memory[form][0] = 0x40490fdb3f800000; memory[form][1] = 0x4000000000000000;
                        memcpy(end[form], start, sizeof start);
                        memset(at_fault, 0, sizeof at_fault);
                        const int before = faults;
                        kAccess[f][form](end[form], fault ? bad : memory[form]);
                        if (faults != before + fault && failures++ < 10) printf("FAIL: access %u: %d faults\n", f, (int)faults - before);
                        memcpy(seen[form], at_fault, sizeof at_fault);
                    }
                    if ((memcmp(end[0], end[1], sizeof *end) || memcmp(seen[0], seen[1], sizeof *seen) || memcmp(memory[0], memory[1], sizeof *memory)) &&
                        failures++ < 10)
                        printf("FAIL: access %u %c case %d%s: %s differs\n", f, dbl ? 'd' : 's', pick, fault ? " with a fault" : "",
                               memcmp(seen[0], seen[1], sizeof *seen) ? "what the handler saw" : memcmp(end[0], end[1], sizeof *end) ? "the end" : "memory");
                }
}

int main(int argc, char** argv) {
    const int faulting = argc < 2 || strcmp(argv[1], "no-fault");  /* frost-run delivers no signals */
    runs();
    selects();
    if (faulting) pairs();
    accesses(faulting);
    printf(failures ? "jit_fp_runs: %d FAILED\n" : "jit_fp_runs: ALL PASS\n", failures);
    return failures != 0;
}
