// test_userfaultfd_threads.c — threads write a range while it is registered, moved away and refilled, as ART's CMC GC
// does to linear alloc.
//
// Every page holds one counter per thread, so a write lost by a move, or a page filled with what the shadow held before
// it, shows as a wrong count. Thread 0 counts with atomics: bifrost-emu checks those in software and sees a move earlier
// than the plain accesses of the other threads, which fault on the host. Its SIGBUS handler then copies a page the
// others may still be writing. Portable: the same source runs natively as a host-kernel oracle.
//
// Build: make setup-tests. Argument: seconds (default 3). Exit 0 + "ALL PASS" = pass, 77 = no userfaultfd here.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

enum { PAGE = 4096, PAGES = 256, THREADS = 3, WORDS = PAGE / 8 };
static int uffd;
static char *arena, *shadow;  // the registered range and where its pages go
static atomic_int stop;
static atomic_long wrong, faults, passed[THREADS];

static void die(const char *what) {
    printf("FAIL %s (errno %d)\n", what, errno);
    fflush(stdout);
    _exit(1);
}

static void on_sigbus(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)context;
    uintptr_t at = (uintptr_t)info->si_addr & ~(uintptr_t)(PAGE - 1);
    if (at < (uintptr_t)arena || at >= (uintptr_t)arena + PAGES * PAGE) _exit(3);
    faults++;
    // ART's handler reads the moved page itself and installs what it made of it.
    static __thread uint64_t copy[WORDS] __attribute__((aligned(PAGE)));
    const volatile uint64_t *from = (const volatile uint64_t *)(shadow + (at - (uintptr_t)arena));
    for (int i = 0; i < WORDS; i++) copy[i] = from[i];
    struct uffdio_copy fill = {.dst = at, .src = (uintptr_t)copy, .len = PAGE};
    ioctl(uffd, UFFDIO_COPY, &fill);  // EEXIST or ENOENT: the access simply runs again
}

static void *count(void *argument) {
    const int slot = (int)(intptr_t)argument;
    uint64_t expected[PAGES] = {0};
    while (!stop)
        for (int p = 0; p < PAGES; p++) {
            volatile uint64_t *word = (volatile uint64_t *)(arena + p * PAGE) + slot;
            const uint64_t seen = slot ? *word : __atomic_fetch_add(word, 0, __ATOMIC_SEQ_CST);
            if (seen != expected[p]) {
                if (wrong++ < 5) printf("thread %d page %d: %ld, not %ld\n", slot, p, (long)seen, (long)expected[p]);
                expected[p] = seen;
            }
            ++expected[p];
            if (slot) *word = expected[p];
            else __atomic_fetch_add(word, 1, __ATOMIC_SEQ_CST);
            passed[slot]++;
        }
    return NULL;
}

int main(int argc, char **argv) {
    const double seconds = argc > 1 ? atof(argv[1]) : 3;
    uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | 1 /* UFFD_USER_MODE_ONLY */);
    if (uffd < 0) {
        printf("no userfaultfd (errno %d)\n", errno);
        return 77;
    }
    struct uffdio_api api = {.api = UFFD_API, .features = UFFD_FEATURE_SIGBUS};
    if (ioctl(uffd, UFFDIO_API, &api)) die("UFFDIO_API");
    struct sigaction action = {.sa_sigaction = on_sigbus, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &action, NULL);
    arena = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    shadow = mmap(NULL, PAGES * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED || shadow == MAP_FAILED) die("mmap");
    for (int p = 0; p < PAGES; p++) ((volatile uint64_t *)(arena + p * PAGE))[THREADS] = 1;  // no page is empty

    pthread_t threads[THREADS];
    for (long i = 0; i < THREADS; i++)
        if (pthread_create(&threads[i], NULL, count, (void *)i)) die("pthread_create");
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long moves = 0;
    do {
        struct uffdio_register range = {.range = {(uintptr_t)arena, PAGES * PAGE}, .mode = UFFDIO_REGISTER_MODE_MISSING};
        if (ioctl(uffd, UFFDIO_REGISTER, &range)) die("UFFDIO_REGISTER");
        if (mremap(arena, PAGES * PAGE, PAGES * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, shadow) != shadow)
            die("mremap");
        for (int p = 0; p < PAGES; p++) (void)*(volatile uint64_t *)(arena + p * PAGE);
        if (ioctl(uffd, UFFDIO_UNREGISTER, &range.range)) die("UFFDIO_UNREGISTER");
        // Each thread leaves its handler before the next move replaces the shadow (ART's checkpoint).
        for (int i = 0; i < THREADS; i++)
            for (const long at = passed[i]; passed[i] < at + 2;) sched_yield();
        moves++;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec + (now.tv_nsec - start.tv_nsec) / 1e9 < seconds);
    stop = 1;
    for (int i = 0; i < THREADS; i++) pthread_join(threads[i], NULL);
    printf("userfaultfd threads: %ld moves, %ld faults, %ld wrong counts: %s\n", moves, (long)faults, (long)wrong,
           wrong ? "FAILED" : "ALL PASS");
    return wrong != 0;
}
