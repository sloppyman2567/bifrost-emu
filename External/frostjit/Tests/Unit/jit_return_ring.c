/* Returns that leave the call order, and calls whose code changes under them. The JIT pairs guest calls with host
 * calls (ReturnRing.cpp): a RET must reach the address in its register whatever the pairs say.
 * "single" keeps to one thread, for differential replay. */
#include <pthread.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int failures;
static void check(int ok, const char *what) {
    if (ok) return;
    printf("FAIL %s\n", what);
    __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
}
/* Deeper than the 255 pairs a ring holds; the oldest returns have lost theirs. */
__attribute__((noinline)) static uint64_t depth_sum(uint64_t n) {
    if (!n) return 0;
    uint64_t rest = depth_sum(n - 1);
    __asm__ volatile("" : "+r"(rest));
    return rest + n;
}
static jmp_buf escape;
__attribute__((noinline)) static uint64_t dive(uint64_t n) {
    if (!n) longjmp(escape, 1);
    uint64_t rest = dive(n - 1);
    __asm__ volatile("" : "+r"(rest));
    return rest + 1;
}
/* x0 += 1 for the expected way back and += 100 or 1000 for a wrong one. */
uint64_t skipped_return(uint64_t), other_register(uint64_t), tail_called(uint64_t), pushed_twice(uint64_t);
void switch_stack(uint64_t *save, uint64_t load);
void start_stack(void);
__asm__(".text\n.align 4\n"
        /* The callee returns past the instruction behind its call. */
        ".global skipped_return\n.type skipped_return,%function\nskipped_return:\n"
        " mov x9, x30\n bl 1f\n add x0, x0, #100\n add x0, x0, #1\n ret x9\n"
        "1: add x30, x30, #4\n ret\n"
        /* A RET through another register, and a BR as a return. */
        ".global other_register\n.type other_register,%function\nother_register:\n"
        " mov x9, x30\n bl 2f\n bl 3f\n add x0, x0, #1\n ret x9\n"
        "2: mov x10, x30\n mov x30, #0\n ret x10\n"
        "3: br x30\n"
        /* The outer callee's frame is gone when the inner one returns. */
        ".global tail_called\n.type tail_called,%function\ntail_called:\n"
        " mov x9, x30\n bl 4f\n add x0, x0, #1\n ret x9\n"
        "4: b 5f\n brk #0\n5: ret\n"
        /* One call returns twice: the second time without a pair. */
        ".global pushed_twice\n.type pushed_twice,%function\npushed_twice:\n"
        " mov x9, x30\n mov x11, #0\n bl 6f\n"
        " add x0, x0, #1\n add x11, x11, #1\n cmp x11, #2\n b.ne 7f\n ret x9\n"
        "6: mov x10, x30\n ret\n"
        "7: mov x30, x10\n ret\n"
        /* Coroutines: every switch returns on the other stack. */
        ".global switch_stack\n.type switch_stack,%function\nswitch_stack:\n"
        " stp x29, x30, [sp, #-96]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
        " stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n mov x9, sp\n str x9, [x0]\n mov sp, x1\n"
        " ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n"
        " ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp x29, x30, [sp], #96\n ret\n"
        ".global start_stack\n.type start_stack,%function\nstart_stack:\n mov x0, x19\n blr x20\n brk #0\n");

struct coroutine {
    uint64_t mine, main, sum;
};
__attribute__((noinline)) static void yield_deep(struct coroutine *c, unsigned depth) {
    if (depth) yield_deep(c, depth - 1);
    else switch_stack(&c->mine, c->main);
    __asm__ volatile("" ::: "memory");
}
static void coroutine_body(struct coroutine *c) {
    for (uint64_t i = 1;; ++i) {
        c->sum += i;
        yield_deep(c, i % 7);
    }
}
__attribute__((noinline)) static void resume_deep(struct coroutine *c, unsigned depth) {
    if (depth) resume_deep(c, depth - 1);
    else switch_stack(&c->main, c->mine);
    __asm__ volatile("" ::: "memory");
}
static void coroutines(void) {
    enum { kStack = 65536, kRounds = 3000 };
    static __thread struct coroutine two[2];
    char *stack = malloc(2 * kStack);
    for (int i = 0; i < 2; ++i) {
        uint64_t *frame = (uint64_t *)(((uintptr_t)stack + (i + 1) * kStack - 4096) & ~15ull);
        memset(frame, 0, 96);
        frame[1] = (uint64_t)(uintptr_t)start_stack;
        frame[2] = (uint64_t)(uintptr_t)&two[i];
        frame[3] = (uint64_t)(uintptr_t)coroutine_body;
        two[i].mine = (uint64_t)(uintptr_t)frame;
        two[i].sum = 0;
    }
    for (unsigned r = 0; r < 2 * kRounds; ++r) resume_deep(&two[r & 1], r % 5);
    for (int i = 0; i < 2; ++i) check(two[i].sum == (uint64_t)kRounds * (kRounds + 1) / 2, "coroutine sum");
    free(stack);
}
static void put(uint32_t *at, uint32_t word) {
    __atomic_store_n(at, word, __ATOMIC_RELAXED);
    __builtin___clear_cache((char *)at, (char *)(at + 1));
}
static uint32_t *code_page(void) { /* above 2 GiB, as a library: a return address does not fit an immediate */
    void *p = mmap((void *)0x5500000000, 8192, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) exit(2);
    return p;
}
/* The callee rewrites the instruction it is about to return to. */
static void __attribute__((noinline)) rewrite_return(uint32_t *add, uint64_t n) { put(add, 0x91000000u | (uint32_t)(n & 4095) << 10); }
static void __attribute__((noinline)) leave_return(uint32_t *add, uint64_t n) { __asm__ volatile("" : : "r"(add), "r"(n) : "memory"); }
static void rewritten_return(void) {
    static const uint32_t caller[] = {
        0xa9be7bfd, 0xf9000bf3, 0xaa1f03f3, 0xd63f0040, /* stp x29,x30,[sp,#-32]!; str x19,[sp,#16]; mov x19,xzr; blr x2 */
        0xaa1303e0, 0x91000000,                         /* mov x0,x19; add x0,x0,#N */
        0xf9400bf3, 0xa8c27bfd, 0xd65f03c0,             /* ldr x19,[sp,#16]; ldp x29,x30,[sp],#32; ret */
    };
    uint32_t *page = code_page();
    memcpy(page, caller, sizeof caller);
    __builtin___clear_cache((char *)page, (char *)page + sizeof caller);
    uint64_t (*call)(uint32_t *, uint64_t, void (*)(uint32_t *, uint64_t)) = (void *)page;
    int bad = 0;
    for (uint64_t i = 0; i < 400; ++i) bad |= call(page + 5, i, rewrite_return) != i;
    /* Long enough between two rewrites for the caller to be translated again. */
    for (uint64_t i = 0; i < 20000; ++i) bad |= call(page + 5, i / 5000, i % 5000 ? leave_return : rewrite_return) != i / 5000;
    check(!bad, "rewritten return point");
    munmap(page, 8192);
}
static void returns(unsigned rounds) {
    uint64_t x = 0;
    for (unsigned r = 0; r < rounds; ++r) {
        x = skipped_return(x);
        x = other_register(x);
        x = tail_called(x);
        x = pushed_twice(x);
    }
    check(x == 5ull * rounds, "changed return addresses");
    int bad = 0;
    for (unsigned r = 0; r < rounds / 100; ++r) {
        const uint64_t n = 250 + r % 600;
        bad |= depth_sum(n) != n * (n + 1) / 2;
    }
    check(!bad, "deep recursion");
}
static void escapes(void) {
    static volatile unsigned count;
    for (count = 0; count < 2000; ++count)
        if (!setjmp(escape)) dive(count % 300);
    check(depth_sum(300) == 45150, "calls after longjmp");
}
/* A function that calls through a pointer, restores x30 and goes on for longer than one translation. */
static void long_after_call(void) {
    uint32_t *page = code_page(), *code = page + 64, *at = code; /* not where rewritten_return ran */
    *at++ = 0xa9bf7bfd; *at++ = 0xd63f0020; *at++ = 0xa8c17bfd;   /* stp x29,x30,[sp,#-16]!; blr x1; ldp x29,x30,[sp],#16 */
    for (int i = 0; i < 600; ++i) *at++ = 0x91000400;             /* add x0,x0,#1 */
    *at++ = 0xd65f03c0;                                           /* ret */
    uint32_t *callee = at;
    *at++ = 0x91000400; *at++ = 0xd65f03c0;                       /* add x0,x0,#1; ret */
    __builtin___clear_cache((char *)code, (char *)at);
    uint64_t (*call)(uint64_t, void *) = (void *)code;
    int bad = 0;
    for (uint64_t i = 0; i < 20000; ++i) bad |= call(i, callee) != i + 601;
    check(!bad, "long function after a call");
    munmap(page, 8192);
}
/* One thread changes a function's result while the others call it. */
static uint32_t *shared_function;
static uint64_t published;
static int stop;
static void *caller_thread(void *arg) {
    (void)arg;
    uint64_t (*f)(void) = (void *)shared_function;
    int bad = 0;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        const uint64_t before = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
        __asm__ volatile("isb");
        for (int i = 0; i < 50; ++i) {
            const uint64_t got = f(), after = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
            bad |= got < before || got > after + 1;
        }
    }
    check(!bad, "function rewritten by another thread");
    returns(2000);
    coroutines();
    return NULL;
}
static void threads(void) {
    pthread_t t[4];
    shared_function = code_page();
    shared_function[1] = 0xd65f03c0;
    put(shared_function, 0xd2800000);
    __builtin___clear_cache((char *)shared_function, (char *)shared_function + 8);
    for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, caller_thread, NULL);
    for (uint64_t n = 1; n <= 3000; ++n) {
        put(shared_function, 0xd2800000u | (uint32_t)n << 5); /* mov x0,#n */
        __atomic_store_n(&published, n, __ATOMIC_RELEASE);
        if (n % 64 == 0) depth_sum(200);
    }
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 4; ++i) pthread_join(t[i], NULL);
}
int main(int argc, char **argv) {
    const int single = argc > 1 && !strcmp(argv[1], "single");
    if (!single) threads(); /* first, so that everything after it runs as multithreaded code */
    returns(single ? 200 : 20000);
    if (!single) escapes();
    coroutines();
    if (!single) rewritten_return();
    if (!single) long_after_call();
    if (failures) return 1;
    puts("jit_return_ring: ALL PASS");
    return 0;
}
