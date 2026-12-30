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
    snprintf(path, sizeof path, "/proc/%d/task/%d/%s", pid, tid, file);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return (int)n;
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
    // In a sandbox the emulator's parent, a host process, stays hidden. (Natively it is visible, as Linux has it.)
    if (argc > 1 && !strcmp(argv[1], "sandboxed")) CHECK(list_tasks(getppid(), tids, 16) == -1 && errno == ENOENT, "a process outside the family has no task directory");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    CHECK(list_tasks(child, tids, 16) == -1 && errno == ENOENT, "a reaped child has no task directory");
    printf(failures ? "test_proc_child_task: FAILED\n" : "test_proc_child_task: ALL PASS\n");
    return failures != 0;
}
