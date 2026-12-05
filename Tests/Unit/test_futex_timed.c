// test_futex_timed.c — timed futex waits with no other thread to wake them.
//
// Bifrost returned 0 at once from a futex wait while no other thread was
// alive, so a lone thread's timed wait never slept, and glibc's sem_timedwait
// on an empty semaphore spun forever: only the kernel's ETIMEDOUT ends it.
//
// Runs under both JIT and --no-jit, and on a native arm64 kernel;
// "checks passed" is the pass marker.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int checks = 0, failures = 0;

static void check(int cond, const char* what) {
    checks++;
    printf("%s: %s\n", cond ? "OK  " : "FAIL", what);
    if (!cond) failures++;
}

static unsigned word = 1;
static volatile sig_atomic_t alarms = 0;

static void on_alarm(int sig) {
    (void)sig;
    alarms++;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct timespec after_ms(clockid_t clock, long ms) {
    struct timespec t;
    clock_gettime(clock, &t);
    t.tv_nsec += ms * 1000000;
    t.tv_sec += t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    return t;
}

// A wait on the unchanged word that must sleep for `ms` and end in ETIMEDOUT.
static int times_out(int op, const struct timespec* limit, long ms) {
    const long start = now_ms();
    errno = 0;
    const long r = syscall(SYS_futex, &word, op, 1, limit, NULL, FUTEX_BITSET_MATCH_ANY);
    return r == -1 && errno == ETIMEDOUT && now_ms() - start >= ms - 5;
}

static int relative_times_out(void) {
    const struct timespec limit = {0, 100000000};
    return times_out(FUTEX_WAIT_PRIVATE, &limit, 100);
}

static void* nothing(void* arg) { return arg; }

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    check(relative_times_out(), "relative timeout sleeps, then ETIMEDOUT");

    struct timespec deadline = after_ms(CLOCK_MONOTONIC, 100);
    check(times_out(FUTEX_WAIT_BITSET_PRIVATE, &deadline, 100), "absolute monotonic deadline");
    deadline = after_ms(CLOCK_REALTIME, 100);
    check(times_out(FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME, &deadline, 100), "absolute realtime deadline");

    struct sigaction sa = {0};
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    const struct itimerval soon = {{0, 0}, {0, 50000}};
    const struct timespec far = {5, 0};
    setitimer(ITIMER_REAL, &soon, NULL);
    const long start = now_ms();
    errno = 0;
    const long r = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &far, NULL, 0);
    check(r == -1 && errno == EINTR && alarms == 1 && now_ms() - start < 3000, "a signal ends the wait with EINTR");

    sem_t sem;
    sem_init(&sem, 0, 0);
    deadline = after_ms(CLOCK_REALTIME, 100);
    errno = 0;
    check(sem_timedwait(&sem, &deadline) == -1 && errno == ETIMEDOUT, "sem_timedwait on an empty semaphore");

    pthread_t thread;
    pthread_create(&thread, NULL, nothing, NULL);
    pthread_join(thread, NULL);
    check(relative_times_out(), "alone again after a thread was joined");

    const pid_t child = fork();
    if (child == 0) _exit(relative_times_out() ? 0 : 1);
    int status = -1;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "in a fork child");

    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures != 0;
}
