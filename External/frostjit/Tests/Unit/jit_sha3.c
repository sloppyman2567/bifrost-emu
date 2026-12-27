// jit_sha3.c — EOR3, BCAX, RAX1 and XAR (FEAT_SHA3).
//
// SHA3-256 written with the four instructions gives FIPS 202's published digests, with the message in either lane. Every
// overlap of the destination with a source is compared with plain integer code: Vd is written after all sources are read.
#pragma GCC target("arch=armv8.2-a+sha3")
#include <arm_neon.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const uint64_t round_constants[24] = {
    0x0000000000000001, 0x0000000000008082, 0x800000000000808a, 0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
    0x8000000080008081, 0x8000000000008009, 0x000000000000008a, 0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
    0x000000008000808b, 0x800000000000008b, 0x8000000000008089, 0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
    0x000000000000800a, 0x800000008000000a, 0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008,
};

// Two independent Keccak states, one in each lane. s[x + 5y].
static void keccak(uint64x2_t s[25]) {
    for (int round = 0; round < 24; ++round) {
        uint64x2_t c[5], d[5], b[25];
        for (int x = 0; x < 5; ++x) c[x] = veor3q_u64(veor3q_u64(s[x], s[x + 5], s[x + 10]), s[x + 15], s[x + 20]);
        for (int x = 0; x < 5; ++x) d[x] = vrax1q_u64(c[(x + 4) % 5], c[(x + 1) % 5]);
// B[y, 2x + 3y] = ROL(A[x, y] ^ D[x], r); XAR rotates right.
#define RHO(x, y, r) b[(y) + 5 * ((2 * (x) + 3 * (y)) % 5)] = vxarq_u64(s[(x) + 5 * (y)], d[x], (64 - (r)) % 64)
        RHO(0, 0, 0);  RHO(1, 0, 1);  RHO(2, 0, 62); RHO(3, 0, 28); RHO(4, 0, 27);
        RHO(0, 1, 36); RHO(1, 1, 44); RHO(2, 1, 6);  RHO(3, 1, 55); RHO(4, 1, 20);
        RHO(0, 2, 3);  RHO(1, 2, 10); RHO(2, 2, 43); RHO(3, 2, 25); RHO(4, 2, 39);
        RHO(0, 3, 41); RHO(1, 3, 45); RHO(2, 3, 15); RHO(3, 3, 21); RHO(4, 3, 8);
        RHO(0, 4, 18); RHO(1, 4, 2);  RHO(2, 4, 61); RHO(3, 4, 56); RHO(4, 4, 14);
        for (int y = 0; y < 25; y += 5)
            for (int x = 0; x < 5; ++x) s[y + x] = vbcaxq_u64(b[y + x], b[y + (x + 2) % 5], b[y + (x + 1) % 5]);
        s[0] = veorq_u64(s[0], vdupq_n_u64(round_constants[round]));
    }
}

// SHA3-256 of two messages shorter than one block.
static void sha3_256(const char *first, const char *second, uint64_t out[2][4]) {
    uint64_t block[2][25] = {{0}};
    const char *text[2] = {first, second};
    uint64x2_t s[25];
    for (int i = 0; i < 2; ++i) {
        uint8_t *bytes = (uint8_t *)block[i];
        const size_t length = strlen(text[i]);
        memcpy(bytes, text[i], length);
        bytes[length] = 0x06;
        bytes[135] |= 0x80;
    }
    for (int i = 0; i < 25; ++i) s[i] = vcombine_u64(vcreate_u64(block[0][i]), vcreate_u64(block[1][i]));
    keccak(s);
    for (int i = 0; i < 4; ++i) {
        out[0][i] = vgetq_lane_u64(s[i], 0);
        out[1][i] = vgetq_lane_u64(s[i], 1);
    }
}

static uint64_t ror(uint64_t x, unsigned n) { return n ? x >> n | x << (64 - n) : x; }

static int fails;
static void check(const char *what, const uint64_t got[2], const uint64_t want[2]) {
    if (got[0] == want[0] && got[1] == want[1]) return;
    printf("NG %s: %016llx %016llx, want %016llx %016llx\n", what, (unsigned long long)got[1], (unsigned long long)got[0],
           (unsigned long long)want[1], (unsigned long long)want[0]);
    ++fails;
}

static const uint64_t in[4][2] = {
    {0x8123456789abcdef, 0x0f1e2d3c4b5a6978}, {0xc3a5f00d12345679, 0x8000000000000001},
    {0x00ff00ff55aa33cc, 0xfedcba9876543210}, {0x7fffffffffffffff, 0x5a5a5a5aa5a5a5a5},
};

// v16-v19 hold in[0..3]; the instruction names them by number. v16 and up need every REX/VEX register bit.
#define RUN(text, d) ({ \
    static uint64_t r[2]; \
    __asm__ volatile("ldp q16, q17, [%1]\n ldp q18, q19, [%1, #32]\n" text "\n str q" #d ", [%0]" \
                     : : "r"(r), "r"(in) : "v16", "v17", "v18", "v19", "memory"); \
    r; })
#define EACH(i, expression) ({ static uint64_t e[2]; for (int i = 0; i < 2; ++i) e[i] = (expression); e; })
#define THREE(d, n, m, a) do { \
    check("eor3 " #d "," #n "," #m "," #a, RUN("eor3 v" #d ".16b, v" #n ".16b, v" #m ".16b, v" #a ".16b", d), \
          EACH(i, in[n - 16][i] ^ in[m - 16][i] ^ in[a - 16][i])); \
    check("bcax " #d "," #n "," #m "," #a, RUN("bcax v" #d ".16b, v" #n ".16b, v" #m ".16b, v" #a ".16b", d), \
          EACH(i, in[n - 16][i] ^ (in[m - 16][i] & ~in[a - 16][i]))); \
} while (0)
#define XAR(d, n, m, r) check("xar " #d "," #n "," #m "," #r, \
    RUN("xar v" #d ".2d, v" #n ".2d, v" #m ".2d, #" #r, d), EACH(i, ror(in[n - 16][i] ^ in[m - 16][i], r)))
#define TWO(d, n, m) do { \
    check("rax1 " #d "," #n "," #m, RUN("rax1 v" #d ".2d, v" #n ".2d, v" #m ".2d", d), \
          EACH(i, in[n - 16][i] ^ ror(in[m - 16][i], 63))); \
    XAR(d, n, m, 0); XAR(d, n, m, 1); XAR(d, n, m, 32); XAR(d, n, m, 63); \
} while (0)

int main(void) {
    static const uint8_t empty[32] = {
        0xa7, 0xff, 0xc6, 0xf8, 0xbf, 0x1e, 0xd7, 0x66, 0x51, 0xc1, 0x47, 0x56, 0xa0, 0x61, 0xd6, 0x62,
        0xf5, 0x80, 0xff, 0x4d, 0xe4, 0x3b, 0x49, 0xfa, 0x82, 0xd8, 0x0a, 0x4b, 0x80, 0xf8, 0x43, 0x4a};
    static const uint8_t abc[32] = {
        0x3a, 0x98, 0x5d, 0xa7, 0x4f, 0xe2, 0x25, 0xb2, 0x04, 0x5c, 0x17, 0x2d, 0x6b, 0xd3, 0x90, 0xbd,
        0x85, 0x5f, 0x08, 0x6e, 0x3e, 0x9d, 0x52, 0x5b, 0x46, 0xbf, 0xe2, 0x45, 0x11, 0x43, 0x15, 0x32};
    uint64_t out[2][4];
    for (int i = 0; i < 200; ++i) {  // often enough for the JIT to translate the loop
        sha3_256("", "abc", out);
        if (memcmp(out[0], empty, 32) || memcmp(out[1], abc, 32)) { printf("NG SHA3-256, lanes empty and abc\n"); ++fails; break; }
        sha3_256("abc", "", out);
        if (memcmp(out[0], abc, 32) || memcmp(out[1], empty, 32)) { printf("NG SHA3-256, lanes abc and empty\n"); ++fails; break; }
    }
    THREE(19, 16, 17, 18); THREE(16, 16, 17, 18); THREE(17, 16, 17, 18); THREE(18, 16, 17, 18);
    THREE(16, 16, 16, 17); THREE(16, 16, 17, 16); THREE(16, 17, 16, 16); THREE(16, 16, 16, 16);
    TWO(19, 16, 17); TWO(16, 16, 17); TWO(17, 16, 17); TWO(16, 16, 16);
    if (fails) { printf("jit_sha3: FAILED (%d)\n", fails); return 1; }
    printf("jit_sha3: ALL PASS\n");
    return 0;
}
