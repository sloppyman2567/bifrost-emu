/* The compiler-scheduled countdown in both CoreMark matrix inner loops.
 * SUBS sets NZCV before the independent multiplies. Check the arithmetic,
 * the final indices and the flags as seen by the next guest instruction. */
#define _GNU_SOURCE
#include <signal.h>
#include <sys/mman.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>

enum { N = 257 };
static int16_t a[N], b[3 * N];

static int check(unsigned n, unsigned stride, int fields) {
    register const int16_t *left __asm__("x20") = a;
    register const int16_t *right __asm__("x23") = b;
    register uint32_t step __asm__("w21") = stride;
    register uint32_t sum __asm__("w12") = 0xface0123;
    register uint32_t i __asm__("w13") = 0, j __asm__("w14") = 0;
    register uint64_t count __asm__("x15") = n;
    uint64_t nzcv;
#define DOT(load, product) __asm__ volatile(                                      \
    "msr nzcv, xzr\n"                                                            \
    "1: " load " w16, [%[a], %w[i], uxtw #1]\n"                                  \
    "   " load " w17, [%[b], %w[j], uxtw #1]\n"                                  \
    "subs %[n], %[n], #1\n"                                                      \
    "add %w[j], %w[j], %w[step]\n"                                               \
    "add %w[i], %w[i], #1\n"                                                     \
    product                                                                      \
    "madd %w[sum], w17, w16, %w[sum]\n"                                          \
    "b.ne 1b\n"                                                                  \
    "mrs %[flags], nzcv\n"                                                       \
    : [sum] "+&r"(sum), [n] "+&r"(count), [i] "+&r"(i), [j] "+&r"(j),            \
      [flags] "=r"(nzcv)                                                         \
    : [a] "r"(left), [b] "r"(right), [step] "r"(step)                            \
    : "x16", "x17", "cc", "memory")
    if (fields) {
        DOT("ldrh", "mul w16, w17, w16\nubfx w17, w16, #2, #4\nubfx w16, w16, #5, #7\n");
    } else {
        DOT("ldrsh", "");
    }
#undef DOT

    uint32_t expected = 0xface0123;
    for (unsigned k = 0; k < n; ++k) {
        const int16_t x = a[k], y = b[k * stride];
        if (fields) {
            uint32_t p = (uint32_t)(uint16_t)x * (uint16_t)y;
            expected += ((p >> 2) & 15) * ((p >> 5) & 127);
        } else {
            expected += (uint32_t)((int32_t)x * y);
        }
    }
    // The terminal subtraction is 1 - 1: Z and C set, N and V clear.
    if (sum == expected && count == 0 && i == n && j == n * stride && (nzcv >> 28) == 6) return 0;
    printf("FAIL fields=%d n=%u stride=%u sum=%x want=%x count=%llu i=%u j=%u flags=%llx\n",
           fields, n, stride, sum, expected, (unsigned long long)count, i, j, (unsigned long long)nzcv);
    return 1;
}

// A guarded read precedes SUBS. A fault on the first trip must retain the
// caller's flags; a later one must expose the previous trip's subtraction.
static volatile sig_atomic_t trip, load, seen;
static int16_t *boundary;

static void fault_frame(int sig, siginfo_t *info, void *context) {
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    if (sig != SIGSEGV || info->si_addr != boundary || m->pc != m->regs[8] + 4 * load ||
        (m->pstate >> 28 & 15) != (trip ? 2 : 10) || m->regs[15] != 4 - trip ||
        m->regs[12] != trip || m->regs[13] != trip || m->regs[14] != trip ||
        m->regs[16] != (load || trip ? 1 : 5) || m->regs[17] != (trip ? 1 : 6))
        _exit(90);
    ++seen;
    m->pc = m->regs[9];  // return past the loop
}

static int check_faults(void) {
    struct sigaction sa = {.sa_sigaction = fault_frame, .sa_flags = SA_SIGINFO};
    sigemptyset(&sa.sa_mask);
    int16_t *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + 2048, 4096, PROT_NONE) || sigaction(SIGSEGV, &sa, NULL)) return 1;
    boundary = p + 2048;
    for (int k = 0; k < 2048; k++) p[k] = 1;
    for (load = 0; load <= 1; load++) {
        for (trip = 0; trip <= 3; trip++) {
            const int16_t *left = load ? p : boundary - trip;
            const int16_t *right = load ? boundary - trip : p;
            __asm__ volatile(
                "adr x8, 1f\nadr x9, 2f\nmov x10, #0xa0000000\nmsr nzcv, x10\n"
                "mov w12, wzr\nmov w13, wzr\nmov w14, wzr\nmov x15, #4\n"
                "mov w16, #5\nmov w17, #6\n"
                "1: ldrsh w16, [%0, w13, uxtw #1]\n"
                "   ldrsh w17, [%1, w14, uxtw #1]\n"
                "subs x15, x15, #1\nadd w14, w14, #1\nadd w13, w13, #1\n"
                "madd w12, w17, w16, w12\nb.ne 1b\n2:"
                :: "r"(left), "r"(right)
                : "x8", "x9", "x10", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
        }
    }
    munmap(p, 8192);
    if (seen != 8) return 1;
    puts("jit_countdown: fault frames PASS");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "fault")) return check_faults();
    for (int i = 0; i < N; ++i) a[i] = (i * 4199 % 65536) - 32768;
    for (int i = 0; i < 3 * N; ++i) b[i] = (i * 1733 % 65536) - 32768;
    const unsigned lengths[] = {1, 2, 3, 17, 64, N};
    int failures = 0;
    for (unsigned k = 0; k < sizeof lengths / sizeof lengths[0]; ++k)
        for (unsigned stride = 1; stride <= 3; ++stride)
            for (int fields = 0; fields <= 1; ++fields)
                failures += check(lengths[k], stride, fields);
    if (failures) return 1;
    puts("jit_countdown: ALL PASS");
    return 0;
}
