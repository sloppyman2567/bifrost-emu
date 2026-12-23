// Linux SA_RESTART: the handler runs before the interrupted call resumes, and the
// restored ucontext, not the emulator, decides what runs after the handler.
// A call that need not wait succeeds whatever signals arrive.
// Runs on any Linux host too, which is how the expectations were checked.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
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

// Calls that wait until the sender ends the wait. All of them restart, except on a socket with a timeout.
enum waiting { WRITE_PIPE, WRITEV_PIPE, READV_PIPE, SENDFILE_PIPE, SPLICE_PIPE, READ_SOCKET, RECV_SOCKET, SEND_SOCKET,
               ACCEPT, READ_EVENTFD, WRITE_EVENTFD, FLOCK, OPEN_FIFO, SEM_WAIT, RECV_TIMEOUT, WAITING_CALLS };
static const char *const waiting_name[] = { "write", "writev", "readv", "sendfile", "splice", "socket read", "recv", "send",
    "accept", "eventfd read", "eventfd write", "flock", "FIFO open", "sem_wait", "recv with SO_RCVTIMEO" };
static char directory[] = "/tmp/sig_restart.XXXXXX", block[65536];

struct wait_case {
    enum waiting call;
    int fd[4];
    sem_t sem;
    struct sockaddr_un address;
    char fifo[64];
};

static void fill(int fd, int full) {  // or empty it
    const int flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (full) { while (write(fd, block, 4096) > 0) {} while (write(fd, block, 1) > 0) {} }
    else while (read(fd, block, sizeof(block)) > 0) {}
    fcntl(fd, F_SETFL, flags);
}

static int prepare(struct wait_case *w) {
    const int fifo_open = w->call == OPEN_FIFO;
    int *fd = w->fd;
    for (int i = 0; i < 4; i++) fd[i] = -1;
    snprintf(w->fifo, sizeof(w->fifo), "%s/%s", directory, fifo_open ? "fifo" : "file");
    unlink(w->fifo);
    switch (w->call) {
        case SENDFILE_PIPE:
            if ((fd[2] = open(w->fifo, O_RDWR | O_CREAT, 0600)) < 0 || ftruncate(fd[2], 4096)) return 0;
            // fall through
        case WRITE_PIPE: case WRITEV_PIPE:
            if (pipe(fd)) return 0;
            fill(fd[1], 1);
            return 1;
        case SPLICE_PIPE: return !pipe(fd) && !pipe(fd + 2);
        case READV_PIPE: return !pipe(fd);
        case READ_SOCKET: case RECV_SOCKET: case RECV_TIMEOUT: {
            const struct timeval timeout = { .tv_sec = 5 };
            return !socketpair(AF_UNIX, SOCK_STREAM, 0, fd) &&
                   (w->call != RECV_TIMEOUT || !setsockopt(fd[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
        }
        case SEND_SOCKET:
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) return 0;
            fill(fd[1], 1);
            return 1;
        case ACCEPT:
            w->address.sun_family = AF_UNIX;
            strcpy(w->address.sun_path, w->fifo);
            fd[0] = socket(AF_UNIX, SOCK_STREAM, 0);
            fd[1] = socket(AF_UNIX, SOCK_STREAM, 0);
            return !bind(fd[0], (struct sockaddr *)&w->address, sizeof(w->address)) && !listen(fd[0], 1);
        case READ_EVENTFD: return (fd[0] = eventfd(0, 0)) >= 0;
        case WRITE_EVENTFD: return (fd[0] = eventfd(0, 0)) >= 0 && !eventfd_write(fd[0], UINT64_MAX - 1);
        case FLOCK:
            fd[0] = open(w->fifo, O_RDWR | O_CREAT, 0600);
            fd[1] = open(w->fifo, O_RDWR);
            return !flock(fd[1], LOCK_EX);
        case OPEN_FIFO: return !mkfifo(w->fifo, 0600);
        case SEM_WAIT: return !sem_init(&w->sem, 0, 0);
        default: return 0;
    }
}

static int end_wait(struct wait_case *w) {
    eventfd_t value;
    switch (w->call) {
        case WRITE_PIPE: case WRITEV_PIPE: case SENDFILE_PIPE: case SEND_SOCKET: fill(w->fd[0], 0); return 1;
        case ACCEPT: return !connect(w->fd[1], (struct sockaddr *)&w->address, sizeof(w->address));
        case READ_EVENTFD: return !eventfd_write(w->fd[0], 5);
        case WRITE_EVENTFD: return !eventfd_read(w->fd[0], &value);
        case FLOCK: return !flock(w->fd[1], LOCK_UN);
        // Without a restart nobody waits for this end any more, and there is nothing to open.
        case OPEN_FIFO: w->fd[1] = open(w->fifo, O_WRONLY | O_NONBLOCK); return w->fd[1] >= 0 || errno == ENXIO;
        case SEM_WAIT: return !sem_post(&w->sem);
        default: return write(w->fd[1], "ab", 2) == 2;
    }
}

static long wait_in_call(struct wait_case *w) {
    char out[16];
    struct iovec iov[2] = { { block, 4 }, { block + 4, 4 } };
    int *fd = w->fd;
    switch (w->call) {
        case WRITE_PIPE: return write(fd[1], block, 8);
        case WRITEV_PIPE: return writev(fd[1], iov, 2);
        case READV_PIPE: return readv(fd[0], iov, 2);
        case SENDFILE_PIPE: { off_t offset = 0; return sendfile(fd[1], fd[2], &offset, 8); }
        case SPLICE_PIPE: return splice(fd[0], NULL, fd[3], NULL, 8, 0);
        case READ_SOCKET: return read(fd[0], out, sizeof(out));
        case RECV_SOCKET: case RECV_TIMEOUT: return recv(fd[0], out, sizeof(out), 0);
        case SEND_SOCKET: return send(fd[1], block, 8, 0);
        case ACCEPT: return fd[2] = accept(fd[0], NULL, NULL);
        case READ_EVENTFD: { uint64_t value; return read(fd[0], &value, sizeof(value)); }
        case WRITE_EVENTFD: { const uint64_t one = 1; return write(fd[0], &one, sizeof(one)); }
        case FLOCK: return flock(fd[0], LOCK_EX);
        case OPEN_FIFO: return fd[0] = open(w->fifo, O_RDONLY);
        case SEM_WAIT: return sem_wait(&w->sem);
        default: return -1;
    }
}

struct wait_sender { struct wait_case *w; pthread_t target; int error; };

static void *signal_then_end_wait(void *arg) {
    struct wait_sender *s = arg;
    nap();
    s->error = pthread_kill(s->target, SIGUSR1);
    nap();
    if (!end_wait(s->w)) s->error = errno;
    return NULL;
}

static void check_waiting_call(enum waiting call, int flags) {
    struct wait_case w = { .call = call };
    const struct sigaction act = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | flags };
    struct wait_sender s = { &w, pthread_self(), 0 };
    pthread_t t;
    handled = 0;
    behavior = RECORD;
    if (!prepare(&w) || sigaction(SIGUSR1, &act, NULL) || pthread_create(&t, NULL, signal_then_end_wait, &s)) {
        fprintf(stderr, "FAIL: cannot set up %s (errno=%d)\n", waiting_name[call], errno);
        failures++;
        return;
    }
    const long r = wait_in_call(&w);
    const int error = errno;
    pthread_join(t, NULL);
    const int restarts = (flags & SA_RESTART) && call != RECV_TIMEOUT;
    if (s.error || handled != 1 || (restarts ? r < 0 : r != -1 || error != EINTR)) {
        fprintf(stderr, "FAIL: %s %s SA_RESTART returned %ld (errno=%d, sender=%d, handled=%d)\n", waiting_name[call],
                flags & SA_RESTART ? "with" : "without", r, r < 0 ? error : 0, s.error, handled);
        failures++;
    }
    for (int i = 0; i < 4; i++) if (w.fd[i] >= 0) close(w.fd[i]);
    unlink(w.fifo);
}

// Signals all the time, and calls with nothing to wait for: Linux completes every one of them.
static void check_ready_calls(int flags) {
    enum { FILE_IO, PIPE_IO, NONBLOCKING_PIPE_IO, SOCKET_IO, EVENTFD_IO, KINDS };
    static const char *const kind_name[] = { "file", "pipe", "non-blocking pipe", "socket", "eventfd" };
    const struct sigaction act = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | flags };
    const struct itimerval often = { { 0, 400 }, { 0, 400 } }, never = { { 0, 0 }, { 0, 0 } };
    char path[64];
    snprintf(path, sizeof(path), "%s/data", directory);
    sigaction(SIGALRM, &act, NULL);
    for (int kind = 0; kind < KINDS; kind++) {
        int fd[2] = { -1, -1 };
        const size_t size = kind == EVENTFD_IO ? 8 : 1024;
        const int ok = kind == FILE_IO ? (fd[1] = open(path, O_RDWR | O_CREAT, 0600)) >= 0 && (fd[0] = open(path, O_RDONLY)) >= 0
                     : kind == SOCKET_IO ? !socketpair(AF_UNIX, SOCK_STREAM, 0, fd)
                     : kind == EVENTFD_IO ? (fd[0] = eventfd(0, 0)) >= 0 && (fd[1] = dup(fd[0])) >= 0
                     : !pipe2(fd, kind == NONBLOCKING_PIPE_IO ? O_NONBLOCK : 0);
        memset(block, 1, size);
        struct iovec iov[2] = { { block, size / 2 }, { block + size / 2, size - size / 2 } };
        struct timespec begin, now;
        long calls = 0, bad = 0;
        int error = 0;
        clock_gettime(CLOCK_MONOTONIC, &begin);
        setitimer(ITIMER_REAL, &often, NULL);
        do {
            for (int i = 0; ok && i < 50 && !bad; i++, calls++) {
                const int vector = kind != EVENTFD_IO && (i & 1);
                if (kind == FILE_IO) { lseek(fd[0], 0, SEEK_SET); lseek(fd[1], 0, SEEK_SET); }
                if ((vector ? writev(fd[1], iov, 2) : write(fd[1], block, size)) != (ssize_t)size) { bad++; error = errno; break; }
                if ((vector ? readv(fd[0], iov, 2) : read(fd[0], block, size)) != (ssize_t)size) { bad++; error = errno; }
            }
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while (ok && !bad && (now.tv_sec - begin.tv_sec) * 1000 + (now.tv_nsec - begin.tv_nsec) / 1000000 < 300);
        setitimer(ITIMER_REAL, &never, NULL);
        if (!ok || bad) {
            fprintf(stderr, "FAIL: ready %s call failed after %ld (errno=%d, flags=%#x)\n", kind_name[kind], calls, error, flags);
            failures++;
        }
        close(fd[0]); close(fd[1]);
    }
    unlink(path);
    signal(SIGALRM, SIG_DFL);
}

int main(void) {
    if (!mkdtemp(directory)) { perror("mkdtemp"); return 1; }
    check_ready_calls(0);
    check_ready_calls(SA_RESTART);
    alarm(20);  // the ready calls use its timer
    for (int call = 0; call < WAITING_CALLS; call++) {
        check_waiting_call(call, 0);
        check_waiting_call(call, SA_RESTART);
    }
    check_wait(0, 1, 0);
    check_wait(SA_RESTART, 0, 0);
    check_wait(SA_RESTART, 0, 1);
    check_read(PIPE_READ, 0, 1);
    check_read(PIPE_READ, SA_RESTART | SA_RESETHAND, 0);
    check_read(POLL_PIPE, SA_RESTART, 1);
#if defined(__aarch64__) || defined(__x86_64__)
    check_read(EDIT_CONTEXT, SA_RESTART, 0);
#endif
    check_read(LEAVE_HANDLER, SA_RESTART, 1);
    int p[2];
    if (!pipe(p)) {
        char bytes[4];
        CHECK(write(p[1], "a", 1) == 1, "seed partial read");
        CHECK(read(p[0], bytes, sizeof(bytes)) == 1 && bytes[0] == 'a', "short read returns immediately");
        close(p[0]); close(p[1]);
    } else failures++;
    rmdir(directory);
    alarm(0);
    if (failures) return 1;
    puts("test_sig_restart: ALL PASS");
    return 0;
}
