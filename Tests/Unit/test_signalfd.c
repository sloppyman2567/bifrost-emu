// Linux signalfd consumers: own/child notifications, poll/epoll, masks and fork.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <time.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s (errno=%d)\n", __LINE__, #expr, errno); exit(1); \
} } while (0)

static sigset_t mask(int signo) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signo);
    return set;
}
static int pending(int signo) {
    sigset_t queued;
    CHECK(sigpending(&queued) == 0);
    return sigismember(&queued, signo);
}
static void empty(int fd) {
    struct signalfd_siginfo info;
    CHECK(read(fd, &info, sizeof(info)) < 0 && errno == EAGAIN);
}
static struct signalfd_siginfo receive(int fd) {
    struct signalfd_siginfo info;
    ssize_t n;
    do { n = read(fd, &info, sizeof(info)); } while (n < 0 && errno == EINTR);
    CHECK(n == sizeof(info));
    return info;
}
static void wait_ready(int fd) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int n;
    do { n = poll(&p, 1, 1000); } while (n < 0 && errno == EINTR);
    CHECK(n == 1 && (p.revents & POLLIN));
}
static void check_child_record(struct signalfd_siginfo info, pid_t child, int want) {
    CHECK(info.ssi_signo == SIGCHLD && info.ssi_code == CLD_EXITED &&
          info.ssi_pid == (unsigned)child && info.ssi_status == want);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == want);
}

static atomic_int thread_gate = 0;
static int thread_fd;
static volatile sig_atomic_t saw_unrelated;
static void unrelated(int signal) { if (signal == SIGUSR2) saw_unrelated = 1; }
static void *thread_read(void *unused) {
    (void)unused;
    atomic_store(&thread_gate, 1);
    while (atomic_load(&thread_gate) != 2) usleep(200);
    wait_ready(thread_fd);
    struct signalfd_siginfo info = receive(thread_fd);
    CHECK(info.ssi_signo == SIGUSR1 && info.ssi_code == SI_TKILL && info.ssi_pid == (unsigned)getpid());
    empty(thread_fd);
    return NULL;
}

int main(void) {
    alarm(15);
    sigset_t one = mask(SIGUSR1), two = mask(SIGUSR2), child_set = mask(SIGCHLD);
    CHECK(sigprocmask(SIG_BLOCK, &one, NULL) == 0 && sigprocmask(SIG_BLOCK, &two, NULL) == 0 &&
          sigprocmask(SIG_BLOCK, &child_set, NULL) == 0);

    // A signal may already be pending before signalfd is opened.
    CHECK(kill(getpid(), SIGUSR1) == 0 && pending(SIGUSR1));
    int fd = signalfd(-1, &one, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && !(st.st_mode & S_IFMT));
    struct iovec zero = {.iov_base = &st, .iov_len = 0};
    CHECK(readv(fd, &zero, 1) == 0);
    int alias = dup(fd);
    CHECK(alias >= 0 && !(fcntl(alias, F_GETFD) & FD_CLOEXEC));
    wait_ready(alias);
    struct signalfd_siginfo info = receive(alias);
    CHECK(info.ssi_signo == SIGUSR1 && info.ssi_code == SI_USER && info.ssi_pid == (unsigned)getpid());
    CHECK(!pending(SIGUSR1));
    empty(fd);
    CHECK(read(fd, &info, sizeof(info) - 1) == -1 && errno == EINVAL);
    CHECK(fcntl(alias, F_SETFL, 0) == 0 && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && (fcntl(alias, F_GETFL) & O_NONBLOCK));

    // Updating one alias changes the mask without taking a different signal from the task.
    CHECK(signalfd(alias, &two, 0) == alias);
    union sigval value = {.sival_int = 12345};
    CHECK(kill(getpid(), SIGUSR1) == 0 && sigqueue(getpid(), SIGUSR2, value) == 0);
    wait_ready(fd);
    info = receive(fd);
    CHECK(info.ssi_signo == SIGUSR2 && info.ssi_code == SI_QUEUE &&
          info.ssi_int == value.sival_int && info.ssi_pid == (unsigned)getpid());
    CHECK(!pending(SIGUSR2) && pending(SIGUSR1));
    CHECK(kill(getpid(), SIGUSR2) == 0);
    struct iovec split[] = {{&info, 3}, {(char *)&info + 3, sizeof(info) - 3}};
    CHECK(readv(fd, split, 2) == sizeof(info) && info.ssi_signo == SIGUSR2);

    struct timespec no_wait = {0};
    CHECK(sigtimedwait(&one, NULL, &no_wait) == SIGUSR1);
    empty(fd);

    // Process-wide realtime delivery keeps both values and their order.
    const int rt = SIGRTMIN;
    sigset_t real_time = mask(rt);
    CHECK(sigprocmask(SIG_BLOCK, &real_time, NULL) == 0 && signalfd(fd, &real_time, 0) == fd);
    union sigval first = {.sival_int = 101}, second = {.sival_int = 102};
    CHECK(sigqueue(getpid(), rt, first) == 0 && sigqueue(getpid(), rt, second) == 0);
    struct signalfd_siginfo queued[2];
    CHECK(read(fd, queued, sizeof(queued)) == sizeof(queued));
    CHECK(queued[0].ssi_signo == (unsigned)rt && queued[1].ssi_signo == (unsigned)rt &&
          queued[0].ssi_int == 101 && queued[1].ssi_int == 102 && !pending(rt));
    CHECK(close(alias) == 0);

    // Child status is present in the signalfd record and separately waitable.
    CHECK(signalfd(fd, &child_set, 0) == fd);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 17};
    CHECK(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) { usleep(15000); _exit(25); }
    int ready;
    do { ready = epoll_wait(ep, &event, 1, 1000); } while (ready < 0 && errno == EINTR);
    CHECK(ready == 1 && event.data.u64 == 17 && (event.events & EPOLLIN));
    CHECK(pending(SIGCHLD));
    check_child_record(receive(fd), child, 25);
    CHECK(!pending(SIGCHLD));
    empty(fd);
    CHECK(epoll_wait(ep, &event, 1, 0) == 0 && close(ep) == 0);

    // select waits for the same guest signal; polling again after read is clear.
    child = fork();
    CHECK(child >= 0);
    if (!child) { usleep(15000); _exit(28); }
    fd_set readable;
    do {
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        const struct timespec bound = {.tv_sec = 1};
        ready = pselect(fd + 1, &readable, NULL, NULL, &bound, NULL);
    } while (ready < 0 && errno == EINTR);
    CHECK(ready == 1 && FD_ISSET(fd, &readable));
    check_child_record(receive(fd), child, 28);

    // A plain blocking read waits for the same guest child event.
    CHECK(fcntl(fd, F_SETFL, 0) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) { usleep(15000); _exit(26); }
    check_child_record(receive(fd), child, 26);

    // Interrupt a blocking read with a different signal that requests a restart.
    struct sigaction action = {.sa_handler = unrelated, .sa_flags = SA_RESTART};
    CHECK(sigaction(SIGUSR2, &action, NULL) == 0 && sigprocmask(SIG_UNBLOCK, &two, NULL) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) { usleep(15000); CHECK(kill(getppid(), SIGUSR2) == 0); usleep(15000); _exit(27); }
    CHECK(read(fd, &info, sizeof(info)) == sizeof(info) && saw_unrelated);
    check_child_record(info, child, 27);
    CHECK(sigprocmask(SIG_BLOCK, &two, NULL) == 0);

    // A thread-directed notification must never be consumed by a different task.
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && signalfd(fd, &one, 0) == fd);
    thread_fd = fd;
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, thread_read, NULL) == 0);
    while (!atomic_load(&thread_gate)) usleep(200);
    CHECK(pthread_kill(worker, SIGUSR1) == 0 && pthread_kill(worker, SIGUSR1) == 0);
    empty(fd);
    atomic_store(&thread_gate, 2);
    CHECK(pthread_join(worker, NULL) == 0);
    empty(fd);

    // A process-directed, blocked POSIX timer still carries its value.
    struct sigevent notify = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1,
                              .sigev_value.sival_int = 322};
    struct itimerspec when = {.it_value.tv_nsec = 15 * 1000 * 1000};
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &notify, &timer) == 0 && timer_settime(timer, 0, &when, NULL) == 0);
    wait_ready(fd);
    info = receive(fd);
    CHECK(info.ssi_signo == SIGUSR1 && info.ssi_code == SI_TIMER && info.ssi_int == 322);
    CHECK(timer_delete(timer) == 0);

    // Preserve the sender of an ordinary signal from another process.
    child = fork();
    CHECK(child >= 0);
    if (!child) _exit(kill(getppid(), SIGUSR1) != 0);
    wait_ready(fd);
    info = receive(fd);
    CHECK(info.ssi_signo == SIGUSR1 && info.ssi_code == SI_USER && info.ssi_pid == (unsigned)child);
    int sender_status;
    CHECK(waitpid(child, &sender_status, 0) == child && WIFEXITED(sender_status) && WEXITSTATUS(sender_status) == 0);

    // A forked guest inherits the handle but does not read the parent's queue.
    CHECK(kill(getpid(), SIGUSR1) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        empty(fd);
        CHECK(kill(getpid(), SIGUSR1) == 0 && receive(fd).ssi_pid == (unsigned)getpid());
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(receive(fd).ssi_pid == (unsigned)getpid() && close(fd) == 0);
    puts("signalfd: ALL PASS");
    return 0;
}
