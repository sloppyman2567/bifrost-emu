// test_proc_processes.c — /proc lists the processes of the guest's family, and each one's folder can be read, as `ps` does it:
// open /proc, read its numbers, then open "<pid>/stat" and "<pid>/cmdline" relative to that descriptor.
//
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)

static int listed(int pid) {
    DIR *dir = opendir("/proc");
    int found = 0;
    if (!dir) return -1;
    for (struct dirent *entry; (entry = readdir(dir));) found += atoi(entry->d_name) == pid;
    closedir(dir);
    return found;
}

static int read_at(int dir, int pid, const char *file, char *text, size_t size) {
    char path[64];
    snprintf(path, sizeof path, "%d/%s", pid, file);
    int fd = openat(dir, path, O_RDONLY);
    if (fd < 0) return -errno;
    ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return (int)n;
}

// The program again, as another process with arguments of its own.
static int sleeper(int ready) {
    prctl(PR_SET_NAME, "the sleeper");
    if (write(ready, "x", 1) != 1) return 1;
    for (;;) pause();
}

static void check_process(int proc, int pid, int parent, const char *name, const char *second) {
    char text[4096], path[64], program[256], own[256], comm[32], state;
    int number = 0, ppid = 0, pages = 0;
    struct stat st;
    CHECK(listed(pid) == 1, "/proc lists the process once");
    snprintf(path, sizeof path, "%d", pid);
    CHECK(fstatat(proc, path, &st, 0) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid(), "its folder belongs to the user");
    CHECK(read_at(proc, pid, "stat", text, sizeof text) > 0, "its stat is readable");
    CHECK(sscanf(text, "%d (%31[^)]) %c %d", &number, comm, &state, &ppid) == 4 && number == pid && ppid == parent &&
          !strcmp(comm, name), "its stat has its number, name and parent");
    CHECK(read_at(proc, pid, "comm", text, sizeof text) > 0 && !strncmp(text, name, strlen(name)), "its comm is its name");
    CHECK(read_at(proc, pid, "statm", text, sizeof text) > 0 && sscanf(text, "%d", &pages) == 1 && pages > 0, "its statm has a size");
    int length = read_at(proc, pid, "cmdline", text, sizeof text);
    CHECK(length > 0 && !strcmp(text + strlen(text) + 1, second), "its cmdline has its own arguments");
    snprintf(path, sizeof path, "%d/exe", pid);
    ssize_t a = readlinkat(proc, path, program, sizeof program), b = readlink("/proc/self/exe", own, sizeof own);
    CHECK(a > 0 && a == b && !memcmp(program, own, (size_t)a), "its exe is its program");
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sleeper")) return sleeper(atoi(argv[2]));
    int ready[2], status;
    char byte, number[16], name[32], text[256];
    if (pipe(ready)) return 1;
    prctl(PR_GET_NAME, name);
    int proc = open("/proc", O_RDONLY | O_DIRECTORY);
    CHECK(listed(getpid()) == 1, "/proc lists a process that never forked");
    pid_t child = fork();
    if (child == 0) {
        snprintf(number, sizeof number, "%d", ready[1]);
        execl("/proc/self/exe", argv[0], "sleeper", number, (char *)NULL);
        _exit(1);
    }
    CHECK(read(ready[0], &byte, 1) == 1, "the child runs");
    check_process(proc, child, getpid(), "the sleeper", "sleeper");

    // And the other way round: a child, as `ps` in a shell is, sees its parent.
    fflush(stdout);
    pid_t looker = fork();
    if (looker == 0) {
        failures = 0;
        CHECK(listed(getppid()) == 1 && listed(getpid()) == 1 && listed(child) == 1, "a child sees the whole family");
        CHECK(read_at(proc, getppid(), "stat", text, sizeof text) > 0 && atoi(text) == getppid() && strstr(text, name), "a child reads its parent's stat");
        fflush(stdout);
        _exit(failures != 0);
    }
    CHECK(waitpid(looker, &status, 0) == looker && status == 0, "a child's view");

    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    CHECK(listed(child) == 0, "a process that ended is gone from /proc");
    CHECK(read_at(proc, child, "stat", text, sizeof text) == -ENOENT, "and so are its files");
    printf(failures ? "test_proc_processes: FAILED\n" : "test_proc_processes: ALL PASS\n");
    return failures != 0;
}
