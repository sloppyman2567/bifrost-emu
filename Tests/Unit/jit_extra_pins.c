/* Self-loops can use RSI and RDI beside R12-R15, then R9, R11 and R8 for read-only values.
 * Differential replay compiles loops without pins, so this test checks its own results:
 *  A. `b.hi`, `cbnz` and `tbnz` back edges with seven or more registers live across iterations (CoreMark's matrix
 *     loop shape), against plain C references.
 *  B. More simultaneous temporaries than the registers left beside the pins, with and without a mid-block exit.
 *  C. Six registers all rewritten every pass, so every pin is ahead of memory at the back edge and at an exit.
 *  D. A fault in the middle of a loop reports every invariant, carried and counting register as it is.
 * Everything runs once single-threaded and again after a second thread starts (the multithreaded back edge). */
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static int failures, checks;
static void check(int ok, const char* what, const char* mode) {
    ++checks;
    if (!ok) { ++failures; printf("  FAIL %s (%s)\n", what, mode); }
}

#define N 300
static int16_t mat_a[N + 64], mat_b[N * 4 + 64];

/* A: CoreMark's inner matrix loop: w4, w20, x19, x21 are invariant; w0, w2, w3 are carried; w5, w6 are temporaries. */
static int32_t matrix_bhi(int32_t off, uint32_t n, uint32_t stride) {
    register int32_t acc __asm__("w3") = 0;
    register uint32_t i __asm__("w0") = 0;
    register uint32_t j __asm__("w2") = 0;
    register int32_t o __asm__("w4") = off;
    register uint32_t lim __asm__("w20") = n;
    register uint32_t st __asm__("w7") = stride;
    register const int16_t* a __asm__("x19") = mat_a;
    register const int16_t* b __asm__("x21") = mat_b;
    __asm__ volatile(
        "1: add w6, %w[i], %w[o]\n"
        "   ldrsh w5, [%[b], %w[j], uxtw #1]\n"
        "   add %w[i], %w[i], #1\n"
        "   add %w[j], %w[j], %w[st]\n"
        "   ldrsh w6, [%[a], x6, lsl #1]\n"
        "   madd %w[acc], w6, w5, %w[acc]\n"
        "   cmp %w[lim], %w[i]\n"
        "   b.hi 1b\n"
        : [acc] "+r"(acc), [i] "+r"(i), [j] "+r"(j)
        : [o] "r"(o), [lim] "r"(lim), [st] "r"(st), [a] "r"(a), [b] "r"(b)
        : "x5", "x6", "cc", "memory");
    return acc;
}
static int32_t matrix_ref(int32_t off, uint32_t n, uint32_t stride) {
    int32_t acc = 0;
    for (uint32_t i = 0, j = 0; i < n; ++i, j += stride) acc += mat_a[i + off] * mat_b[j];
    return acc;
}
/* A: a counted-down `cbnz` loop reading four invariants (x9 base, w10 scale, w11 bias, w12 mask). */
static uint64_t mix_cbnz(uint32_t n, uint32_t scale, uint32_t bias, uint32_t mask) {
    register uint64_t acc __asm__("x1") = 0;
    register uint32_t c __asm__("w2") = n;
    register const int16_t* base __asm__("x9") = mat_b;
    register uint32_t sc __asm__("w10") = scale;
    register uint32_t bi __asm__("w11") = bias;
    register uint32_t mk __asm__("w12") = mask;
    __asm__ volatile(
        "1: and w3, %w[c], %w[mk]\n"
        "   ldrsh w4, [%[base], w3, uxtw #1]\n"
        "   madd w4, w4, %w[sc], %w[bi]\n"
        "   add %[acc], %[acc], w4, sxtw\n"
        "   sub %w[c], %w[c], #1\n"
        "   cbnz %w[c], 1b\n"
        : [acc] "+r"(acc), [c] "+r"(c)
        : [base] "r"(base), [sc] "r"(sc), [bi] "r"(bi), [mk] "r"(mk)
        : "x3", "x4", "memory");
    return acc;
}
static uint64_t mix_ref(uint32_t n, uint32_t scale, uint32_t bias, uint32_t mask) {
    uint64_t acc = 0;
    for (uint32_t c = n; c; --c) acc += (int64_t)(int32_t)(mat_b[c & mask] * (int32_t)scale + (int32_t)bias);
    return acc;
}
/* A: a `tbnz` loop (stops when bit 9 of the counter clears) with three invariants (w13 step, w14 xor, x15 base). */
static uint32_t walk_tbnz(uint32_t start, uint32_t step, uint32_t x) {
    register uint32_t acc __asm__("w1") = 0;
    register uint32_t c __asm__("w2") = start;
    register uint32_t s __asm__("w13") = step;
    register uint32_t k __asm__("w14") = x;
    register const int16_t* base __asm__("x15") = mat_a;
    __asm__ volatile(
        "1: and w3, %w[c], #63\n"
        "   ldrsh w4, [%[base], w3, uxtw #1]\n"
        "   eor w4, w4, %w[k]\n"
        "   add %w[acc], %w[acc], w4\n"
        "   add %w[c], %w[c], %w[s]\n"
        "   tbnz %w[c], #9, 1b\n"
        : [acc] "+r"(acc), [c] "+r"(c)
        : [s] "r"(s), [k] "r"(k), [base] "r"(base)
        : "x3", "x4", "memory");
    return acc;
}
static uint32_t walk_ref(uint32_t start, uint32_t step, uint32_t x) {
    uint32_t acc = 0, c = start;
    do { acc += (uint32_t)((int32_t)mat_a[c & 63] ^ (int32_t)x); c += step; } while (c & 0x200);
    return acc;
}

/* B: six invariants and five temporaries live at once: more than the registers left beside the pins. */
static uint64_t pressure_blo(uint32_t n, const uint64_t k[6]) {
    register uint64_t acc __asm__("x1") = 1;
    register uint32_t i __asm__("w2") = 0;
    register uint64_t k1 __asm__("x19") = k[0];
    register uint64_t k2 __asm__("x20") = k[1];
    register uint64_t k3 __asm__("x21") = k[2];
    register uint64_t k4 __asm__("x22") = k[3];
    register uint64_t k5 __asm__("x23") = k[4];
    register uint32_t lim __asm__("w24") = n;
    __asm__ volatile(
        "1: add x3, %[acc], %[k1]\n"
        "   add x4, %[acc], %[k2]\n"
        "   add x5, %[acc], %[k3]\n"
        "   add x6, %[acc], %[k4]\n"
        "   add x7, %[acc], %[k5]\n"
        "   eor x3, x3, x4, ror #7\n"
        "   eor x5, x5, x6, ror #13\n"
        "   eor x3, x3, x7, ror #29\n"
        "   add %[acc], %[acc], x3\n"
        "   add %[acc], %[acc], x5\n"
        "   add %w[i], %w[i], #1\n"
        "   cmp %w[i], %w[lim]\n"
        "   b.lo 1b\n"
        : [acc] "+r"(acc), [i] "+r"(i)
        : [k1] "r"(k1), [k2] "r"(k2), [k3] "r"(k3), [k4] "r"(k4), [k5] "r"(k5), [lim] "r"(lim)
        : "x3", "x4", "x5", "x6", "x7", "cc");
    return acc;
}
/* B with a mid-block exit (a `cbz` that never leaves). */
static uint64_t pressure_exit_blo(uint32_t n, const uint64_t k[6]) {
    register uint64_t acc __asm__("x1") = 1;
    register uint32_t i __asm__("w2") = 0;
    register uint64_t k1 __asm__("x19") = k[0];
    register uint64_t k2 __asm__("x20") = k[1];
    register uint64_t k3 __asm__("x21") = k[2];
    register uint64_t k4 __asm__("x22") = k[3];
    register uint64_t k5 __asm__("x23") = k[4];
    register uint32_t lim __asm__("w24") = n;
    __asm__ volatile(
        "1: add x3, %[acc], %[k1]\n"
        "   add x4, %[acc], %[k2]\n"
        "   cbz %[k3], 2f\n"
        "   add x5, %[acc], %[k3]\n"
        "   add x6, %[acc], %[k4]\n"
        "   add x7, %[acc], %[k5]\n"
        "   eor x3, x3, x4, ror #7\n"
        "   eor x5, x5, x6, ror #13\n"
        "   eor x3, x3, x7, ror #29\n"
        "   add %[acc], %[acc], x3\n"
        "   add %[acc], %[acc], x5\n"
        "   add %w[i], %w[i], #1\n"
        "   cmp %w[i], %w[lim]\n"
        "   b.lo 1b\n"
        "2:\n"
        : [acc] "+r"(acc), [i] "+r"(i)
        : [k1] "r"(k1), [k2] "r"(k2), [k3] "r"(k3), [k4] "r"(k4), [k5] "r"(k5), [lim] "r"(lim)
        : "x3", "x4", "x5", "x6", "x7", "cc");
    return acc;
}
static uint64_t ror64(uint64_t v, int r) { return (v >> r) | (v << (64 - r)); }
static uint64_t pressure_ref(uint32_t n, const uint64_t k[6]) {
    uint64_t acc = 1;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t t3 = acc + k[0], t4 = acc + k[1], t5 = acc + k[2], t6 = acc + k[3], t7 = acc + k[4];
        t3 ^= ror64(t4, 7);
        t5 ^= ror64(t6, 13);
        t3 ^= ror64(t7, 29);
        acc += t3;
        acc += t5;
    }
    return acc;
}

/* C: every one of six registers changes each pass; `stop` leaves through a mid-block exit when the counter reaches it. */
static void carried_loop(uint32_t n, uint32_t stop, uint64_t r[6]) {
    register uint64_t a __asm__("x1") = r[0];
    register uint64_t b __asm__("x2") = r[1];
    register uint64_t c __asm__("x3") = r[2];
    register uint64_t d __asm__("x4") = r[3];
    register uint64_t e __asm__("x5") = r[4];
    register uint64_t f __asm__("x6") = r[5];
    register uint32_t count __asm__("w7") = n;
    register uint32_t until __asm__("w9") = stop;
    __asm__ volatile(
        "1: add %[a], %[a], %[b]\n"
        "   add %[b], %[b], #3\n"
        "   eor %[c], %[c], %[a]\n"
        "   add %[d], %[d], %[c]\n"
        "   add %[e], %[e], %[d], lsr #1\n"
        "   eor %[f], %[f], %[e]\n"
        "   cmp %w[count], %w[until]\n"
        "   b.eq 2f\n"
        "   subs %w[count], %w[count], #1\n"
        "   b.ne 1b\n"
        "2:\n"
        : [a] "+r"(a), [b] "+r"(b), [c] "+r"(c), [d] "+r"(d), [e] "+r"(e), [f] "+r"(f), [count] "+r"(count)
        : [until] "r"(until)
        : "cc");
    r[0] = a; r[1] = b; r[2] = c; r[3] = d; r[4] = e; r[5] = f;
}
static void carried_ref(uint32_t n, uint32_t stop, uint64_t r[6]) {
    for (uint32_t count = n; count; --count) {
        r[0] += r[1]; r[1] += 3; r[2] ^= r[0]; r[3] += r[2]; r[4] += r[3] >> 1; r[5] ^= r[4];
        if (count == stop) break;
    }
}
static void check_carried(uint32_t n, uint32_t stop, const char* what, const char* mode) {
    uint64_t got[6] = {1, 2, 3, 4, 5, 6}, want[6] = {1, 2, 3, 4, 5, 6};
    carried_loop(n, stop, got);
    carried_ref(n, stop, want);
    check(!memcmp(got, want, sizeof got), what, mode);
}

/* D: the load faults before x3 changes. With nine pins, x21-x23 live in R9, R11 and R8.
 * The handler records the registers and leaves through siglongjmp. */
static sigjmp_buf fault_jump;
static uint64_t fault_regs[31];
static void on_segv(int sig, siginfo_t* info, void* ctx) {
    (void)sig; (void)info;
    const ucontext_t* uc = ctx;
    for (int r = 0; r < 31; ++r) fault_regs[r] = uc->uc_mcontext.regs[r];
    siglongjmp(fault_jump, 1);
}
static void fault_in_loop(const char* mode) {
    const long page = sysconf(_SC_PAGESIZE);
    uint8_t* map = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) { check(0, "mmap for the fault loop", mode); return; }
    mprotect(map + page, page, PROT_NONE);
    int32_t* end = (int32_t*)(map + page);
    int32_t* start = end - 64;
    for (int k = 0; k < 64; ++k) start[k] = k;
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    if (!sigsetjmp(fault_jump, 1)) {
        register int32_t* p __asm__("x9") = start;
        register uint32_t i __asm__("w2") = 0;
        register uint64_t acc __asm__("x1") = 0;
        register uint64_t k1 __asm__("x19") = 0x1111222233334444ull;
        register uint64_t k2 __asm__("x20") = 0x5555666677778888ull;
        register uint64_t k3 __asm__("x21") = 0x0123456789abcdefull;
        register uint64_t k4 __asm__("x22") = 0x0fedcba987654321ull;
        register uint64_t k5 __asm__("x23") = 0xdeadbeef01234567ull;
        __asm__ volatile(
            "1: ldr w3, [%[p], w2, uxtw #2]\n"
            "   add %[acc], %[acc], x3\n"
            "   eor %[acc], %[acc], %[k1]\n"
            "   add %[acc], %[acc], %[k2]\n"
            "   eor %[acc], %[acc], %[k3]\n"
            "   add %[acc], %[acc], %[k4]\n"
            "   eor %[acc], %[acc], %[k5]\n"
            "   add %w[i], %w[i], #1\n"
            "   cmp %w[i], #4095\n"   /* never false before the fault at 64 */
            "   b.lo 1b\n"
            : [acc] "+r"(acc), [i] "+r"(i)
            : [p] "r"(p), [k1] "r"(k1), [k2] "r"(k2), [k3] "r"(k3), [k4] "r"(k4), [k5] "r"(k5)
            : "x3", "cc", "memory");
        check(0, "the fault loop faults", mode);
    } else {
        uint64_t total = 0;
        for (uint64_t k = 0; k < 64; ++k) {
            total += k;
            total ^= 0x1111222233334444ull; total += 0x5555666677778888ull;
            total ^= 0x0123456789abcdefull; total += 0x0fedcba987654321ull;
            total ^= 0xdeadbeef01234567ull;
        }
        check(fault_regs[1] == total, "the running total at the fault", mode);
        check(fault_regs[2] == 64, "the counter at the fault is the first index past the mapping", mode);
        check(fault_regs[9] == (uint64_t)(uintptr_t)start, "the base at the fault", mode);
        check(fault_regs[19] == 0x1111222233334444ull && fault_regs[20] == 0x5555666677778888ull &&
              fault_regs[21] == 0x0123456789abcdefull && fault_regs[22] == 0x0fedcba987654321ull &&
              fault_regs[23] == 0xdeadbeef01234567ull,
              "the invariant registers at the fault", mode);
        check(fault_regs[3] == 63, "the faulting load preserves its previous result", mode);
    }
    sigaction(SIGSEGV, &old, NULL);
    munmap(map, 2 * page);
}

/* D with the pointer and four totals all carried: each pin that changed must be in the signal frame. */
static void fault_carried(const char* mode) {
    const long page = sysconf(_SC_PAGESIZE);
    uint8_t* map = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) { check(0, "mmap for the carried fault loop", mode); return; }
    mprotect(map + page, page, PROT_NONE);
    uint32_t* start = (uint32_t*)(map + page) - 100;
    for (int k = 0; k < 100; ++k) start[k] = (uint32_t)(k * 2654435761u);
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    if (!sigsetjmp(fault_jump, 1)) {
        register uint32_t* p __asm__("x9") = start;
        register uint64_t a __asm__("x1") = 1;
        register uint64_t b __asm__("x2") = 2;
        register uint64_t c __asm__("x4") = 3;
        register uint64_t d __asm__("x5") = 4;
        register uint64_t n __asm__("x6") = 0;
        __asm__ volatile(
            "1: ldr w3, [%[p]], #4\n"
            "   add %[a], %[a], x3\n"
            "   eor %[b], %[b], %[a]\n"
            "   add %[c], %[c], %[b]\n"
            "   eor %[d], %[d], %[c]\n"
            "   add %[n], %[n], #1\n"
            "   cbnz %[p], 1b\n"
            : [p] "+r"(p), [a] "+r"(a), [b] "+r"(b), [c] "+r"(c), [d] "+r"(d), [n] "+r"(n)
            : : "x3", "memory");
        check(0, "the carried fault loop faults", mode);
    } else {
        uint64_t a = 1, b = 2, c = 3, d = 4;
        for (int k = 0; k < 100; ++k) {
            a += (uint32_t)(k * 2654435761u); b ^= a; c += b; d ^= c;
        }
        check(fault_regs[9] == (uint64_t)(uintptr_t)(start + 100), "the advancing pointer at the fault", mode);
        check(fault_regs[1] == a && fault_regs[2] == b && fault_regs[4] == c && fault_regs[5] == d,
              "four carried totals at the fault", mode);
        check(fault_regs[6] == 100, "the pass count at the fault", mode);
    }
    sigaction(SIGSEGV, &old, NULL);
    munmap(map, 2 * page);
}

static void run_all(const char* mode) {
    for (int round = 0; round < 3; ++round) {  // later rounds run translations promoted on the earlier ones
        check(matrix_bhi(3, N, 3) == matrix_ref(3, N, 3), "b.hi matrix loop", mode);
        check(matrix_bhi(7, N / 2, 5) == matrix_ref(7, N / 2, 5), "b.hi matrix loop, second shape", mode);
        check(mix_cbnz(N * 2, 7, 1234, 255) == mix_ref(N * 2, 7, 1234, 255), "cbnz loop", mode);
        check(walk_tbnz(0x200, 3, 0x5a5a) == walk_ref(0x200, 3, 0x5a5a), "tbnz loop", mode);
        static const uint64_t keys[6] = {0x9e3779b97f4a7c15ull, 0xbf58476d1ce4e5b9ull, 0x94d049bb133111ebull,
                                         0x2545f4914f6cdd1dull, 0xd6e8feb86659fd93ull, 0};
        check(pressure_blo(N * 3, keys) == pressure_ref(N * 3, keys), "loop with more temporaries than free registers", mode);
        check(pressure_exit_blo(N * 3, keys) == pressure_ref(N * 3, keys),
              "the same loop with a mid-block exit", mode);
        check_carried(N * 4, 0, "six carried registers, run to the end", mode);
        check_carried(N * 4, N, "six carried registers, left through the mid-block exit", mode);
    }
    fault_in_loop(mode);
    fault_carried(mode);
}
static volatile int stop_sleeper;
static void* sleeper(void* arg) {
    (void)arg;
    while (!stop_sleeper) usleep(1000);
    return NULL;
}
int main(void) {
    for (int k = 0; k < N + 64; ++k) mat_a[k] = (int16_t)(k * 37 - 900);
    for (int k = 0; k < N * 4 + 64; ++k) mat_b[k] = (int16_t)(k * 11 + 3 - (k & 7) * 250);
    run_all("one thread");
    pthread_t t;
    pthread_create(&t, NULL, sleeper, NULL);
    run_all("two threads");
    stop_sleeper = 1;
    pthread_join(t, NULL);
    if (failures) { printf("jit_extra_pins: %d of %d checks FAILED\n", failures, checks); return 1; }
    printf("jit_extra_pins: ALL PASS (%d checks)\n", checks);
    return 0;
}
