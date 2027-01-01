// Locks in memory that processes share, and thread ids across processes: who holds a lock, what a waiter gets when its owner ends in
// any way, and where a signal for another process's thread goes. Also build natively to compare the contract with Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static struct Shared {
    volatile int tid[2], pid[2], step[4], result[8];
    volatile int word;
    pthread_mutex_t mutex;
} *shared;
static int failures;
static void check(int ok, const char* label) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}
static int until(volatile int* value) {
    for (int i = 0; i < 3000 && !*value; ++i) usleep(1000);
    return *value;
}
static void new_mutex(int type, int robust) {
    memset(shared, 0, sizeof(*shared));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_settype(&attr, type);
    if (robust) pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&shared->mutex, &attr);
}
static int lock_for(int ms) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += ms % 1000 * 1000000L;
    if (t.tv_nsec >= 1000000000) { ++t.tv_sec; t.tv_nsec -= 1000000000; }
    return pthread_mutex_timedlock(&shared->mutex, &t);
}
static void* call(void* f) { ((void (*)(void))f)(); return NULL; }
// `f` on the first worker of a new process: both processes of a case number their threads alike.
static pid_t start(void (*f)(void), int worker) {
    const pid_t child = fork();
    if (child) return child;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    pthread_t thread;
    if (worker) { pthread_create(&thread, NULL, call, (void*)f); pthread_join(thread, NULL); }
    else f();
    _exit(0);
}
static void finish(pid_t a, pid_t b) { waitpid(a, NULL, 0); waitpid(b, NULL, 0); }

static void holder(void) {
    pthread_mutex_lock(&shared->mutex);
    shared->step[0] = 1; until(&shared->step[1]);
    pthread_mutex_unlock(&shared->mutex);
}
static void intruder(void) {
    until(&shared->step[0]);
    shared->result[0] = pthread_mutex_trylock(&shared->mutex);
    shared->result[1] = pthread_mutex_unlock(&shared->mutex);
    shared->result[2] = lock_for(50);
    shared->step[1] = 1;
    shared->result[3] = lock_for(3000);
}
static void ownership(int type, const char* label) {
    new_mutex(type, 0);
    const pid_t a = start(holder, 1), b = start(intruder, 1);
    finish(a, b);
    check(shared->result[0] == EBUSY && shared->result[1] == EPERM && shared->result[2] == ETIMEDOUT && !shared->result[3], label);
}

enum End { THREAD_ENDS, EXIT_GROUP, KILLED, FAULT, EXEC, OTHER_THREAD_EXITS };
static enum End end;
static void owner(void) {
    pthread_mutex_lock(&shared->mutex);
    shared->step[0] = 1; until(&shared->step[1]);
    usleep(30000);  // let the waiter sleep
    switch (end) {
        case THREAD_ENDS: return;
        case EXIT_GROUP: _exit(0);
        case FAULT: raise(SIGSEGV); break;
        case EXEC: execl("/proc/self/exe", "test_shared_locks", "--sleep", (char*)NULL); break;
        case KILLED: case OTHER_THREAD_EXITS: for (;;) pause();
    }
}
static void owner_and_main(void) {
    pthread_t thread;
    pthread_create(&thread, NULL, call, (void*)owner);
    until(&shared->step[1]); usleep(60000);
    _exit(0);
}
static void waiter(void) {
    until(&shared->step[0]); shared->step[1] = 1;
    shared->result[0] = lock_for(2000);
    if (shared->result[0] == EOWNERDEAD) shared->result[1] = pthread_mutex_consistent(&shared->mutex);
    shared->result[2] = pthread_mutex_unlock(&shared->mutex);
}
static void owner_ends(enum End how, int worker, const char* label) {
    new_mutex(PTHREAD_MUTEX_NORMAL, 1);
    end = how;
    const pid_t b = start(waiter, 1), a = how == OTHER_THREAD_EXITS ? start(owner_and_main, 0) : start(owner, worker);
    if (how == KILLED) { until(&shared->step[1]); usleep(30000); kill(a, SIGKILL); }
    waitpid(b, NULL, 0);
    kill(a, SIGKILL);
    waitpid(a, NULL, 0);
    check(shared->result[0] == EOWNERDEAD && !shared->result[1] && !shared->result[2], label);
}
// A lock whose owner is alive stays taken, however long the wait.
static void owner_lives(void) {
    new_mutex(PTHREAD_MUTEX_NORMAL, 1);
    end = KILLED;
    const pid_t a = start(owner, 1);
    until(&shared->step[0]);
    const int result = lock_for(300);
    kill(a, SIGKILL); waitpid(a, NULL, 0);
    check(result == ETIMEDOUT, "a robust lock stays with an owner that lives");
}

static volatile sig_atomic_t received;
static void on_signal(int signo) { (void)signo; ++received; }
static void target(void) {
    signal(SIGUSR1, on_signal);
    shared->tid[0] = (int)syscall(SYS_gettid); shared->pid[0] = getpid();
    shared->step[0] = 1; until(&shared->step[1]);
    usleep(30000);
    shared->result[0] = received;
}
static void sender(void) {
    signal(SIGUSR1, on_signal);
    until(&shared->step[0]);
    const int tid = shared->tid[0], pid = shared->pid[0], own = (int)syscall(SYS_gettid);
    shared->result[1] = tid != own;
    shared->result[2] = syscall(SYS_tgkill, getpid(), tid, SIGUSR1) == -1 && errno == ESRCH;
    shared->result[3] = syscall(SYS_tgkill, pid, own, SIGUSR1) == -1 && errno == ESRCH;
    shared->result[4] = syscall(SYS_tgkill, pid, tid, SIGUSR1) == 0;
    usleep(30000);
    shared->result[5] = received;
    shared->step[1] = 1;
}
static void thread_ids(void) {
    memset(shared, 0, sizeof(*shared));
    const pid_t a = start(target, 1), b = start(sender, 1);
    finish(a, b);
    check(shared->result[1], "threads of two processes have different ids");
    check(shared->result[2] && shared->result[3], "tgkill checks that the thread belongs to the process");
    check(shared->result[4] && shared->result[0] == 1 && !shared->result[5], "a signal reaches the other process's thread");
}
static int fails_with(int error, volatile int* word, int op, const struct timespec* timeout, int bits) {
    errno = 0;
    return syscall(SYS_futex, word, op, 0, timeout, NULL, bits) == -1 && errno == error;
}
static void arguments(void) {
    const struct timespec long_ns = {0, 1000000000}, negative = {-1, 0};
    shared->word = 0;
    check(fails_with(EINVAL, &shared->word, FUTEX_WAIT, &long_ns, 0) && fails_with(EINVAL, &shared->word, FUTEX_WAIT, &negative, 0) &&
          fails_with(EINVAL, &shared->word, FUTEX_WAIT_BITSET, NULL, 0) && fails_with(EINVAL, &shared->word, FUTEX_WAKE_BITSET, NULL, 0) &&
          fails_with(EINVAL, (volatile int*)((char*)&shared->word + 1), FUTEX_WAKE, NULL, 0), "futex refuses bad arguments");
    check(syscall(SYS_set_robust_list, shared, 8) == -1 && errno == EINVAL, "set_robust_list checks the length");
}
int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--sleep")) { sleep(10); return 0; }
    setbuf(stdout, NULL); alarm(40);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    ownership(PTHREAD_MUTEX_RECURSIVE, "a recursive lock has one owner across processes");
    ownership(PTHREAD_MUTEX_ERRORCHECK, "an error-checking lock has one owner across processes");
    owner_ends(THREAD_ENDS, 1, "owner's thread ends");
    owner_ends(EXIT_GROUP, 1, "owner's process exits");
    owner_ends(OTHER_THREAD_EXITS, 0, "another thread ends the owner's process");
    owner_ends(FAULT, 1, "owner's process ends by a fault");
    owner_ends(KILLED, 1, "owner's process is killed");
    owner_ends(KILLED, 0, "a killed main thread was the owner");
    owner_ends(EXEC, 0, "owner starts another program");
    owner_lives();
    thread_ids();
    arguments();
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS"); return 0;
}
