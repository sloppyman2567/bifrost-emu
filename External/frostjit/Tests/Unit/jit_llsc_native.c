// jit_llsc_native.c — native LDXR/LDAXR/STXR/STLXR/STLR sequences and the exclusive monitor behind them.
// 1. Single CPU, hashed and compared with QEMU: every width and acquire/release form, a store-exclusive
//    with no reservation, to another address, after CLREX, after a success, after a plain store of a
//    different value, and after another load-exclusive replaced the reservation.
// 2. Four CPUs, exact results: LL/SC counters of each width, a spinlock built from LDAXR/STXR and STLR, cells
//    that share a cache line, and an ABA-prone LIFO (pop reads next through the head, nodes are recycled):
//    a store-exclusive must fail when another CPU completed a store-exclusive to the same word in between,
//    which a bare value compare cannot see.
// 3. One block, registers across the exclusives: general registers written before and read after a load-acquire,
//    store-release, load-exclusive, store-exclusive, a NEON compare and an sp-relative save and restore (a frame
//    prologue around an LDAR), against the values computed in C. The optimizer forwards a register's value
//    across these operations, so a stale forward shows here.
// 4. Faults: a store-exclusive to a read-only page, a load-exclusive from a PROT_NONE page and a store-release
//    to a read-only page each raise SIGSEGV once; the handler opens the page and the loop completes.
// 5. The LDXR/ORR/STXR/CBNZ loop, which the JIT compiles as one operation: results and registers with the bits set and
//    clear, both widths and operand orders, no reservation left behind, no lost update between four CPUs, and the
//    fault of its STXR on a read-only page, also when the bits are already set and nothing would change.
// 6. The loops that add, subtract and swap, which are one operation too: every form against C, no reservation left behind,
//    exact sums between four CPUs of which some use loops the JIT keeps as pairs, a store-exclusive that must fail after
//    an addition and its undoing, and faults.
// 7. Pairs (LDXP/LDAXP/STXP/STLXP) of X and W registers: element order, XZR and repeated registers, a base that is also
//    loaded, a store to either half in between, a 16-byte counter and whole reads of it between four CPUs, and faults.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static int fails;
#define CHECK(c, what, a, b) do { if (!(c)) { ++fails; if (fails < 16) printf("NG %s %llx %llx\n", what, (unsigned long long)(a), (unsigned long long)(b)); } } while (0)

// ── single-register forms ────────────────────────────────────────────────
#define LL(name, insn, T, r) static inline T name(volatile void* p) { T v; \
    __asm__ volatile(insn " %" r "0, [%1]" : "=&r"(v) : "r"(p) : "memory"); return v; }
#define SC(name, insn, T, r) static inline uint32_t name(volatile void* p, T v) { uint32_t s; \
    __asm__ volatile(insn " %w0, %" r "1, [%2]" : "=&r"(s) : "r"(v), "r"(p) : "memory"); return s; }
LL(ldxrb, "ldxrb", uint32_t, "w")   LL(ldxrh, "ldxrh", uint32_t, "w")
LL(ldxrw, "ldxr", uint32_t, "w")    LL(ldxrx, "ldxr", uint64_t, "")
LL(ldaxrb, "ldaxrb", uint32_t, "w") LL(ldaxrh, "ldaxrh", uint32_t, "w")
LL(ldaxrw, "ldaxr", uint32_t, "w")  LL(ldaxrx, "ldaxr", uint64_t, "")
SC(stxrb, "stxrb", uint32_t, "w")   SC(stxrh, "stxrh", uint32_t, "w")
SC(stxrw, "stxr", uint32_t, "w")    SC(stxrx, "stxr", uint64_t, "")
SC(stlxrb, "stlxrb", uint32_t, "w") SC(stlxrh, "stlxrh", uint32_t, "w")
SC(stlxrw, "stlxr", uint32_t, "w")  SC(stlxrx, "stlxr", uint64_t, "")
static inline void clrex(void) { __asm__ volatile("clrex" ::: "memory"); }
static inline void stlrb(volatile void* p, uint32_t v) { __asm__ volatile("stlrb %w0, [%1]" :: "r"(v), "r"(p) : "memory"); }
static inline void stlrh(volatile void* p, uint32_t v) { __asm__ volatile("stlrh %w0, [%1]" :: "r"(v), "r"(p) : "memory"); }
static inline void stlrw(volatile void* p, uint32_t v) { __asm__ volatile("stlr %w0, [%1]" :: "r"(v), "r"(p) : "memory"); }
static inline void stlrx(volatile void* p, uint64_t v) { __asm__ volatile("stlr %1, [%0]" :: "r"(p), "r"(v) : "memory"); }
static inline uint32_t ldarb(volatile void* p) { uint32_t v; __asm__ volatile("ldarb %w0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
static inline uint32_t ldarh(volatile void* p) { uint32_t v; __asm__ volatile("ldarh %w0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
static inline uint32_t ldarw(volatile void* p) { uint32_t v; __asm__ volatile("ldar %w0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
static inline uint64_t ldarx(volatile void* p) { uint64_t v; __asm__ volatile("ldar %0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }

typedef struct { int bytes; uint64_t (*ll)(volatile void*); uint32_t (*sc)(volatile void*, uint64_t); } Form;
#define WRAP_LL(n, f) static uint64_t n(volatile void* p) { return f(p); }
#define WRAP_SC(n, f, T) static uint32_t n(volatile void* p, uint64_t v) { return f(p, (T)v); }
WRAP_LL(w_ldxrb, ldxrb) WRAP_LL(w_ldxrh, ldxrh) WRAP_LL(w_ldxrw, ldxrw) WRAP_LL(w_ldxrx, ldxrx)
WRAP_LL(w_ldaxrb, ldaxrb) WRAP_LL(w_ldaxrh, ldaxrh) WRAP_LL(w_ldaxrw, ldaxrw) WRAP_LL(w_ldaxrx, ldaxrx)
WRAP_SC(w_stxrb, stxrb, uint32_t) WRAP_SC(w_stxrh, stxrh, uint32_t) WRAP_SC(w_stxrw, stxrw, uint32_t) WRAP_SC(w_stxrx, stxrx, uint64_t)
WRAP_SC(w_stlxrb, stlxrb, uint32_t) WRAP_SC(w_stlxrh, stlxrh, uint32_t) WRAP_SC(w_stlxrw, stlxrw, uint32_t) WRAP_SC(w_stlxrx, stlxrx, uint64_t)
static const Form forms[] = {
    {1, w_ldxrb, w_stxrb}, {2, w_ldxrh, w_stxrh}, {4, w_ldxrw, w_stxrw}, {8, w_ldxrx, w_stxrx},
    {1, w_ldaxrb, w_stlxrb}, {2, w_ldaxrh, w_stlxrh}, {4, w_ldaxrw, w_stlxrw}, {8, w_ldaxrx, w_stlxrx},
    {1, w_ldxrb, w_stlxrb}, {4, w_ldaxrw, w_stxrw}, {8, w_ldaxrx, w_stxrx}, {2, w_ldxrh, w_stlxrh},
};

static uint64_t h;
static void mix(uint64_t x) { h = (h ^ x) * 1099511628211ull; h ^= h >> 31; }
static uint64_t mem_at(volatile uint8_t* p, int bytes) { uint64_t v = 0; memcpy(&v, (const void*)p, bytes); return v; }

static void single_cpu(void) {
    static volatile uint8_t cells[256] __attribute__((aligned(64)));
    static const uint64_t seeds[] = {0, 1, 0x7f, 0x80, 0xff, 0x8000, 0x7fffffff, 0x80000000ull, 0xffffffffull,
                                     0x123456789abcdef0ull, ~0ull};
    for (unsigned f = 0; f < sizeof forms / sizeof *forms; ++f)
        for (unsigned s = 0; s < sizeof seeds / sizeof *seeds; ++s) {
            const Form* F = &forms[f];
            volatile uint8_t* a = cells + 64 * (f & 1);        // two granules
            volatile uint8_t* b = cells + 128;
            uint64_t v0 = seeds[s], v1 = seeds[(s + 3) % (sizeof seeds / sizeof *seeds)] * 3 + 1;
            memset((void*)cells, 0xA5, sizeof cells);
            memcpy((void*)a, &v0, F->bytes);
            // a. success, then the reservation is gone.
            uint64_t got = F->ll(a);
            uint32_t st = F->sc(a, v1);
            mix(got); mix(st); mix(mem_at(a, F->bytes));
            mix(F->sc(a, v0)); mix(mem_at(a, F->bytes));
            // b. no reservation (CLREX) / reservation for another address.
            clrex(); mix(F->sc(a, v0)); mix(mem_at(a, F->bytes));
            F->ll(b); mix(F->sc(a, v1)); mix(mem_at(a, F->bytes)); mix(mem_at(b, F->bytes));
            // c. the second load-exclusive replaces the first reservation.
            F->ll(a); F->ll(b); mix(F->sc(a, v1)); mix(mem_at(a, F->bytes));
            F->ll(a); F->ll(b); mix(F->sc(b, v1)); mix(mem_at(b, F->bytes));
            // d. a plain store of a different value between the pair.
            got = F->ll(a);
            uint64_t other = got ^ 0x5a;
            memcpy((void*)a, &other, F->bytes);
            mix(F->sc(a, v1)); mix(mem_at(a, F->bytes));
            // e. CLREX between.
            F->ll(a); clrex(); mix(F->sc(a, v1)); mix(mem_at(a, F->bytes));
        }
    // Release store and acquire load of every width.
    for (unsigned s = 0; s < sizeof seeds / sizeof *seeds; ++s) {
        volatile uint8_t* a = cells; memset((void*)cells, 0x5A, 32);
        stlrb(a, (uint32_t)seeds[s]); mix(ldarb(a)); mix(mem_at(a, 4));
        stlrh(a + 2, (uint32_t)seeds[s]); mix(ldarh(a + 2)); mix(mem_at(a, 8));
        stlrw(a + 4, (uint32_t)seeds[s]); mix(ldarw(a + 4)); mix(mem_at(a, 8));
        stlrx(a + 8, seeds[s]); mix(ldarx(a + 8)); mix(mem_at(a + 8, 8));
    }
    // A pair reservation and its failures.
    static volatile uint64_t pair[2] __attribute__((aligned(16)));
    for (int i = 0; i < 4; ++i) {
        pair[0] = 11 + i; pair[1] = 22 + i;
        uint64_t x0, x1; uint32_t st1, st2, st3;
        __asm__ volatile("ldxp %0, %1, [%5]\n stxp %w2, %6, %7, [%5]\n stxp %w3, %6, %7, [%5]\n"
                         "clrex\n stxp %w4, %6, %7, [%5]\n"
                         : "=&r"(x0), "=&r"(x1), "=&r"(st1), "=&r"(st2), "=&r"(st3)
                         : "r"(pair), "r"((uint64_t)(100 + i)), "r"((uint64_t)(200 + i)) : "memory");
        mix(x0); mix(x1); mix(st1); mix(st2); mix(st3); mix(pair[0]); mix(pair[1]);
    }
}

// ── contention ───────────────────────────────────────────────────────────
#define THREADS 4
static volatile uint64_t cnt64, cnt32x, cnt16x, cnt8x;
static volatile uint32_t lock_word;
static volatile uint64_t guarded;
static volatile uint64_t lanes[THREADS * 2] __attribute__((aligned(64)));
static volatile uint32_t arrive;
static void barrier(void) {
    __atomic_add_fetch(&arrive, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&arrive, __ATOMIC_SEQ_CST) < THREADS) __asm__ volatile("yield");
}
typedef struct Node { struct Node* next; } Node;
static Node nodes[8];
static volatile uint64_t head;
static volatile uint64_t aba_lost;

static uint64_t pop(void) {
    uint64_t n, next; uint32_t st;
    do {
        __asm__ volatile("ldaxr %0, [%3]\n"
                         "cbz %0, 1f\n"
                         "ldr %1, [%0]\n"
                         "stlxr %w2, %1, [%3]\n"
                         "b 2f\n"
                         "1: clrex\n mov %w2, #0\n 2:"
                         : "=&r"(n), "=&r"(next), "=&r"(st) : "r"(&head) : "memory");
    } while (st);
    return n;
}
static void push(uint64_t n) {
    uint64_t old; uint32_t st;
    do {
        __asm__ volatile("ldxr %0, [%3]\n str %0, [%2]\n stlxr %w1, %2, [%3]"
                         : "=&r"(old), "=&r"(st) : "r"(n), "r"(&head) : "memory");
    } while (st);
}

static void* worker(void* arg) {
    const int id = (int)(intptr_t)arg;
    barrier();
    for (int i = 0; i < 100000; ++i) {
        uint64_t v; uint32_t st;
        do { __asm__ volatile("ldaxr %0, [%2]\n add %0, %0, #1\n stlxr %w1, %0, [%2]" : "=&r"(v), "=&r"(st) : "r"(&cnt64) : "memory"); } while (st);
        uint32_t w;
        do { __asm__ volatile("ldxr %w0, [%2]\n add %w0, %w0, #1\n stxr %w1, %w0, [%2]" : "=&r"(w), "=&r"(st) : "r"(&cnt32x) : "memory"); } while (st);
        do { __asm__ volatile("ldxrh %w0, [%2]\n add %w0, %w0, #1\n stxrh %w1, %w0, [%2]" : "=&r"(w), "=&r"(st) : "r"(&cnt16x) : "memory"); } while (st);
        do { __asm__ volatile("ldaxrb %w0, [%2]\n add %w0, %w0, #1\n stlxrb %w1, %w0, [%2]" : "=&r"(w), "=&r"(st) : "r"(&cnt8x) : "memory"); } while (st);
        // each CPU increments its own cell; the cells share a cache line
        do { __asm__ volatile("ldxr %0, [%2]\n add %0, %0, #1\n stxr %w1, %0, [%2]" : "=&r"(v), "=&r"(st) : "r"(&lanes[id]) : "memory"); } while (st);
        // spinlock: LDAXR/STXR acquire, STLR release; guards a plain increment
        do {
            __asm__ volatile("1: ldaxr %w0, [%2]\n cbnz %w0, 1b\n mov %w0, #1\n stxr %w1, %w0, [%2]"
                             : "=&r"(w), "=&r"(st) : "r"(&lock_word) : "memory");
        } while (st);
        guarded = guarded + 1;
        stlrw(&lock_word, 0);
    }
    // ABA-prone stack: pop one, push it back; with eight nodes a node is popped and pushed again by other CPUs
    // between a pop's load-exclusive and its store-exclusive all the time.
    for (int i = 0; i < 150000; ++i) {
        uint64_t n = pop();
        if (n) push(n);
    }
    return 0;
}

static void contention(void) {
    pthread_t t[THREADS];
    for (int i = 0; i < 8; ++i) push((uint64_t)&nodes[i]);
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], 0, worker, (void*)(intptr_t)i);
    for (int i = 0; i < THREADS; ++i) pthread_join(t[i], 0);
    CHECK(cnt64 == 400000, "cnt64", cnt64, 400000);
    CHECK(cnt32x == 400000, "cnt32", cnt32x, 400000);
    CHECK(cnt16x == (uint16_t)400000, "cnt16", cnt16x, (uint16_t)400000);
    CHECK(cnt8x == (uint8_t)400000, "cnt8", cnt8x, (uint8_t)400000);
    CHECK(guarded == 400000, "spinlock-guarded counter", guarded, 400000);
    for (int i = 0; i < THREADS; ++i) CHECK(lanes[i] == 100000, "lane", i, lanes[i]);
    int seen[8] = {0}, total = 0;
    for (uint64_t n; (n = pop()) && total < 16; ++total) {
        long idx = (Node*)n - nodes;
        if (idx >= 0 && idx < 8) ++seen[idx]; else ++aba_lost;
    }
    CHECK(total == 8 && aba_lost == 0, "stack node count", total, aba_lost);
    for (int i = 0; i < 8; ++i) CHECK(seen[i] == 1, "stack node seen once", i, seen[i]);
}

// ── faults ───────────────────────────────────────────────────────────────
static uint8_t* page;
static volatile int segv_count;
static volatile uint64_t segv_addr;
static void on_segv(int sig, siginfo_t* si, void* uc) {
    (void)sig; (void)uc;
    ++segv_count; segv_addr = (uint64_t)si->si_addr;
    mprotect(page, 4096, PROT_READ | PROT_WRITE);
}
static void faults(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    // F1: STXR to a read-only page
    *(uint64_t*)(page + 16) = 41;
    mprotect(page, 4096, PROT_READ);
    segv_count = 0;
    uint64_t v; uint32_t st; int tries = 0;
    do { __asm__ volatile("ldxr %0, [%2]\n add %0, %0, #1\n stxr %w1, %0, [%2]" : "=&r"(v), "=&r"(st) : "r"(page + 16) : "memory"); ++tries; } while (st && tries < 10);
    CHECK(*(uint64_t*)(page + 16) == 42 && segv_count == 1 && segv_addr == (uint64_t)(page + 16), "F1 stxr to read-only page", segv_count, *(uint64_t*)(page + 16));
    // F2: LDXR from a PROT_NONE page
    *(uint64_t*)(page + 32) = 7;
    mprotect(page, 4096, PROT_NONE);
    segv_count = 0; tries = 0;
    do { __asm__ volatile("ldaxr %0, [%2]\n add %0, %0, #1\n stlxr %w1, %0, [%2]" : "=&r"(v), "=&r"(st) : "r"(page + 32) : "memory"); ++tries; } while (st && tries < 10);
    CHECK(*(uint64_t*)(page + 32) == 8 && segv_count == 1 && segv_addr == (uint64_t)(page + 32), "F2 ldxr from PROT_NONE page", segv_count, *(uint64_t*)(page + 32));
    // F3: STLR to a read-only page; the instruction restarts and stores once
    mprotect(page, 4096, PROT_READ);
    segv_count = 0;
    stlrw(page + 64, 0x11223344);
    CHECK(*(uint32_t*)(page + 64) == 0x11223344 && segv_count == 1 && segv_addr == (uint64_t)(page + 64), "F3 stlr to read-only page", segv_count, *(uint32_t*)(page + 64));
    // The 32-bit retry tail can reuse a bucket address, but must still
    // recover each fault separately. Vary the bucket at the same site.
    for (int i = 0; i < 4; ++i) {
        uint32_t* word = (uint32_t*)(page + 128 + 64 * i);
        const uint32_t initial = i ? (uint32_t)i : UINT32_MAX;
        *word = initial;
        mprotect(page, 4096, i & 1 ? PROT_READ : PROT_NONE);
        segv_count = 0;
        uint64_t old, next, status, flags;
        __asm__ volatile(
            "cmp %4, %4\n"
            "b 1f\n"
            "1: ldaxr %w0, [%4]\n"
            "add %w1, %w0, #1\n"
            "stlxr %w2, %w1, [%4]\n"
            "cbnz %w2, 1b\n"
            "mrs %3, nzcv"
            : "=&r"(old), "=&r"(next), "=&r"(status), "=&r"(flags)
            : "r"(word) : "memory", "cc");
        CHECK(segv_count == 1 && segv_addr == (uint64_t)word, "retry fault", segv_count, segv_addr);
        CHECK(old == initial && next == initial + 1u && *word == next, "retry result", old, next);
        CHECK(status == 0 && flags == 0x60000000u, "retry status and flags", status, flags);
    }
    // F4: a fault between the load-exclusive and the store-exclusive does not leave a stale reservation
    // that lets a later store-exclusive to the first address succeed
    *(uint64_t*)(page + 80) = 5;
    uint64_t a = ldxrx(page + 80);
    mprotect(page, 4096, PROT_READ);
    segv_count = 0;
    stlrw(page + 96, 1);  // faults, handler runs (signal delivery clears the monitor)
    uint32_t s2 = stxrx(page + 80, a + 1);
    CHECK(segv_count == 1 && s2 == 1 && *(uint64_t*)(page + 80) == 5, "F4 stxr after a signal", s2, *(uint64_t*)(page + 80));
}

// ── setting bits with an exclusive loop ──────────────────────────────────
#define OR_LOOP(name, r, ll, orr) static inline __attribute__((always_inline)) uint32_t name(volatile void* p, uint64_t mask, uint64_t* old, uint64_t* set) { \
    uint64_t o = 0x5555, d = 0x6666, s = 0x7777; \
    __asm__ volatile("1: " ll " %" r "[o], [%[p]]\n" orr "\n stxr %w[s], %" r "[d], [%[p]]\n cbnz %w[s], 1b" \
                     : [o]"+&r"(o), [d]"+&r"(d), [s]"+&r"(s) : [p]"r"(p), [m]"r"(mask) : "memory"); \
    *old = o; *set = d; return (uint32_t)s; }
OR_LOOP(or_x, "x", "ldxr", "orr %x[d], %x[o], %x[m]")
OR_LOOP(or_x_swapped, "x", "ldaxr", "orr %x[d], %x[m], %x[o]")
OR_LOOP(or_w, "w", "ldxr", "orr %w[d], %w[o], %w[m]")
OR_LOOP(or_w_swapped, "w", "ldaxr", "orr %w[d], %w[m], %w[o]")
static inline __attribute__((always_inline)) uint64_t or_same_reg(volatile void* p, uint64_t mask) {  // the loaded register takes the result, as compilers write it
    uint64_t v; uint32_t s;
    __asm__ volatile("1: ldxr %0, [%2]\n orr %0, %0, %3\n stxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(v), "=&r"(s) : "r"(p), "r"(mask) : "memory");
    return v + s;
}
static void bit_set_values(void) {
    static volatile uint64_t cell[2], other;
    static const uint64_t values[] = {0, 1, 0x80000000ull, 0xffffffffull, 0x8000000000000000ull, 0x123456789abcdef0ull, ~0ull};
    enum { N = sizeof values / sizeof *values };
    for (int i = 0; i < N; ++i) for (int j = 0; j < N; ++j) for (int again = 0; again < 2; ++again) {
        const uint64_t was = again ? values[i] | values[j] : values[i], m = values[j], want = was | m;
        uint64_t o, d;
        cell[0] = was; CHECK(or_x(cell, m, &o, &d) == 0 && o == was && d == want && cell[0] == want, "or x", o, d);
        cell[0] = was; CHECK(or_x_swapped(cell, m, &o, &d) == 0 && o == was && d == want && cell[0] == want, "or x swapped", o, d);
        cell[0] = was; CHECK(or_same_reg(cell, m) == want && cell[0] == want, "or same register", cell[0], want);
        const uint64_t mixed = (was & ~0xffffffffull) | (uint32_t)want;   // the word next to it stays
        cell[0] = was; CHECK(or_w(cell, m, &o, &d) == 0 && o == (uint32_t)was && d == (uint32_t)want && cell[0] == mixed, "or w", o, d);
        cell[0] = was; CHECK(or_w_swapped(cell, m, &o, &d) == 0 && o == (uint32_t)was && d == (uint32_t)want && cell[0] == mixed, "or w swapped", o, d);
        // The loop's own STXR used up any reservation, whether or not a bit changed.
        other = 9; cell[0] = was;
        const uint64_t r = ldxrx(&other);
        or_same_reg(cell, m);
        const uint32_t s = stxrx(&other, r + 1);
        CHECK(s == 1 && other == 9, "reservation after or", s, other);
    }
}
// Each CPU sets and clears only its own bits of one word, so it must always find them as it left them.
static volatile uint64_t shared_bits;
static void* bit_worker(void* arg) {
    const uint64_t mine = 0x0001000100010001ull << (int)(intptr_t)arg;
    uint64_t lost = 0;
    for (int i = 0; i < 100000; ++i) {
        uint64_t v; uint32_t s;
        lost += (or_same_reg(&shared_bits, mine) & mine) != mine;
        lost += (shared_bits & mine) != mine;
        lost += (or_same_reg(&shared_bits, mine) & mine) != mine;   // already set
        do { __asm__ volatile("ldxr %0, [%2]\n bic %0, %0, %3\n stlxr %w1, %0, [%2]" : "=&r"(v), "=&r"(s) : "r"(&shared_bits), "r"(mine) : "memory"); } while (s);
        lost += (shared_bits & mine) != 0;
    }
    return (void*)lost;
}
static void bit_set_contention(void) {
    pthread_t t[THREADS];
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], 0, bit_worker, (void*)(intptr_t)i);
    for (int i = 0; i < THREADS; ++i) { void* lost; pthread_join(t[i], &lost); CHECK(lost == 0, "bits lost", i, lost); }
    CHECK(shared_bits == 0, "bits left", shared_bits, 0);
}
static volatile uint32_t segv_insn;
static void on_segv_insn(int sig, siginfo_t* si, void* uc) {
    segv_insn = *(uint32_t*)((ucontext_t*)uc)->uc_mcontext.pc;
    on_segv(sig, si, uc);
}
static void bit_set_faults(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_segv_insn; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    for (int i = 0; i < 12; ++i) {
        volatile uint64_t* word = (volatile uint64_t*)(page + 512 + 64 * i);
        const int prot = i % 3 == 0 ? PROT_NONE : PROT_READ, set = i & 1;
        *word = set ? 0xff : 0xf0;
        mprotect(page, 4096, prot);
        segv_count = 0;
        const uint64_t v = or_same_reg(word, 0x0f);
        // bit 22 of an exclusive is its load bit
        CHECK(segv_count == 1 && segv_addr == (uint64_t)word && ((segv_insn >> 22) & 1) == (prot == PROT_NONE), "or loop fault", segv_count, segv_insn);
        CHECK(v == 0xff && *word == 0xff, "or loop after the fault", v, *word);
    }
}

static void registers_across_exclusives(void) {
    for (uint64_t round = 0; round < 8; round++) {
        uint64_t cell = 0x1111 + round, seed = 5 + 7 * round, out_a, out_b, out_c, spill;
        uint32_t status, lanes;
        __asm__ volatile(
            "mov x9, %[seed]\n"
            "stp x29, x30, [sp, #-32]!\n"      // frame: sp changes, then is read by every access below
            "str x9, [sp, #16]\n"
            "ldar x10, [%[p]]\n"               // x10 = cell
            "add x9, x9, x10\n"                // x9 = seed + cell
            "movi v0.4s, #1\n"
            "movi v1.4s, #1\n"
            "cmeq v2.4s, v0.4s, v1.4s\n"       // a NEON op between register uses
            "umov %w[lanes], v2.s[3]\n"
            "stlr x9, [%[p]]\n"                // cell = seed + cell
            "ldxr x11, [%[p]]\n"               // x11 = seed + cell
            "add x11, x11, x9\n"               // 2 * (seed + cell)
            "stxr %w[status], x11, [%[p]]\n"   // cell = 2 * (seed + cell), status 0
            "ldr x12, [sp, #16]\n"             // seed back from the frame
            "ldp x29, x30, [sp], #32\n"
            "mov %[a], x9\n"
            "mov %[b], x11\n"
            "add %[c], x12, x10\n"
            "mov %[spill], x12\n"
            : [a]"=&r"(out_a), [b]"=&r"(out_b), [c]"=&r"(out_c), [spill]"=&r"(spill),
              [status]"=&r"(status), [lanes]"=&r"(lanes)
            : [p]"r"(&cell), [seed]"r"(seed)
            : "x9", "x10", "x11", "x12", "v0", "v1", "v2", "memory");
        const uint64_t base = (0x1111 + round);
        CHECK(out_a == seed + base, "register after LDAR and STLR", out_a, seed + base);
        CHECK(out_b == 2 * (seed + base), "register after LDXR", out_b, 2 * (seed + base));
        CHECK(status == 0 && cell == 2 * (seed + base), "STXR stored the doubled value", cell, 2 * (seed + base));
        CHECK(spill == seed && out_c == seed + base, "frame slot and register read after the exclusives", spill, seed);
        CHECK(lanes == 0xFFFFFFFFu, "NEON compare between exclusives", lanes, 0xFFFFFFFFu);
    }
}

// ── adding, subtracting and swapping with an exclusive loop ──────────────
#define OP_LOOP(name, type, r, ll, op, sc) static inline __attribute__((always_inline)) uint32_t name(volatile void* p, type m, type* old, type* now) { \
    uint64_t o = 0x5555, d = 0x6666, s = 0x7777; \
    __asm__ volatile("1: " ll " %" r "[o], [%[p]]\n " op "\n " sc " %w[s], %" r "[d], [%[p]]\n cbnz %w[s], 1b" \
                     : [o]"+&r"(o), [d]"+&r"(d), [s]"+&r"(s) : [p]"r"(p), [m]"r"(m) : "memory"); \
    *old = (type)o; *now = (type)d; return (uint32_t)s | (uint32_t)((o | d) >> 32 && sizeof(type) == 4); }
OP_LOOP(add_x, uint64_t, "x", "ldxr", "add %x[d], %x[o], %x[m]", "stxr")
OP_LOOP(add_x_swapped, uint64_t, "x", "ldaxr", "add %x[d], %x[m], %x[o]", "stlxr")
OP_LOOP(sub_x, uint64_t, "x", "ldxr", "sub %x[d], %x[o], %x[m]", "stlxr")
OP_LOOP(reverse_sub_x, uint64_t, "x", "ldxr", "sub %x[d], %x[m], %x[o]", "stxr")  // no subtraction from the word: runs as a pair
OP_LOOP(add_one_x, uint64_t, "x", "ldaxr", "add %x[d], %x[o], #1", "stxr")
OP_LOOP(sub_page_x, uint64_t, "x", "ldxr", "sub %x[d], %x[o], #3, lsl #12", "stxr")
OP_LOOP(or_release_x, uint64_t, "x", "ldxr", "orr %x[d], %x[o], %x[m]", "stlxr")
OP_LOOP(add_w, uint32_t, "w", "ldxr", "add %w[d], %w[o], %w[m]", "stxr")
OP_LOOP(sub_w, uint32_t, "w", "ldaxr", "sub %w[d], %w[o], %w[m]", "stlxr")
OP_LOOP(sub_one_w, uint32_t, "w", "ldxr", "sub %w[d], %w[o], #1", "stxr")
OP_LOOP(add_most_w, uint32_t, "w", "ldxr", "add %w[d], %w[o], #4095", "stlxr")
static inline __attribute__((always_inline)) uint64_t add_same_reg(volatile void* p, uint64_t m) {
    uint64_t v; uint32_t s;
    __asm__ volatile("1: ldaxr %0, [%2]\n add %0, %0, %3\n stlxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(v), "=&r"(s) : "r"(p), "r"(m) : "memory");
    return v + s;
}
static inline __attribute__((always_inline)) uint64_t swap_x(volatile void* p, uint64_t v) {
    uint64_t o; uint32_t s;
    __asm__ volatile("1: ldaxr %0, [%2]\n stlxr %w1, %3, [%2]\n cbnz %w1, 1b" : "=&r"(o), "=&r"(s) : "r"(p), "r"(v) : "memory");
    return o + s;
}
static inline __attribute__((always_inline)) uint64_t swap_w(volatile void* p, uint64_t v) {
    uint64_t o = ~0ull; uint32_t s;
    __asm__ volatile("1: ldxr %w0, [%2]\n stxr %w1, %w3, [%2]\n cbnz %w1, 1b" : "+&r"(o), "=&r"(s) : "r"(p), "r"(v) : "memory");
    return o + s;
}
static inline __attribute__((always_inline)) uint64_t swap_zero(volatile void* p) {
    uint64_t o; uint32_t s;
    __asm__ volatile("1: ldxr %0, [%2]\n stlxr %w1, xzr, [%2]\n cbnz %w1, 1b" : "=&r"(o), "=&r"(s) : "r"(p) : "memory");
    return o + s;
}
static inline __attribute__((always_inline)) uint64_t swap_own_address(volatile void* p) {  // the stored register is the base
    uint64_t o; uint32_t s;
    __asm__ volatile("1: ldxr %0, [%2]\n stxr %w1, %2, [%2]\n cbnz %w1, 1b" : "=&r"(o), "=&r"(s) : "r"(p) : "memory");
    return o + s;
}
static void op_loop_values(void) {
    static volatile uint64_t cell[2], other;
    static const uint64_t values[] = {0, 1, 0xfff, 0x7fffffffull, 0x80000000ull, 0xffffffffull, 0x8000000000000000ull, 0x123456789abcdef0ull, ~0ull};
    enum { N = sizeof values / sizeof *values };
    for (int i = 0; i < N; ++i) for (int j = 0; j < N; ++j) {
        const uint64_t was = values[i], m = values[j];
        uint64_t o, d; uint32_t ow, dw;
#define X_FORM(f, want) cell[0] = was; cell[1] = 7; CHECK(f(cell, m, &o, &d) == 0 && o == was && d == (want) && cell[0] == (want) && cell[1] == 7, #f, d, cell[0])
#define W_FORM(f, want) cell[0] = was; CHECK(f(cell, (uint32_t)m, &ow, &dw) == 0 && ow == (uint32_t)was && dw == (uint32_t)(want) && \
                                             cell[0] == ((was & ~0xffffffffull) | (uint32_t)(want)), #f, dw, cell[0])
        X_FORM(add_x, was + m); X_FORM(add_x_swapped, was + m); X_FORM(sub_x, was - m); X_FORM(reverse_sub_x, m - was);
        X_FORM(add_one_x, was + 1); X_FORM(sub_page_x, was - 0x3000); X_FORM(or_release_x, was | m);
        W_FORM(add_w, was + m); W_FORM(sub_w, was - m); W_FORM(sub_one_w, was - 1); W_FORM(add_most_w, was + 4095);
        cell[0] = was; CHECK(add_same_reg(cell, m) == was + m && cell[0] == was + m, "add same register", cell[0], was + m);
        cell[0] = was; CHECK(swap_x(cell, m) == was && cell[0] == m, "swap x", cell[0], m);
        cell[0] = was; CHECK(swap_w(cell, m) == (uint32_t)was && cell[0] == ((was & ~0xffffffffull) | (uint32_t)m), "swap w", cell[0], m);
        cell[0] = was; CHECK(swap_zero(cell) == was && cell[0] == 0, "swap with xzr", cell[0], was);
        cell[0] = was; CHECK(swap_own_address(cell) == was && cell[0] == (uint64_t)cell, "swap with the base", cell[0], was);
        other = 9;
        uint64_t r = ldxrx(&other); add_same_reg(cell, 1);
        CHECK(stxrx(&other, r + 1) == 1 && other == 9, "reservation after add", other, 9);
        r = ldxrx(&other); swap_x(cell, 1);
        CHECK(stxrx(&other, r + 1) == 1 && other == 9, "reservation after swap", other, 9);
    }
}
static inline __attribute__((always_inline)) void add_as_pair(volatile void* p, uint64_t m) {  // the NOP keeps it out of the one operation
    uint64_t v; uint32_t s;
    __asm__ volatile("1: ldxr %0, [%2]\n add %0, %0, %3\n nop\n stxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(v), "=&r"(s) : "r"(p), "r"(m) : "memory");
}
// Each CPU adds 5 a round, and swaps its token against whichever is in the cell: none may get lost or double.
static volatile uint64_t sum, token_cell;
static void* op_worker(void* arg) {
    const int me = (int)(intptr_t)arg;
    uint64_t token = 1ull << (16 * me), o, d;
    for (int i = 0; i < 100000; ++i) {
        if (me & 1) add_as_pair(&sum, 5);
        else { add_same_reg(&sum, 7); sub_x(&sum, 2, &o, &d); }
        token = swap_x(&token_cell, token);
    }
    return (void*)token;
}
// Another CPU adds one and takes it away again between a load-exclusive and its store: the value is the same, the store must fail.
static volatile uint64_t undone;
static volatile uint32_t undo_turn;
static void* undo_worker(void* unused) {
    uint64_t o, d;
    (void)unused;
    for (uint32_t round = 1; round < 2000; round += 2) {
        while (__atomic_load_n(&undo_turn, __ATOMIC_ACQUIRE) != round) sched_yield();
        if (round & 2) { add_one_x(&undone, 0, &o, &d); sub_x(&undone, 1, &o, &d); }
        else swap_x(&undone, swap_x(&undone, 77));
        __atomic_store_n(&undo_turn, round + 1, __ATOMIC_RELEASE);
    }
    return 0;
}
static void op_loop_contention(void) {
    pthread_t t[THREADS];
    uint64_t tokens = 0;
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], 0, op_worker, (void*)(intptr_t)i);
    for (int i = 0; i < THREADS; ++i) { void* token; pthread_join(t[i], &token); tokens += (uint64_t)token; }
    tokens += token_cell;
    CHECK(tokens == 0x0001000100010001ull, "tokens swapped", tokens, token_cell);
    CHECK(sum == THREADS * 100000ull * 5, "sum of additions", sum, THREADS * 100000ull * 5);
    pthread_create(&t[0], 0, undo_worker, 0);
    uint32_t stored = 0;
    for (uint32_t round = 1; round < 2000; round += 2) {
        const uint64_t v = ldxrx(&undone);
        __atomic_store_n(&undo_turn, round, __ATOMIC_RELEASE);
        while (__atomic_load_n(&undo_turn, __ATOMIC_ACQUIRE) != round + 1) sched_yield();
        stored += stxrx(&undone, v) == 0;
    }
    pthread_join(t[0], 0);
    CHECK(stored == 0, "stores after an undone write", stored, undone);
}
static void op_loop_faults(void) {  // on_segv_insn is still installed
    for (int i = 0; i < 12; ++i) {
        volatile uint64_t* word = (volatile uint64_t*)(page + 1536 + 64 * i);
        const int prot = i % 3 == 0 ? PROT_NONE : PROT_READ, swap = i & 1;
        *word = 40;
        mprotect(page, 4096, prot);
        segv_count = 0;
        const uint64_t v = swap ? swap_x(word, 42) : add_same_reg(word, 2);
        CHECK(segv_count == 1 && segv_addr == (uint64_t)word && ((segv_insn >> 22) & 1) == (prot == PROT_NONE), "add or swap loop fault", segv_count, segv_insn);
        CHECK(v == (swap ? 40 : 42) && *word == 42, "add or swap loop after the fault", v, *word);
    }
}
// ── pairs ────────────────────────────────────────────────────────────────
static volatile uint64_t cell[2] __attribute__((aligned(16)));
static volatile uint32_t wcell[2] __attribute__((aligned(8)));
static void pair_values(void) {
    for (uint64_t i = 1; i < 200; ++i) {
        const uint64_t lo = i * 0x9e3779b97f4a7c15ull, hi = ~lo * 3, nlo = lo ^ 0xffff0000ffffull, nhi = hi + i;
        uint64_t a, b; uint32_t st;
        cell[0] = lo; cell[1] = hi;
        __asm__ volatile("ldaxp %0, %1, [%3]\n stlxp %w2, %4, %5, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(cell), "r"(nlo), "r"(nhi) : "memory");
        CHECK(a == lo && b == hi && !st && cell[0] == nlo && cell[1] == nhi, "X pair", a, cell[1]);
        // the base is loaded too, one register is stored twice, and the second result is dropped
        __asm__ volatile("mov x9, %2\n ldxp x9, %0, [x9]\n stxp %w1, %3, %3, [%2]\n eor %0, %0, x9" : "=&r"(a), "=&r"(st) : "r"(cell), "r"(lo) : "x9", "memory");
        CHECK(a == (nlo ^ nhi) && !st && cell[0] == lo && cell[1] == lo, "X pair that loads its base", a, cell[0]);
        __asm__ volatile("ldxp xzr, %0, [%2]\n stxp %w1, %3, xzr, [%2]" : "=&r"(b), "=&r"(st) : "r"(cell), "r"(hi) : "memory");
        CHECK(b == lo && !st && cell[0] == hi && cell[1] == 0, "X pair with XZR", b, cell[1]);
        // a store to either half in between makes the store-exclusive fail and leaves memory alone
        for (int half = 0; half < 2; ++half) {
            cell[0] = lo; cell[1] = hi;
            __asm__ volatile("ldxp %0, %1, [%3]\n str %4, [%3, %5]\n stxp %w2, %4, %4, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(cell), "r"(nlo), "r"((uint64_t)half * 8) : "memory");
            CHECK(st == 1 && cell[half] == nlo && cell[1 - half] == (half ? lo : hi), "store between an X pair", st, half);
        }
        wcell[0] = (uint32_t)lo; wcell[1] = (uint32_t)hi;
        a = b = ~0ull;
        __asm__ volatile("ldxp %w0, %w1, [%3]\n stlxp %w2, %w4, %w5, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(wcell), "r"(nlo), "r"(nhi) : "memory");
        CHECK(a == (uint32_t)lo && b == (uint32_t)hi && !st && wcell[0] == (uint32_t)nlo && wcell[1] == (uint32_t)nhi, "W pair", a, b);
        __asm__ volatile("ldaxp %w0, %w1, [%3]\n str %w4, [%3, #4]\n stxp %w2, %w4, %w4, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(wcell), "r"((uint32_t)~nhi) : "memory");
        CHECK(st == 1 && wcell[0] == (uint32_t)nlo && wcell[1] == (uint32_t)~nhi, "store between a W pair", st, wcell[0]);
    }
}
static volatile uint64_t pair_torn;
static void* pair_worker(void* unused) {
    (void)unused;
    barrier();
    for (int i = 0; i < 60000; ++i) {
        uint64_t a, b; uint32_t st;
        do { __asm__ volatile("ldaxp %0, %1, [%3]\n add %0, %0, #1\n sub %1, %1, #3\n stlxp %w2, %0, %1, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(cell) : "memory"); } while (st);
        do { __asm__ volatile("ldxp %0, %1, [%3]\n stxp %w2, %0, %1, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(cell) : "memory"); } while (st);  // a 16-byte read
        if (b != 0 - 3 * a) __atomic_add_fetch(&pair_torn, 1, __ATOMIC_RELAXED);
        do { __asm__ volatile("ldxp %w0, %w1, [%3]\n add %w0, %w0, #1\n add %w1, %w1, #2\n stxp %w2, %w0, %w1, [%3]" : "=&r"(a), "=&r"(b), "=&r"(st) : "r"(wcell) : "memory"); } while (st);
    }
    return 0;
}
static void pair_contention(void) {
    pthread_t t[THREADS];
    cell[0] = cell[1] = 0; wcell[0] = wcell[1] = 0; arrive = 0;
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], 0, pair_worker, 0);
    for (int i = 0; i < THREADS; ++i) pthread_join(t[i], 0);
    CHECK(cell[0] == 240000 && cell[1] == 0ull - 720000, "X pair counter", cell[0], cell[1]);
    CHECK(wcell[0] == 240000 && wcell[1] == 480000, "W pair counter", wcell[0], wcell[1]);
    CHECK(pair_torn == 0, "torn X pair", pair_torn, 0);
}
static void pair_faults(void) {
    uint64_t* q = (uint64_t*)(page + 256);
    for (int i = 0; i < 3; ++i) {
        const int prot = i == 1 ? PROT_NONE : PROT_READ;  // the load faults, or the store
        mprotect(page, 4096, PROT_READ | PROT_WRITE);
        q[0] = 10 + i; q[1] = 20 + i;
        mprotect(page, 4096, prot);
        segv_count = 0;
        uint64_t base = (uint64_t)q, a, b, keep; uint32_t st;
        __asm__ volatile("mov %3, #77\n 1: ldaxp %0, %1, [%4]\n add %0, %0, #1\n add %1, %1, %3\n stlxp %w2, %0, %1, [%4]\n cbnz %w2, 1b\n add %3, %3, #1"
                         : "=&r"(a), "=&r"(b), "=&r"(st), "=&r"(keep) : "r"(base) : "memory");
        CHECK(segv_count == 1 && segv_addr == base, "pair fault", segv_count, segv_addr);
        CHECK(q[0] == 11u + i && q[1] == 97u + i && a == q[0] && b == q[1] && keep == 78, "pair after a fault", q[0], q[1]);
    }
    mprotect(page, 4096, PROT_NONE);
    segv_count = 0;
    uint64_t a = (uint64_t)q, b;
    __asm__ volatile("ldxp %0, %1, [%0]\n clrex" : "+&r"(a), "=&r"(b) : : "memory");
    CHECK(segv_count == 1 && a == 13 && b == 99, "faulting pair that loads its base", a, b);
}

int main(void) {
    h = 1469598103934665603ull;
    single_cpu();
    static const uint64_t want = 0xbcc73c5d51090ef6ull;
    CHECK(h == want, "single-CPU hash", h, want);
    registers_across_exclusives();
    contention();
    faults();
    bit_set_values();
    bit_set_contention();
    bit_set_faults();
    op_loop_values();
    op_loop_contention();
    op_loop_faults();
    pair_values();
    pair_contention();
    pair_faults();
    printf("jit_llsc_native: %s\n", fails ? "FAILED" : "ALL PASS");
    return fails != 0;
}
