// Linux SA_RESTART: the handler runs before wait/pipe read resumes, and the
// restored ucontext, not the emulator, decides what runs after the handler.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;
static volatile sig_atomic_t handled;
static sigjmp_buf escape_to;
enum handler_mode { RECORD, REDIRECT, ESCAPE };
static volatile sig_atomic_t behavior, redirect_fd;

#define CHECK(test, name) do { \
    if (!(test)) { fprintf(stderr, "FAIL: %s (errno=%d)\n", name, errno); failures++; } \
} while (0)

static void on_signal(int sig, siginfo_t *info, void *context) {
    (void)info;
    if (sig != SIGUSR1) return;
    handled++;
    if (behavior == ESCAPE) siglongjmp(escape_to, 1);
    if (behavior == REDIRECT) {
        ucontext_t *uc = context;
#if defined(__aarch64__)
        uc->uc_mcontext.regs[0] = redirect_fd;
#elif defined(__x86_64__)
        uc->uc_mcontext.gregs[REG_RDI] = redirect_fd;
#else
        (void)uc;
#endif
    }
}

static void nap(void) {
    struct timespec ts = { .tv_nsec = 80000000 };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

struct sender {
    pthread_t target;
    int release_fd, other_fd;
    int error;
};

static void *send_signal(void *arg) {
    struct sender *s = arg;
    nap();
    s->error = pthread_kill(s->target, SIGUSR1);
    nap();
    if (write(s->release_fd, "a", 1) != 1) s->error = errno;
    if (s->other_fd >= 0 && write(s->other_fd, "b", 1) != 1) s->error = errno;
    return NULL;
}

static int start(pthread_t *thread, struct sender *s, int flags, enum handler_mode mode) {
    struct sigaction act = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | flags };
    sigemptyset(&act.sa_mask);
    handled = 0;
    behavior = mode;
    s->target = pthread_self();
    return sigaction(SIGUSR1, &act, NULL) == 0 && pthread_create(thread, NULL, send_signal, s) == 0;
}

static void finish(pthread_t thread, const struct sender *s) {
    CHECK(pthread_join(thread, NULL) == 0 && s->error == 0, "signal sender finished");
    CHECK(handled == 1, "signal handler ran once");
}

enum read_check { PIPE_READ, POLL_PIPE, EDIT_CONTEXT, LEAVE_HANDLER };

static void check_read(enum read_check operation, int flags, int expect_intr) {
    int p[2], alternate[2];
    if (pipe(p) || pipe(alternate)) { failures++; return; }
    redirect_fd = alternate[0];
    struct sender s = { .release_fd = p[1], .other_fd = alternate[1] };
    pthread_t t;
    if (!start(&t, &s, flags, operation == EDIT_CONTEXT ? REDIRECT :
                             operation == LEAVE_HANDLER ? ESCAPE : RECORD)) { failures++; return; }
    char out = 0;
    if (operation == POLL_PIPE) {
        struct pollfd fd = { .fd = p[0], .events = POLLIN };
        const int r = poll(&fd, 1, 1500);
        CHECK(r == -1 && errno == EINTR, "poll does not restart");
    } else if (operation == LEAVE_HANDLER) {
        if (!sigsetjmp(escape_to, 1)) {
            (void)read(p[0], &out, 1);
            CHECK(0, "siglongjmp leaves the syscall");
        }
    } else {
        ssize_t r = read(p[0], &out, 1);
        if (expect_intr) CHECK(r == -1 && errno == EINTR, "pipe read without restart returns EINTR");
        else if (operation == EDIT_CONTEXT) CHECK(r == 1 && out == 'b', "handler changed the restarted read fd");
        else CHECK(r == 1 && out == 'a', "pipe read resumes");
    }
    finish(t, &s);
    if (operation == LEAVE_HANDLER)
        CHECK(read(p[0], &out, 1) == 1 && out == 'a', "nonlocal handler exit did not read the byte");
    close(p[0]); close(p[1]); close(alternate[0]); close(alternate[1]);
}

static void check_wait(int flags, int expect_intr, int use_waitid) {
    int p[2];
    if (pipe(p)) { failures++; return; }
    pid_t child = fork();
    if (child < 0) { failures++; return; }
    if (!child) {
        close(p[1]);
        char ch;
        _exit(read(p[0], &ch, 1) == 1 ? 29 : 98);
    }
    close(p[0]);
    struct sender s = { .release_fd = p[1], .other_fd = -1 };
    pthread_t t;
    if (!start(&t, &s, flags, RECORD)) {
        close(p[1]);
        (void)waitpid(child, NULL, 0);
        failures++; return;
    }
    int status = 0;
    if (use_waitid) {
        siginfo_t info = {0};
        const int r = waitid(P_PID, child, &info, WEXITED | WNOWAIT);
        if (expect_intr) CHECK(r == -1 && errno == EINTR, "waitid without restart returns EINTR");
        else CHECK(r == 0 && info.si_pid == child && info.si_code == CLD_EXITED && info.si_status == 29,
                   "waitid resumes with the child's exit status");
        CHECK(waitpid(child, &status, 0) == child, "reap waitid child");
    } else {
        const pid_t r = waitpid(child, &status, 0);
        if (expect_intr) CHECK(r == -1 && errno == EINTR, "waitpid without restart returns EINTR");
        else CHECK(r == child, "waitpid resumes");
        if (r != child) CHECK(waitpid(child, &status, 0) == child, "reap waitpid child");
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 29, "child exit status survived");
    finish(t, &s);
    close(p[1]);
}

int main(int argc, char **argv) {
    const int legacy = argc == 2 && !strcmp(argv[1], "android-no-restart");
    alarm(15);
    check_wait(0, 1, 0);
    check_wait(SA_RESTART, legacy, 0);
    check_wait(SA_RESTART, legacy, 1);
    check_read(PIPE_READ, 0, 1);
    check_read(PIPE_READ, SA_RESTART | SA_RESETHAND, legacy);
    check_read(POLL_PIPE, SA_RESTART, 1);
#if defined(__aarch64__) || defined(__x86_64__)
    if (!legacy) check_read(EDIT_CONTEXT, SA_RESTART, 0);
#endif
    check_read(LEAVE_HANDLER, SA_RESTART, 1);
    int p[2];
    if (!pipe(p)) {
        char bytes[4];
        CHECK(write(p[1], "a", 1) == 1, "seed partial read");
        CHECK(read(p[0], bytes, sizeof(bytes)) == 1 && bytes[0] == 'a', "short read returns immediately");
        close(p[0]); close(p[1]);
    } else failures++;
    alarm(0);
    if (failures) return 1;
    puts("test_sig_restart: ALL PASS");
    return 0;
}
