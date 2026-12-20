// jit_guard_stubs.c — software page checks and fault exits with the gate closed.
//
// Lean keeps one copy per JIT of the page checks and the recoverable fault
// exit. They run only while the bounds gate is closed, which a registered,
// missing userfaultfd page does for every access in the process. This drives
// each width and direction, in and out of a page crossing, with the address in
// different host registers (the live values before an access move it), and
// checks results, fault kinds and the state a guest handler sees. The 16-byte
// Q-register accesses keep their page checks in their own tail (the shared
// 16-byte stubs serve only integer pairs); their crossing case faults in bytes 8-15.
//
// Two accesses to one address in one block (`ldr x8,[x9]; str x8,[x9]`) check the
// bound once: the second needs no compare when it has the first's base and offset
// and a width no larger. The pair cases at the end run each shape open and closed,
// and prove that the shapes which keep both checks still fault (a wider or
// displaced second access crossing into a missing page) and that a covered store
// still recovers through its registered fault site. On a tagged base the covered
// access reuses the first one's untagged address, and a pinned loop keeps BZHI's
// bit count in a register: a list reversal over pointers with a different tag
// each checks both, including a fault on its covered store.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

// Linux 5.11 uapi; toolchains with older kernel headers (CI's Bootlin musl has
// 4.19) lack it. Older kernels reject the flag with EINVAL, handled below.
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

enum { PAGE = 4096, LEVELS = 8, WIDTHS = 5, REPEATS = 8 };
static const int widths[WIDTHS] = {1, 2, 4, 8, 16};
// Kinds 0-15: GPR widths 1-8 (load, store; +8 at offset 1). 16-19: Q loads and
// stores, at offset 0 and 1. A Q load returns low ^ ror(high, 8).
static int load_kind(int w, int offset) { return w < 4 ? w + (offset ? 8 : 0) : 16 + (offset ? 2 : 0); }
static int store_kind(int w, int offset) { return w < 4 ? w + 4 + (offset ? 8 : 0) : 17 + (offset ? 2 : 0); }
static const uint64_t PATTERN = 0x8877665544332211ull;

// Each kind of access at each pressure level is its own guest code, so each
// compiles its own guard. x10.. are live before the access; x9 is the base.
#define LIVE0 ""
#define LIVE1 LIVE0 "mov x10,#0x11\n eor x10,x10,x9\n"
#define LIVE2 LIVE1 "mov x11,#0x22\n eor x11,x11,x9\n mov x12,#0x33\n eor x12,x12,x9\n"
#define LIVE3 LIVE2 "mov x13,#0x44\n eor x13,x13,x9\n mov x14,#0x55\n eor x14,x14,x9\n"
#define LIVE4 LIVE3 "mov x15,#0x66\n eor x15,x15,x9\n mov x16,#0x77\n eor x16,x16,x9\n"
#define LIVE5 LIVE4 "mov x17,#0x88\n eor x17,x17,x9\n mov x19,#0x99\n eor x19,x19,x9\n"
#define LIVE6 LIVE5 "mov x20,#0xaa\n eor x20,x20,x9\n mov x21,#0xbb\n eor x21,x21,x9\n"
#define LIVE7 LIVE6 "mov x22,#0xcc\n eor x22,x22,x9\n mov x23,#0xdd\n eor x23,x23,x9\n"
#define CLOBBERS "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","x19","x20","x21","x22","x23","x24","v0","memory"

#define OP(live, insn) \
    __asm__ volatile("mov x9,%[a]\n mov x8,%[v]\n" live insn "\n mov %[r],x8\n" \
                     : [r] "=&r"(value) : [a] "r"(address), [v] "r"(value_in) : CLOBBERS)
#define LEVEL(live) \
    switch (kind) { \
    case 0: OP(live, "ldrb w8,[x9]"); break; \
    case 1: OP(live, "ldrh w8,[x9]"); break; \
    case 2: OP(live, "ldr w8,[x9]"); break; \
    case 3: OP(live, "ldr x8,[x9]"); break; \
    case 4: OP(live, "strb w8,[x9]"); break; \
    case 5: OP(live, "strh w8,[x9]"); break; \
    case 6: OP(live, "str w8,[x9]"); break; \
    case 7: OP(live, "str x8,[x9]"); break; \
    case 8: OP(live, "ldurb w8,[x9,#1]"); break; \
    case 9: OP(live, "ldurh w8,[x9,#1]"); break; \
    case 10: OP(live, "ldur w8,[x9,#1]"); break; \
    case 11: OP(live, "ldur x8,[x9,#1]"); break; \
    case 12: OP(live, "sturb w8,[x9,#1]"); break; \
    case 13: OP(live, "sturh w8,[x9,#1]"); break; \
    case 14: OP(live, "stur w8,[x9,#1]"); break; \
    case 15: OP(live, "stur x8,[x9,#1]"); break; \
    case 16: OP(live, "ldr q0,[x9]\n fmov x8,d0\n mov x24,v0.d[1]\n eor x8,x8,x24,ror #8"); break; \
    case 17: OP(live, "dup v0.2d,x8\n str q0,[x9]"); break; \
    case 18: OP(live, "ldur q0,[x9,#1]\n fmov x8,d0\n mov x24,v0.d[1]\n eor x8,x8,x24,ror #8"); break; \
    case 19: OP(live, "dup v0.2d,x8\n stur q0,[x9,#1]"); break; \
    }

__attribute__((noinline)) static uint64_t access_at(int level, int kind, uint64_t address, uint64_t value_in) {
    uint64_t value = 0;
    switch (level) {
    case 0: LEVEL(LIVE0) break;
    case 1: LEVEL(LIVE1) break;
    case 2: LEVEL(LIVE2) break;
    case 3: LEVEL(LIVE3) break;
    case 4: LEVEL(LIVE4) break;
    case 5: LEVEL(LIVE5) break;
    case 6: LEVEL(LIVE6) break;
    case 7: LEVEL(LIVE7) break;
    }
    return value;
}

static sigjmp_buf resume;
static volatile int caught_signo, caught_code;
static volatile uint64_t caught_addr, caught_x8, caught_x9, caught_x10, caught_pc, caught_nzcv;

static void on_fault(int signo, siginfo_t *info, void *raw) {
    const ucontext_t *uc = raw;
    caught_signo = signo;
    caught_code = info->si_code;
    caught_addr = (uint64_t)info->si_addr;
    caught_x8 = uc->uc_mcontext.regs[8];
    caught_x9 = uc->uc_mcontext.regs[9];
    caught_x10 = uc->uc_mcontext.regs[10];
    caught_pc = uc->uc_mcontext.pc;
    caught_nzcv = (uc->uc_mcontext.pstate >> 28) & 15;
    siglongjmp(resume, 1);
}

// The indexed address dies at the load. On failure the destination must
// still contain the tagged base and the comparison must be visible.
extern uint64_t indexed_load(uint64_t base, uint64_t offset);
extern char indexed_load_pc[];
__asm__(".text\n.balign 4\n.global indexed_load\n"
        "indexed_load: cmp x1,#8\n mov x9,x0\n"
        ".global indexed_load_pc\nindexed_load_pc: ldr x9,[x9,x1]\n mov x0,x9\n ret\n");

static void expect_indexed_fault(uint64_t base, uint64_t address, int signo, int code) {
    if (sigsetjmp(resume, 1) == 0) {
        indexed_load(base, 8);
        CHECK(0);
        return;
    }
    CHECK(caught_signo == signo && caught_code == code && caught_addr == address);
    CHECK(caught_pc == (uint64_t)indexed_load_pc);
    CHECK(caught_x9 == base && caught_nzcv == 6);
}

static inline uint64_t low_bytes(uint64_t v, int width) {
    if (width == 16) return v ^ ((v >> 8) | (v << 56));  // a Q load of {v, v}
    return width == 8 ? v : v & ((1ull << (width * 8)) - 1);
}

// A load returns the pattern and a store writes it and nothing next to it, for
// every level, width and direction, at offset 0 and 1 of the given address.
static void check_values(char *base, const char *what) {
    for (int level = 0; level < LEVELS; level++) {
        for (int w = 0; w < WIDTHS; w++) {
            const int width = widths[w];
            for (int offset = 0; offset < 2; offset++) {
                // The access starts `start` bytes before the second page, so widths
                // above one cross it; a byte access stays inside the first page.
                const size_t start = PAGE - (width > 1 ? width / 2 : 1);
                char *at = base + start - offset;
                const int load = load_kind(w, offset), store = store_kind(w, offset);
                const uint64_t pattern2[2] = {PATTERN, PATTERN};
                for (int repeat = 0; repeat < REPEATS; repeat++) {
                    memcpy(base + start, pattern2, (size_t)width);
                    uint64_t got = access_at(level, load, (uint64_t)at, 0);
                    if (got != low_bytes(PATTERN, width)) {
                        printf("%s: level %d width %d offset %d load %llx\n", what, level, width, offset,
                               (unsigned long long)got);
                        failures++;
                    }
                    memset(base + start - 1, 0xAA, (size_t)width + 2);
                    access_at(level, store, (uint64_t)at, PATTERN);
                    uint64_t stored = 0, stored_hi = PATTERN;
                    memcpy(&stored, base + start, width < 8 ? (size_t)width : 8);
                    if (width == 16) memcpy(&stored_hi, base + start + 8, 8);
                    if (stored != (width == 16 ? PATTERN : low_bytes(PATTERN, width)) || stored_hi != PATTERN ||
                        (unsigned char)base[start - 1] != 0xAA ||
                        (unsigned char)base[start + width] != 0xAA) {
                        printf("%s: level %d width %d offset %d store %llx\n", what, level, width, offset,
                               (unsigned long long)stored);
                        failures++;
                    }
                    checks += 2;
                }
            }
        }
    }
}

// One access that must fault: the kind and the address, and a pre-instruction
// register state where the access left it. Levels with x10 live check its value.
static void expect_fault(int level, int kind, uint64_t address, int signo, int code, uint64_t fault_addr) {
    caught_signo = 0;
    if (sigsetjmp(resume, 1) == 0) {
        access_at(level, kind, address, PATTERN);
        printf("no fault: level %d kind %d address %llx\n", level, kind, (unsigned long long)address);
        failures++;
        return;
    }
    checks += 3;
    if (caught_signo != signo || caught_code != code || caught_addr != fault_addr) {
        printf("level %d kind %d address %llx: signal %d code %d addr %llx, expected %d %d %llx\n", level, kind,
               (unsigned long long)address, caught_signo, caught_code, (unsigned long long)caught_addr, signo, code,
               (unsigned long long)fault_addr);
        failures++;
    }
    if (caught_x9 != address) { printf("level %d kind %d: x9 %llx\n", level, kind, (unsigned long long)caught_x9); failures++; }
    if (level > 0 && caught_x10 != (0x11 ^ address)) {
        printf("level %d kind %d: x10 %llx\n", level, kind, (unsigned long long)caught_x10);
        failures++;
    }
    CHECK(caught_pc >= (uint64_t)access_at - 0x10000 && caught_pc < (uint64_t)access_at + 0x10000);
}

// A compare, CSEL's scratch result forwarded past enough live values to evict
// it from its register, then used: the value must survive in its spill slot.
__attribute__((noinline)) static uint64_t csel_under_pressure(uint64_t a, uint64_t b, uint64_t seed) {
    uint64_t r;
    __asm__ volatile(
        "cmp %[a],%[b]\n"
        "csel x0,%[a],%[b],lo\n"
        "eor x1,%[s],#1\n eor x2,x1,#2\n eor x3,x2,#4\n eor x4,x3,#8\n eor x5,x4,#16\n eor x6,x5,#32\n"
        "eor x7,x6,#64\n eor x8,x7,#128\n eor x9,x8,#256\n eor x10,x9,#512\n eor x11,x10,#1024\n"
        "add x12,x1,x2\n add x12,x12,x3\n add x12,x12,x4\n add x12,x12,x5\n add x12,x12,x6\n"
        "add x12,x12,x7\n add x12,x12,x8\n add x12,x12,x9\n add x12,x12,x10\n add x12,x12,x11\n"
        "add %[r],x12,x0\n"
        : [r] "=&r"(r) : [a] "r"(a), [b] "r"(b), [s] "r"(seed)
        : "x0","x1","x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12","cc");
    return r;
}

static uint64_t csel_expected(uint64_t a, uint64_t b, uint64_t s) {
    uint64_t v = s ^ 1, sum = v;
    for (int bit = 1; bit <= 10; bit++) { v ^= 1ull << bit; sum += v; }
    return sum + (a < b ? a : b);
}

// Pairs: kinds 0-2 read, change and write one address (covered stores); 3 reads a narrower value second
// (covered); 4 a wider one and 5 a displaced one (each keeps its own check); 6 stores what it loaded.
enum { PAIR_KINDS = 7 };
#define PAIR(insn) \
    __asm__ volatile("mov x9,%[a]\n mov x8,%[v]\n" insn "\n mov %[r],x8\n" \
                     : [r] "=&r"(value) : [a] "r"(address), [v] "r"(value_in) : "x8", "x9", "x10", "v0", "v1", "memory")
__attribute__((noinline)) static uint64_t pair_at(int kind, uint64_t address, uint64_t value_in) {
    uint64_t value = 0;
    switch (kind) {
    case 0: PAIR("ldr x8,[x9]\n add x8,x8,#1\n str x8,[x9]"); break;
    case 1: PAIR("ldr w8,[x9]\n add w8,w8,#1\n str w8,[x9]"); break;
    case 2: PAIR("ldrb w8,[x9]\n add w8,w8,#1\n strb w8,[x9]"); break;
    case 3: PAIR("ldr x8,[x9]\n ldrb w10,[x9]\n add x8,x8,x10"); break;
    case 4: PAIR("ldrb w8,[x9]\n ldr x10,[x9]\n add x8,x8,x10"); break;
    case 5: PAIR("ldr x8,[x9]\n ldr x10,[x9,#8]\n add x8,x8,x10"); break;
    case 6: PAIR("ldr x8,[x9]\n str x8,[x9]"); break;
    case 7: PAIR("ldp x8,x10,[x9],#16\n add x8,x8,x10"); break;
    case 8: PAIR("ldpsw x8,x10,[x9]\n add x8,x8,x10"); break;
    case 9: PAIR("stp x8,x8,[x9,#-16]!"); break;
    case 10: PAIR("stp w8,w8,[x9]"); break;
    case 11: PAIR("ldp q0,q1,[x9],#32\n fmov x8,d0\n mov x10,v1.d[1]\n add x8,x8,x10"); break;
    case 12: PAIR("dup v0.2d,x8\n add x10,x8,#1\n dup v1.2d,x10\n stp q0,q1,[x9,#-32]!"); break;
    case 13: PAIR("ldr q0,[x9]\n ldr q1,[x9,#512]\n fmov x8,d0\n mov x10,v1.d[1]\n add x8,x8,x10"); break;
    case 14: PAIR("dup v0.2d,x8\n add x10,x8,#1\n dup v1.2d,x10\n str q0,[x9]\n str q1,[x9,#512]"); break;
    case 15: PAIR("ldr q0,[x9,#16]\n ldp x8,x10,[x9,#496]\n add x8,x8,x10"); break;
    }
    return value;
}

static void expect_pair_fault(int kind, uint64_t address, int signo, int code, uint64_t fault_addr, uint64_t x8) {
    caught_signo = 0;
    if (sigsetjmp(resume, 1) == 0) {
        pair_at(kind, address, 0);
        printf("pair %d: no fault at %llx\n", kind, (unsigned long long)address);
        failures++;
        return;
    }
    checks += 3;
    if (caught_signo != signo || caught_code != code || caught_addr != fault_addr) {
        printf("pair %d at %llx: signal %d code %d addr %llx, expected %d %d %llx\n", kind,
               (unsigned long long)address, caught_signo, caught_code, (unsigned long long)caught_addr, signo, code,
               (unsigned long long)fault_addr);
        failures++;
    }
    if (caught_x9 != address) { printf("pair %d: x9 %llx\n", kind, (unsigned long long)caught_x9); failures++; }
    // The first access completed and the fault is precise: x8 is its result, not the faulting access's.
    if (caught_x8 != x8) {
        printf("pair %d: x8 %llx, expected %llx\n", kind, (unsigned long long)caught_x8, (unsigned long long)x8);
        failures++;
    }
}

// A self-loop with three pinned registers, the shape of CoreMark's list reversal: x10 next, x9 node, x8 previous.
__attribute__((noinline)) static uint64_t reverse_list(uint64_t head) {
    uint64_t prev;
    __asm__ volatile("mov x8,xzr\n mov x10,%[h]\n cbz x10,2f\n"
                     "1: mov x9,x10\n ldr x10,[x10]\n str x8,[x9]\n mov x8,x9\n cbnz x10,1b\n"
                     "2: mov %[p],x8\n"
                     : [p] "=&r"(prev) : [h] "r"(head) : "x8", "x9", "x10", "memory");
    return prev;
}
static uint64_t tagged(int i, void *at) { return ((uint64_t)(i * 0x1D + 1) & 0xFF) << 56 | (uint64_t)at; }

// `missing` is the first byte of a registered, missing page that follows a readable one (closed gate), or NULL.
static void check_pairs(char *base, char *missing) {
    static const uint64_t second = 0x1122334455667788ull;
    char *at = base + 256;
    const uint64_t init[2] = {PATTERN, second};
    uint64_t out[2];
    const struct { uint64_t returned; uint64_t first; } expect[PAIR_KINDS] = {
        {PATTERN + 1, PATTERN + 1},
        {(PATTERN & 0xFFFFFFFFull) + 1, (PATTERN & ~0xFFFFFFFFull) | ((PATTERN + 1) & 0xFFFFFFFFull)},
        {(PATTERN & 0xFF) + 1, (PATTERN & ~0xFFull) | ((PATTERN + 1) & 0xFF)},
        {PATTERN + (PATTERN & 0xFF), PATTERN},
        {PATTERN + (PATTERN & 0xFF), PATTERN},
        {PATTERN + second, PATTERN},
        {PATTERN, PATTERN},
    };
    for (int kind = 0; kind < PAIR_KINDS; kind++) {
        for (int repeat = 0; repeat < REPEATS; repeat++) {
            memcpy(at, init, sizeof init);
            const uint64_t got = pair_at(kind, (uint64_t)at, 0);
            memcpy(out, at, sizeof out);
            CHECK(got == expect[kind].returned);
            CHECK(out[0] == expect[kind].first);
            CHECK(out[1] == second);
        }
    }
    // A covered store to a read-only page: the load completes, the store faults through its fault site.
    const uint64_t ro = (uint64_t)base + 3 * PAGE + 64;
    expect_pair_fault(6, ro, SIGSEGV, SEGV_ACCERR, ro, PATTERN);
    // The real bound still rejects an address far outside the window, at the first access.
    const uint64_t far = 1ull << 50;
    expect_pair_fault(0, far, SIGSEGV, SEGV_MAPERR, far, 0);
    if (missing) {
        const uint64_t m = (uint64_t)missing;
        // A covered narrower read at the end of the readable page is a plain read.
        memset(missing - PAGE, 0x5A, PAGE);
        CHECK(pair_at(3, m - 8, 0) == 0x5A5A5A5A5A5A5A5Aull + 0x5A);
        // Kinds 4 and 5 keep their second check: the first access passes, the second reaches the missing page.
        expect_pair_fault(4, m - 1, SIGBUS, BUS_ADRERR, m, 0x5A);
        expect_pair_fault(5, m - 8, SIGBUS, BUS_ADRERR, m, 0x5A5A5A5A5A5A5A5Aull);
    }
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    // [RW][RW][none][read-only][unmapped]
    char *base = mmap(NULL, 5 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(base != MAP_FAILED);
    memset(base, 0, 4 * PAGE);
    CHECK(mprotect(base + 2 * PAGE, PAGE, PROT_NONE) == 0);
    memcpy(base + 3 * PAGE + 64, &PATTERN, sizeof PATTERN);  // read by the pair cases; the checks above use offset 0
    CHECK(mprotect(base + 3 * PAGE, PAGE, PROT_READ) == 0);
    CHECK(munmap(base + 4 * PAGE, PAGE) == 0);

    check_values(base, "gate open");
    check_pairs(base, NULL);

    // A registered page that stays missing closes the gate for the whole test.
    int uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
    if (uffd < 0 && errno == EINVAL) uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC);
    // [RW][missing][missing]: only the software checks see the second page
    // as absent, so an access crossing into it must not complete natively.
    char *before_missing = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(before_missing != MAP_FAILED);
    memset(before_missing, 0x5A, PAGE);
    char *missing = before_missing + PAGE;
    // Discarded before registering, as ART does (a page never touched stays
    // missing under the kernel either way).
    CHECK(madvise(missing, 2 * PAGE, MADV_DONTNEED) == 0);
    int closed = 0;
    if (uffd >= 0) {
        struct uffdio_api api = {.api = UFFD_API, .features = UFFD_FEATURE_SIGBUS};
        struct uffdio_register reg = {.range = {.start = (uintptr_t)missing, .len = 2 * PAGE},
                                      .mode = UFFDIO_REGISTER_MODE_MISSING};
        closed = ioctl(uffd, UFFDIO_API, &api) == 0 && ioctl(uffd, UFFDIO_REGISTER, &reg) == 0;
    }
    if (!closed) printf("userfaultfd unavailable (%s): only the open gate ran\n", strerror(errno));

    check_values(base, closed ? "gate closed" : "gate open again");
    check_pairs(base, closed ? missing : NULL);

    for (int level = 0; level < LEVELS; level++) {
        for (int w = 0; w < WIDTHS; w++) {
            const int width = widths[w];
            const uint64_t none = (uint64_t)base + 2 * PAGE, ro = (uint64_t)base + 3 * PAGE;
            const uint64_t unmapped = (uint64_t)base + 4 * PAGE;
            // No access, wrong direction, nothing mapped, a crossing into no access.
            const int ld = load_kind(w, 0), st = store_kind(w, 0);
            expect_fault(level, ld, none, SIGSEGV, SEGV_ACCERR, none);
            expect_fault(level, st, none, SIGSEGV, SEGV_ACCERR, none);
            expect_fault(level, st, ro, SIGSEGV, SEGV_ACCERR, ro);
            CHECK(access_at(level, ld, ro, 0) == 0);
            CHECK(((unsigned char *)ro)[0] == 0);
            expect_fault(level, ld, unmapped, SIGSEGV, SEGV_MAPERR, unmapped);
            expect_fault(level, st, unmapped, SIGSEGV, SEGV_MAPERR, unmapped);
            if (width > 1) {
                const uint64_t crossing = none - (uint64_t)(width / 2);
                caught_signo = 0;
                if (sigsetjmp(resume, 1) == 0) {
                    access_at(level, ld, crossing, 0);
                    printf("no fault: crossing load level %d width %d\n", level, width);
                    failures++;
                } else {
                    CHECK(caught_signo == SIGSEGV && caught_x9 == crossing);
                }
            }
            // Far outside the window: the real bound rejects it, not the page flags.
            const uint64_t far = 1ull << 50;
            expect_fault(level, ld, far, SIGSEGV, SEGV_MAPERR, far);
            if (closed) expect_fault(level, ld, (uint64_t)missing, SIGBUS, BUS_ADRERR, (uint64_t)missing);
            if (closed && width > 1) {
                // Crossing into the missing page; the fault names its first byte.
                const uint64_t into = (uint64_t)missing - (uint64_t)(width / 2);
                expect_fault(level, ld, into, SIGBUS, BUS_ADRERR, (uint64_t)missing);
                expect_fault(level, st, into, SIGBUS, BUS_ADRERR, (uint64_t)missing);
            }
        }
    }

    // Check one gate for both halves of a tagged GPR pair. The second
    // half alone faults; neither writeback nor a loaded register may commit.
    if (prctl(55 /* PR_SET_TAGGED_ADDR_CTRL */, 1UL, 0UL, 0UL, 0UL) == 0) {
        const uint64_t tag = 0x4300000000000000ull;
        const uint64_t at = tag | (uint64_t)(base + PAGE);
        for (int i = 0; i < 3000; ++i) {
            // Distinct Q values across a page, including unaligned pairs.
            const uint64_t q = at - 16 + (i & 7);
            pair_at(12, q + 32, PATTERN);
            CHECK(pair_at(11, q, 0) == PATTERN + PATTERN + 1);
            pair_at(14, q - 512, PATTERN);
            CHECK(pair_at(13, q - 512, 0) == PATTERN + PATTERN + 1);
            CHECK(pair_at(15, q - 496, 0) == PATTERN + PATTERN + 2);
            pair_at(9, at + 8, PATTERN);
            CHECK(pair_at(7, at - 8, 0) == PATTERN + PATTERN);
            pair_at(10, at - 4, 0xfffffff1);
            CHECK(pair_at(8, at - 4, 0) == (uint64_t)-30);
            *(uint32_t *)(base + PAGE) = 19;
            CHECK(pair_at(8, at - 4, 0) == 4);
        }
        const uint64_t end = (uint64_t)(base + 2 * PAGE);
        memcpy(base + PAGE, &PATTERN, sizeof PATTERN);
        CHECK(indexed_load(at - 8, 8) == PATTERN);
        expect_indexed_fault((tag | end) - 8, end, SIGSEGV, SEGV_ACCERR);
        expect_pair_fault(13, (tag | end) - 512, SIGSEGV, SEGV_ACCERR, end, 0);
        expect_pair_fault(14, (tag | end) - 512, SIGSEGV, SEGV_ACCERR, end, 0);
        expect_pair_fault(11, (tag | end) - 16, SIGSEGV, SEGV_ACCERR, end, 0);
        expect_pair_fault(12, (tag | end) + 16, SIGSEGV, SEGV_ACCERR, end, 0);
        expect_pair_fault(7, (tag | end) - 8, SIGSEGV, SEGV_ACCERR, end, 0);
        expect_pair_fault(9, (tag | end) + 8, SIGSEGV, SEGV_ACCERR, end, 0);
        // Covered accesses on a tagged base: a narrower load and a store of what was loaded.
        const uint64_t pt = tag | (uint64_t)(base + 256), ro = (uint64_t)base + 3 * PAGE + 64;
        memcpy(base + 256, &PATTERN, sizeof PATTERN);
        CHECK(pair_at(3, pt, 0) == PATTERN + (PATTERN & 0xFF));
        CHECK(pair_at(6, pt, 0) == PATTERN);
        expect_pair_fault(6, tag | ro, SIGSEGV, SEGV_ACCERR, ro, PATTERN);
        enum { NODES = 48 };
        uint64_t *nodes = (uint64_t *)(base + 1024);
        for (int i = 0; i < 3000; ++i) {
            for (int n = 0; n < NODES; ++n)
                nodes[2 * n] = n + 1 < NODES ? tagged(n + 1 + i, &nodes[2 * (n + 1)]) : 0;
            const uint64_t head = tagged(i, &nodes[0]);
            int reversed = reverse_list(head) == tagged(NODES - 1 + i, &nodes[2 * (NODES - 1)]) && nodes[0] == 0;
            for (int n = 1; n < NODES; ++n) reversed &= nodes[2 * n] == tagged(n - 1 + i, &nodes[2 * (n - 1)]);
            CHECK(reversed);
        }
        // The third node is read-only: its load completes, its covered store faults with the loop's state.
        uint64_t *ro_node = (uint64_t *)((uint64_t)base + 3 * PAGE + 128);
        nodes[0] = tagged(1, &nodes[2]);
        nodes[2] = tagged(2, ro_node);
        caught_signo = 0;
        if (sigsetjmp(resume, 1) == 0) {
            reverse_list(tagged(0, &nodes[0]));
            printf("reverse_list: no fault\n");
            failures++;
        } else {
            CHECK(caught_signo == SIGSEGV && caught_code == SEGV_ACCERR && caught_addr == (uint64_t)ro_node);
            CHECK(caught_x8 == tagged(1, &nodes[2]) && caught_x9 == tagged(2, ro_node) && caught_x10 == 0);
            CHECK(nodes[0] == 0 && nodes[2] == tagged(0, &nodes[0]));
        }
        if (closed) {
            const uint64_t m = (uint64_t)missing;
            expect_indexed_fault((tag | m) - 8, m, SIGBUS, BUS_ADRERR);
            expect_pair_fault(13, (tag | m) - 512, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(14, (tag | m) - 512, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(11, (tag | m) - 16, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(12, (tag | m) + 16, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(7, (tag | m) - 8, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(8, (tag | m) - 4, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(9, (tag | m) + 8, SIGBUS, BUS_ADRERR, m, 0);
            expect_pair_fault(10, (tag | m) - 4, SIGBUS, BUS_ADRERR, m, 0);
        }
    }

    for (uint64_t i = 0; i < 64; i++) {
        const uint64_t a = i * 0x9E3779B97F4A7C15ull, b = (i ^ 21) * 0xC2B2AE3D27D4EB4Full, s = i * 77;
        CHECK(csel_under_pressure(a, b, s) == csel_expected(a, b, s));
    }

    if (failures) {
        printf("%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("jit_guard_stubs: %d checks, gate %s: ALL PASS\n", checks, closed ? "closed" : "open only");
    return 0;
}
