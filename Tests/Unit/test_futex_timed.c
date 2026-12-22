// test_futex_timed.c — timed futex waits with no other thread to wake them, and wakes that arrive as a wait's time runs out.
//
// Bifrost returned 0 at once from a futex wait while no other thread was
// alive, so a lone thread's timed wait never slept, and glibc's sem_timedwait
// on an empty semaphore spun forever: only the kernel's ETIMEDOUT ends it.
//
// Its first thread also interrupts an untimed wait every 100 ms to look for signals. A wake at that moment was taken for the
// end of the 100 ms and lost, so pthread_join could sleep forever. The same mistake made a woken thread report ETIMEDOUT.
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

static long long now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

// Sleeps until shortly before `when` and spins for the rest: a sleep alone is not exact enough to hit the race.
static void until_ns(long long when) {
    const long long left = when - now_ns() - 1000000;
    if (left > 0) nanosleep(&(struct timespec){left / 1000000000, left % 1000000000}, NULL);
    while (now_ns() < when) {}
}

static unsigned raced;                        // 1 while the waiter should sleep
static long long wait_start;                  // when the wait in progress began, 0 between waits
static int answers;                           // waits that ended
static int lost;
enum { LOOKS = 30, DEADLINES = 200 };

// Wakes the first thread once, 100 ms and a little after each wait began. A wait that has not ended half a second later lost
// its wake; it is woken again so that the test can go on.
static void* wake_at_the_look(void* arg) {
    for (int i = 0; i < LOOKS; ++i) {
        long long start;
        while (!(start = __atomic_exchange_n(&wait_start, 0, __ATOMIC_ACQ_REL))) usleep(100);
        until_ns(start + 100000000 + i * 5000);
        __atomic_store_n(&raced, 0, __ATOMIC_RELEASE);
        syscall(SYS_futex, &raced, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        for (int ms = 0; __atomic_load_n(&answers, __ATOMIC_ACQUIRE) <= i; ++ms) {
            if (ms == 500) ++lost;
            if (ms >= 500) syscall(SYS_futex, &raced, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
            usleep(1000);
        }
    }
    return arg;
}

static int no_wake_is_lost(void) {
    pthread_t waker;
    pthread_create(&waker, NULL, wake_at_the_look, NULL);
    for (int i = 0; i < LOOKS; ++i) {
        __atomic_store_n(&raced, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&wait_start, now_ns(), __ATOMIC_RELEASE);
        while (__atomic_load_n(&raced, __ATOMIC_ACQUIRE)) syscall(SYS_futex, &raced, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0);
        __atomic_store_n(&answers, i + 1, __ATOMIC_RELEASE);
    }
    pthread_join(waker, NULL);
    if (lost) printf("      %d of %d wakes were lost\n", lost, LOOKS);
    return lost == 0;
}

static int timed_out[DEADLINES];

static void* wait_five_ms(void* arg) {
    const struct timespec limit = {0, 5000000};
    for (int i = 0; i < DEADLINES; ++i) {
        __atomic_store_n(&wait_start, now_ns(), __ATOMIC_RELEASE);
        errno = 0;
        timed_out[i] = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &limit, NULL, 0) == -1 && errno == ETIMEDOUT;
        __atomic_store_n(&answers, i + 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&answers, __ATOMIC_ACQUIRE)) usleep(50);
    }
    return arg;
}

// FUTEX_WAKE says how many waiters it woke. A waiter it counted must not say that its time ran out.
static int a_woken_wait_has_no_timeout(void) {
    pthread_t waiter;
    int wrong = 0;
    __atomic_store_n(&answers, 0, __ATOMIC_RELEASE);
    pthread_create(&waiter, NULL, wait_five_ms, NULL);
    for (int i = 0; i < DEADLINES; ++i) {
        long long start;
        while (!(start = __atomic_exchange_n(&wait_start, 0, __ATOMIC_ACQ_REL))) {}
        until_ns(start + 5000000 + i % 40 * 3000);
        const long woken = syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        while (!__atomic_load_n(&answers, __ATOMIC_ACQUIRE)) usleep(50);
        wrong += woken == 1 && timed_out[i];
        __atomic_store_n(&answers, 0, __ATOMIC_RELEASE);
    }
    pthread_join(waiter, NULL);
    if (wrong) printf("      %d of %d waits were woken and reported ETIMEDOUT\n", wrong, DEADLINES);
    return wrong == 0;
}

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

    check(no_wake_is_lost(), "a wake 100 ms into the first thread's wait is not lost");
    check(a_woken_wait_has_no_timeout(), "a wait that was woken at its deadline returns 0");

    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures != 0;
}
