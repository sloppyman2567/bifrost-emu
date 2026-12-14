// Each branch tests live state after an arbitrary number of taken backedges.
// x4 is converted from 64 bits to a W-register, x5 depends on it, and the
// first load on the next iteration faults with the preceding NZCV live.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
struct state {
    uint64_t ptr, left, loaded, acc, hash, flags;
};
extern void scan(uint64_t *, uint64_t, struct state *, uint64_t, uint64_t, uint64_t);
extern const char scan_head[], scan_middle[];
asm(".text\n.balign 64\n.global scan,scan_head,scan_middle\n"
    "scan: b scan_head\n"
    ".balign 64\n"
    "scan_head: ldr x3,[x0],#8\n"
    "add w4,w4,w3\n"
    "cmp x3,#1\n"
    "b.lo 3f\n"
    "scan_middle: eor x5,x5,x4,lsl #7\n"
    "tbnz x3,#63,3f\n"
    "subs x1,x1,#1\n"
#ifdef CONTROL
    "b.ne scan_head\n"
#else
    "b.eq 3f\nb scan_head\n"
#endif
    "3: mrs x6,nzcv\n"
    "stp x0,x1,[x2]\n"
    "stp x3,x4,[x2,#16]\n"
    "stp x5,x6,[x2,#32]\n"
    "ret\n");
static sigjmp_buf back;
static volatile struct state got;
static volatile uintptr_t pc, addr;
static void handler(int sig, siginfo_t *si, void *ctx) {
    mcontext_t *m = &((ucontext_t *)ctx)->uc_mcontext;
    pc = m->pc;
    addr = (uintptr_t)si->si_addr;
    got = (struct state){m->regs[0], m->regs[1], m->regs[3], m->regs[4], m->regs[5], m->pstate & 0xf0000000};
    siglongjmp(back, 1);
}
static int check(struct state s, unsigned n, unsigned mode) {
    if (got.ptr == s.ptr && got.left == s.left && got.loaded == s.loaded && got.acc == s.acc && got.hash == s.hash &&
        got.flags == s.flags)
        return 0;
    printf("FAIL n=%u mode=%u ptr delta %ld left %ld/%ld loaded %lx/%lx acc %lx/%lx hash %lx/%lx flags %lx/%lx\n", n,
           mode, (long)(got.ptr - s.ptr), got.left, s.left, got.loaded, s.loaded, got.acc, s.acc, got.hash, s.hash,
           got.flags, s.flags);
    return 1;
}
static int run(uint64_t *end, unsigned n, unsigned mode) {
    uint64_t *p = end - n;
    const uint64_t seed = 0xffffffffffffffefUL, h = 0x9b002224da231fb9UL;
    struct state want = {(uintptr_t)end, n + (mode == 3), 0, seed, h, 0};
    for (unsigned i = 0; i < n; i++) {
        uint64_t v = 2 + i * 3491239717UL;
        if (i + 1 == n && mode == 1)
            v = 0;
        if (i + 1 == n && mode == 2)
            v |= 1UL << 63;
        p[i] = want.loaded = v;
        want.acc = (uint32_t)(want.acc + v);
        if (v == 0) {
            want.flags = 0x80000000;
            break;
        }
        want.hash ^= want.acc << 7;
        if (v >> 63) {
            want.flags = 0xa0000000;
            break;
        }
        want.flags = --want.left ? 0x20000000 : 0x60000000;
    }
    if (!sigsetjmp(back, 1)) {
        scan(p, n + (mode == 3), (struct state *)&got, 0, seed, h);
        if (mode == 3) {
            puts("FAIL missing fault");
            return 1;
        }
    } else if (mode != 3 || pc != (uintptr_t)scan_head || addr != (uintptr_t)end) {
        printf("FAIL fault mode=%u pc delta %ld addr delta %ld\n", mode, (long)(pc - (uintptr_t)scan_head),
               (long)(addr - (uintptr_t)end));
        return 1;
    }
    return check(want, n, mode);
}
#include <pthread.h>
static int pipes[2];
static void *idle(void *arg) {
    char c;
    while (read(pipes[0], &c, 1) < 0) {
    }
    return NULL;
}
int main(int argc, char **argv) {
    pthread_t worker;
    if (argc > 1 && (pipe(pipes) || pthread_create(&worker, NULL, idle, NULL)))
        return 2;
    long size = sysconf(_SC_PAGESIZE);
    char *map = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED || mprotect(map + size, size, PROT_NONE))
        return 2;
    struct sigaction sa = {.sa_flags = SA_SIGINFO, .sa_sigaction = handler};
    if (sigaction(SIGSEGV, &sa, NULL))
        return 2;
    uint64_t *end = (void *)(map + size);
    for (unsigned i = 0; i < 2048; i++)
        if (run(end, 41 + (i & 63), 0))
            return 1;
    for (unsigned n = 1; n <= 256; n++)
        for (unsigned k = 0; k < 4; k++)
            if (run(end, n, k))
                return 1;
    // Indirect entry into mid-loop must not consume any prior pin layout.
    void (*volatile mid)(uint64_t *, uint64_t, struct state *, uint64_t, uint64_t, uint64_t) = (void *)scan_middle;
    for (unsigned i = 0; i < 128; i++) {
        mid(end, 1, (struct state *)&got, 0, i, 73);
        if (check((struct state){(uintptr_t)end, 0, 0, i, 73 ^ (i << 7), 0x60000000}, i, 4))
            return 1;
    }
    if (argc > 1 && (write(pipes[1], "!", 1) != 1 || pthread_join(worker, NULL)))
        return 2;
    puts("PASS 128 indirect entries, 2048 warmups, 768 normal/side exits, 256 precise faults");
}
