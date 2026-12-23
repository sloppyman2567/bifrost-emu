// test_call_cost.c — what a game does every frame must not cost more because the game is big.
//
// Every call is timed in a small process and again in one of a game's size: thousands of mappings, shared files, open
// files, threads and translated functions. The two are compared with each other, so the speed of the machine doesn't
// matter. 2.2.0 listed every mapping to answer /proc/self/statm, which Unity reads up to 100 times a second, and no test
// noticed. Plain C: built natively it compares with the host kernel, without the part about translated code.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { FUTEX_WAKE_PRIVATE_OP = 129, MAPPINGS = 6000, SHARED = 1500, FILES = 400, THREADS = 60, FUNCTIONS = 20000 };
static long page;
static char text[4096], path[] = "/tmp/bifrost-call-cost-XXXXXX", *spare;
static int file, event, epoll, ends[2];

static void slurp(const char *name) {
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    (void)!read(fd, text, sizeof text);
    close(fd);
}
static void protect(void) { mprotect(spare, page, PROT_READ); mprotect(spare, page, PROT_READ | PROT_WRITE); }
// A game's mappings change all the time, so an answer kept from the last read is no use: they change before each one here.
static void statm(void) { protect(); slurp("/proc/self/statm"); }
static void stat_file(void) { protect(); slurp("/proc/self/stat"); }
static void status(void) { protect(); slurp("/proc/self/status"); }
static void meminfo(void) { slurp("/proc/meminfo"); }
static void thread_stat(void) {
    char name[64];
    protect();
    snprintf(name, sizeof name, "/proc/self/task/%ld/stat", syscall(SYS_gettid));
    slurp(name);
}
static void read_file(void) { slurp(path); }
static void missing_file(void) { (void)!access("/no/such/file", R_OK); }
static void stat_path(void) { struct stat s; stat(path, &s); }
static void clock_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); }
static void thread_time(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); }
static void usage(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); }
static void system_info(void) { struct sysinfo s; sysinfo(&s); }
static void yield(void) { sched_yield(); }
static void futex_wake(void) { static int word; syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE_OP, 1, 0, 0, 0); }
static void map_memory(void) {
    char *p = mmap(0, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[0] = p[page] = 1;
    munmap(p, 4 * page);
}
static void map_file(void) { munmap(mmap(0, page, PROT_READ, MAP_PRIVATE, file, 0), page); }
static void discard(void) { spare[0] = 1; madvise(spare, page, MADV_DONTNEED); }
static void resident(void) { unsigned char v[4]; mincore(spare, 4 * page, v); }
static void grow(void) {
    char *p = mmap(0, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(mremap(p, page, 8 * page, MREMAP_MAYMOVE), 8 * page);
}
static void count_event(void) { uint64_t v = 1; (void)!write(event, &v, 8); (void)!read(event, &v, 8); }
static void wait_epoll(void) { struct epoll_event e; epoll_wait(epoll, &e, 1, 0); }
static void wait_poll(void) { struct pollfd p = {event, POLLIN, 0}; poll(&p, 1, 0); }
static void use_pipe(void) { (void)!write(ends[1], text, 64); (void)!read(ends[0], text, 64); }
static void block_signals(void) {
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    sigprocmask(SIG_SETMASK, &old, 0);
}
static void on_signal(int s) { (void)s; }
static void take_signal(void) { raise(SIGUSR2); }
static void copy_descriptor(void) { close(dup(event)); }
static void *nothing(void *p) { return p; }
static void start_thread(void) { pthread_t t; if (!pthread_create(&t, 0, nothing, 0)) pthread_join(t, 0); }
static void copy_memory(void) {
    char to[64];
    struct iovec a = {to, 64}, b = {text, 64};
    syscall(SYS_process_vm_readv, getpid(), &a, 1L, &b, 1L, 0L);
}
#ifdef __aarch64__
// Small functions, `mov w0, #n; ret`. One is rewritten and called again: new code beside a lot of old code.
static uint32_t *code;
static int call(int i) { return ((int (*)(void))(code + 2 * i))(); }
static void put_function(int i, unsigned n) {
    code[2 * i] = 0x52800000u | (n & 0xffff) << 5;
    code[2 * i + 1] = 0xd65f03c0u;
}
static void new_code(void) {
    static unsigned n;
    put_function(0, ++n);
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    if (call(0) != (int)(n & 0xffff)) { puts("FAIL new code did not run"); exit(1); }
}
#endif
static const struct { const char *name; void (*run)(void); } calls[] = {
#define CALL(f) {#f, f}
    CALL(statm), CALL(stat_file), CALL(status), CALL(meminfo), CALL(thread_stat), CALL(read_file), CALL(missing_file),
    CALL(stat_path), CALL(clock_now), CALL(thread_time), CALL(usage), CALL(system_info), CALL(yield), CALL(futex_wake),
    CALL(map_memory), CALL(map_file), CALL(protect), CALL(discard), CALL(resident), CALL(grow), CALL(count_event),
    CALL(wait_epoll), CALL(wait_poll), CALL(use_pipe), CALL(block_signals), CALL(take_signal), CALL(copy_descriptor),
    CALL(start_thread), CALL(copy_memory),
#ifdef __aarch64__
    CALL(new_code),
#endif
};
enum { CALLS = sizeof calls / sizeof *calls };
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}
// Microseconds of one call: the best of many short batches, so what else the machine does hardly shows.
static double cost(void (*run)(void)) {
    double best = 1e18, took = 0;
    int n = 1;
    for (int i = 0; i < 20; i++) run();
    for (;; n *= 2) {
        const double start = now();
        for (int i = 0; i < n; i++) run();
        took = now() - start;
        if (took > 200 || n >= 4096) break;
    }
    for (int round = 0; round < 15; round++) {
        const double start = now();
        for (int i = 0; i < n; i++) run();
        took = (now() - start) / n;
        if (took < best) best = took;
    }
    return best;
}
static void *sleeper(void *p) { pause(); return p; }
static void become_big(void) {
    char *area = mmap(0, 2L * MAPPINGS * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (long i = 0; i < MAPPINGS; i++) { area[2 * i * page] = 1; mprotect(area + 2 * i * page, page, PROT_READ); }
    for (int i = 0; i < SHARED; i++) mmap(0, (1 + i % 3) * page, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    for (int i = 0; i < FILES; i++) (void)!dup(file);
    pthread_attr_t small;
    pthread_attr_init(&small);
    pthread_attr_setstacksize(&small, 65536);
    for (int i = 0; i < THREADS; i++) { pthread_t t; pthread_create(&t, &small, sleeper, 0); }
#ifdef __aarch64__
    for (int i = 1; i < FUNCTIONS; i++) put_function(i, i);
    __builtin___clear_cache((char *)code, (char *)(code + 2 * FUNCTIONS));
    for (int i = 1; i < FUNCTIONS; i++) if (call(i) != (i & 0xffff)) { puts("FAIL a translated function"); exit(1); }
#endif
    usleep(50000);  // the threads go to sleep
}
int main(void) {
    double small[CALLS];
    int failures = 0;
    page = sysconf(_SC_PAGESIZE);
    signal(SIGUSR2, on_signal);
    file = mkstemp(path);
    event = eventfd(0, EFD_NONBLOCK);
    epoll = epoll_create1(0);
    struct epoll_event e = {EPOLLIN, {0}};
    epoll_ctl(epoll, EPOLL_CTL_ADD, event, &e);
    spare = mmap(0, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (file < 0 || ftruncate(file, 4 * page) || pipe(ends) || spare == MAP_FAILED) { puts("FAIL setup"); return 1; }
#ifdef __aarch64__
    code = mmap(0, 8L * FUNCTIONS, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    for (int i = 0; i < CALLS; i++) small[i] = cost(calls[i].run);
    become_big();
    for (int i = 0; i < CALLS; i++) {
        const double limit = 3 * small[i] + 20;
        double big = cost(calls[i].run);
        for (int again = 0; big > limit && again < 3; again++) { usleep(200000); big = cost(calls[i].run); }
        printf("%-16s %8.2f us, in a big process %8.2f us%s\n", calls[i].name, small[i], big, big > limit ? "  FAIL" : "");
        failures += big > limit;
    }
    unlink(path);
    puts(failures ? "test_call_cost: FAILED" : "test_call_cost: ALL PASS");
    fflush(stdout);
    _exit(failures != 0);  // the sleeping threads stay behind
}
