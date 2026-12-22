// test_honest_answers.c — calls that must do what they say or say no: memory advice and locks, scheduling, privileged
// calls and bad arguments. An "ok" for something that didn't happen is a bug here.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, error, what) do { errno = 0; CHECK((long)(call) == -1 && errno == (error), what); } while (0)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
static int child_says(int yes) { if (!fork()) _exit(!yes); int s; wait(&s); return s == 0; }
static void *idle(void *gate) { pthread_mutex_lock(gate); pthread_mutex_unlock(gate); return 0; }

static void memory(void) {
    const long page = sysconf(_SC_PAGESIZE);
    char *m = mmap(0, 4 * page, PROT_READ | PROT_WRITE, ANON, -1, 0);
    memset(m, 7, 4 * page);
    CHECK(madvise(m, page, MADV_WIPEONFORK) == 0, "MADV_WIPEONFORK");
    pid_t pid = fork();
    if (!pid) _exit(m[0] == 0 && m[page - 1] == 0 && m[page] == 7 ? 7 : 1);
    int s;
    CHECK(waitpid(pid, &s, 0) == pid && WEXITSTATUS(s) == 7 && m[0] == 7, "the child's copy of the page is empty");
    CHECK(mmap(m, page, PROT_READ | PROT_WRITE, ANON | MAP_FIXED, -1, 0) == m, "a new mapping in its place");
    m[0] = 9;
    pid = fork();
    if (!pid) _exit(m[0] == 9 ? 7 : 1);
    CHECK(waitpid(pid, &s, 0) == pid && WEXITSTATUS(s) == 7, "which a child does get");

    FAILS(madvise(m, page, -1), EINVAL, "unknown advice");
    FAILS(mmap(0, page, PROT_READ, MAP_ANONYMOUS, -1, 0), EINVAL, "neither shared nor private");
    FAILS(munmap(m, 0), EINVAL, "munmap of nothing");
    unsigned char vec[8];
    memset(vec, 0xaa, sizeof vec);
    CHECK(mlock(m, 2 * page) == 0 && mincore(m, 2 * page, vec) == 0 && (vec[0] & 1) && (vec[1] & 1) && vec[2] == 0xaa, "mlock and mincore");
    FAILS(madvise(m, page, MADV_DONTNEED), EINVAL, "discarding a locked page");
    CHECK(munlock(m, 2 * page) == 0 && madvise(m, page, MADV_DONTNEED) == 0 && m[0] == 0, "and an unlocked one");
    CHECK(mlock(m, page) == 0, "a locked page");
    CHECK(munmap(m + 2 * page, page) == 0, "a hole");
    FAILS(madvise(m, 4 * page, MADV_NORMAL), ENOMEM, "advice across a hole");
    FAILS(mlock(m, 4 * page), ENOMEM, "locking across a hole");
    memset(vec, 0xaa, sizeof vec);
    FAILS(mincore(m, 64 * 1024 * page, vec), ENOMEM, "mincore past the mapping");
    CHECK(vec[0] != 0xaa && vec[2] == 0xaa, "which writes up to the hole");
    FAILS(syscall(SYS_mlock2, m, page, 8), EINVAL, "an unknown lock flag");
    FAILS(mlockall(0), EINVAL, "mlockall of nothing");
    CHECK(munmap(m, page) == 0 && mmap(m, page, PROT_READ | PROT_WRITE, ANON | MAP_FIXED, -1, 0) == m && m[0] == 0, "unmapping a locked page");
}
static void scheduling(void) {
    cpu_set_t set, got;
    CPU_ZERO(&set);
    CPU_SET(1, &set);
    pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
    pthread_t thread;
    pthread_mutex_lock(&gate);
    pthread_create(&thread, 0, idle, &gate);
    CHECK(pthread_setaffinity_np(thread, sizeof set, &set) == 0, "another thread's CPUs");
    CHECK(pthread_getaffinity_np(thread, sizeof got, &got) == 0 && CPU_EQUAL(&set, &got), "are kept");
    CHECK(sched_getaffinity(0, sizeof got, &got) == 0 && !CPU_EQUAL(&set, &got), "and only its own");
    CHECK(sched_setaffinity(0, sizeof set, &set) == 0 && sched_getcpu() == 1, "this thread's CPU");
    CHECK(child_says(sched_getaffinity(0, sizeof got, &got) == 0 && CPU_EQUAL(&set, &got)), "a child inherits it");
    CPU_ZERO(&set);
    FAILS(sched_setaffinity(0, sizeof set, &set), EINVAL, "no CPU at all");
    FAILS(sched_setaffinity(0x3ffffff, sizeof set, &got), ESRCH, "a missing process");

    // Called directly: musl's own functions refuse without asking the kernel.
    struct sched_param none = {0}, five = {5};
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER && syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &none) == 0 && syscall(SYS_sched_getscheduler, 0) == SCHED_BATCH, "SCHED_BATCH is kept");
    FAILS(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &five), EINVAL, "a priority for SCHED_OTHER");
    CHECK(sched_get_priority_max(SCHED_OTHER) == 0 && sched_get_priority_max(SCHED_FIFO) == 99, "priority ranges");
    FAILS(sched_get_priority_max(77), EINVAL, "an unknown policy");
    const int nice0 = getpriority(PRIO_PROCESS, 0);
    CHECK(setpriority(PRIO_PROCESS, 0, nice0 + 3) == 0 && getpriority(PRIO_PROCESS, 0) == nice0 + 3, "setpriority is kept");
    FAILS(getpriority(PRIO_PROCESS, 0x3ffffff), ESRCH, "a missing process's priority");
    FAILS(setpriority(9, 0, 0), EINVAL, "an unknown kind of priority");
    pthread_mutex_unlock(&gate);
    pthread_join(thread, 0);
}
static void arguments(void) {
    struct stat st;
    struct statfs sf;
    char byte;
    char name[] = "/tmp/bifrost-honest-XXXXXX";
    int fd = mkstemp(name), closed = dup(fd);
    close(closed);
    CHECK(syscall(452 /* fchmodat2 */, AT_FDCWD, name, 0640, AT_SYMLINK_NOFOLLOW) == 0 || errno == ENOSYS, "fchmodat2");
    CHECK(errno == ENOSYS || (fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0640), "changes the mode");
    FAILS(syscall(SYS_openat, AT_FDCWD, 0, O_RDONLY), EFAULT, "a null path");
    FAILS(statfs("/nonexistent", &sf), ENOENT, "statfs of a missing path");
    FAILS(readlink(name, &byte, 1), EINVAL, "readlink of a file");
    struct iovec v = {&byte, (size_t)-1};
    FAILS(syscall(SYS_writev, fd, &v, 1), EINVAL, "a negative length");
    FAILS(syscall(SYS_readv, fd, &v, 1025), EINVAL, "too many buffers");
    CHECK(fallocate(fd, 0, 0, 8192) == 0 && pwrite(fd, "xy", 2, 4095) == 2, "a file with two blocks");
    CHECK(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 4096) == 0 || errno == EOPNOTSUPP, "a punched hole");
    int path = open(name, O_PATH);
    FAILS(syscall(SYS_ioctl, path, 0x5401 /* TCGETS */, &st), EBADF, "ioctl on an O_PATH descriptor");
    struct sockaddr_storage at;
    socklen_t length = sizeof at;
    FAILS(getsockname(closed + 40, (void *)&at, &length), EBADF, "getsockname on a closed descriptor");
    FAILS(send(closed + 40, "x", 1, 0), EBADF, "send on a closed descriptor");
    FAILS(fsync(closed + 40), EBADF, "fsync on a closed descriptor");
    struct pollfd p = {closed + 40, POLLIN, 0};
    CHECK(poll(&p, 1, 1000) == 1 && p.revents == POLLNVAL, "poll on a closed descriptor");
    fd_set set;
    FD_ZERO(&set);
    FD_SET(closed + 40, &set);
    struct timeval now = {0, 0};
    FAILS(select(closed + 41, &set, 0, 0, &now), EBADF, "select on a closed descriptor");
    FAILS(syscall(SYS_getrandom, &byte, 1, 0x80), EINVAL, "an unknown getrandom flag");
    FAILS(syscall(SYS_tgkill, 0, 1, 0), EINVAL, "tgkill without a process");
    if (geteuid() != 0) {
        FAILS(sethostname("x", 1), EPERM, "sethostname");
        FAILS(syscall(SYS_vhangup), EPERM, "vhangup");
    }
    unlink(name);
}
int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    memory();
    arguments();
    scheduling();
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
