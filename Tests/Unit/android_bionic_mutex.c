// Bionic's pthread_mutex_lock and pthread_mutex_unlock, whose simple case FrostJIT emits itself
// (External/frostjit/Source/FrostJIT/CodeGen/Native/NativeMutex.cpp). Freestanding, like android_bionic_memory.c: the pinned Bionic is
// linked, no host headers. It checks what a mutex holds after each call, what the calls return, who gets the lock, and where a bad
// mutex faults. Scripts/Android/test_android_native_mutex.sh runs it with the native path on, off and in the interpreter.
// With the argument `bench` it prints the time of a lock and unlock pair instead.
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long u64;
typedef struct { int words[10]; } mutex_t;   // pthread_mutex_t: 40 bytes, aligned to 4
typedef struct { int words[12]; } cond_t;    // pthread_cond_t
typedef struct { long sec, nsec; } timespec_t;
typedef struct { int flags; void* handler; u64 mask; void* restorer; } sigaction_t;
extern int printf(const char*, ...);
extern int strcmp(const char*, const char*);
extern int gettid(void);
extern void* mmap(void*, u64, int, int, int, long);
extern int mprotect(void*, u64, int);
extern int munmap(void*, u64);
extern int clock_gettime(int, timespec_t*);
extern int usleep(unsigned);
extern int sigaction(int, const sigaction_t*, sigaction_t*);
extern int sigsetjmp(long*, int);
extern void siglongjmp(long*, int) __attribute__((noreturn));
extern int pthread_create(u64*, const void*, void* (*)(void*), void*);
extern int pthread_join(u64, void**);
extern int pthread_mutexattr_init(long*);
extern int pthread_mutexattr_settype(long*, int);
extern int pthread_mutexattr_setpshared(long*, int);
extern int pthread_mutexattr_setprotocol(long*, int);
extern int pthread_mutex_init(mutex_t*, const long*);
extern int pthread_mutex_lock(mutex_t*);
extern int pthread_mutex_trylock(mutex_t*);
extern int pthread_mutex_timedlock(mutex_t*, const timespec_t*);
extern int pthread_mutex_unlock(mutex_t*);
extern int pthread_cond_wait(cond_t*, mutex_t*);
extern int pthread_cond_signal(cond_t*);

enum { NORMAL, RECURSIVE, ERRORCHECK };
enum { EPERM = 1, EBUSY = 16, EDEADLK = 35, ETIMEDOUT = 110, SIGSEGV = 11 };
enum { PAGE = 4096, READ = 1, WRITE = 2, EXEC = 4 };

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

static int (*volatile lock)(mutex_t*) = pthread_mutex_lock;
static int (*volatile unlock)(mutex_t*) = pthread_mutex_unlock;

static unsigned state(const mutex_t* m) { return *(const volatile u16*)m; }
static int owner(const mutex_t* m) { return ((const volatile int*)m)[1]; }
static void make(mutex_t* m, int type, int shared) {
    long attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, type);
    pthread_mutexattr_setpshared(&attr, shared);
    CHECK(pthread_mutex_init(m, &attr) == 0);
}
static void* pages(int count) { return mmap(0, (u64)count * PAGE, READ | WRITE, 0x22, -1, 0); }

typedef struct { int (*call)(mutex_t*); mutex_t* mutex; int result; } other_t;
static void* other_run(void* p) { other_t* o = p; o->result = o->call(o->mutex); return 0; }
static int from_other_thread(int (*call)(mutex_t*), mutex_t* m) {
    other_t o = {call, m, -1};
    u64 thread;
    pthread_create(&thread, 0, other_run, &o);
    pthread_join(thread, 0);
    return o.result;
}

// What one thread sees: the state word and the owner after each call, for a mutex at `m`.
static void one_thread(mutex_t* m, int type, int shared) {
    const unsigned free_state = (unsigned)type << 14 | (unsigned)shared << 13;
    const int me = type == NORMAL ? 0 : gettid();
    make(m, type, shared);
    for (int i = 0; i < 40; i++) {
        CHECK(lock(m) == 0 && state(m) == (free_state | 1) && owner(m) == me);
        CHECK(pthread_mutex_trylock(m) == (type == RECURSIVE ? 0 : EBUSY));
        if (type == RECURSIVE) {
            CHECK(lock(m) == 0 && state(m) == (free_state | 1 | 2 << 2));
            CHECK(unlock(m) == 0 && unlock(m) == 0 && state(m) == (free_state | 1) && owner(m) == me);
        }
        if (type == ERRORCHECK) CHECK(lock(m) == EDEADLK && state(m) == (free_state | 1));
        CHECK(unlock(m) == 0 && state(m) == free_state && owner(m) == 0);
        CHECK(unlock(m) == (type == NORMAL ? 0 : EPERM) && state(m) == free_state);
    }
    CHECK(lock(m) == 0);
    CHECK(from_other_thread(pthread_mutex_trylock, m) == EBUSY && state(m) == (free_state | 1));
    if (type != NORMAL) CHECK(from_other_thread(pthread_mutex_unlock, m) == EPERM && owner(m) == me);
    CHECK(unlock(m) == 0 && state(m) == free_state);
}

// Threads that fight over a mutex. The counters are plain, so a lock that lets two in loses counts, and a lost wake hangs.
enum { THREADS = 6 };
typedef struct { mutex_t* mutex; volatile long* counters; int rounds, type; volatile int bad; } fight_t;
static void* fight(void* p) {
    fight_t* f = p;
    const int me = gettid();
    for (int i = 0; i < f->rounds; i++) {
        if (lock(f->mutex)) f->bad = 1;
        const int again = f->type == RECURSIVE && i % 3 == 0;
        if (again && lock(f->mutex)) f->bad = 1;
        if (f->type != NORMAL && owner(f->mutex) != me) f->bad = 1;
        f->counters[0]++;
        for (volatile int spin = i % 7; spin; spin--) {}
        f->counters[1]++;
        if (i % 1024 == 0) usleep(50);  // long enough that the others go to sleep on it
        if (again && unlock(f->mutex)) f->bad = 1;
        if (unlock(f->mutex)) f->bad = 1;
        if (i % 5 == 0) for (volatile int spin = 60; spin; spin--) {}
    }
    return 0;
}
static void contention(int type, int shared, int rounds) {
    static mutex_t m;
    long counters[2] = {0, 0};
    make(&m, type, shared);
    fight_t f = {&m, counters, rounds, type, 0};
    u64 threads[THREADS];
    for (int i = 0; i < THREADS; i++) pthread_create(&threads[i], 0, fight, &f);
    for (int i = 0; i < THREADS; i++) pthread_join(threads[i], 0);
    CHECK(!f.bad && counters[0] == (long)THREADS * rounds && counters[1] == counters[0]);
    CHECK((state(&m) & 0x1fff) == 0 && owner(&m) == 0);
}

// Two threads take turns through a condition variable, whose wait releases and takes the mutex inside Bionic.
static mutex_t turn_mutex;
static cond_t turn_cond[2];
static int turn, turns;
static void* take_turns(void* p) {
    const int me = (int)(long)p;
    for (int i = 0; i < 2000; i++) {
        lock(&turn_mutex);
        while (turn != me) pthread_cond_wait(&turn_cond[me], &turn_mutex);
        turn = !me;
        turns++;
        pthread_cond_signal(&turn_cond[!me]);
        unlock(&turn_mutex);
    }
    return 0;
}

static long jump[40];  // sigjmp_buf
static volatile u64 fault_address;
static void on_fault(int number, u64* info, void* context) {
    (void)number; (void)context;
    fault_address = info[2];
    siglongjmp(jump, 1);
}
static u64 fault_of(int (*call)(mutex_t*), void* m) {
    fault_address = 0;
    if (sigsetjmp(jump, 1) == 0) { call(m); return 0; }
    return fault_address;
}

static void bad_places(void) {
    const sigaction_t action = {4 /* SA_SIGINFO */, (void*)on_fault, 0, 0};
    sigaction(SIGSEGV, &action, 0);
    CHECK(fault_of(lock, (void*)0x18) == 0x18 && fault_of(unlock, (void*)0x18) == 0x18);
    u8* p = pages(3);
    mutex_t* const m = (mutex_t*)(p + 64);
    for (int type = NORMAL; type <= ERRORCHECK; type++) {
        // Readable but not writable: the swap faults, and the mutex is untouched.
        make(m, type, 0);
        mprotect(p, PAGE, READ);
        CHECK(fault_of(lock, m) == (u64)m && (state(m) & 0x1fff) == 0);
        mprotect(p, PAGE, READ | WRITE);
        CHECK(lock(m) == 0);
        mprotect(p, PAGE, READ);
        CHECK(fault_of(unlock, m) == (u64)m + (type == NORMAL ? 0 : 4) && (state(m) & 0x1fff) == 1);
        mprotect(p, PAGE, READ | WRITE);
        CHECK(owner(m) == (type == NORMAL ? 0 : gettid()) && unlock(m) == 0);
        // State and owner on two pages, then the second one read-only: the state is taken and the owner's store faults.
        mutex_t* const split = (mutex_t*)(p + 2 * PAGE - 4);
        one_thread(split, type, 0);
        if (type != NORMAL) {
            mprotect(p + 2 * PAGE, PAGE, READ);
            CHECK(fault_of(lock, split) == (u64)split + 4 && (state(split) & 0x1fff) == 1 && owner(split) == 0);
            mprotect(p + 2 * PAGE, PAGE, READ | WRITE);
        }
    }
    mprotect(p, PAGE, 0);
    CHECK(fault_of(lock, m) == (u64)m && fault_of(unlock, m) == (u64)m);
    munmap(p, 3 * PAGE);
    CHECK(fault_of(lock, m) == (u64)m);
}

// A program that writes its own code over pthread_mutex_lock, as hooking libraries do, gets its own code.
static void hooked(void) {
    static mutex_t m;
    make(&m, RECURSIVE, 0);
    for (int i = 0; i < 5000; i++) { lock(&m); unlock(&m); }
    unsigned* const code = (unsigned*)pthread_mutex_lock;
    void* const page = (void*)((u64)code & ~(u64)(PAGE - 1));
    const unsigned old[2] = {code[0], code[1]};
    CHECK(mprotect(page, 2 * PAGE, READ | WRITE | EXEC) == 0);
    code[0] = 0x528009a0;  // mov w0, #77
    code[1] = 0xd65f03c0;  // ret
    __builtin___clear_cache((char*)code, (char*)(code + 2));
    CHECK(lock(&m) == 77 && state(&m) == 0x4000);
    code[0] = old[0];
    code[1] = old[1];
    __builtin___clear_cache((char*)code, (char*)(code + 2));
    mprotect(page, 2 * PAGE, READ | EXEC);
    CHECK(lock(&m) == 0 && state(&m) == 0x4001 && unlock(&m) == 0);
}
void __clear_cache(void* begin, void* end) {
    for (u64 at = (u64)begin & ~63ul; at < (u64)end; at += 4) __asm__ volatile("dc cvau, %0" :: "r"(at));
    __asm__ volatile("dsb ish");
    for (u64 at = (u64)begin & ~63ul; at < (u64)end; at += 4) __asm__ volatile("ic ivau, %0" :: "r"(at));
    __asm__ volatile("dsb ish; isb");
}

static void* idle(void* p) { usleep(1000); return p; }
static double now(void) { timespec_t t; clock_gettime(1, &t); return (double)t.sec * 1e9 + (double)t.nsec; }
static void bench(void) {
    static const char* const names[] = {"plain", "recursive", "error-checking"};
    static mutex_t m;
    u64 thread;
    pthread_create(&thread, 0, idle, 0);  // multithreaded code, as in every app
    pthread_join(thread, 0);
    for (int type = NORMAL; type <= ERRORCHECK; type++) {
        make(&m, type, 0);
        double best = 1e30;
        for (int round = 0; round < 12; round++) {
            const double start = now();
            for (int i = 0; i < 400000; i++) { pthread_mutex_lock(&m); pthread_mutex_unlock(&m); }
            const double took = (now() - start) / 400000;
            if (round && took < best) best = took;
        }
        printf("%s: %.2f ns a pair\n", names[type], best);
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "bench") == 0) { bench(); return 0; }
    static mutex_t m[2];
    for (int type = NORMAL; type <= ERRORCHECK; type++)
        for (int shared = 0; shared < 2; shared++) {
            one_thread(&m[0], type, shared);
            one_thread((mutex_t*)((u8*)m + 4), type, shared);
            contention(type, shared, 6000);
        }
    // Priority inheritance keeps its own layout; the native path leaves it alone.
    long attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setprotocol(&attr, 1);
    CHECK(pthread_mutex_init(&m[0], &attr) == 0 && state(&m[0]) == 0xc000);
    for (int i = 0; i < 40; i++) CHECK(lock(&m[0]) == 0 && ((int*)&m[0])[2] == gettid() && unlock(&m[0]) == 0 && ((int*)&m[0])[2] == 0);
    // A timed lock on a mutex someone else holds gives up, and marks it as waited for: the unlock has to wake.
    make(&m[0], RECURSIVE, 0);
    CHECK(from_other_thread(pthread_mutex_lock, &m[0]) == 0);
    timespec_t until;
    clock_gettime(0, &until);
    until.nsec += 2000000;
    if (until.nsec >= 1000000000) { until.nsec -= 1000000000; until.sec++; }
    CHECK(pthread_mutex_timedlock(&m[0], &until) == ETIMEDOUT && state(&m[0]) == 0x4002);
    make(&turn_mutex, NORMAL, 0);
    u64 threads[2];
    for (long i = 0; i < 2; i++) pthread_create(&threads[i], 0, take_turns, (void*)i);
    for (int i = 0; i < 2; i++) pthread_join(threads[i], 0);
    CHECK(turns == 4000);
    bad_places();
    hooked();
    if (failures) { printf("android_bionic_mutex: %d of %d checks failed\n", failures, checks); return 1; }
    printf("android_bionic_mutex: %d checks: ALL PASS\n", checks);
    return 0;
}
