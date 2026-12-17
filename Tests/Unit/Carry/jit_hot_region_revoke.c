// An unrelated code page is rewritten repeatedly while an MT loop lives.
// Each round must publish the new function result. A revoked loop may leave
// on any backedge; all recurrence values and its carried flags must survive.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
static _Atomic unsigned done, ready;
struct state {
    uint64_t n, sum, cs, flags;
};
extern void spin(_Atomic unsigned *, struct state *, unsigned, _Atomic unsigned *);
asm(".text\n.balign 64\n.global spin,spin_head\n"
    "spin: mov x8,x3\n mov x4,#0\n mov x5,#0\n mov x6,#0\n cmp x4,#0\n b spin_head\n"
    ".balign 64\n"
    "spin_head: ldr w3,[x0]\n cbnz w3,1f\n"
    "csel x7,x2,xzr,cs\n add x6,x6,x7\n"
    "add x4,x4,#1\n str w4,[x8]\n add x5,x5,x4\n cmp x4,#1\n b spin_head\n"
    "1: mrs x7,nzcv\n stp x4,x5,[x1]\n stp x6,x7,[x1,#16]\n ret\n");
static void *writer(void *unused) {
    long s = sysconf(_SC_PAGESIZE);
    uint32_t *p = mmap(NULL, s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        abort();
    while (atomic_load(&ready) < 4096)
        sched_yield();
    for (unsigned k = 1; k <= 64; k++) {
        if (mprotect(p, s, PROT_READ | PROT_WRITE))
            abort();
        p[0] = 0x52800000 | (k << 5);
        p[1] = 0xd65f03c0;
        __builtin___clear_cache((char *)p, (char *)(p + 2));
        if (mprotect(p, s, PROT_READ | PROT_EXEC))
            abort();
        unsigned (*volatile fn)(void) = (void *)p;
        if (fn() != k)
            abort();
        usleep(100);
    }
    atomic_store(&done, 1);
    return NULL;
}
int main(void) {
    pthread_t t;
    struct state out;
    if (pthread_create(&t, NULL, writer, NULL))
        return 2;
    spin(&done, &out, 17, &ready);
    if (pthread_join(t, NULL))
        return 2;
    if (out.n < 2048 || out.sum != out.n * (out.n + 1) / 2 || out.cs != out.n * 17 || out.flags != 0x20000000) {
        printf("FAIL n=%lu sum=%lu cs=%lu flags=%lx\n", out.n, out.sum, out.cs, out.flags);
        return 1;
    }
    printf("PASS 64 remaps, %lu iterations\n", out.n);
}
