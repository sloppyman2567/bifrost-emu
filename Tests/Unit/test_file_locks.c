// test_file_locks.c — record locks (F_SETLK) and open file description locks (F_OFD_SETLK): who holds them, what drops
// them, and the limits on descriptor numbers.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
static int lock(int fd, int cmd, int type, int at) {
    struct flock l = {.l_type = type, .l_whence = SEEK_SET, .l_start = at, .l_len = 1};
    return fcntl(fd, cmd, &l);
}
// The process that keeps another one from locking byte `at`: its pid, or 0.
static int owner(int fd, int at) {
    int out[2], pid = -1;
    if (pipe(out)) return -1;
    if (!fork()) {
        struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = at, .l_len = 1};
        int who = fcntl(fd, F_GETLK, &l) ? -2 : l.l_type == F_UNLCK ? 0 : l.l_pid;
        _exit(write(out[1], &who, sizeof who) != sizeof who);
    }
    if (read(out[0], &pid, sizeof pid) != sizeof pid) pid = -3;
    close(out[0]); close(out[1]);
    wait(0);
    return pid;
}
static void nothing(int s) { (void)s; }

int main(void) {
    char name[] = "/tmp/bifrost-locks-XXXXXX";
    int fd = mkstemp(name), other = open(name, O_RDWR);
    CHECK(fd >= 0 && other >= 0 && ftruncate(fd, 8192) == 0, "a file");
    unlink(name);

    CHECK(lock(fd, F_SETLK, F_WRLCK, 0) == 0 && owner(fd, 0) == getpid(), "F_GETLK names the holder");
    void *map = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED && munmap(map, 8192) == 0 && owner(fd, 0) == getpid(), "unmapping the file keeps the lock");
    char name2[] = "/tmp/bifrost-locks-XXXXXX";
    int second = mkstemp(name2);
    unlink(name2);
    CHECK(second >= 0 && ftruncate(second, 4096) == 0 && lock(second, F_SETLK, F_WRLCK, 0) == 0, "a second file");
    for (int i = 0; i < 3; i++) {
        map = mmap(0, 4096, PROT_READ, MAP_SHARED, second, 0);
        CHECK(map != MAP_FAILED && munmap(map, 4096) == 0, "mapping it");
    }
    close(open("/dev/null", O_RDONLY));
    CHECK(owner(fd, 0) == getpid() && owner(second, 0) == getpid(), "closing another file keeps both locks");
    close(dup(second));
    CHECK(owner(fd, 0) == getpid() && owner(second, 0) == 0, "closing the second drops only its own");
    close(second);
    close(dup(fd));
    CHECK(owner(fd, 0) == 0, "closing any descriptor of the file drops it");
    CHECK(lock(fd, F_SETLK, F_WRLCK, 0) == 0, "locking again");
    int copy = dup(fd);
    CHECK(dup2(1, copy) == copy && owner(fd, 0) == 0, "so does replacing one with dup2");
    close(copy);

    // Waiting for a lock ends with EINTR when a signal handler runs.
    int go[2];
    char c;
    CHECK(pipe(go) == 0, "a pipe");
    pid_t holder = fork();
    if (!holder) { lock(fd, F_SETLK, F_WRLCK, 1); if (write(go[1], "x", 1) != 1) _exit(1); for (;;) pause(); }
    CHECK(read(go[0], &c, 1) == 1, "the holder is ready");
    struct sigaction act = {.sa_handler = nothing};
    sigaction(SIGALRM, &act, 0);
    alarm(1);
    CHECK(lock(fd, F_SETLKW, F_WRLCK, 1) == -1 && errno == EINTR, "a signal ends the wait");
    kill(holder, SIGKILL);
    CHECK(lock(fd, F_SETLKW, F_WRLCK, 1) == 0, "the lock is free once the holder is gone");
    wait(0);

    CHECK(lock(fd, F_OFD_SETLK, F_WRLCK, 5) == 0, "an open file description lock");
    CHECK(lock(other, F_OFD_SETLK, F_WRLCK, 5) == -1 && errno == EAGAIN, "holds against another open of the file");
    CHECK(owner(other, 5) == -1, "and has no process");
    close(dup(fd));
    CHECK(lock(other, F_OFD_SETLK, F_WRLCK, 5) == -1, "and outlives a dup");
    close(fd);
    CHECK(lock(other, F_OFD_SETLK, F_WRLCK, 5) == 0, "until the last descriptor closes");

    struct f_owner_ex to = {F_OWNER_TID, gettid()}, is = {0};
    CHECK(fcntl(other, F_SETOWN_EX, &to) == 0 && fcntl(other, F_GETOWN_EX, &is) == 0 && is.type == F_OWNER_TID && is.pid == gettid(), "F_SETOWN_EX");
    to.type = 9;
    CHECK(fcntl(other, F_SETOWN_EX, &to) == -1 && errno == EINVAL, "an unknown kind of owner");

    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    const int max = limit.rlim_cur > 1 << 30 ? 1 << 30 : (int)limit.rlim_cur;
    CHECK(dup2(1, max) == -1 && errno == EBADF, "dup2 at the limit");
    CHECK(fcntl(1, F_DUPFD, max) == -1 && errno == EINVAL, "F_DUPFD at the limit");
    CHECK(fcntl(1, F_DUPFD, -1) == -1 && errno == EINVAL, "F_DUPFD below zero");
    CHECK(dup3(1, 20, 1) == -1 && errno == EINVAL, "dup3 with an unknown flag");

    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
