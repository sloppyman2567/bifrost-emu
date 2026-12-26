/* The usual target of an indirect branch that only part of the passes reach (BIFROST_REGIONS=1, Carry/HotSide.cpp): the passes that got
 * there vote, not all entries of the block. `often`: 12 of 20 passes reach the BR and 10 of those go to one target, so the loop becomes a
 * region that follows it. `rarely`: 8 of 20 reach it, all with one target, and neither exit before it is taken by most of the passes that
 * get to it. A region would end before the BR, so there is none. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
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
    const uint8_t *pattern = argc > 1 && !strcmp(argv[1], "rarely") ? rarely : often;
    for (unsigned i = 0; i < sizeof kinds; ++i) kinds[i] = pattern[i % 20];
    int bad = 0;
    for (int i = 0; i < 20; ++i) bad |= walk(kinds, sizeof kinds) != model(kinds, sizeof kinds);
    puts(bad ? "region vote: FAIL" : "region vote: ALL PASS");
    return bad;
}
