// test_process_groups.c — one set of process numbers for a program and its forked children: getppid, setpgid, setsid,
// kill and waitpid on a group, and a terminal's foreground group, and
// signals that end a waiting program.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
static int exit_of(pid_t pid) { int s = -1; waitpid(pid, &s, 0); return WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s); }
static volatile sig_atomic_t hits;
static void hit(int s) { (void)s; hits++; }
static void *sleeper(void *arg) { for (;;) pause(); return arg; }

int main(void) {
    const pid_t me = getpid(), group = getpgrp();
    pid_t pid = fork();
    if (!pid) _exit(getppid() == me && getpid() != me && getpgrp() == group ? 7 : 1);
    CHECK(exit_of(pid) == 7, "the child's parent and group are the numbers its parent sees");

    CHECK(setpgid(0, -1) == -1 && errno == EINVAL, "a negative group");
    CHECK(setpgid(0x3ffffff, 0) == -1 && errno == ESRCH, "a process that isn't there");
    CHECK(setpgid(0, 0x3ffffff) == -1 && errno == EPERM, "a group that isn't there");

    // Two children in a group of their own; both sides call setpgid, as shells do.
    pid_t child[2];
    for (int i = 0; i < 2; i++) {
        child[i] = fork();
        if (!child[i]) { setpgid(0, i ? child[0] : 0); for (;;) pause(); }
        CHECK(setpgid(child[i], child[0]) == 0, "moving a child");
        CHECK(getpgid(child[i]) == child[0], "the child's group");
    }
    signal(SIGUSR1, hit);
    CHECK(getpgrp() == group, "the parent stays in its group");
    CHECK(kill(-child[0], 0) == 0, "the group exists");
    CHECK(kill(-child[0], SIGKILL) == 0, "killing the group");
    int status, reaped = 0;
    while (waitpid(-child[0], &status, 0) > 0) reaped += WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    CHECK(reaped == 2 && errno == ECHILD, "both died, and waitpid(-group) saw both");
    CHECK(kill(-child[0], 0) == -1 && errno == ESRCH, "the group is gone");

    // A signal's default action ends a program that waits, whatever it waits for, and also one that is only about to.
    for (int round = 0, lost = 0; round < 180 && !lost; round++) {
        const int i = round % 3;
        int never[2], ready[2];
        if (pipe(never) || pipe(ready)) return 1;
        pid = fork();
        if (!pid) {
            signal(SIGUSR1, SIG_DFL);
            if (write(ready[1], "r", 1) != 1) _exit(1);
            fd_set set;
            FD_ZERO(&set);
            FD_SET(never[0], &set);
            for (;;) { if (i == 0) pause(); if (i == 1) select(never[0] + 1, &set, 0, 0, 0); if (i == 2) { char c; if (read(never[0], &c, 1)) _exit(2); } }
        }
        char c;
        if (read(ready[0], &c, 1) != 1) return 1;
        kill(pid, SIGUSR1);
        int s = 0;
        for (int waited = 0; waited < 2000 && waitpid(pid, &s, WNOHANG) == 0; waited++) usleep(1000);
        lost = !WIFSIGNALED(s) || WTERMSIG(s) != SIGUSR1;
        CHECK(!lost, i == 0 ? "ending a paused child" : i == 1 ? "a child in select" : "a child in read");
        if (lost) { kill(pid, SIGKILL); wait(0); }
        close(never[0]); close(never[1]); close(ready[0]); close(ready[1]);
    }

    // So does a program whose threads all wait: main() in pthread_join.
    pid = fork();
    if (!pid) {
        pthread_t thread;
        signal(SIGUSR1, SIG_DFL);
        pthread_create(&thread, 0, sleeper, 0);
        pthread_join(thread, 0);
        _exit(1);
    }
    usleep(100000);
    kill(pid, SIGUSR1);
    CHECK(exit_of(pid) == 128 + SIGUSR1, "ending a program in pthread_join");

    // kill(0, ...) reaches the caller's group, the caller included, and nobody else.
    pid = fork();
    if (!pid) {
        setpgid(0, 0);
        int ready[2];
        if (pipe(ready)) _exit(2);
        pid_t peer = fork();
        if (!peer) { signal(SIGUSR1, SIG_DFL); if (write(ready[1], "r", 1) != 1) _exit(1); for (;;) pause(); }
        char c;
        if (read(ready[0], &c, 1) != 1) _exit(3);
        if (kill(0, SIGUSR1)) _exit(4);
        _exit(exit_of(peer) == 128 + SIGUSR1 && hits == 1 ? 7 : 5);
    }
    CHECK(exit_of(pid) == 7, "kill(0) reaches the whole group");
    CHECK(hits == 0, "and not the parent's");

    pid = fork();
    if (!pid) _exit(setsid() == getpid() && getsid(0) == getpid() && getpgrp() == getpid() && setsid() == -1 && errno == EPERM ? 7 : 1);
    CHECK(exit_of(pid) == 7, "a new session");

    // A shell's job control: the terminal's foreground group is the one it was given.
    int master;
    pid = forkpty(&master, 0, 0, 0);
    if (!pid) {
        signal(SIGTTOU, SIG_IGN);
        if (tcgetpgrp(0) != getpgrp()) _exit(1);
        pid_t job = fork();
        if (!job) { setpgid(0, 0); for (;;) pause(); }
        setpgid(job, job);
        if (tcsetpgrp(0, job) || tcgetpgrp(0) != job) _exit(2);
        if (tcsetpgrp(0, 0x3ffffff) != -1) _exit(3);
        if (write(1, "go", 2) != 2) _exit(4);
        _exit(exit_of(job) == 128 + SIGINT ? 7 : 5);
    }
    char two[2];
    CHECK(read(master, two, 2) == 2 && write(master, "\3", 1) == 1, "typing Ctrl+C");
    CHECK(exit_of(pid) == 7, "Ctrl+C reaches the foreground job only");

    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
