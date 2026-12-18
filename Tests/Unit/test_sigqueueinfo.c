// rt_sigqueueinfo and rt_tgsigqueueinfo (Linux kernel/signal.c): the caller's siginfo is delivered as
// given, to the calling thread, another thread or the process, and a queued signal that was blocked
// arrives as soon as it is unblocked. The first case is Crashpad's re-raise (WebView, Crashlytics): a
// SIGSEGV handler restores the previous handler and queues the signal to its own thread, then returns.
// The signal must reach the restored handler at rt_sigreturn, before the faulting load runs again.
// Bifrost used to answer rt_tgsigqueueinfo with ENOSYS, and Crashpad then ended the app with _exit(191).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); failures++; } } while (0)

static long tgsigqueue(pid_t tgid, pid_t tid, int sig, siginfo_t *info) {
    return syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, info);
}
static pid_t thread_id(void) { return (pid_t)syscall(SYS_gettid); }
// What glibc's pthread_sigqueue sends (musl has none): SI_QUEUE with the caller's pid, uid and the value.
static long queue_to_thread(pid_t tid, int sig, int value) {
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_code = SI_QUEUE;
    info.si_pid = getpid();
    info.si_uid = getuid();
    info.si_value.sival_int = value;
    return tgsigqueue(getpid(), tid, sig, &info);
}

// ── Crash re-raise ──────────────────────────────────────────────────────
#define MARKER_ADDR ((void *)0x5a5a000)
static void *bad_page;
static volatile int first_calls, second_calls, second_code;
static void *volatile second_addr;
static volatile uint64_t fault_pc, second_pc;
static struct sigaction second_action;

static void second_handler(int sig, siginfo_t *info, void *raw) {
    (void)sig;
    ucontext_t *uc = raw;
    second_calls++;
    second_addr = info->si_addr;
    second_code = info->si_code;
    second_pc = uc->uc_mcontext.pc;
    uc->uc_mcontext.pc += 4;  // step over the load
}

static void first_handler(int sig, siginfo_t *info, void *raw) {
    (void)sig;
    ucontext_t *uc = raw;
    first_calls++;
    fault_pc = uc->uc_mcontext.pc;
    sigaction(SIGSEGV, &second_action, NULL);
    siginfo_t copy = *info;
    copy.si_addr = MARKER_ADDR;  // tells the queued signal apart from a second fault
    if (tgsigqueue(getpid(), thread_id(), SIGSEGV, &copy) != 0) _exit(3);
}

static void test_crash_reraise(void) {
    struct sigaction first;
    memset(&first, 0, sizeof(first));
    first.sa_sigaction = first_handler;
    first.sa_flags = SA_SIGINFO;
    sigemptyset(&first.sa_mask);
    memset(&second_action, 0, sizeof(second_action));
    second_action.sa_sigaction = second_handler;
    second_action.sa_flags = SA_SIGINFO;
    sigemptyset(&second_action.sa_mask);
    sigaction(SIGSEGV, &first, NULL);
    bad_page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(bad_page, 4096);
    uint64_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(bad_page) : "memory");
    (void)value;
    CHECK(first_calls == 1, "re-raise: first handler ran once");
    CHECK(second_calls == 1, "re-raise: restored handler ran once (queued signal, not a second fault)");
    CHECK(second_addr == MARKER_ADDR, "re-raise: restored handler got the queued si_addr");
    CHECK(second_code == SEGV_MAPERR, "re-raise: restored handler got the queued si_code");
    CHECK(second_pc == fault_pc, "re-raise: delivered at rt_sigreturn, at the faulting instruction");
    signal(SIGSEGV, SIG_DFL);
}

// ── sigqueue values ─────────────────────────────────────────────────────
static volatile int usr_calls, usr_code, usr_value;
static volatile pid_t usr_pid, usr_tid;

static void usr_handler(int sig, siginfo_t *info, void *raw) {
    (void)sig; (void)raw;
    usr_code = info->si_code;
    usr_value = info->si_value.sival_int;
    usr_pid = info->si_pid;
    usr_tid = thread_id();
    __atomic_add_fetch(&usr_calls, 1, __ATOMIC_SEQ_CST);
}

static volatile pid_t worker_tid;
static volatile int worker_stop;

static void *worker(void *arg) {
    (void)arg;
    worker_tid = thread_id();
    while (!__atomic_load_n(&worker_stop, __ATOMIC_SEQ_CST)) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static int wait_for_calls(int want) {
    for (int i = 0; i < 5000 && __atomic_load_n(&usr_calls, __ATOMIC_SEQ_CST) < want; i++) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    return __atomic_load_n(&usr_calls, __ATOMIC_SEQ_CST) >= want;
}

static void test_values(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = usr_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGUSR2, &action, NULL);

    // Process-directed (rt_sigqueueinfo): the caller does not block it, so it runs before sigqueue returns.
    CHECK(sigqueue(getpid(), SIGUSR1, (union sigval){.sival_int = 0x1234}) == 0, "sigqueue returns 0");
    CHECK(usr_calls == 1, "sigqueue: handler ran in the caller");
    CHECK(usr_code == SI_QUEUE && usr_value == 0x1234, "sigqueue: SI_QUEUE and si_value");
    CHECK(usr_pid == getpid(), "sigqueue: si_pid");

    // Thread-directed to another thread, as pthread_sigqueue does.
    pthread_t thread;
    pthread_create(&thread, NULL, worker, NULL);
    while (!__atomic_load_n(&worker_tid, __ATOMIC_SEQ_CST)) sched_yield();
    CHECK(queue_to_thread(worker_tid, SIGUSR2, 0x777) == 0, "thread queue returns 0");
    CHECK(wait_for_calls(2), "thread queue: other thread's handler ran");
    CHECK(usr_tid == worker_tid, "thread queue: ran on the target thread");
    CHECK(usr_code == SI_QUEUE && usr_value == 0x777, "thread queue: SI_QUEUE and si_value");

    // Kernel rules (do_rt_tgsigqueueinfo): checked while the worker exists.
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    info.si_code = SI_QUEUE;
    errno = 0;
    CHECK(tgsigqueue(getpid(), 0, SIGUSR1, &info) == -1 && errno == EINVAL, "tid 0 is EINVAL");
    errno = 0;
    CHECK(tgsigqueue(getpid(), 999999, SIGUSR1, &info) == -1 && errno == ESRCH, "unknown tid is ESRCH");
    errno = 0;
    CHECK(tgsigqueue(getpid(), thread_id(), 65, &info) == -1 && errno == EINVAL, "signal 65 is EINVAL");
    errno = 0;
    CHECK(tgsigqueue(getpid(), thread_id(), SIGUSR1, bad_page) == -1 && errno == EFAULT, "unmapped siginfo is EFAULT");
    CHECK(tgsigqueue(getpid(), worker_tid, 0, &info) == 0, "signal 0 probes the thread");
    info.si_code = SI_USER;
    errno = 0;
    CHECK(tgsigqueue(getpid(), worker_tid, SIGUSR1, &info) == -1 && errno == EPERM,
          "a kernel si_code to another thread is EPERM");
    __atomic_store_n(&worker_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(thread, NULL);

    // Blocked, then unblocked: the queued signal keeps its siginfo and runs before sigprocmask returns.
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    CHECK(queue_to_thread(thread_id(), SIGUSR1, 0x42) == 0, "queue to self while blocked");
    CHECK(usr_calls == 2, "blocked: not delivered yet");
    sigprocmask(SIG_SETMASK, &old, NULL);
    CHECK(usr_calls == 3, "unblocked: delivered before sigprocmask returned");
    CHECK(usr_code == SI_QUEUE && usr_value == 0x42, "unblocked: SI_QUEUE and si_value");
}

// ── thread-directed signals keep SI_TKILL and the sender ────────────────
static volatile sig_atomic_t tkill_code, tkill_pid, tkill_uid, tkill_calls;
static void tkill_handler(int sig, siginfo_t *info, void *raw) {
    (void)sig; (void)raw;
    tkill_code = info->si_code;
    tkill_pid = info->si_pid;
    tkill_uid = info->si_uid;
    tkill_calls++;
}

static void test_thread_directed_siginfo(void) {
    struct sigaction action, old_action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = tkill_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, &old_action);
    const int tid = (int)thread_id();

    // Unblocked: the handler runs with SI_TKILL and the sender's pid and uid.
    tkill_calls = 0;
    CHECK(syscall(SYS_tkill, tid, SIGUSR1) == 0, "tkill returns 0");
    CHECK(tkill_calls == 1 && tkill_code == SI_TKILL && tkill_pid == getpid() && tkill_uid == getuid(),
          "tkill: SI_TKILL and sender pid/uid");

    // Blocked: the signal is queued, seen by rt_sigpending, and dequeued with the same siginfo.
    sigset_t set, previous;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &previous);
    tkill_calls = 0;
    CHECK(syscall(SYS_tgkill, getpid(), tid, SIGUSR1) == 0, "tgkill returns 0");
    CHECK(tkill_calls == 0, "blocked tgkill: not delivered yet");
    uint64_t pending = 0;
    CHECK(syscall(SYS_rt_sigpending, &pending, sizeof(pending)) == 0, "rt_sigpending");
    CHECK((pending & (1ULL << (SIGUSR1 - 1))) != 0, "rt_sigpending sees the queued tkill");
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    struct timespec none = {0, 0};
    CHECK(sigtimedwait(&set, &info, &none) == SIGUSR1, "sigtimedwait takes the queued tkill");
    CHECK(info.si_code == SI_TKILL && info.si_pid == getpid() && info.si_uid == getuid(),
          "queued tkill: SI_TKILL and sender pid/uid");
    CHECK(syscall(SYS_rt_sigpending, &pending, sizeof(pending)) == 0 &&
          (pending & (1ULL << (SIGUSR1 - 1))) == 0, "rt_sigpending clears after take");
    sigprocmask(SIG_SETMASK, &previous, NULL);
    sigaction(SIGUSR1, &old_action, NULL);
}

// ── process-wide realtime signals queue separately ───────────────────────
static void test_realtime_queue(void) {
    const int rt = SIGRTMIN;
    sigset_t set, previous;
    sigemptyset(&set);
    sigaddset(&set, rt);
    sigprocmask(SIG_BLOCK, &set, &previous);
    union sigval first = {.sival_int = 0x111}, second = {.sival_int = 0x222};
    CHECK(sigqueue(getpid(), rt, first) == 0, "rt sigqueue first");
    CHECK(sigqueue(getpid(), rt, second) == 0, "rt sigqueue second");
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    struct timespec none = {0, 0};
    CHECK(sigtimedwait(&set, &info, &none) == rt && info.si_code == SI_QUEUE &&
          info.si_value.sival_int == 0x111, "rt first value kept");
    memset(&info, 0, sizeof(info));
    CHECK(sigtimedwait(&set, &info, &none) == rt && info.si_code == SI_QUEUE &&
          info.si_value.sival_int == 0x222, "rt second value kept in order");
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

int main(void) {
    test_crash_reraise();
    test_values();
    test_thread_directed_siginfo();
    test_realtime_queue();
    if (failures) return 1;
    printf("ALL PASS\n");
    return 0;
}
