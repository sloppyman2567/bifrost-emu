// NZCV at a fault the JIT reaches before it stores the flags (Source/FrostJIT/Compiler/Flags.cpp, nzcv_lazy_). Each probe sets the flags
// with cmp, cmn or tst, faults on a guarded access, and sets them again: the JIT keeps the flags out of memory between the two setters
// and its fault exit recomputes them from the compare's inputs. The handler checks the NZCV and registers the signal frame shows and
// skips the access. A second set checks carry and overflow at a branch after a native load. Forms: 64 and 32 bits, register and immediate operands, all four flags, a load that overwrites a compare input,
// a store, a fault on the second access, and a control whose input is rewritten before the access. QEMU is an oracle.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

static uintptr_t expected_pc;
static uint32_t expected_nzcv;
static uint64_t expected_x19;
static volatile sig_atomic_t faults;
static int bad;
static char *page;

static void handler(int signo, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    if (signo == SIGILL) {
        if (uc->uc_mcontext.pc != expected_pc) _exit(91);
        if ((uc->uc_mcontext.pstate & 0xf0000000u) != 0x80000000u) ++bad;
        ++faults;
        uc->uc_mcontext.pc += 4;
        return;
    }
    if (signo != SIGSEGV || !expected_pc) _exit(90);
    const uint32_t nzcv = uc->uc_mcontext.pstate & 0xf0000000u;
    if ((char *)info->si_addr < page || (char *)info->si_addr >= page + 4096 || uc->uc_mcontext.pc != expected_pc ||
        nzcv != expected_nzcv || uc->uc_mcontext.regs[19] != expected_x19) {
        if (bad < 8)
            printf("FAIL: pc %llx (want %llx) nzcv %08x (want %08x) x19 %llx (want %llx)\n", (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)expected_pc, nzcv, expected_nzcv, (unsigned long long)uc->uc_mcontext.regs[19],
                   (unsigned long long)expected_x19);
        ++bad;
    }
    ++faults;
    uc->uc_mcontext.regs[12] = 1;  // let a faulting scan exit after the skipped load
    uc->uc_mcontext.pc += 4;
}

enum { SUB, ADD, AND };
static uint32_t flags_of(int kind, int w64, uint64_t a, uint64_t b) {
    uint64_t r;
    int n, z, c = 0, v = 0;
    if (!w64) { a = (uint32_t)a; b = (uint32_t)b; }
    const uint64_t sign = w64 ? 1ull << 63 : 1ull << 31, mask = w64 ? ~0ull : 0xffffffffull;
    if (kind == AND) {
        r = a & b;
    } else if (kind == SUB) {
        r = (a - b) & mask;
        c = a >= b;
        v = ((a ^ b) & (a ^ r) & sign) != 0;
    } else {
        r = (a + b) & mask;
        c = r < a;
        v = (~(a ^ b) & (a ^ r) & sign) != 0;
    }
    n = (r & sign) != 0;
    z = r == 0;
    return (uint32_t)n << 31 | (uint32_t)z << 30 | (uint32_t)c << 29 | (uint32_t)v << 28;
}

// SETTER sets the flags from x19 and x20; BETWEEN runs before the faulting ACCESS; the next cmp ends the window.
#define PROBE(SETTER, BETWEEN, ACCESS, kind, w64, a, b, x19_after) do { \
    expected_nzcv = flags_of(kind, w64, a, b); \
    expected_x19 = (x19_after); \
    const int before = faults; \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\t" \
        "mov x19, %[va]\n\tmov x20, %[vb]\n\tmov x12, #3\n\t" \
        SETTER "\n\t" BETWEEN "\n\t" \
        "1: " ACCESS "\n\t" \
        "add x12, x12, #1\n\tcmp x12, #9\n\t" \
        : : [epc] "r"(&expected_pc), [va] "r"((uint64_t)(a)), [vb] "r"((uint64_t)(b)), [addr] "r"(page), [ok] "r"(&scratch) \
        : "x9", "x10", "x11", "x12", "x19", "x20", "x21", "cc", "memory"); \
    if (faults != before + 1) { if (bad < 8) printf("FAIL: %s did not fault once\n", SETTER); ++bad; } \
} while (0)

static uint64_t scratch;

// The first load reads a zero just below the protected page. The second
// faults with the updated counter in a loop pin. The handler must see the
// committed counter and the flags that the following CMP would overwrite.
#define SCAN_FAULT(SETTER, kind, w64, initial, operand, result) do { \
    const int before = faults; \
    expected_nzcv = flags_of(kind, w64, operand, 1); \
    expected_x19 = (result); \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\t" \
        "mov x19, %[start]\n\tsub x10, %[addr], #4\n\t" \
        "2: " SETTER "\n\tmov x11, x10\n\tb.eq 3f\n\t" \
        "1: ldr w12, [x10], #4\n\tcmp w12, #1\n\tb.ne 2b\n\t3:" \
        : : [epc] "r"(&expected_pc), [start] "r"((uint64_t)(initial)), [addr] "r"(page) \
        : "x9", "x10", "x11", "x12", "x19", "cc", "memory"); \
    if (faults != before + 1) ++bad; \
} while (0)

static void scan_fault(void) {
    SCAN_FAULT("subs x19, x19, #1", SUB, 1, 0x8000000000000001ull, 0x8000000000000000ull, 0x7fffffffffffffffull);
    SCAN_FAULT("adds x19, x19, #1", ADD, 1, 0x7ffffffffffffffeull, 0x7fffffffffffffffull, 0x8000000000000000ull);
    SCAN_FAULT("subs w19, w19, #1", SUB, 0, 0xffffffff80000001ull, 0x80000000u, 0x7fffffffu);
    SCAN_FAULT("adds w19, w19, #1", ADD, 0, 0xffffffff7ffffffeull, 0x7fffffffu, 0x80000000u);
}

// Enter with Z=1. The first access succeeds; the second faults before
// the counter changes again. The handler must see the last taken edge's
// flags and x19=1, not the block-entry state. Keep the first word zero
// for scan_fault(), which also reads just below the protected page.
#define HEADER_FAULT(ACCESS, LATCHES, flags) do { \
    const int before = faults; \
    expected_nzcv = (flags); \
    expected_x19 = 1; \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\t" \
        "mov x19, #2\n\tsub x10, %[addr], #8\n\tcmp xzr, xzr\n\tb 1f\n\t" \
        "1: " ACCESS "\n\tsubs x19, x19, #1\n\t" LATCHES "\n\t3:" \
        : : [epc] "r"(&expected_pc), [addr] "r"(page), [k] "r"(key) \
        : "x9", "x10", "x12", "x19", "cc", "memory"); \
    if (faults != before + 1) ++bad; \
} while (0)

static void header_fault(uint64_t key) {
    HEADER_FAULT("ldr x12, [x10], #8", "b.ne 1b", flags_of(SUB, 1, 2, 1));
    HEADER_FAULT("str xzr, [x10], #8", "b.ne 1b", flags_of(SUB, 1, 2, 1));
    // Three conditional continues to the same header. Stop on the
    // second iteration, immediately after the handler skips the load.
    const uint64_t rhs = key < 3 ? 3 : key >= 7 ? 7 : 5;
    HEADER_FAULT("ldr x12, [x10], #8",
                 "b.eq 3f\n\tcmp %[k], #3\n\tb.lo 1b\n\tcmp %[k], #7\n\tb.hs 1b\n\tcmp %[k], #5\n\tb.ne 1b",
                 flags_of(SUB, 1, key, rhs));
}

// A loop that starts with an access and faults there on pass `at` (from 0), entered with NZCV = 0xb0000000. The first pass must show the
// entry's flags and a later one those of the compare that ended the pass before, which the JIT leaves out of memory (plan_loop_nzcv).
// The handler puts 1 in x12, which ends the loop at the b.eq. x19 is the index, x10 its limit.
#define LOOP_FAULT(BODY, start, step, limit, at, base, flags) do { \
    const int before = faults; \
    expected_x19 = (uint64_t)(start) + (uint64_t)(at) * (uint64_t)(step); \
    expected_nzcv = (at) ? (flags) : 0xb0000000u; \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\t" \
        "mov x19, %[from]\n\tmov x10, %[to]\n\tmov x11, %[mem]\n\tmov x20, #1\n\tmov x12, #0\n\tmov x13, #0\n\t" \
        "mov x9, #0xb0000000\n\tmsr nzcv, x9\n\tb 1f\n\t" BODY "\n\t3:" \
        : : [epc] "r"(&expected_pc), [from] "r"((uint64_t)(start)), [to] "r"((uint64_t)(limit)), [mem] "r"(base) \
        : "x9", "x10", "x11", "x12", "x13", "x19", "x20", "cc", "memory"); \
    if (faults != before + 1) { if (bad < 8) printf("FAIL: loop, pass %d: %s\n", (int)(at), BODY); ++bad; } \
} while (0)

static void loop_fault(int at) {
    const uint64_t up = (uint64_t)at;
    // A search by index: the flags left are those of the index and its limit.
    LOOP_FAULT("1: ldr w12, [x11, x19, lsl #2]\n\tcmp w12, w20\n\tb.eq 3f\n\tadd x19, x19, #1\n\tcmp x19, x10\n\tb.ne 1b",
               0, 1, 9, at, page - 4 * at, flags_of(SUB, 1, up, 9));
    // A search by pointer, as Unity has it, with a 32-bit compare at the end.
    LOOP_FAULT("1: ldr w12, [x11]\n\tcmp w12, w20\n\tb.eq 3f\n\tadd x19, x19, #1\n\tadd x11, x11, #8\n\tcmp w19, w10\n\tb.ne 1b",
               0, 1, 0x80000001u, at, page - 8 * at, flags_of(SUB, 0, up, 0x80000001u));
    // Downwards, two registers, and an exit that reads no flags in front of the first compare.
    LOOP_FAULT("1: ldp w12, w13, [x11]\n\ttbnz w12, #31, 3f\n\tcmp w12, w20\n\tb.eq 3f\n\tsub x19, x19, #8\n\tsub x11, x11, #8\n\tcmn x19, x10\n\tb.ne 1b",
               64, -8, 1, at, page + 4096 - 8 + 8 * at, flags_of(ADD, 1, 64 - 8 * up, 1));
    // The setter moves the index itself, and a store in front.
    LOOP_FAULT("1: str w13, [x11, x19, lsl #2]\n\tcmp x12, x20\n\tb.eq 3f\n\tadds x19, x19, #1\n\tb.ne 1b",
               -9, 1, 0, at, page + 36 - 4 * at, flags_of(ADD, 1, up - 10, 1));
}

// A timer signal that stops the loop at its head sees the flags of the compare that ended the pass before.
static volatile uintptr_t tick_pc;
static uint64_t tick_limit;
static volatile sig_atomic_t head_ticks;
static void tick(int signo, siginfo_t *info, void *context) {
    const ucontext_t *uc = context;
    (void)signo; (void)info;
    if (!tick_pc || uc->uc_mcontext.pc != tick_pc) return;
    const uint64_t index = uc->uc_mcontext.regs[19];
    const uint32_t want = index ? flags_of(SUB, 1, index, tick_limit) : 0xb0000000u;
    if ((uc->uc_mcontext.pstate & 0xf0000000u) != want) ++bad;
    ++head_ticks;
}

static void tick_loop(uint64_t passes) {
    struct itimerval timer = {{0, 300}, {0, 300}};
    tick_limit = passes;
    setitimer(ITIMER_REAL, &timer, NULL);
    __asm__ volatile(
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\tmov x19, #0\n\tmov x10, %[to]\n\tmov x11, %[mem]\n\tmov x20, #1\n\t"
        "mov x9, #0xb0000000\n\tmsr nzcv, x9\n\tb 1f\n\t"
        "1: ldr w12, [x11]\n\tcmp w12, w20\n\tb.eq 3f\n\tadd x19, x19, #1\n\tcmp x19, x10\n\tb.ne 1b\n\t3:"
        : : [epc] "r"(&tick_pc), [to] "r"(tick_limit), [mem] "r"(page - 8) : "x9", "x10", "x11", "x12", "x19", "x20", "cc", "memory");
    memset(&timer, 0, sizeof timer);
    setitimer(ITIMER_REAL, &timer, NULL);
    tick_pc = 0;
}

// Short runs first, so that the long one starts in optimized code.
static void tick_rounds(void) {
    for (int i = 0; i < 3000; ++i) tick_loop(3);
    tick_loop(20000000);
}

// The successor decodes as FP_SCALAR but faults before its CMP. The
// handler must see N from the predecessor, not the earlier cleared NZCV.
static void illegal_successor(void) {
    const int before = faults;
    __asm__ volatile(
        "adr x9, 2f\n\tstr x9, [%[epc]]\n\t"
        "mov x9, #0\n\tmsr nzcv, x9\n\tb 1f\n\tnop\n\t"
        "1: cmp x9, #1\n\tb 2f\n\tnop\n\t"
        "2: .inst 0xffffffff\n\tcmp x9, #0"
        : : [epc] "r"(&expected_pc) : "x9", "cc", "memory");
    if (faults != before + 1) ++bad;
}

// Here B.cond immediately follows an ordinary LDRH. Read the real branch
// result as well as NZCV after the join, including for skipped faulting loads.
#define LOAD_BRANCH(SETTER, COND, INPUT, OUT19, NZCV, TAKEN, FAILING) do { \
    const int before = faults; \
    uint16_t bytes[] = {0, 0x5137}; \
    const void *addr = (FAILING) ? (void *)page : bytes; \
    expected_x19 = (OUT19); expected_nzcv = (NZCV); \
    uint64_t x19_out, load_out, pstate, taken; \
    __asm__ volatile( \
        "adr x9, 1f\n\tstr x9, [%[epc]]\n\tmov x19, %[input]\n\tmov x20, #77\n\t" \
        "mov x9, #0xb0000000\n\tmsr nzcv, x9\n\tb 2f\n\t2: " SETTER "\n\t" \
        "1: ldrh w20, [%[addr], #2]\n\tb." COND " 3f\n\tmov %[taken], #0\n\tb 4f\n\t" \
        "3: mov %[taken], #1\n\t4: mrs %[pstate], nzcv\n\tmov %[x19out], x19\n\tmov %[value], x20" \
        : [taken] "=&r"(taken), [pstate] "=&r"(pstate), [x19out] "=&r"(x19_out), [value] "=&r"(load_out) \
        : [epc] "r"(&expected_pc), [input] "r"((uint64_t)(INPUT)), [addr] "r"(addr) \
        : "x9", "x12", "x19", "x20", "cc", "memory"); \
    if (faults != before + (FAILING) || x19_out != expected_x19 || pstate != expected_nzcv || \
        taken != (TAKEN) || load_out != ((FAILING) ? 77u : 0x5137u)) ++bad; \
} while (0)

static void native_load_branch(int key) {
    const uint64_t masked = key & 15u, word = UINT64_C(0xfedcba9880000000) + key;
    const uint64_t masked64 = (word << 8) & 0xff00u;
    const uint32_t c = flags_of(SUB, 1, key, 8);
    const uint64_t sum_arg = key < 8 ? (uint64_t)key : UINT64_MAX;
    const uint32_t add = flags_of(ADD, 1, sum_arg, 1);
    const uint64_t signed_arg = key < 8 ? (uint64_t)key : INT64_MAX;
    const uint32_t overflow = flags_of(ADD, 1, signed_arg, 1);
    for (int fail = 0; fail <= 1; ++fail) {
        // ADD carry is set and Z is clear only for the wrapped input.
        // Check both the signal frame and the following selects.
        const uint64_t arg = key < 8 ? (uint64_t)key : UINT64_MAX;
        uint64_t hi, lo, flags;
        expected_x19 = arg;
        expected_nzcv = flags_of(ADD, 1, arg, 2);
        const int before = faults;
        __asm__ volatile(
            "adr x9, 1f\n str x9, [%[epc]]\n mov x19, %[arg]\n b 2f\n"
            "2: cmn x19, #2\n 1: str x19, [%[dst]]\n"
            "csel %[hi], x19, xzr, hi\n csel %[lo], x19, xzr, ls\n mrs %[flags], nzcv"
            : [hi] "=&r"(hi), [lo] "=&r"(lo), [flags] "=&r"(flags)
            : [epc] "r"(&expected_pc), [arg] "r"(arg), [dst] "r"(fail ? (void *)page : &scratch)
            : "x9", "x19", "cc", "memory");
        if (faults != before + fail || flags != expected_nzcv || (!fail && scratch != arg) ||
            hi != (key >= 8 ? arg : 0) || lo != (key < 8 ? arg : 0)) ++bad;
        LOAD_BRANCH("ands w19, w19, #0xf", "eq", word, masked,
                    masked ? 0 : 0x40000000u, !masked, fail);
        LOAD_BRANCH("ands x19, x19, #0xff00", "cc", word << 8, masked64,
                    masked64 ? 0 : 0x40000000u, 1, fail);
        LOAD_BRANCH("cmp x19, #8", "hi", key, (uint64_t)key, c, key > 8, fail);
        LOAD_BRANCH("adds x19, x19, #1", "hs", sum_arg, sum_arg + 1, add, key >= 8, fail);
        LOAD_BRANCH("adds x19, x19, #1", "vs", signed_arg, signed_arg + 1, overflow, key >= 8, fail);
    }
}

static void round_of_probes(void) {
    const uint64_t big = 0x8000000000000000ull, max = 0x7fffffffffffffffull;
    PROBE("cmp x19, x20", "", "ldr x10, [%[addr]]", SUB, 1, 0x1357, 0x2468, 0x1357);
    PROBE("cmp x19, x20", "", "ldr x10, [%[addr]]", SUB, 1, 5, 5, 5);
    PROBE("cmp x19, x20", "", "ldr x10, [%[addr]]", SUB, 1, big, 1, big);
    // Force a block entry before the comparison so the inputs are live,
    // not propagated constants. EOR overwrites an input before the first fault.
    PROBE("b 2f\n\t2: cmp x19, x20", "eor x19, x19, x20",
          "ldr x10, [%[addr]]", SUB, 1, big, 1, big + 1);
    // A shifted ADD preserves the compare, including C and V, at the next fault.
    PROBE("b 2f\n\t2: and x11, x20, #0x3ff\n\tcmp x19, x20", "add x19, x19, x11, lsl #6",
          "ldr x10, [%[addr]]", SUB, 1, big, 1, big + 64);
    PROBE("cmp w19, w20", "", "ldr w10, [%[addr]]", SUB, 0, 0x80000000u, 1, 0x80000000u);
    PROBE("cmp x19, #0x123", "", "ldrb w10, [%[addr], #7]", SUB, 1, 0x100, 0x123, 0x100);
    PROBE("cmn x19, x20", "", "ldr x10, [%[addr]]", ADD, 1, max, 1, max);
    PROBE("cmn x19, x20", "", "ldrh w10, [%[addr]]", ADD, 1, ~0ull, 1, ~0ull);
    PROBE("cmn w19, #5", "", "ldr w10, [%[addr]]", ADD, 0, 0xfffffffbu, 5, 0xfffffffbu);
    PROBE("tst x19, x20", "", "ldr x10, [%[addr]]", AND, 1, 0xf0, 0x0f, 0xf0);
    PROBE("tst x19, x20", "", "ldr x10, [%[addr]]", AND, 1, big, ~0ull, big);
    PROBE("tst w19, #0xff00", "", "ldr x10, [%[addr]]", AND, 0, 0x1200, 0xff00, 0x1200);
    // The load writes a compare input: the fault comes first, so the flags and x19 are the old ones.
    PROBE("cmp x19, x20", "", "ldr x19, [%[addr]]", SUB, 1, 7, 9, 7);
    PROBE("cmp x19, x20", "", "str x21, [%[addr], #16]", SUB, 1, 9, 7, 9);
    // Plain ALU work and a good access before the faulting one.
    PROBE("cmp x19, x20", "add x11, x19, #1\n\tldr x10, [%[ok]]\n\teor x11, x11, x10", "ldr x10, [%[addr]]", SUB, 1, 3, 3, 3);
    // The setter writes its own source. Fault recovery must undo the update
    // modulo the guest width, including wraparound, then recreate all flags.
    PROBE("subs x19, x19, #1", "", "ldr w10, [%[addr]]", SUB, 1, 0, 1, ~0ull);
    PROBE("subs x19, x19, #1", "", "ldr w19, [%[addr]]", SUB, 1, big, 1, max);
    PROBE("adds x19, x19, #1", "", "str x10, [%[addr]]", ADD, 1, max, 1, big);
    PROBE("adds w19, w19, #1", "", "ldr x10, [%[addr]]", ADD, 0, ~0ull, 1, 0);
    PROBE("subs w19, w19, #1", "", "ldr w10, [%[addr]]", SUB, 0, 0, 1, 0xffffffffu);
    PROBE("subs x19, x19, #1", "mov x11, x19\n\tb.eq 1f", "ldr w10, [%[addr]]", SUB, 1, 8, 1, 7);
    PROBE("adds x19, x19, #1", "ldr x10, [%[ok]]", "ldr x11, [%[addr]]", ADD, 1, ~0ull, 1, 0);
    PROBE("subs x19, x19, #3", "mov x19, #29", "ldr x10, [%[addr]]", SUB, 1, 3, 3, 29);
    // The JIT moves the setter past the plain ops (sink_flag_setters), whose results the frame must show with the setter's flags.
#define SUNK(SETTER, BETWEEN, COND, kind, w64, a, b, after) \
    PROBE("b 2f\n\t2: " SETTER, BETWEEN, "str x19, [%[addr]]\n\tb." COND " 5f\n\tnop\n\t5:", kind, w64, a, b, after)
    SUNK("tst x19, x20", "bic x19, x19, x20", "eq", AND, 1, 0xf1, 1, 0xf0);
    SUNK("tst x19, x20", "bic x19, x19, x20", "eq", AND, 1, big, big, 0);
    SUNK("tst w19, #0xff00", "lsr x19, x19, #4", "ne", AND, 0, 0x1200, 0xff00, 0x120);
    SUNK("cmp x19, x20", "and x19, x19, #0xff\n\teor x20, x20, x19", "lo", SUB, 1, 0x101, 0x102, 1);
    SUNK("cmp x19, #0x123", "and x19, x19, #0xff\n\tmov x20, #0x123", "hi", SUB, 1, big, 0x123, 0);
    SUNK("cmn w19, w20", "eor w19, w19, w20", "vs", ADD, 0, 0x7fffffff, 1, 0x7ffffffe);
#undef SUNK
    // Control: x19 is rewritten before the access, so the flags must be stored first.
    PROBE("cmp x19, x20", "mov x19, #77", "ldr x10, [%[addr]]", SUB, 1, 4, 8, 77);
    // The signal frame sees the W result, not the old high half, even if
    // a constant count of 32 folds away the arithmetic shift.
    PROBE("cmp x19, x20", "mov w11, #32\n\tasr w19, w19, w11",
          "ldr x10, [%[addr]]", SUB, 1, 0xffffffff80000001ull, 1, 0x80000001u);
    PROBE("cmp x19, x20", "lsl w19, w19, w20\n\tmvn w19, w19",
          "ldr x10, [%[addr]]", SUB, 1, 0xffffffff80000001ull, 1, 0xfffffffdu);
}

int main(void) {
    page = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return 2;
    page += 4096;
    if (mprotect(page, 4096, PROT_NONE)) return 2;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sa.sa_sigaction = tick;
    sigaction(SIGALRM, &sa, NULL);
    illegal_successor();
    // Enough rounds for the probes to be translated again once they are hot (Lean first, Carry when hot).
    for (int i = 0; i < 3000 && !bad; ++i) { round_of_probes(); scan_fault(); }
    for (int i = 0; i < 1600 && !bad; ++i) native_load_branch(i % 16);
    const uint64_t keys[] = {1, 7, 8, 4, 6};
    for (int i = 0; i < 1000 && !bad; ++i) header_fault(keys[i % 5]);
    for (int i = 0; i < 3000 && !bad; ++i) loop_fault(i % 6);
    if (!bad) tick_rounds();
    // Exercise the separate tagged-address guard layout as well as plain
    // loads. Enabling TBI retires prior translations of these four loops.
    if (prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0L, 0L, 0L)) return 3;
    for (int i = 0; i < 100 && !bad; ++i) { scan_fault(); header_fault(keys[i % 5]); }
    for (int i = 0; i < 3000 && !bad; ++i) loop_fault(i % 6);
    for (int i = 0; i < 32 && !bad; ++i) native_load_branch(i % 16);
    if (!bad) tick_rounds();
    printf("jit_nzcv_fault: %d faults, %d timer signals at a loop head\n", (int)faults, (int)head_ticks);
    if (bad) { printf("jit_nzcv_fault: %d FAIL\n", bad); return 1; }
    printf("jit_nzcv_fault: ALL PASS\n");
    return 0;
}
