// jit_fwd_direct_write.c — a copy of a register keeps its value when the source
// register is overwritten later in the same block.
//
// FrostJIT's umov writes its general register without a STORE_REG. Forwarding
// then recorded `mov x8, x5` as "x8 is x5's own vreg" and kept that after x5
// changed, so x8 read the new x5: zstd's row match finder walked a garbage
// candidate list and segfaulted. Other producers of x5 are here to hold the same
// line. Passes on qemu-aarch64.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Each producer writes x5 from d31 / x1 (both hold `in`).
#define PRODUCERS(X)                                  \
    X(umov_d, "umov x5, v31.d[0]")                    \
    X(umov_b, "umov w5, v31.b[1]")                    \
    X(umov_h, "umov w5, v31.h[3]")                    \
    X(umov_s, "umov w5, v31.s[1]")                    \
    X(smov_wb, "smov w5, v31.b[3]")                   \
    X(smov_wh, "smov w5, v31.h[3]")                   \
    X(smov_xh, "smov x5, v31.h[3]")                   \
    X(smov_xs, "smov x5, v31.s[1]")                   \
    X(fmov_x, "fmov x5, d31")                         \
    X(fmov_w, "fmov w5, s31")                         \
    X(fmov_hi, "fmov x5, v31.d[1]")                   \
    X(fcvtzu, "fcvtzu x5, d30")                       \
    X(fcvtzs_fixed, "fcvtzs x5, d30, #3")             \
    X(csel, "cmp xzr, xzr\n csel x5, x1, xzr, eq")    \
    X(csinc, "cmp xzr, xzr\n csinc x5, x1, x1, eq")   \
    X(ubfx, "ubfx x5, x1, #4, #40")                   \
    X(sbfx, "sbfx x5, x1, #8, #24")                   \
    X(clz, "clz x5, x1")                              \
    X(add, "add x5, x1, x1")                          \
    X(ldr, "ldr x5, [%[mem]]")

// Run the producer, copy x5 to x8, overwrite x5 (with a constant, with arithmetic
// on it, or with another umov), then read both.
#define BODY(producer, clobber)                                                          \
    "fmov d31, %[in]\n fmov v31.d[1], %[in]\n fmov d30, %[fp]\n movi v29.16b, #0x5a\n"   \
    "mov x1, %[in]\n" producer "\n mov x8, x5\n" clobber "\n mov %[copy], x8\n mov %[now], x5\n"

struct pair { uint64_t copy, now; };

#define RUN(producer_name, producer, clobber_name, clobber)                              \
    static __attribute__((noinline)) struct pair producer_name##_##clobber_name(         \
            uint64_t in, double fp, const uint64_t* mem) {                               \
        struct pair r;                                                                   \
        __asm__ volatile(BODY(producer, clobber) : [copy] "=&r"(r.copy), [now] "=&r"(r.now) \
                         : [in] "r"(in), [fp] "r"(fp), [mem] "r"(mem)                    \
                         : "x1", "x5", "x8", "v29", "v30", "v31", "cc", "memory");       \
        return r;                                                                        \
    }                                                                                    \
    static __attribute__((noinline)) uint64_t producer_name##_##clobber_name##_ref(      \
            uint64_t in, double fp, const uint64_t* mem) {                               \
        uint64_t r;                                                                      \
        __asm__ volatile("fmov d31, %[in]\n fmov v31.d[1], %[in]\n fmov d30, %[fp]\n"    \
                         "mov x1, %[in]\n" producer "\n str x5, [%[out]]\n"              \
                         : : [in] "r"(in), [fp] "r"(fp), [mem] "r"(mem), [out] "r"(&r)   \
                         : "x1", "x5", "v30", "v31", "cc", "memory");                    \
        return r;                                                                        \
    }

#define EMIT3(name, text) RUN(name, text, constant, "mov x5, #0x3f") \
    RUN(name, text, arith, "add x5, x5, #1") RUN(name, text, again, "umov x5, v29.d[0]")
PRODUCERS(EMIT3)

static __attribute__((noinline)) void x0_copy(uint64_t in, uint64_t* out) {
    __asm__ volatile("fmov d31, %[in]\n umov x0, v31.d[0]\n mov x8, x0\n mov x0, #0x3f\n str x0, [%[out]]\n"
                     "str x8, [%[out], #8]\n"
                     : : [in] "r"(in), [out] "r"(out) : "x0", "x8", "v31", "memory");
}

int main(void) {
    static const uint64_t cell = 0x0123456789abcdefull;
    volatile uint64_t in = 0xfedcba9876543210ull;
    volatile double fp = 12345.75;
    int checks = 0, failures = 0;
#define CHECK(name, clobber)                                                                     \
    do {                                                                                         \
        const uint64_t want = name##_##clobber##_ref(in, fp, &cell);                             \
        const struct pair got = name##_##clobber(in, fp, &cell);                                 \
        const uint64_t now = !strcmp(#clobber, "constant") ? 0x3f                                \
                           : !strcmp(#clobber, "arith") ? want + 1 : 0x5a5a5a5a5a5a5a5aull;      \
        ++checks;                                                                                \
        if (got.copy != want || got.now != now) {                                                \
            ++failures;                                                                          \
            printf("FAIL %s/%s: x8=%#llx want %#llx, x5=%#llx want %#llx\n", #name, #clobber,    \
                   (unsigned long long)got.copy, (unsigned long long)want,                       \
                   (unsigned long long)got.now, (unsigned long long)now);                        \
        }                                                                                        \
    } while (0);
#define CHECK3(name, text) CHECK(name, constant) CHECK(name, arith) CHECK(name, again)
    PRODUCERS(CHECK3)
    // x0 is the optimizer's "no destination" number elsewhere, so it gets its own case.
    ++checks;
    uint64_t zero[2];
    x0_copy(in, zero);
    if (zero[0] != 0x3f || zero[1] != in) {
        ++failures;
        printf("FAIL umov_x0/constant\n");
    }
    printf("jit_fwd_direct_write: %d/%d checks passed\n", checks - failures, checks);
    return failures != 0;
}
