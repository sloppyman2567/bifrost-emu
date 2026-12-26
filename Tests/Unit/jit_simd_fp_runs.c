/* jit_simd_fp_runs.c — vector float operations that share one NaN test (ScalarRuns.cpp).
 *
 * Like jit_fp_runs.c for whole Q registers: each run executes once as a whole and once with every operation in a block of its own, and
 * all 128 bits of every register must agree. Each lane gets values of its own, so a NaN is often in one lane only.
 * A run with a guest load or store in it is done with a good and with a bad address: the signal handler must find the same registers.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

typedef struct { uint64_t lo, hi; } V;
static int failures;

#define LOAD "ldp q0, q1, [%0]\n ldp q2, q3, [%0, #32]\n ldp q4, q5, [%0, #64]\n ldp q6, q7, [%0, #96]\n"
#define STORE "stp q0, q1, [%0]\n stp q2, q3, [%0, #32]\n stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]\n"
#define CLOBBERS "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", \
    "v26", "v27", "v28", "v29", "v30", "v31", "x9", "memory", "cc"
#define ALONE "b 9f\n 9:\n"  /* a branch to the next instruction ends the block */
#define WHOLE(op) op
#define SPLIT(op) op ALONE

/* O(op) is one operation, r the arrangement (4s or 2d) and e the element (s or d). */
#define OP(name, d, n, m, r) name " v" #d "." r ", v" #n "." r ", v" #m "." r "\n"
#define EL(name, d, n, m, i, r, e) name " v" #d "." r ", v" #n "." r ", v" #m "." e "[" #i "]\n"
#define MOV(d, n) "mov v" #d ".16b, v" #n ".16b\n"
#define SUMS(O, r, e)    /* a = a * m + k as compilers write it, for three values: more old values than the run can keep */ \
    O(MOV(16, 7)) O(OP("fmla", 16, 0, 3, r)) O(MOV(0, 16)) O(MOV(16, 7)) O(OP("fmla", 16, 1, 3, r)) O(MOV(1, 16)) \
    O(MOV(16, 7)) O(OP("fmla", 16, 2, 3, r)) O(MOV(2, 16)) O(MOV(4, 16))
#define POINT(O, r, e)   /* a matrix times a point */ \
    O(EL("fmul", 4, 0, 3, 0, r, e)) O(EL("fmla", 4, 1, 3, 1, r, e)) O(EL("fmla", 4, 2, 3, 0, r, e)) O(EL("fmls", 4, 5, 3, 1, r, e))
#define BESIDE(O, r, e)  /* v4 and v5 are read again, but only one lane of them */ \
    O(OP("fmul", 4, 0, 1, r)) O(EL("fmla", 5, 2, 4, 0, r, e)) O(OP("fadd", 6, 0, 3, r)) O(EL("fmul", 7, 5, 6, 1, r, e))
#define ORDER(O, r, e)   /* subtraction, division and results over their operands */ \
    O(OP("fsub", 0, 1, 0, r)) O(OP("fdiv", 1, 0, 1, r)) O(OP("fmla", 1, 1, 1, r)) O(OP("fmls", 2, 1, 2, r)) O(OP("fadd", 0, 2, 2, r)) \
    O(MOV(3, 0)) O(OP("fsub", 0, 3, 1, r))
#define WIDE(O, r, e)    /* five results nothing uses */ \
    O(OP("fadd", 4, 0, 1, r)) O(OP("fsub", 5, 1, 2, r)) O(OP("fmul", 6, 2, 3, r)) O(OP("fdiv", 7, 3, 0, r)) O(OP("fmla", 0, 1, 2, r))
#define WIDTHS(O, r, e)  /* the other width ends the run; a move of a result goes on */ \
    O(OP("fmul", 4, 0, 1, r)) O(MOV(5, 4)) O(OP("fadd", 6, 5, 2, "2d")) O(OP("fsub", 7, 5, 3, "4s")) O("fadd " e "0, " e "7, " e "1\n")
#define CROWD(O, r, e)   /* more registers than the host has */ \
    "mov v17.16b, v0.16b\n mov v18.16b, v1.16b\n mov v19.16b, v2.16b\n mov v20.16b, v3.16b\n mov v21.16b, v1.16b\n mov v22.16b, v2.16b\n" \
    "mov v23.16b, v3.16b\n mov v24.16b, v0.16b\n mov v25.16b, v5.16b\n mov v26.16b, v6.16b\n mov v27.16b, v7.16b\n mov v28.16b, v4.16b\n" ALONE \
    O(OP("fmla", 0, 17, 18, r)) O(OP("fmls", 0, 19, 20, r)) O(OP("fmla", 0, 21, 22, r)) O(OP("fmla", 0, 23, 24, r)) \
    O(OP("fmla", 0, 25, 26, r)) O(OP("fmls", 0, 27, 28, r)) O(OP("fadd", 1, 0, 2, r))

#define ASM(code) __asm__ volatile(LOAD code STORE : : "r"(v) : CLOBBERS)
#define RUN(name) \
    __attribute__((noinline)) static void name##_s(V* v) { ASM(name(WHOLE, "4s", "s")); } \
    __attribute__((noinline)) static void name##_d(V* v) { ASM(name(WHOLE, "2d", "d")); } \
    __attribute__((noinline)) static void name##_s1(V* v) { ASM(name(SPLIT, "4s", "s")); } \
    __attribute__((noinline)) static void name##_d1(V* v) { ASM(name(SPLIT, "2d", "d")); }
RUN(SUMS) RUN(POINT) RUN(BESIDE) RUN(ORDER) RUN(WIDE) RUN(WIDTHS) RUN(CROWD)
static const struct { const char* name; void (*whole[2])(V*); void (*split[2])(V*); } kRuns[] = {
#define ROW(name) {#name, {name##_s, name##_d}, {name##_s1, name##_d1}}
    ROW(SUMS), ROW(POINT), ROW(BESIDE), ROW(ORDER), ROW(WIDE), ROW(WIDTHS), ROW(CROWD),
};

static const uint32_t kSingle[] = {0x3fc00000, 0xc0200000, 0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc12345, 0xffc54321, 0x7f812345};
static const uint64_t kDouble[] = {0x3ff8000000000000, 0xc004000000000000, 0, 0x8000000000000000, 0x7ff0000000000000, 0xfff0000000000000,
                                   0x7ff8000012345678, 0xfff8000087654321, 0x7ff0000012345678};
enum { kValues = 9, kPicks = kValues * kValues * kValues * kValues };
/* Registers 0-3 take every combination in one lane; the other lanes are mostly numbers. */
static void fill(V* v, int dbl, int pick) {
    for (int i = 0, p = pick; i < 8; ++i, p /= kValues) {
        const int at = i < 4 ? p % kValues : i % 2;
        uint32_t s[4];
        uint64_t d[2];
        for (int lane = 0; lane < 4; ++lane) s[lane] = kSingle[lane == pick % 4 ? at : pick % 7 ? (i + lane) % 2 : (at + lane) % kValues];
        for (int lane = 0; lane < 2; ++lane) d[lane] = kDouble[lane == pick % 2 ? at : pick % 7 ? (i + lane) % 2 : (at + lane) % kValues];
        memcpy(&v[i], dbl ? (void*)d : (void*)s, sizeof *v);
    }
}
static void runs(void) {
    for (unsigned dn = 0; dn < 2; ++dn) {
        __asm__ volatile("msr fpcr, %0\n isb" : : "r"((uint64_t)dn << 25));
        for (unsigned r = 0; r < sizeof kRuns / sizeof *kRuns; ++r)
            for (int dbl = 0; dbl < 2; ++dbl)
                for (int pick = 0; pick < kPicks; ++pick) {
                    V a[8], b[8];
                    fill(a, dbl, pick);
                    memcpy(b, a, sizeof a);
                    kRuns[r].whole[dbl](a);
                    kRuns[r].split[dbl](b);
                    if (memcmp(a, b, sizeof a) && failures++ < 10)
                        for (int i = 0; i < 8; ++i)
                            if (memcmp(&a[i], &b[i], sizeof *a))
                                printf("FAIL: %s %s case %d dn %u v%d: %016lx%016lx, alone %016lx%016lx\n", kRuns[r].name, dbl ? "2d" : "4s",
                                       pick, dn, i, a[i].hi, a[i].lo, b[i].hi, b[i].lo);
                }
    }
    __asm__ volatile("msr fpcr, xzr\n isb");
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
/* An access in the middle of a run. The product before it overwrites a factor, so the run keeps the old value somewhere. */
#define ACCESS(O, r, access) \
    O(OP("fmul", 4, 0, 1, r)) O(OP("fmul", 0, 2, 0, r)) O(OP("fmls", 1, 4, 3, r)) O(access "\n") \
    O(OP("fmla", 4, 0, 5, r)) O(OP("fadd", 5, 4, 1, r)) O(OP("fmla", 5, 5, 6, r))
#define ACCESS_FN(name, r, access) \
    __attribute__((noinline)) static void name##_whole(V* v, void* at) { \
        __asm__ volatile(LOAD ACCESS(WHOLE, r, access) STORE : : "r"(v), "r"(at) : CLOBBERS); } \
    __attribute__((noinline)) static void name##_split(V* v, void* at) { \
        __asm__ volatile(LOAD ACCESS(SPLIT, r, access) STORE : : "r"(v), "r"(at) : CLOBBERS); }
ACCESS_FN(load, "4s", "ldr q6, [%1]")
ACCESS_FN(load_wide, "2d", "ldr q6, [%1, #16]")
ACCESS_FN(load_pair, "4s", "ldp q6, q7, [%1]")
ACCESS_FN(load_used, "4s", "ldr q3, [%1]")
ACCESS_FN(load_scalar, "4s", "ldr s6, [%1]")
ACCESS_FN(load_x, "2d", "ldr x9, [%1]")
ACCESS_FN(store_input, "4s", "str q2, [%1]")
ACCESS_FN(store_result, "4s", "str q1, [%1]")
ACCESS_FN(store_pair, "2d", "stp q2, q1, [%1]")
#define PAIR(name) {#name, {name##_whole, name##_split}}
static const struct { const char* name; void (*form[2])(V*, void*); } kAccess[] = {
    PAIR(load), PAIR(load_wide), PAIR(load_pair), PAIR(load_used), PAIR(load_scalar), PAIR(load_x), PAIR(store_input), PAIR(store_result), PAIR(store_pair)};
static void accesses(int faulting) {
    void* bad = mmap(0, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    for (unsigned f = 0; f < sizeof kAccess / sizeof *kAccess; ++f)
        for (int dbl = 0; dbl < 2; ++dbl)
            for (int fault = 0; fault <= faulting; ++fault)
                for (int pick = 0; pick < kPicks; pick += fault ? 7 : 1) {
                    V start[8], end[2][8], seen[2][8], memory[2][2];
                    fill(start, dbl, pick);
                    for (int form = 0; form < 2; ++form) {
                        memory[form][0] = (V){0x40490fdb3f800000, 0x7fc000013f000000};
                        memory[form][1] = (V){0x4000000000000000, 0xfff8000000000001};
                        memcpy(end[form], start, sizeof start);
                        memset(at_fault, 0, sizeof at_fault);
                        const int before = faults;
                        kAccess[f].form[form](end[form], fault ? bad : memory[form]);
                        if (faults != before + fault && failures++ < 10) printf("FAIL: %s: %d faults\n", kAccess[f].name, (int)faults - before);
                        memcpy(seen[form], at_fault, sizeof at_fault);
                    }
                    const char* differs = memcmp(seen[0], seen[1], sizeof *seen) ? "what the handler saw" : memcmp(end[0], end[1], sizeof *end) ? "the end" :
                                          memcmp(memory[0], memory[1], sizeof *memory) ? "memory" : 0;
                    if (differs && failures++ < 10)
                        printf("FAIL: %s, %s values, case %d%s: %s differs\n", kAccess[f].name, dbl ? "2d" : "4s", pick, fault ? " with a fault" : "", differs);
                }
}

int main(int argc, char** argv) {
    runs();
    accesses(argc < 2 || strcmp(argv[1], "no-fault"));  /* frost-run delivers no signals */
    printf(failures ? "jit_simd_fp_runs: %d FAILED\n" : "jit_simd_fp_runs: ALL PASS\n", failures);
    return failures != 0;
}
