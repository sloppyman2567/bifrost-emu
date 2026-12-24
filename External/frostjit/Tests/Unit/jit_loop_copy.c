// Short integer loops of multithreaded code, whose body the JIT translates twice in a row once they ran long (BlockFormer::copy_loop_body).
// Each thread first runs every loop for many passes. Then every loop ends after 1 to 9 passes, by its own count or by a fault, so it ends in the first copy and in the second. Registers and NZCV must be
// those of the passes that finished: for a fault, the flags of the pass before it, or the incoming ones in the first pass. QEMU is an oracle.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>

enum { N = 1u << 31, Z = 1u << 30, C = 1u << 29, V = 1u << 28, IN = N | V };  // IN: what every loop starts with
typedef struct { uint64_t x0, x1, x2, x4, x5, nzcv; } state;
// Runs a loop on s with x3 as its key. A fault returns through the handler with the state it saw.
extern void find(state *s, uint64_t key), list(state *s, uint64_t key), pairs(state *s, uint64_t key), fill(state *s, uint64_t key),
    bytes(state *s, uint64_t key);
#define LOOP(name, body)                                                                                                             \
    __asm__(".text\n.globl " #name "\n.type " #name ",%function\n" #name ":\n mov x9,x0\n mov x3,x1\n mov w10,#0x90000000\n msr nzcv,x10\n" \
            " ldp x0,x1,[x9]\n ldp x2,x4,[x9,#16]\n ldr x5,[x9,#32]\n b 1f\n .p2align 4\n" body                                      \
            "2: mrs x10,nzcv\n stp x0,x1,[x9]\n stp x2,x4,[x9,#16]\n stp x5,x10,[x9,#32]\n ret\n.size " #name ",.-" #name "\n")
LOOP(find, "1: ldr w4,[x1]\n cmp w4,w3\n b.eq 2f\n add x0,x0,#1\n add x1,x1,#8\n cmp x2,x0\n b.ne 1b\n");
LOOP(list, "1: ldr x1,[x1]\n add x0,x0,#1\n cbnz x1,1b\n");
LOOP(pairs, "1: ldp x4,x5,[x1],#16\n add x0,x0,x4\n subs x2,x2,#1\n eor x0,x0,x5\n b.hi 1b\n");
LOOP(fill, "1: str x2,[x1],#8\n subs x2,x2,#1\n b.pl 1b\n");
LOOP(bytes, "1: ldrb w4,[x1],#1\n adds w0,w0,w4\n tbz w4,#7,1b\n");

static __thread state *running;
static __thread int faulted;
static void handler(int number, siginfo_t *info, void *context) {
    (void)number; (void)info;
    ucontext_t *uc = context;
    const uint64_t *x = (const uint64_t *)uc->uc_mcontext.regs;
    *running = (state){x[0], x[1], x[2], x[4], x[5], uc->uc_mcontext.pstate & 0xf0000000u};
    faulted = 1;
    uc->uc_mcontext.pc = x[30];
}
static uint32_t flags_sub(uint64_t a, uint64_t b) {
    const uint64_t r = a - b;
    return (r >> 63 ? N : 0) | (r ? 0 : Z) | (a >= b ? C : 0) | (((a ^ b) & (a ^ r)) >> 63 ? V : 0);
}
static uint32_t flags_add32(uint32_t a, uint32_t b) {
    const uint32_t r = a + b;
    return (r >> 31 ? N : 0) | (r ? 0 : Z) | (r < a ? C : 0) | ((~(a ^ b) & (a ^ r)) >> 31 ? V : 0);
}

// Runs of 1,000 passes, each loop for 10 ms: the preemption ticks (1 ms) find it running, and it is then seen to run long.
static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void run_long(void) {
    enum { PASSES = 1000 };
    static __thread uint64_t words[2 * PASSES + 1];
    static void (*const loops[])(state *, uint64_t) = {find, pairs, fill, list, bytes};
    for (int kind = 0; kind < 5; ++kind)
        for (const int64_t until = now_ms() + 10; now_ms() < until;) {
            memset(words, 0, sizeof words);  // fill writes to them
            if (kind == 3) for (int i = 0; i + 1 < PASSES; ++i) words[i] = (uint64_t)&words[i + 1];
            if (kind == 4) ((uint8_t *)words)[PASSES - 1] = 0x80;
            for (int run = 0; run < 50; ++run) {
                state s = {.x1 = (uint64_t)words, .x2 = kind == 2 ? PASSES - 1 : PASSES};
                loops[kind](&s, 5);
            }
        }
}

typedef struct { int bad; } result;
static void *check(void *argument) {
    result *out = argument;
    char *page = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(page + 4096, 4096, PROT_NONE);
    char alternate[16384];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
    sigaltstack(&stack, 0);
    run_long();
    for (int round = 0; round < 400; ++round)
        for (int kind = 0; kind < 5; ++kind)
            for (int passes = 1; passes <= 9; ++passes)
                for (int fault = 0; fault < (kind == 0 ? 3 : 2); ++fault) {  // find also ends at its key (2)
                    static const int width[] = {8, 0, 16, 8, 1};
                    const int done = passes - 1;  // the passes that finish before a fault, or before the key
                    uint64_t *const words = (uint64_t *)(page + 4096) - 32;
                    char *at = page + 4096 - (fault == 1 ? done : 16) * width[kind];
                    state s = {.x0 = 0, .x1 = (uint64_t)at, .x2 = 0, .x4 = 77, .x5 = 88}, want = s;
                    want.nzcv = IN;
                    uint64_t key = 5;
                    if (kind == 0) {
                        uint32_t *a = (uint32_t *)at;
                        const int count = fault == 1 ? done : 16;
                        for (int i = 0; i < count; ++i) a[2 * i] = 100 + i;
                        if (fault == 2) key = 100 + done;
                        want.x2 = s.x2 = fault ? 1000 : passes;
                        const int finished = fault ? done : passes;
                        want.x0 = finished; want.x1 += 8 * finished;
                        if (finished) want.x4 = 100 + finished - 1, want.nzcv = flags_sub(s.x2, finished);
                        if (fault == 2) want.x4 = key, want.nzcv = Z | C;
                    } else if (kind == 1) {
                        for (int i = 0; i < passes; ++i) words[i] = (uint64_t)&words[i + 1];
                        words[passes - 1] = fault ? (uint64_t)page + 4096 + 64 : 0;
                        want.x1 = words[passes - 1]; s.x1 = (uint64_t)words; want.x0 = passes;
                    } else if (kind == 2) {
                        uint64_t *a = (uint64_t *)at;
                        const int finished = fault ? done : passes;
                        for (int i = 0; i < finished; ++i) {
                            a[2 * i] = 3 * i + 1; a[2 * i + 1] = i << 4;
                            want.x4 = a[2 * i]; want.x5 = a[2 * i + 1]; want.x0 = (want.x0 + want.x4) ^ want.x5;
                        }
                        s.x2 = fault ? 1000 : passes;
                        want.x2 = s.x2 - finished; want.x1 += 16 * finished;
                        if (finished) want.nzcv = flags_sub(want.x2 + 1, 1);
                    } else if (kind == 3) {
                        const int finished = fault ? done : passes;
                        s.x2 = fault ? 1000 : passes - 1;
                        want.x2 = s.x2 - finished; want.x1 += 8 * finished;
                        if (finished) want.nzcv = flags_sub(want.x2 + 1, 1);
                    } else {
                        const int finished = fault ? done : passes;
                        uint32_t sum = s.x0 = 0xffffff00u;
                        for (int i = 0; i < finished; ++i) {
                            const uint8_t byte = !fault && i == passes - 1 ? 0x80 : 0x31 + i;
                            at[i] = byte;
                            want.nzcv = flags_add32(sum, byte); sum += byte; want.x4 = byte;
                        }
                        want.x0 = finished ? sum : s.x0; want.x1 += finished;
                    }
                    running = &s; faulted = 0;
                    static void (*const loops[])(state *, uint64_t) = {find, list, pairs, fill, bytes};
                    loops[kind](&s, key);
                    if (faulted != (fault == 1) || memcmp(&s, &want, sizeof s)) {
                        if (out->bad++ < 4)
                            printf("FAIL loop %d, %d passes, end %d: x0 %llx/%llx x1 %llx/%llx x2 %llx/%llx x4 %llx/%llx x5 %llx/%llx nzcv %llx/%llx\n",
                                   kind, passes, fault, (long long)s.x0, (long long)want.x0, (long long)s.x1, (long long)want.x1, (long long)s.x2,
                                   (long long)want.x2, (long long)s.x4, (long long)want.x4, (long long)s.x5, (long long)want.x5,
                                   (long long)s.nzcv >> 28, (long long)want.nzcv >> 28);
                    }
                }
    return 0;
}
int main(void) {
    const struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaction(SIGSEGV, &action, 0);
    pthread_t threads[4];
    result results[4] = {{0}};
    for (int i = 0; i < 4; ++i) pthread_create(&threads[i], 0, check, &results[i]);
    int bad = 0;
    for (int i = 0; i < 4; ++i) { pthread_join(threads[i], 0); bad += results[i].bad; }
    if (bad) { printf("jit_loop_copy: %d FAILED\n", bad); return 1; }
    puts("jit_loop_copy: ALL PASS");
    return 0;
}
