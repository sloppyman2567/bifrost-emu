// test_proc_child_task.c — a process sees the threads of a process it forked in /proc/<pid>/task, as on Linux.
//
// The listing and each task's status and comm come from the fork family's own table: guest thread ids, never the
// emulator's threads. A process outside the family stays invisible, and a reaped child is gone.
//
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)

static int ready[2];

static void *worker(void *unused) {
    (void)unused;
    prctl(PR_SET_NAME, "second");
    int tid = (int)syscall(SYS_gettid);
    if (write(ready[1], &tid, sizeof tid) != sizeof tid) _exit(2);
    for (;;) pause();
}

// A tracer that is not its process's first thread: TracerPid names the thread, as on Linux.
static int traced, tracer_tid, tracer_seen = -1;
static void *tracer(void *unused) {
    (void)unused;
    char path[64], text[8192];
    tracer_tid = (int)syscall(SYS_gettid);
    if (ptrace(PTRACE_ATTACH, traced, NULL, NULL)) return NULL;
    waitpid(traced, NULL, __WALL);
    snprintf(path, sizeof path, "/proc/%d/status", traced);
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, text, sizeof text - 1);
    if (fd >= 0) close(fd);
    text[n > 0 ? n : 0] = 0;
    const char *at = strstr(text, "TracerPid:");
    if (at) tracer_seen = atoi(at + 10);
    ptrace(PTRACE_DETACH, traced, NULL, NULL);
    return NULL;
}

static int list_tasks(int pid, int *tids, int room) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", pid);
    DIR *dir = opendir(path);
    if (!dir) return -1;
    int count = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (entry->d_name[0] != '.' && count < room) tids[count++] = atoi(entry->d_name);
    closedir(dir);
    return count;
}

static int read_task(int pid, int tid, const char *file, char *text, size_t size) {
    char path[96];
    if (tid) snprintf(path, sizeof path, "/proc/%d/task/%d/%s", pid, tid, file);
    else snprintf(path, sizeof path, "/proc/%d/%s", pid, file);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return (int)n;
}

// A number in a status text, or -1.
static int status_number(const char *text, const char *field) {
    char key[32];
    snprintf(key, sizeof key, "\n%s:\t", field);
    const char *at = strstr(text, key);
    return at ? atoi(at + strlen(key)) : -1;
}

// What a forked child reads from a status file this process opened: whether it still names `pid` and its thread `tid`.
static int inherited_status_names(const char *path, int pid, int tid) {
    char text[8192];
    int fd = open(path, O_RDONLY), code = -1;
    if (fd < 0) return 0;
    pid_t reader = fork();
    if (reader == 0) {
        // Seeking back to the start makes the text again, on Linux too.
        lseek(fd, 0, SEEK_SET);
        ssize_t n = read(fd, text, sizeof text - 1);
        text[n > 0 ? n : 0] = 0;
        _exit(status_number(text, "Tgid") == pid && status_number(text, "Pid") == tid ? 0 : 1);
    }
    close(fd);
    waitpid(reader, &code, 0);
    return WIFEXITED(code) && WEXITSTATUS(code) == 0;
}

// The number of fields in a stat line, and the ones the test compares.
static int parse_stat(const char *text, int *pid, char *state, int *ppid, int *pgid, int *sid, int *threads) {
    const char *at = strrchr(text, ')');
    if (!at || sscanf(text, "%d", pid) != 1) return 0;
    if (sscanf(at + 1, " %c %d %d %d", state, ppid, pgid, sid) != 4) return 0;
    int field = 2;
    char copy[4096];
    snprintf(copy, sizeof copy, "%s", at + 1);
    for (char *word = strtok(copy, " \n"); word; word = strtok(NULL, " \n"))
        if (++field == 20) *threads = atoi(word);
    return field;
}

int main(int argc, char **argv) {
    int tids[16], second = 0;
    char text[8192], want[64], path[64];
    if (pipe(ready)) return 1;
    pid_t child = fork();
    if (child == 0) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, worker, NULL)) _exit(1);
        for (;;) pause();
    }
    CHECK(read(ready[0], &second, sizeof second) == sizeof second, "the child started its second thread");

    int count = list_tasks(child, tids, 16);
    CHECK(count == 2, "the child's task directory lists its two threads");
    int leader = 0, other = 0;
    for (int i = 0; i < count; i++) { leader += tids[i] == child; other += tids[i] == second; }
    CHECK(leader == 1 && other == 1, "the listing has the child's own thread ids");

    snprintf(path, sizeof path, "/proc/%d/task", child);
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISDIR(st.st_mode), "stat says the task directory is a directory");

    CHECK(read_task(child, child, "status", text, sizeof text) > 0, "the leader's status is readable");
    snprintf(want, sizeof want, "\nTgid:\t%d\n", child);
    CHECK(strstr(text, want), "the leader's Tgid is the child");
    snprintf(want, sizeof want, "\nPPid:\t%d\n", getpid());
    CHECK(strstr(text, want), "the leader's PPid is this process");
    CHECK(strstr(text, "\nThreads:\t2\n"), "the leader's status counts the child's threads");
    CHECK(read_task(child, second, "status", text, sizeof text) > 0, "the second thread's status is readable");
    snprintf(want, sizeof want, "\nPid:\t%d\n", second);
    CHECK(strstr(text, want), "the second thread's Pid is its thread id");
    CHECK(read_task(child, child, "comm", text, sizeof text) > 0 && strchr(text, '\n'), "the leader's comm is readable");

    CHECK(read_task(child, 999999999, "status", text, sizeof text) == -ENOENT, "an unknown thread is ENOENT");

    // The same process seen without its task directory: its stat and comm, and each thread's stat.
    char state = 0;
    int pid = 0, ppid = 0, pgid = 0, sid = 0, threads = 0;
    CHECK(read_task(child, 0, "stat", text, sizeof text) > 0, "the child's stat is readable");
    CHECK(parse_stat(text, &pid, &state, &ppid, &pgid, &sid, &threads) == 52, "the child's stat has all 52 fields");
    CHECK(pid == child && ppid == getpid(), "the child's stat has its pid and parent");
    CHECK(pgid == getpgid(child) && sid == getsid(child), "the child's stat has its group and session");
    CHECK(threads == 2, "the child's stat counts its own threads");
    CHECK(strchr("RSDt", state), "the child's stat says it is alive");
    CHECK(read_task(child, 0, "comm", text, sizeof text) > 0 && strchr(text, '\n'), "the child's comm is readable");
    CHECK(read_task(child, second, "stat", text, sizeof text) > 0, "the second thread's stat is readable");
    CHECK(parse_stat(text, &pid, &state, &ppid, &pgid, &sid, &threads) == 52 && pid == second, "the second thread's stat names it");
    CHECK(strstr(text, "(second)"), "the second thread's stat has its name");
    snprintf(path, sizeof path, "/proc/%d/stat", child);
    CHECK(stat(path, &st) == 0 && S_ISREG(st.st_mode), "stat says the child's stat is a file");

    // This process's own worker thread has a status file too, and the listing of its directory names it.
    pthread_t thread;
    int own = 0;
    CHECK(pthread_create(&thread, NULL, worker, NULL) == 0 && read(ready[0], &own, sizeof own) == sizeof own, "a second thread of this process");
    CHECK(read_task(getpid(), own, "status", text, sizeof text) > 0, "an own thread's status is readable");
    snprintf(want, sizeof want, "\nPid:\t%d\n", own);
    CHECK(strstr(text, want), "an own thread's status names that thread");
    snprintf(want, sizeof want, "\nTgid:\t%d\n", getpid());
    CHECK(strstr(text, want), "an own thread's Tgid is this process");
    CHECK(strstr(text, "\nThreads:\t2\n"), "an own thread's status counts this process's threads");
    CHECK(read_task(getpid(), 999999999, "status", text, sizeof text) == -ENOENT, "an unknown own thread is ENOENT");

    // A status file opened before a fork still describes the process that opened it.
    CHECK(inherited_status_names("/proc/self/status", getpid(), getpid()), "an inherited status file keeps its process");
    snprintf(path, sizeof path, "/proc/self/task/%d/status", getpid());
    CHECK(inherited_status_names(path, getpid(), getpid()), "the first thread's inherited status file keeps its process");
    snprintf(path, sizeof path, "/proc/self/task/%d/status", own);
    CHECK(inherited_status_names(path, getpid(), own), "a worker's inherited status file keeps its thread");

    // A child that traces only the worker shows up in the worker's status, and not in the first thread's.
    int attached[2], done[2], code = -1;
    char byte = 0;
    CHECK(pipe(attached) == 0 && pipe(done) == 0, "pipes for the tracing child");
    pid_t attacher = fork();
    if (attacher == 0) {
        close(done[1]);
        if (read(done[0], &byte, 1) != 1) _exit(1);  // the parent has allowed this child to trace it
        if (ptrace(PTRACE_ATTACH, own, NULL, NULL)) _exit(2);
        waitpid(own, NULL, __WALL);
        if (write(attached[1], "a", 1) != 1) _exit(3);
        if (read(done[0], &byte, 1) != 1) _exit(4);
        _exit(ptrace(PTRACE_DETACH, own, NULL, NULL) ? 5 : 0);
    }
    close(attached[1]);
    close(done[0]);
    prctl(PR_SET_PTRACER, attacher, 0, 0, 0);
    CHECK(write(done[1], "g", 1) == 1 && read(attached[0], &byte, 1) == 1, "the child attached to the worker");
    CHECK(read_task(getpid(), own, "status", text, sizeof text) > 0 && status_number(text, "TracerPid") == attacher, "a traced worker's status names its tracer");
    CHECK(read_task(getpid(), getpid(), "status", text, sizeof text) > 0 && status_number(text, "TracerPid") == 0, "the first thread is not traced");
    CHECK(write(done[1], "d", 1) == 1, "the child may detach");
    waitpid(attacher, &code, 0);
    CHECK(WIFEXITED(code) && WEXITSTATUS(code) == 0, "the tracing child ended well");

    // A process whose parent has ended: its threads' status has the new parent, as getppid does.
    int orphan[2], same = 0;
    CHECK(pipe(orphan) == 0, "a pipe for the orphan");
    pid_t middle = fork();
    if (middle == 0) {
        pid_t old = getpid();
        if (fork() == 0) {
            for (int i = 0; i < 2000 && getppid() == old; i++) usleep(1000);
            int good = getppid() != old && read_task(getpid(), getpid(), "status", text, sizeof text) > 0 && status_number(text, "PPid") == getppid();
            _exit(write(orphan[1], &good, sizeof good) != sizeof good);
        }
        _exit(0);
    }
    close(orphan[1]);
    waitpid(middle, NULL, 0);
    CHECK(read(orphan[0], &same, sizeof same) == sizeof same && same == 1, "an orphan's thread status has its new parent");

    pthread_t tracing;
    traced = child;
    CHECK(pthread_create(&tracing, NULL, tracer, NULL) == 0 && pthread_join(tracing, NULL) == 0, "the tracing thread ran");
    CHECK(tracer_seen == tracer_tid, "TracerPid is the tracing thread's id");

    // In a sandbox the emulator's parent, a host process, stays hidden. (Natively it is visible, as Linux has it.)
    if (argc > 1 && !strcmp(argv[1], "sandboxed")) CHECK(list_tasks(getppid(), tids, 16) == -1 && errno == ENOENT, "a process outside the family has no task directory");
    if (argc > 1 && !strcmp(argv[1], "sandboxed")) CHECK(read_task(getppid(), 0, "stat", text, sizeof text) < 0, "a process outside the family has no stat");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    CHECK(list_tasks(child, tids, 16) == -1 && errno == ENOENT, "a reaped child has no task directory");
    CHECK(read_task(child, 0, "stat", text, sizeof text) == -ENOENT, "a reaped child has no stat");
    printf(failures ? "test_proc_child_task: FAILED\n" : "test_proc_child_task: ALL PASS\n");
    return failures != 0;
}
