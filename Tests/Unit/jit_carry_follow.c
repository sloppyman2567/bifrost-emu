// Carry follows the hot side of a mid-block exit (BIFROST_CARRY, Source/FrostJIT/Carry/HotSide.cpp). A block that Carry formed an exit in
// profiles its first entries, and a forward branch taken more often than not is flipped on the next translation: the block goes on at the
// branch's target and leaves on the fall-through side. Each loop below has a forward cbnz, tbnz or b.ne whose direction comes from a
// pattern array, and runs over patterns that are taken always, never, only for bit 1, alternating and mostly, in phases, so a branch is
// flipped and flipped back, and every result is checked against C. The same loops then run on four threads, which trip the profile at once.
//
// `loop` and `loop-mt` run only close_loop and close_mid. close_loop is a loop that closes only through a followed b.ne, so its back edge
// skips the block's entry, and most of its runs end on the other side of that branch. close_mid enters the same code past its head, so a
// second block holds the branch and was compiled before it was flipped. The profile must count the loop's passes, not its entries, and a trip must set the shared
// decision, not toggle it: either mistake flips the branch back and breaks the loop, which the test script sees as a second flip.
//
// `jump` and `jump-mt` run only jump_back, whose entry jumps back to code placed before it: a call, then a forward cbnz that is taken
// most of the time. The jump is followed (its tail ends at the call). With BIFROST_NO_CHAIN_SKIP=1 the block also goes on past the
// call, so the cbnz's exit lies below the block's start, and its profile must still trip and flip the branch.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// x0 = pattern, x1 = n, x2 = seed.
extern uint64_t bias_cbnz(const uint64_t *, uint64_t n, uint64_t seed);
extern uint64_t bias_tbnz(const uint64_t *, uint64_t n, uint64_t seed);
extern uint64_t bias_cond(const uint64_t *, uint64_t n, uint64_t seed);
// A flag set before the branch and read on both sides of it.
extern uint64_t bias_flags(const uint64_t *, uint64_t n, uint64_t seed);
// A call before the branch and one at its target: the flipped block reaches the two-call limit at the target's call.
extern uint64_t bias_calls(const uint64_t *, uint64_t n, uint64_t seed);
// x0 points one character before a string: count its leading digits, + 1000 when they end at 'e' or 'E', + 2000 at ',' or NUL, + 1 at
// anything else.
// close_mid starts at the second character test, so it does not check the first character for NUL.
extern uint64_t close_loop(const char *before);
extern uint64_t close_mid(const char *before);
// x0 = value, x1 = seed: the bias_cbnz body once, reached through a backward jump.
extern uint64_t jump_back(uint64_t v, uint64_t seed);

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); __atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED); } } while (0)

static uint64_t model(const uint64_t *p, uint64_t n, uint64_t seed, int kind) {
    uint64_t x4 = seed, x5 = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t v = p[i];
        const int taken = kind == 1 ? (v & 1) : v != 0;
        if (!taken) { x4 += 13; x5 ^= x4; }
        x4 += v;
        x5 += x4 << 1;
    }
    return x4 ^ x5;
}
static uint64_t model_flags(const uint64_t *p, uint64_t n, uint64_t seed) {
    uint64_t x4 = seed, x5 = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t v = p[i];
        x5 += (v < 3);                       // cset lo after cmp v, #3 (both sides read the flags)
        if (v == 0) x4 += 5; else x4 += v * 3;
        x5 += (v >= 3);
    }
    return x4 ^ x5;
}

static uint64_t model_calls(const uint64_t *p, uint64_t n, uint64_t seed) {
    uint64_t x4 = seed, x5 = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t v = p[i];
        x4 += 7;
        if (v == 0) { x4 += 13; x5 ^= x4; }
        x5 += x4;
        x4 += v;
        x5 += x4 << 1;
    }
    return x4 ^ x5;
}

static uint64_t model_close(const char *before, int mid) {
    uint64_t n = 0;
    for (const unsigned char *c = (const unsigned char *)before + 1;; ++c) {
        if ((*c == 0 && !(mid && c == (const unsigned char *)before + 1)) || *c == ',') return n + 2000;
        if ((*c & 0xdf) == 'E') return n + 1000;
        if ((unsigned char)(*c - '0') > 9) return n + 1;  // the asm counts the character before it tests it
        ++n;
    }
}
// Mostly digit runs ending at 'e', a few at ',' or another character; each starts with a pad character the pre-index skips.
static const char *const close_strings[8] = {" 1234567e", " 98765e", " 31415926e", " 2718,", " 1234567e", " 4242x", " 600613e", " 7e"};
static uint64_t close_expect[8][2];
static uint64_t close_calls(uint64_t (*fn)(const char *), int mid, unsigned calls) {
    uint64_t bad = 0;  // no branch on the result: the driver loop must not add flips of its own
    for (unsigned i = 0; i < calls; ++i) bad |= fn(close_strings[i & 7]) ^ close_expect[i & 7][mid];
    return bad;
}
static int idle_pipe[2];
static void *idle(void *arg) { (void)arg; char c; while (read(idle_pipe[0], &c, 1) < 0) {} return NULL; }
static int run_close(int threaded) {
    pthread_t helper;
    if (threaded) {  // a second thread from the start: every block is compiled as multithreaded code
        if (pipe(idle_pipe) != 0 || pthread_create(&helper, NULL, idle, NULL) != 0) { puts("jit_carry_follow loop: no thread"); return 1; }
    }
    for (int k = 0; k < 8; ++k) {
        close_expect[k][0] = model_close(close_strings[k], 0);
        close_expect[k][1] = model_close(close_strings[k], 1);
    }
    uint64_t bad = close_calls(close_loop, 0, 1);  // the head first: a block start past it would cut its translation there
    bad |= close_calls(close_mid, 1, 1);           // the block past the head is compiled before the branch is flipped
    bad |= close_calls(close_loop, 0, 3000);       // the head flips the branch and becomes a loop, whose profile then trips
    bad |= close_calls(close_mid, 1, 1500);        // the stale block past the head trips, asking for the flip already made
    bad |= close_calls(close_loop, 0, 3000);
    if (threaded) { if (write(idle_pipe[1], "x", 1) != 1) bad = 1; pthread_join(helper, NULL); }
    if (bad) { puts("jit_carry_follow loop: FAIL"); return 1; }
    puts("jit_carry_follow loop: PASS");
    return 0;
}

static uint64_t model_jump(uint64_t v, uint64_t seed) {
    uint64_t x4 = seed, x5 = 0;
    if (v == 0) { x4 += 13; x5 ^= x4; }
    x4 += v;
    x5 += x4 << 1;
    return x4 ^ x5;
}
static int run_jump(int threaded) {
    pthread_t helper;
    if (threaded) {
        if (pipe(idle_pipe) != 0 || pthread_create(&helper, NULL, idle, NULL) != 0) { puts("jit_carry_follow jump: no thread"); return 1; }
    }
    uint64_t bad = 0;  // no branch on the result, as in close_calls
    for (unsigned i = 0; i < 6000; ++i) {
        const uint64_t v = i % 10 ? i : 0, seed = 31 + (i & 7);
        bad |= jump_back(v, seed) ^ model_jump(v, seed);
    }
    if (threaded) { if (write(idle_pipe[1], "x", 1) != 1) bad = 1; pthread_join(helper, NULL); }
    if (bad) { puts("jit_carry_follow jump: FAIL"); return 1; }
    puts("jit_carry_follow jump: PASS");
    return 0;
}

enum { N = 3000 };
static void fill(uint64_t *p, int kind, unsigned salt) {
    for (int i = 0; i < N; ++i) {
        switch (kind) {
            case 0: p[i] = 1; break;                                   // always taken
            case 1: p[i] = 0; break;                                   // never
            case 2: p[i] = 2; break;                                   // cbnz taken, tbnz bit 0 not
            case 3: p[i] = (uint64_t)(i + salt) & 1; break;            // alternating
            default: p[i] = ((uint64_t)(i * 2654435761u + salt) >> 7) % 10 ? 3 : 0; break;  // mostly
        }
    }
}
static void run_all(unsigned rounds) {
    uint64_t (*pat)[N] = malloc(5 * sizeof *pat);  // one set per thread: the loops read it while the other threads fill theirs
    for (unsigned round = 0; round < rounds; ++round) {
        for (int kind = 0; kind < 5; ++kind) fill(pat[kind], kind, round);
        // phases: the same branch is taken for a while, then not, then taken again
        static const int order[] = {0, 0, 1, 1, 0, 2, 3, 4, 4, 0, 1};
        for (unsigned k = 0; k < sizeof order / sizeof *order; ++k) {
            const uint64_t *p = pat[order[k]];
            const uint64_t seed = 77 + round * 5 + k;
            CHECK(bias_cbnz(p, N, seed) == model(p, N, seed, 0), "bias_cbnz pattern %d", order[k]);
            CHECK(bias_tbnz(p, N, seed) == model(p, N, seed, 1), "bias_tbnz pattern %d", order[k]);
            CHECK(bias_cond(p, N, seed) == model(p, N, seed, 0), "bias_cond pattern %d", order[k]);
            CHECK(bias_flags(p, N, seed) == model_flags(p, N, seed), "bias_flags pattern %d", order[k]);
            CHECK(bias_calls(p, N, seed) == model_calls(p, N, seed), "bias_calls pattern %d", order[k]);
            for (int c = 0; c < 8; ++c) {
                CHECK(close_loop(close_strings[c]) == close_expect[c][0], "close_loop string %d", c);
                CHECK(close_mid(close_strings[c]) == close_expect[c][1], "close_mid string %d", c);
            }
        }
    }
    free(pat);
}
static void *worker(void *arg) { (void)arg; run_all(2); return NULL; }

// Only the load/CBZ block is a hot forward branch. Its cold memory exit
// writes the faulting PC itself; a redundant chain-entry PC stub would keep
// the disk hit from ever earning Carry.
extern uint64_t load_loop(const uint32_t *p, uint64_t n);
__asm__(".global load_loop\n.type load_loop,%function\nload_loop:\n"
        " mov x2, #0\n"
        "1: ldr w3, [x0]\n cbz w3, 2f\n"
        " add x2, x2, x3\n subs x1, x1, #1\n b.ne 1b\n"
        "2: mov x0, x2\n ret\n.size load_loop,.-load_loop\n");

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "load") == 0) {
        const uint32_t v = 7, zero = 0;
        if (load_loop(&v, 20000) != 140000 || load_loop(&zero, 20000) != 0) return 1;
        puts("jit_carry_follow load: PASS");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "loop") == 0) return run_close(0);
    if (argc > 1 && strcmp(argv[1], "loop-mt") == 0) return run_close(1);
    if (argc > 1 && strcmp(argv[1], "jump") == 0) return run_jump(0);
    if (argc > 1 && strcmp(argv[1], "jump-mt") == 0) return run_jump(1);
    for (int k = 0; k < 8; ++k) {
        close_expect[k][0] = model_close(close_strings[k], 0);
        close_expect[k][1] = model_close(close_strings[k], 1);
    }
    run_all(3);
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) pthread_create(&threads[i], NULL, worker, NULL);
    run_all(2);
    for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    if (failures) { printf("jit_carry_follow: %d FAILURES\n", failures); return 1; }
    puts("jit_carry_follow: ALL PASS");
    return 0;
}

#define BODY_TAIL \
        " add x4, x4, x6\n" \
        " add x5, x5, x4, lsl #1\n" \
        " subs x1, x1, #1\n" \
        " b.ne 1b\n" \
        " eor x0, x4, x5\n ret\n"
__asm__(".text\n.align 4\n.global bias_cbnz\n.type bias_cbnz,%function\nbias_cbnz:\n"
        " mov x4, x2\n mov x5, #0\n cbz x1, 9f\n"
        "1: ldr x6, [x0], #8\n"
        " cbnz x6, 2f\n"
        " add x4, x4, #13\n"
        " eor x5, x5, x4\n"
        "2:" BODY_TAIL
        "9: eor x0, x4, x5\n ret\n"
        ".size bias_cbnz,.-bias_cbnz\n"
        ".global bias_tbnz\n.type bias_tbnz,%function\nbias_tbnz:\n"
        " mov x4, x2\n mov x5, #0\n cbz x1, 9f\n"
        "1: ldr x6, [x0], #8\n"
        " tbnz x6, #0, 2f\n"
        " add x4, x4, #13\n"
        " eor x5, x5, x4\n"
        "2:" BODY_TAIL
        "9: eor x0, x4, x5\n ret\n"
        ".size bias_tbnz,.-bias_tbnz\n"
        ".global bias_cond\n.type bias_cond,%function\nbias_cond:\n"
        " mov x4, x2\n mov x5, #0\n cbz x1, 9f\n"
        "1: ldr x6, [x0], #8\n"
        " cmp x6, #0\n"
        " b.ne 2f\n"
        " add x4, x4, #13\n"
        " eor x5, x5, x4\n"
        "2:" BODY_TAIL
        "9: eor x0, x4, x5\n ret\n"
        ".size bias_cond,.-bias_cond\n"
        ".global bias_flags\n.type bias_flags,%function\nbias_flags:\n"
        " mov x4, x2\n mov x5, #0\n cbz x1, 9f\n"
        "1: ldr x6, [x0], #8\n"
        " cmp x6, #3\n"
        " cset x7, lo\n"
        " add x5, x5, x7\n"
        " cbnz x6, 2f\n"
        " add x4, x4, #5\n"
        " b 3f\n"
        "2: add x4, x4, x6, lsl #1\n"
        " add x4, x4, x6\n"
        "3: cmp x6, #3\n"
        " cset x7, hs\n"
        " add x5, x5, x7\n"
        " subs x1, x1, #1\n"
        " b.ne 1b\n"
        "9: eor x0, x4, x5\n ret\n"
        ".size bias_flags,.-bias_flags\n"
        ".global bias_calls\n.type bias_calls,%function\nbias_calls:\n"
        " mov x20, x30\n adr x9, 8f\n mov x4, x2\n mov x5, #0\n cbz x1, 9f\n"
        "1: ldr x6, [x0], #8\n"
        " bl 7f\n"
        " cbnz x6, 2f\n"
        " add x4, x4, #13\n"
        " eor x5, x5, x4\n"
        "2: blr x9\n"
        " add x4, x4, x6\n"
        " add x5, x5, x4, lsl #1\n"
        " subs x1, x1, #1\n"
        " b.ne 1b\n"
        "9: eor x0, x4, x5\n mov x30, x20\n ret\n"
        "7: add x4, x4, #7\n ret\n"
        "8: add x5, x5, x4\n ret\n"
        ".size bias_calls,.-bias_calls\n"
        ".global close_loop\n.type close_loop,%function\nclose_loop:\n"
        " mov x3, #0\n"
        "1: ldrb w2, [x0, #1]!\n"
        " cbz w2, 8f\n"
        "3: cmp w2, #','\n"
        " b.eq 8f\n"
        " and w4, w2, #0xffffffdf\n"
        " cmp w4, #'E'\n"
        " b.ne 2f\n"
        " add x0, x3, #1000\n ret\n"
        "2: sub w2, w2, #'0'\n"
        " and w2, w2, #0xff\n"
        " add x3, x3, #1\n"
        " cmp w2, #9\n"
        " b.ls 1b\n"
        " mov x0, x3\n ret\n"
        "8: add x0, x3, #2000\n ret\n"
        ".size close_loop,.-close_loop\n"
        ".global close_mid\n.type close_mid,%function\nclose_mid:\n"
        " mov x3, #0\n"
        " ldrb w2, [x0, #1]!\n"
        " b 3b\n"
        ".size close_mid,.-close_mid\n"
        "6: bl 8f\n"  // jump_back's body, before its entry
        " cbnz x6, 7f\n"
        " add x4, x4, #13\n"
        " eor x5, x5, x4\n"
        "7: add x4, x4, x6\n"
        " add x5, x5, x4, lsl #1\n"
        " eor x0, x4, x5\n"
        " mov x30, x9\n ret\n"
        "8: ret\n"
        ".global jump_back\n.type jump_back,%function\njump_back:\n"
        " mov x9, x30\n mov x6, x0\n mov x4, x1\n mov x5, #0\n"
        " b 6b\n"
        ".size jump_back,.-jump_back\n");
