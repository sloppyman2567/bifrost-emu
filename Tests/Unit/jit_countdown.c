/* The compiler-scheduled countdown in both CoreMark matrix inner loops.
 * SUBS sets NZCV before the independent multiplies. Check the arithmetic,
 * the final indices and the flags as seen by the next guest instruction. */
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

int main(void) {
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
