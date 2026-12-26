/* The usual target of an indirect branch that only part of the passes reach (BIFROST_REGIONS=1, Carry/HotSide.cpp): the passes that got
 * there vote, not all entries of the block. `often`: 12 of 20 passes reach the BR and 10 of those go to one target, so the loop becomes a
 * region that follows it. `rarely`: 8 of 20 reach it, all with one target, and neither exit before it is taken by most of the passes that
 * get to it. A region would end before the BR, so there is none.
 * `back`: a loop calls two handlers in turn, so its BLR has no usual target, but both return to the loop. Their regions go on there and must
 * end at the branch that closes it, not go on along the long way out. `even`: half of the passes leave a block of two calls at its first
 * branch, so it must not become a region. `out`: two handlers return to a function that returns at once, in a loop of four passes inside a
 * longer one. A region may follow those returns, but not beside a second thread (`out-mt`): returns are host returns there, and following one
 * out of the block puts the CPU's return predictor out of step. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
uint64_t walk(const uint8_t *kinds, uint64_t n);
/* Kinds 0 and 4 leave before the BR; 1 and 2 pick its target. */
__asm__(".text\n.align 4\n.global walk\n.type walk,%function\nwalk:\n"
        " mov x9, x0\n mov x10, x1\n mov x0, #0\n adr x11, 3f\n"
        "1: ldrb w3, [x9], #1\n cbz w3, 2f\n add x0, x0, #1\n tbnz w3, #2, 2f\n add x4, x11, x3, lsl #4\n eor x0, x0, x3\n br x4\n"
        "2: add x0, x0, #7\n subs x10, x10, #1\n b.ne 1b\n ret\n"
        ".align 4\n3: brk #0\n.align 4\n"
        " add x0, x0, #3\n b 4f\n.align 4\n"
        " add x0, x0, x0, lsl #1\n b 4f\n.align 4\n"
        "4: subs x10, x10, #1\n b.ne 1b\n ret\n");
uint64_t spin(uint64_t n);
__asm__(".text\n.align 4\n.global spin\n.type spin,%function\nspin:\n"
        " mov x10, x0\n mov x0, #0\n mov x12, x30\n adr x11, 3f\n"
        "1: and x4, x10, #1\n add x4, x11, x4, lsl #4\n blr x4\n add x0, x0, #1\n subs x10, x10, #1\n b.ne 1b\n"
        ".rept 60\n add x0, x0, #1\n.endr\n mov x30, x12\n ret\n"
        ".align 4\n3: add x0, x0, #3\n ret\n.align 4\n eor x0, x0, x10\n ret\n");
uint64_t split(const uint8_t *kinds, uint64_t n);
/* The callee has three callers, so its RET has no usual target either. */
__asm__(".text\n.align 4\n.global split\n.type split,%function\nsplit:\n"
        " mov x9, x0\n mov x10, x1\n mov x0, #0\n mov x12, x30\n"
        "1: ldrb w3, [x9], #1\n tbnz w3, #0, 2f\n bl 5f\n bl 6f\n b 4f\n"
        "2: tbnz w3, #1, 3f\n bl 6f\n add x0, x0, #1\n b 4f\n"
        "3: bl 6f\n add x0, x0, #2\n"
        "4: subs x10, x10, #1\n b.ne 1b\n mov x30, x12\n ret\n"
        "5: add x0, x0, x3\n ret\n"
        "6: add x0, x0, x0, lsl #1\n eor x0, x0, x3\n ret\n");
uint64_t visit(uint64_t n);
__asm__(".text\n.align 4\n.global visit\n.type visit,%function\nvisit:\n"
        " mov x10, x0\n mov x0, #0\n mov x12, x30\n adr x11, 7f\n"
        "1: mov x9, #4\n"
        "2: bl 5f\n subs x9, x9, #1\n b.ne 2b\n subs x10, x10, #1\n b.ne 1b\n mov x30, x12\n ret\n"
        "5: mov x13, x30\n and x4, x9, #1\n add x4, x11, x4, lsl #4\n blr x4\n add x0, x0, #1\n mov x30, x13\n ret\n"
        ".align 4\n7: add x0, x0, #3\n ret\n.align 4\n eor x0, x0, x10\n ret\n");
static uint64_t visit_model(uint64_t n) {
    uint64_t x = 0;
    for (uint64_t i = n; i; --i)
        for (unsigned k = 4; k; --k) x = (k & 1 ? x ^ i : x + 3) + 1;
    return x;
}
static void *idle(void *arg) {
    for (;;) pause();
    return arg;
}
static uint64_t spin_model(uint64_t n) {
    uint64_t x = 0;
    for (uint64_t i = n; i; --i) x = (i & 1 ? x ^ i : x + 3) + 1;
    return x + 60;
}
static uint64_t split_model(const uint8_t *kinds, uint64_t n) {
    uint64_t x = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t k = kinds[i];
        if (!(k & 1)) x += k;
        x = x * 3 ^ k;
        if (k & 1) x += k & 2 ? 2 : 1;
    }
    return x;
}
static uint64_t model(const uint8_t *kinds, uint64_t n) {
    uint64_t x = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t k = kinds[i];
        if (!k) { x += 7; continue; }
        ++x;
        if (k == 4) { x += 7; continue; }
        x ^= k;
        x = k == 1 ? x + 3 : x * 3;
    }
    return x;
}
int main(int argc, char **argv) {
    static const uint8_t often[20] = {1, 0, 1, 1, 0, 2, 0, 1, 1, 0, 1, 0, 1, 1, 0, 2, 0, 1, 0, 1};
    static const uint8_t rarely[20] = {0, 4, 1, 0, 1, 4, 1, 0, 1, 0, 4, 1, 0, 1, 4, 0, 1, 4, 0, 1};
    static uint8_t kinds[20000];
    const char *mode = argc > 1 ? argv[1] : "often";
    const uint8_t *pattern = !strcmp(mode, "rarely") ? rarely : often;
    const int back = !strcmp(mode, "back"), even = !strcmp(mode, "even"), out = !strncmp(mode, "out", 3);
    pthread_t thread;
    if (!strcmp(mode, "out-mt") && pthread_create(&thread, 0, idle, 0)) return 2;
    for (unsigned i = 0; i < sizeof kinds; ++i) kinds[i] = even ? i & 3 : pattern[i % 20];
    int bad = 0;
    for (int i = 0; i < 20; ++i)
        bad |= back ? spin(sizeof kinds) != spin_model(sizeof kinds)
             : out ? visit(sizeof kinds) != visit_model(sizeof kinds)
             : even ? split(kinds, sizeof kinds) != split_model(kinds, sizeof kinds)
                    : walk(kinds, sizeof kinds) != model(kinds, sizeof kinds);
    puts(bad ? "region vote: FAIL" : "region vote: ALL PASS");
    return bad;
}
