// jit_unallocated_encodings.c — words Arm leaves unallocated raise SIGILL, and their nearest allocated neighbours run.
//
// decode() took many reserved fields as the instruction next to them. RCWCLR (o3:opc = 9) ran as the IR's fused "set
// bits" atomic and changed memory, o3:opc = 11 made the JIT emit an invalid x86 instruction, and a W bitfield with a bit
// position above 31 trapped in the interpreter only. One pair of words for each rule. The words, and all the others with
// these fixed registers, were checked on an Exynos 2400e. STGP is allocated with FEAT_MTE, so it is skipped on a CPU that
// runs ADDG (the kernel may not report the feature).
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

// Rd/Rt is 1 and Rn is 2, the pointer; X0 and X3 are 0.
static const struct { uint32_t bad, good; const char *what; } cases[] = {
    {0xf8209041, 0xf8208041, "atomic o3:opc 9 (RCWCLR) / SWP"},
    {0xf820a041, 0xf8200041, "atomic o3:opc 10 / LDADD"},
    {0xf820b041, 0xf8203041, "atomic o3:opc 11 / LDSET"},
    {0x3820b041, 0x38203041, "atomic byte, o3:opc 11 / LDSETB"},
    {0xf820c041, 0xf8bfc041, "atomic o3:opc 12 / LDAPR"},
    {0xf820f041, 0xf8207041, "atomic o3:opc 15 / LDUMIN"},
    {0xc8a07841, 0xc8a07c41, "CAS with Rt2 != 31"},
    {0xe9000c41, 0xa9000c41, "pair opc 3 / STP X"},
    {0x68800c41, 0x68c00c41, "STGP / LDPSW, post-index"},
    {0x68400c41, 0xa8400c41, "LDNPSW / LDNP X"},
    {0x09000c41, 0x29000c41, "pair with bit 29 clear / STP W"},
    {0xed000c41, 0xad000c41, "vector pair opc 3 / STP Q"},
    {0xb8c00041, 0xb8800041, "LDUR size 2 opc 3 / LDURSW"},
    {0xf8800441, 0xf8800041, "PRFM with writeback / PRFUM"},
    {0x7d800041, 0x3d800041, "vector size 1 opc 2 / STR Q"},
    {0xf8600841, 0xf8606841, "register offset, option UXTB / LSL"},
    {0x0c017041, 0x0c007041, "ST1 with Rm but no post-index"},
    {0x0c001041, 0x0c000041, "structure opcode 1 / ST4"},
    {0x0c008c41, 0x4c008c41, "ST2 .1d / .2d"},
    {0x0d004441, 0x0d004041, "lane ST1 .h with size<0>"},
    {0x0d009441, 0x0d008441, "lane ST1 .d with S"},
    {0x0d00c041, 0x0d40c041, "replicating store / LD1R"},
    {0x13200041, 0x131f0041, "SBFM W, immr 32 / 31"},
    {0x53008041, 0x53007c41, "UBFM W, imms 32 / 31"},
    {0x33400041, 0xb3400041, "BFM W with N / BFM X"},
    {0x13838041, 0x13837c41, "EXTR W, lsb 32 / 31"},
    {0x93e30041, 0x93c30041, "EXTR with o0"},
    {0x0a008041, 0x0a007c41, "AND W, lsl 32 / 31"},
    {0x0b008041, 0x0b007c41, "ADD W, lsl 32 / 31"},
    {0x8bc00041, 0x8b800041, "ADD with ROR / ASR"},
    {0x8b207441, 0x8b207041, "ADD extended, shift 5 / 4"},
    {0x12400041, 0x92400041, "AND W immediate with N / AND X"},
    {0x9240fc41, 0x9240f841, "AND immediate of all ones / 63 ones"},
    {0x52c00041, 0x52a00041, "MOVZ W, lsl 32 / 16"},
    {0x5ac00c41, 0xdac00c41, "REV W, opcode 3 / REV X"},
    {0xbac00841, 0x9ac00841, "UDIV with S"},
    {0x1b200041, 0x9b200041, "SMADDL with sf = 0 / 1"},
    {0x9b408041, 0x9b407c41, "SMULH with o0"},
    {0x3b000041, 0x1b000041, "MADD with op54 = 1"},
    {0x0e003c41, 0x0e013c41, "UMOV, imm5 0 / 1"},
    {0x0e042c41, 0x4e042c41, "SMOV W from .s / SMOV X"},
    {0x0ec03841, 0x4ec03841, "ZIP1 .1d / .2d"},
    {0x0eb1b841, 0x4eb1b841, "ADDV .2s / .4s"},
    {0x0e601841, 0x0e201841, "REV16 .4h / .8b"},
    {0x2ea00841, 0x2e600841, "REV32 .2s / .4h"},
    {0x0ee0f841, 0x4ee0f841, "FABS .1d / .2d"},
    {0x0fc01041, 0x4fc01041, "FMLA by element .1d / .2d"},
    {0x4fe09041, 0x4fc09041, "FMUL by element .2d with L"},
    {0x5e410441, 0x5e010441, "scalar DUP with bit 22"},
    {0x7e20d441, 0x7ea0d441, "scalar U=1 opcode 11010 / FABD"},
    {0xd9800041, 0xd9400041, "LDAPUR size 3 opc 2 / LDAPUR X"},
    {0xd9c00041, 0xd9000041, "LDAPUR size 3 opc 3 / STLUR X"},
    {0x99c00041, 0x99800041, "LDAPUR size 2 opc 3 / LDAPURSW"},
    {0x1ea32841, 0x1ee32841, "FADD, ptype 10 / 11 (half)"},
    {0x1ee84041, 0x1e684041, "FRINT32Z half / double"},
    {0xce038041, 0xce030041, "EOR3 with bit 15"},
    {0xce238041, 0xce230041, "BCAX with bit 15"},
    {0xcea30041, 0xce830041, "bits 23:21 = 5 / XAR"},
};
enum { N = sizeof(cases) / sizeof(cases[0]) };

static sigjmp_buf trap;
static void on_signal(int sig) { siglongjmp(trap, sig); }
static uint64_t memory[32] __attribute__((aligned(16))), before[32];

static int run(const uint32_t *code) {  // the signal that ended the word, or 0
    const int sig = sigsetjmp(trap, 1);
    if (sig) return sig;
    register uint64_t x2 __asm__("x2") = (uint64_t)&memory[16];
    register uint64_t x0 __asm__("x0") = 0, x3 __asm__("x3") = 0;
    __asm__ volatile("blr %3" : "+r"(x2), "+r"(x0), "+r"(x3) : "r"(code)
        : "x1", "x30", "v1", "v2", "v3", "v4", "cc", "memory");
    return 0;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGILL, &sa, 0);
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    uint32_t *code = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return 2;
    for (int i = 0; i < N; ++i) {
        code[4 * i] = cases[i].bad;
        code[4 * i + 2] = cases[i].good;
        code[4 * i + 1] = code[4 * i + 3] = 0xd65f03c0;  // ret
    }
    code[4 * N] = 0x91800041;  // addg x1, x2, #0, #0
    code[4 * N + 1] = 0xd65f03c0;
    __builtin___clear_cache((char *)code, (char *)(code + 4 * N + 2));
    if (mprotect(code, 4096, PROT_READ | PROT_EXEC)) return 2;
    const int mte = run(code + 4 * N) == 0;

    int fails = 0;
    for (int i = 0; i < N; ++i) {
        for (int k = 0; k < 32; ++k) memory[k] = before[k] = 0x0101010101010101ull * k;
        if (!(mte && cases[i].bad == 0x68800c41)) {
            const int sig = run(code + 4 * i);
            if (sig != SIGILL || memcmp(memory, before, sizeof(memory))) {
                printf("NG %08x (%s): signal %d, expected SIGILL%s\n", cases[i].bad, cases[i].what, sig,
                       memcmp(memory, before, sizeof(memory)) ? "; it changed memory" : "");
                ++fails;
            }
        }
        const int sig = run(code + 4 * i + 2);
        if (sig) { printf("NG %08x (allocated, %s): signal %d\n", cases[i].good, cases[i].what, sig); ++fails; }
    }
    if (fails) { printf("jit_unallocated_encodings: FAILED (%d)\n", fails); return 1; }
    printf("jit_unallocated_encodings: ALL PASS (%d pairs)\n", N);
    return 0;
}
