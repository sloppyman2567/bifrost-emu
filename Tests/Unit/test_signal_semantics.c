// test_signal_semantics.c — dedicated signal-delivery regression tests.
//
// Covers these fixes:
//   1. rt_sigaction aliasing: act == oldact must behave like a swap
//      (the new action is read BEFORE the old one is written back).
//   2. sigsuspend restores the PRE-suspend mask after a caught signal
//      (the handler frame must save the original mask, not the temporary
//      one passed to sigsuspend).
//   3. Cross-thread delivery: pthread_kill -> tgkill -> per-CPU pending
//      queue -> per-CPU signal frame stack.
//   4. Process-directed kill() blocked by every thread stays pending for
//      the process and reaches another thread's sigtimedwait.
//   5. A worker thread's SIGILL handler runs and the thread continues.
//   6. A pending signal that is ignored neither ends sigsuspend nor leaves
//      its temporary mask behind (a handler later restored that stale mask,
//      SIGSEGV with it, and ART's next suspend-check fault killed the app).
//
// Build: make setup-tests
// Run:   ./bifrost-emu Tests/Unit/test_signal_semantics.elf
// Exit 0 + "ALL PASS" = pass.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdatomic.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <ucontext.h>

static volatile sig_atomic_t g_got = 0;
static void h_simple(int sig) { g_got = sig; }

static int test_uncatchable_query(void) {
    const int signals[] = {SIGKILL, SIGSTOP};
    struct kernel_action { unsigned long handler, flags, restorer, mask; } old, action = {0};
    for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        memset(&old, 0xa5, sizeof(old));
        if (syscall(SYS_rt_sigaction, signals[i], NULL, &old, 8) || old.handler) return -1;
        if (syscall(SYS_rt_sigaction, signals[i], NULL, NULL, 8)) return -2;
        errno = 0;
        if (syscall(SYS_rt_sigaction, signals[i], &action, NULL, 8) != -1 || errno != EINVAL)
            return -3;
    }
    return 0;
}

// ── 1. sigaction aliasing ─────────────────────────────────────────────
static int test_sigaction_alias(void) {
    struct sigaction a, b, q;
    memset(&a, 0, sizeof a);
    a.sa_handler = h_simple;
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGUSR1, &a, NULL) != 0) return -1;

    memset(&b, 0, sizeof b);
    b.sa_handler = SIG_IGN;
    sigemptyset(&b.sa_mask);
    // Alias in/out: must read the NEW action before writing the OLD one.
    if (sigaction(SIGUSR1, &b, &b) != 0) return -2;

    memset(&q, 0, sizeof q);
    if (sigaction(SIGUSR1, NULL, &q) != 0) return -3;
    int installed_ok = (q.sa_handler == SIG_IGN);
    int old_ok       = (b.sa_handler == h_simple);

    // restore the handler for later tests
    sigaction(SIGUSR1, &a, NULL);
    if (!installed_ok) return -4;
    if (!old_ok)       return -5;
    return 0;
}

// ── 2. sigsuspend mask restore ────────────────────────────────────────
static volatile sig_atomic_t g_susp_count = 0;
static void h_susp(int sig) { (void)sig; g_susp_count++; }

static int test_sigsuspend(void) {
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_handler = h_susp;
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGUSR1, &a, NULL) != 0) return -1;

    // Block both signals, then make SIGUSR1 pending while blocked.
    sigset_t base, empty, cur, orig;
    sigemptyset(&base);
    sigaddset(&base, SIGUSR1);
    sigaddset(&base, SIGUSR2);            // marker: must remain blocked
    if (sigprocmask(SIG_SETMASK, &base, &orig) != 0) return -2;

    g_susp_count = 0;
    raise(SIGUSR1);                        // pending (blocked)

    // sigsuspend with an empty mask temporarily unblocks SIGUSR1, so the
    // pending signal is delivered; on return the PRE-suspend mask must be
    // in effect again.
    sigemptyset(&empty);
    errno = 0;
    int r = sigsuspend(&empty);
    int e = errno;

    memset(&cur, 0, sizeof cur);
    if (sigprocmask(SIG_SETMASK, NULL, &cur) != 0) return -3;
    int usr2_blocked = sigismember(&cur, SIGUSR2);
    int usr1_blocked = sigismember(&cur, SIGUSR1);
    sigprocmask(SIG_SETMASK, &orig, NULL); // restore the ORIGINAL mask

    if (r != -1 || e != EINTR) return -4;
    if (g_susp_count == 0)     return -5;
    if (!usr2_blocked)         return -6;   // pre-fix: temporary mask leaked
    if (!usr1_blocked)         return -7;
    return 0;
}

// ── 2b. an ignored pending signal does not end sigsuspend ─────────────
static pthread_t g_ign_main;
static void* ign_sender(void* unused) {
    (void)unused;
    struct timespec d = {0, 50 * 1000 * 1000};
    nanosleep(&d, NULL);
    pthread_kill(g_ign_main, SIGUSR1);
    return NULL;
}

static int test_sigsuspend_ignored(void) {
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_handler = h_susp;
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGUSR1, &a, NULL) != 0) return -1;
    struct sigaction ign, old_pipe;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &ign, &old_pipe) != 0) return -2;

    sigset_t base, wait, cur, orig;
    sigemptyset(&base);
    sigaddset(&base, SIGUSR1);
    sigaddset(&base, SIGPIPE);
    if (sigprocmask(SIG_SETMASK, &base, &orig) != 0) return -3;
    raise(SIGPIPE);                        // blocked, so it stays pending though ignored

    // The wait unblocks SIGPIPE and SIGUSR1 and blocks the SIGUSR2 marker. Linux discards the
    // ignored SIGPIPE and keeps waiting until SIGUSR1's handler runs.
    sigemptyset(&wait);
    sigaddset(&wait, SIGUSR2);
    g_susp_count = 0;
    g_ign_main = pthread_self();
    pthread_t sender;
    if (pthread_create(&sender, NULL, ign_sender, NULL) != 0) return -4;
    errno = 0;
    int r = sigsuspend(&wait);
    int e = errno;
    int handled = g_susp_count;
    pthread_join(sender, NULL);
    if (!handled) {                        // the broken path returned early: let SIGUSR1 land now
        sigset_t usr1;
        sigemptyset(&usr1);
        sigaddset(&usr1, SIGUSR1);
        sigprocmask(SIG_UNBLOCK, &usr1, NULL);
    }

    memset(&cur, 0, sizeof cur);
    if (sigprocmask(SIG_SETMASK, NULL, &cur) != 0) return -5;
    int usr2_blocked = sigismember(&cur, SIGUSR2);
    int usr1_blocked = sigismember(&cur, SIGUSR1);
    sigprocmask(SIG_SETMASK, &orig, NULL);
    sigaction(SIGPIPE, &old_pipe, NULL);

    if (r != -1 || e != EINTR) return -6;
    if (!handled)              return -7;   // pre-fix: returned for the ignored SIGPIPE
    if (usr2_blocked)          return -8;   // pre-fix: the temporary mask stayed
    if (!usr1_blocked)         return -9;
    return 0;
}

// ── 3. cross-thread signal storm (per-CPU frames + pending queue) ─────
#define XT_N 16
static volatile sig_atomic_t g_recv = 0;
static volatile int g_recv_tid = 0;
static volatile int g_send_done = 0;
static void h_recv(int sig) { (void)sig; g_recv++; }

// The sender targets the receiver's actual guest TID via tgkill, so this
// exercises the emulator's cross-thread pending queue directly (rather
// than depending on musl's pthread_kill internals).
static void* recv_loop(void* arg) {
    (void)arg;
    g_recv_tid = (int)syscall(SYS_gettid);
    // Raw syscalls (no libc cancellation mask) so the receiver crosses the
    // emulator's 4096-instruction pending-drain boundary quickly.
    while (!g_send_done) syscall(SYS_getpid);
    return NULL;
}
static void* send_loop(void* arg) {
    (void)arg;
    int mypid = (int)syscall(SYS_getpid);
    while (g_recv_tid == 0) usleep(1000);
    // A second SIGUSR2 merges with one still pending, so each waits for the
    // one before it to be handled. A lost one ends the test after 5 seconds.
    for (int i = 0; i < XT_N; i++) {
        syscall(SYS_tgkill, mypid, g_recv_tid, SIGUSR2);
        for (int ms = 0; g_recv <= i && ms < 5000; ms++) usleep(1000);
        if (g_recv <= i) break;
    }
    g_send_done = 1;
    return NULL;
}

static int test_cross_thread(void) {
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_handler = h_recv;
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGUSR2, &a, NULL) != 0) return -1;

    g_recv = 0;
    g_recv_tid = 0;
    g_send_done = 0;
    pthread_t rt;
    if (pthread_create(&rt, NULL, recv_loop, NULL) != 0) return -2;
    pthread_t s;
    if (pthread_create(&s, NULL, send_loop, NULL) != 0) return -3;
    pthread_join(s, NULL);
    pthread_join(rt, NULL);

    if (g_recv != XT_N) return -4;
    return 0;
}

// Blocked signals must remain pending without hiding an unblocked signal
// that interrupts a futex, host read, or all-but-one sigsuspend mask.
static atomic_int wait_tid, wait_done;
static volatile sig_atomic_t wait_usr1, wait_usr2;
static int wait_kind, wait_word, wait_pipe[2], wait_result, wait_errno;
static void h_wait(int sig) {
    if (sig == SIGUSR1) ++wait_usr1;
    if (sig == SIGUSR2) ++wait_usr2;
}
static void* blocked_wait(void* unused) {
    (void)unused;
    sigset_t blocked, original;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, &original);
    atomic_store(&wait_tid, (int)syscall(SYS_gettid));
    errno = 0;
    if (wait_kind == 0) {
        struct timespec timeout = {2, 0};
        wait_result = syscall(SYS_futex, &wait_word, FUTEX_WAIT_PRIVATE,
                              0, &timeout, NULL, 0);
    } else if (wait_kind == 1) {
        char byte;
        wait_result = read(wait_pipe[0], &byte, 1);
    } else {
        sigset_t mask;
        sigfillset(&mask);
        sigdelset(&mask, SIGUSR2);
        wait_result = sigsuspend(&mask);
    }
    wait_errno = errno;
    // The earlier blocked signal has not run inside the interrupted wait.
    if (wait_usr1 != 0) wait_result = -2;
    pthread_sigmask(SIG_SETMASK, &original, NULL);
    for (int i = 0; i < 10000 && !wait_usr1; ++i) syscall(SYS_getpid);
    atomic_store(&wait_done, 1);
    return NULL;
}
static int test_blocked_wait(int kind) {
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = h_wait;
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGUSR2, &action, NULL);
    wait_kind = kind;
    wait_word = wait_usr1 = wait_usr2 = 0;
    atomic_store(&wait_tid, 0);
    atomic_store(&wait_done, 0);
    if (pipe(wait_pipe) != 0) return -1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, blocked_wait, NULL) != 0) return -2;
    while (!atomic_load(&wait_tid)) usleep(1000);
    usleep(30000);
    syscall(SYS_tgkill, getpid(), atomic_load(&wait_tid), SIGUSR1);
    usleep(10000);
    syscall(SYS_tgkill, getpid(), atomic_load(&wait_tid), SIGUSR2);
    // An outer alarm bounds the sigsuspend case even on a broken emulator.
    for (int i = 0; i < 300 && !atomic_load(&wait_done); ++i) usleep(1000);
    if (!atomic_load(&wait_done) && kind == 1) write(wait_pipe[1], "x", 1);
    pthread_join(thread, NULL);
    close(wait_pipe[0]);
    close(wait_pipe[1]);
    if (wait_result != -1 || wait_errno != EINTR || wait_usr1 != 1 || wait_usr2 != 1)
        printf("wait kind=%d result=%d errno=%d usr1=%d usr2=%d\n",
               kind, wait_result, wait_errno, (int)wait_usr1, (int)wait_usr2);
    return wait_result == -1 && wait_errno == EINTR &&
           wait_usr1 == 1 && wait_usr2 == 1 ? 0 : -3;
}

// A signal at SVC entry must not drop an unstarted syscall. In particular,
// returning mmap's NULL hint as a successful result corrupts the linker.
static atomic_int boundary_stop;
static int boundary_pid, boundary_tid;
static volatile sig_atomic_t boundary_hits;
static void h_boundary(int sig) { (void)sig; ++boundary_hits; }
static void* boundary_sender(void* arg) {
    (void)arg;
    while (!atomic_load(&boundary_stop)) {
        syscall(SYS_tgkill, boundary_pid, boundary_tid, SIGUSR1);
        usleep(50);
    }
    return NULL;
}
static int test_syscall_entry(void) {
    struct sigaction action, old;
    memset(&action, 0, sizeof action);
    action.sa_handler = h_boundary;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, &old) != 0) return -1;
    boundary_pid = getpid();
    boundary_tid = syscall(SYS_gettid);
    boundary_hits = 0;
    atomic_store(&boundary_stop, 0);
    pthread_t sender;
    if (pthread_create(&sender, NULL, boundary_sender, NULL) != 0) {
        sigaction(SIGUSR1, &old, NULL);
        return -2;
    }
    int bad_pid = 0, bad_map = 0, bad_unmap = 0;
    for (int i = 0; i < 10000; ++i) {
        // getpid ignores its arguments; a leaked first argument is visible.
        if (syscall(SYS_getpid, 0x12345678) != boundary_pid) ++bad_pid;
        void* map = (void*)syscall(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (map == NULL || map == MAP_FAILED) {
            ++bad_map;
        } else {
            *(volatile int*)map = i;
            if (syscall(SYS_munmap, map, 4096) != 0) ++bad_unmap;
        }
    }
    atomic_store(&boundary_stop, 1);
    pthread_join(sender, NULL);
    sigaction(SIGUSR1, &old, NULL);
    printf("syscall entry signals: hits=%d bad_pid=%d bad_map=%d bad_unmap=%d\n",
           (int)boundary_hits, bad_pid, bad_map, bad_unmap);
    return boundary_hits && !bad_pid && !bad_map && !bad_unmap ? 0 : -3;
}

// ── 6. process-directed signal that every thread blocks ───────────────
// kill(getpid()) is process-directed: blocked everywhere, it stays pending
// for the process (sigpending shows it) until any thread sigwaits for it, as
// ART's signal catcher does for SIGQUIT. It used to be parked on one thread,
// where another thread's sigwait never saw it.
static volatile int pd_spin = 1;
static void *pd_busy(void *arg) { (void)arg; while (pd_spin) {} return NULL; }
static void *pd_wait(void *arg) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    struct timespec timeout = {2, 0};
    *(int *)arg = sigtimedwait(&set, NULL, &timeout);
    return NULL;
}
static void *pd_send(void *arg) { (void)arg; kill(getpid(), SIGUSR2); return NULL; }

static int test_process_directed(void) {
    sigset_t set, orig, pending;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    if (pthread_sigmask(SIG_BLOCK, &set, &orig) != 0) return -1;
    pthread_t busy, waiter, sender;
    int got = 0, r = 0;
    if (pthread_create(&busy, NULL, pd_busy, NULL) != 0) return -2;
    // From the main thread, before anyone waits.
    kill(getpid(), SIGUSR2);
    if (sigpending(&pending) != 0 || !sigismember(&pending, SIGUSR2)) r = -3;
    else if (pthread_create(&waiter, NULL, pd_wait, &got) != 0) r = -4;
    else {
        pthread_join(waiter, NULL);
        if (got != SIGUSR2) r = -5;
    }
    // From a sibling while another thread waits.
    if (r == 0) {
        got = 0;
        if (pthread_create(&waiter, NULL, pd_wait, &got) != 0) {
            r = -6;
        } else {
            usleep(50000);
            if (pthread_create(&sender, NULL, pd_send, NULL) != 0) r = -7;
            else pthread_join(sender, NULL);
            pthread_join(waiter, NULL);
            if (r == 0 && got != SIGUSR2) r = -8;
        }
    }
    pd_spin = 0;
    pthread_join(busy, NULL);
    pthread_sigmask(SIG_SETMASK, &orig, NULL);
    return r;
}

// ── 7. synchronous SIGILL in a worker thread with a handler ───────────
// An undecodable instruction in a non-main thread used to end that thread
// silently once its handler frame was set up (Roblox's crash handler).
static volatile int ill_handled, ill_resumed;
static void h_skip_ill(int sig, siginfo_t *info, void *ctx) {
    (void)sig; (void)info;
    ((ucontext_t *)ctx)->uc_mcontext.pc += 4;
    ill_handled++;
}
static void *ill_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 3; i++) __asm__ volatile("udf #0");
    ill_resumed = 1;
    return NULL;
}

static int test_thread_sigill(void) {
    struct sigaction a, old;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = h_skip_ill;
    a.sa_flags = SA_SIGINFO;
    if (sigaction(SIGILL, &a, &old) != 0) return -1;
    pthread_t t;
    if (pthread_create(&t, NULL, ill_worker, NULL) != 0) return -2;
    pthread_join(t, NULL);
    sigaction(SIGILL, &old, NULL);
    if (ill_handled != 3) return -3;
    if (!ill_resumed) return -4;
    return 0;
}

// kill/tkill/tgkill on the caller with an unblocked handler: the handler frame is built inside
// the syscall, so the return value must already be 0 (it used to come back as the first
// argument) and the handler must receive the signal number (it used to receive 0).
static volatile int g_self_sig;
static void self_handler(int s) { g_self_sig = s; }
static int test_self_signal(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = self_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL)) return 1;
    const long tid = syscall(SYS_gettid);
    int bad = 0;
#define SELF_CASE(label, call) do { g_self_sig = 0; long rc = (call); \
        if (rc != 0 || g_self_sig != SIGUSR1) { printf("self signal %s: rc=%ld handler saw %d\n", \
            label, rc, (int)g_self_sig); bad |= 1; } } while (0)
    SELF_CASE("kill(getpid())", kill(getpid(), SIGUSR1));
    SELF_CASE("kill(0)", kill(0, SIGUSR1));
    SELF_CASE("tgkill", syscall(SYS_tgkill, getpid(), tid, SIGUSR1));
    SELF_CASE("tkill", syscall(SYS_tkill, tid, SIGUSR1));
    SELF_CASE("pthread_kill(self)", pthread_kill(pthread_self(), SIGUSR1));
#undef SELF_CASE
    return bad;
}

// kill(pid, 0) answers "can this pid be signalled": ESRCH once a child has been reaped or for a pid
// that never existed (it used to succeed for everything, so `kill -0 $pid` loops never ended).
static int test_kill_zero(void) {
    int bad = 0;
    pid_t child = fork();
    if (child == 0) _exit(0);
    int st = 0;
    waitpid(child, &st, 0);
    errno = 0;
    if (kill(child, 0) != -1 || errno != ESRCH) { printf("kill(reaped child, 0): expected ESRCH (errno %d)\n", errno); bad = 1; }
    errno = 0;
    if (kill(999999, 0) != -1 || errno != ESRCH) { printf("kill(999999, 0): expected ESRCH (errno %d)\n", errno); bad = 1; }
    if (kill(getpid(), 0) != 0) { printf("kill(self, 0): expected success\n"); bad = 1; }
    return bad;
}

static volatile sig_atomic_t child_notification_pid, child_notification_status;
static void note_child(int sig, siginfo_t *info, void *context) {
    (void)context;
    if (sig == SIGCHLD && info->si_code == CLD_EXITED) {
        child_notification_pid = info->si_pid;
        child_notification_status = info->si_status;
    }
}

static int test_child_reaping(void) {
    struct sigaction act = {0}, previous;
    sigemptyset(&act.sa_mask);
    if (sigaction(SIGCHLD, NULL, &previous)) return 1;
    for (int i = 0; i < 3; ++i) {
        if (i == 2) {
            act.sa_sigaction = note_child;
            act.sa_flags = SA_NOCLDWAIT | SA_SIGINFO;
        } else {
            act.sa_handler = i ? SIG_IGN : SIG_DFL;
            act.sa_flags = 0;
        }
        if (sigaction(SIGCHLD, &act, NULL)) return 2;
        int gate[2];
        if (pipe(gate)) return 3;
        child_notification_pid = child_notification_status = 0;
        pid_t child = fork();
        if (child < 0) return 4;
        if (!child) {
            char byte;
            close(gate[1]);
            _exit(read(gate[0], &byte, 1) == 1 ? 25 : 99);
        }
        close(gate[0]);
        int status = 0;
        if (waitpid(child, &status, WNOHANG) != 0) return 5;
        if (write(gate[1], "x", 1) != 1 || close(gate[1])) return 6;
        if (!i) {
            siginfo_t info = {0};
            int r;
            do { r = waitid(P_PID, child, &info, WEXITED | WNOWAIT); } while (r < 0 && errno == EINTR);
            if (r || info.si_pid != child || info.si_status != 25 || info.si_code != CLD_EXITED ||
                waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 25)
                return 7;
            continue;
        }
        // The kernel discards the status without waiting on it: host subprocesses
        // are separate from this guest action.
        int tries;
        for (tries = 0; tries < 200 && kill(child, 0) == 0; ++tries) usleep(1000);
        if (tries == 200 || errno != ESRCH) return 8;
        errno = 0;
        if (i == 1) {
            if (waitpid(child, &status, 0) != -1 || errno != ECHILD) return 9;
        } else {
            siginfo_t info = {0};
            if (waitid(P_PID, child, &info, WEXITED) != -1 || errno != ECHILD) return 10;
            if (child_notification_pid != child || child_notification_status != 25) return 11;
        }
    }
    // Test a blocking wait racing the child's exit, not just a poll after
    // auto-reap. Neither status nor rusage may contain a hidden result.
    act.sa_handler = SIG_IGN;
    act.sa_flags = 0;
    if (sigaction(SIGCHLD, &act, NULL)) return 12;
    pid_t child = fork();
    if (child < 0) return 13;
    if (!child) { usleep(15000); _exit(9); }
    int status = 0x2468;
    struct rusage usage, unchanged;
    memset(&usage, 0xa5, sizeof(usage));
    unchanged = usage;
    pid_t waited;
    do { waited = wait4(child, &status, 0, &usage); } while (waited < 0 && errno == EINTR);
    if (waited != -1 || errno != ECHILD || status != 0x2468 || memcmp(&usage, &unchanged, sizeof(usage)))
        return 14;
    return sigaction(SIGCHLD, &previous, NULL) != 0;
}

int main(void) {
    alarm(15);
    setvbuf(stdout, NULL, _IONBF, 0);   // progress visible even if we hang
    printf("=== signal semantics test ===\n");
    int r0 = test_uncatchable_query();
    printf("SIGKILL/SIGSTOP disposition query: %s (%d)\n", r0 == 0 ? "ok" : "bad", r0);
    int r1 = test_sigaction_alias();
    printf("sigaction alias: %s\n", r1 == 0 ? "ok" : "bad");
    int r2 = test_sigsuspend();
    printf("sigsuspend mask: %s\n", r2 == 0 ? "ok" : "bad");
    int r12 = test_sigsuspend_ignored();
    printf("sigsuspend past an ignored pending signal: %s (%d)\n", r12 == 0 ? "ok" : "bad", r12);
    int r3 = test_cross_thread();
    printf("cross-thread delivery: %s (%d/%d)\n",
           r3 == 0 ? "ok" : "bad", (int)g_recv, XT_N);
    int r4 = test_blocked_wait(0);
    int r5 = test_blocked_wait(1);
    int r6 = test_blocked_wait(2);
    printf("cross-thread blocked waits: futex=%d read=%d sigsuspend=%d\n", r4, r5, r6);
    int r7 = test_syscall_entry();
    int r8 = test_process_directed();
    printf("process-directed sigwait: %s (%d)\n", r8 == 0 ? "ok" : "bad", r8);
    int r9 = test_thread_sigill();
    printf("worker SIGILL handler: %s (%d)\n", r9 == 0 ? "ok" : "bad", r9);
    int r10 = test_self_signal();
    printf("self-directed signals: %s\n", r10 == 0 ? "ok" : "bad");
    int r11 = test_kill_zero();
    printf("kill(pid, 0) existence check: %s\n", r11 == 0 ? "ok" : "bad");
    int r13 = test_child_reaping();
    printf("SIGCHLD child reaping and notification: %s (%d)\n", r13 == 0 ? "ok" : "bad", r13);
    if (r0 || r1 || r2 || r3 || r4 || r5 || r6 || r7 || r8 || r9 || r10 || r11 || r12 || r13) {
        printf("FAIL (r0=%d r1=%d r2=%d r3=%d r4=%d r5=%d r6=%d r7=%d r8=%d r9=%d r10=%d r11=%d r12=%d r13=%d)\n",
               r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, r13);
        return 1;
    }
    printf("signal semantics: ALL PASS\n");
    return 0;
}
