/* Registers a path sets to constants and overwrites later: a fault in between must show the constants. Two calls, so x30 is one of them. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
void path(uint64_t *data, uint64_t *out); extern char path_a[], path_b[], leaf_load[], leaf2_load[];
__asm__(".text\n.align 4\n.global path\npath:\n stp x29,x30,[sp,#-16]!\n mov x9,x0\n mov x12,x1\n mov x8,#5\n mov x10,#-7\n movz x11,#0x1234,lsl #48\n movk x11,#0x5678,lsl #16\n movk x11,#9\n"
 " bl leaf\n.global path_a\npath_a:\n mov x8,#6\n mov x10,#77\n movz x11,#0x4321,lsl #32\n movk x11,#0x9abc\n bl leaf2\n.global path_b\npath_b:\n mov x8,#0\n mov x10,#1\n mov x11,#2\n str x13,[x12]\n str x14,[x12,#8]\n ldp x29,x30,[sp],#16\n ret\n"
 "leaf:\n cmp x9,#0\n.global leaf_load\nleaf_load:\n ldr x13,[x9]\n mov x8,#50\n ret\nleaf2:\n cmp x8,#6\n.global leaf2_load\nleaf2_load:\n ldr x14,[x9,#8]\n mov x10,#51\n ret\n");
static volatile int faults, bad;
static void handler(int s, siginfo_t *i, void *u) {
    (void)s; (void)i; mcontext_t *m = &((ucontext_t *)u)->uc_mcontext; const uint64_t *x = (const uint64_t *)m->regs; ++faults;
    if (m->pc == (uint64_t)leaf_load) bad |= x[8] != 5 || x[10] != (uint64_t)-7 || x[11] != 0x1234000056780009ull || x[30] != (uint64_t)path_a;
    else if (m->pc == (uint64_t)leaf2_load) bad |= x[8] != 6 || x[10] != 77 || x[11] != 0x432100009abcull || x[30] != (uint64_t)path_b || !(m->pstate >> 30 & 1);
    else bad |= 2;
    if (bad == 1) { printf("pc %llx x8 %llx x10 %llx x11 %llx x30 %llx nzcv %llx\n", (unsigned long long)m->pc, (unsigned long long)x[8], (unsigned long long)x[10], (unsigned long long)x[11], (unsigned long long)x[30], (unsigned long long)m->pstate); bad = 5; }
    m->regs[m->pc == (uint64_t)leaf_load ? 13 : 14] = 99; m->pc += 4;
}
static void *idle(void *a) { for (;;) pause(); return a; }
int main(int argc, char **argv) {
    (void)argv; pthread_t t; if (argc < 2) { pthread_create(&t, 0, idle, 0); usleep(20000); }
    struct sigaction a = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO}; sigaction(SIGSEGV, &a, 0); sigaction(SIGBUS, &a, 0);
    long pg = sysconf(_SC_PAGESIZE); char *m = mmap(0, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); mprotect(m + pg, pg, PROT_NONE);
    uint64_t *ok = (uint64_t *)m, *none = (uint64_t *)(m + pg), *half = (uint64_t *)(m + pg - 8), out[2]; ok[0] = 3; ok[1] = 4; half[0] = 3;
    for (int i = 0; i < 60000; ++i) {
        uint64_t *d = i % 1000 == 999 ? none : i % 1000 == 499 ? half : ok; path(d, out);
        if (out[0] != (d == none ? 99 : 3) || out[1] != (d == ok ? 4 : 99)) bad |= 8;
    }
    printf("faults %d, %s\n", faults, bad || faults != 180 ? "FAIL" : "late registers: ALL PASS"); return bad != 0;
}
