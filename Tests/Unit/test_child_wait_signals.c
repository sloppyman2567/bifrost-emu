// test_child_wait_signals.c — signals around a wait for a child: a handler runs while the wait goes on, a stream of one signal
// doesn't push out the SIGCHLD, and a forked child has none of its parent's signals waiting. Runs on Linux too.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { ROUNDS = 80 };
static pid_t self;
static volatile sig_atomic_t handled, inherited;
static void take(int s) { (void)s; if (getpid() == self) handled = 1; else inherited = 1; }
static void nap(long ms) { const struct timespec t = {0, ms * 1000000}; nanosleep(&t, NULL); }
static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Without SA_RESTART the handler ends the wait with EINTR long before the child does.
static int interrupts(int use_waitid) {
    const pid_t child = fork();
    if (child == 0) { nap(20); kill(self, SIGUSR1); nap(900); _exit(0); }
    const long start = now_ms();
    siginfo_t info;
    handled = 0;
    const int result = use_waitid ? waitid(P_PID, child, &info, WEXITED) : waitpid(child, NULL, 0);
    const int ok = result == -1 && errno == EINTR && handled && now_ms() - start < 600;
    printf("%s: %s after %ld ms\n", use_waitid ? "waitid" : "waitpid", ok ? "interrupted" : "NOT interrupted", now_ms() - start);
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    return ok;
}

int main(void) {
    int lost = 0, wrong = 0, status;
    sigset_t child_ended, waiting;
    const struct timespec at_once = {0, 0};
    const struct sigaction action = {.sa_handler = take};
    self = getpid();
    sigaction(SIGUSR1, &action, NULL);
    int ok = interrupts(0) & interrupts(1);

    sigemptyset(&child_ended);
    sigaddset(&child_ended, SIGCHLD);
    sigprocmask(SIG_BLOCK, &child_ended, NULL);
    while (sigtimedwait(&child_ended, NULL, &at_once) > 0) {}
    const pid_t sender = fork();
    if (sender == 0) {
        const struct timespec gap = {0, 5000};
        while (getppid() == self) { kill(self, SIGWINCH); kill(self, SIGUSR1); nanosleep(&gap, NULL); }
        _exit(0);
    }
    for (int round = 0; round < ROUNDS; ++round) {
        const pid_t child = fork();
        if (child == 0) {
            for (int i = 0; i < 20; ++i) getppid();  // a signal is taken at a system call, if not before
            if (inherited) _exit(1);
            kill(getpid(), SIGTERM);
            _exit(2);
        }
        while (waitpid(child, &status, 0) < 0) {}
        wrong += !WIFSIGNALED(status);
        sigpending(&waiting);
        lost += !sigismember(&waiting, SIGCHLD);
        while (sigtimedwait(&child_ended, NULL, &at_once) > 0) {}
    }
    kill(sender, SIGKILL);
    waitpid(sender, NULL, 0);
    printf("%d of %d SIGCHLD lost, %d children got their parent's signal\n", lost, ROUNDS, wrong);
    ok = ok && !lost && !wrong;
    puts(ok ? "ALL PASS" : "FAIL");
    return !ok;
}
