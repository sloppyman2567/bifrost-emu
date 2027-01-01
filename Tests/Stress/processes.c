// processes: up to four children that fork, exec, stop, change their group, exit and are killed on command, and every way
// of waiting for them. The parent waits for a change before it asks about it, so the answers don't depend on timing.
#define _GNU_SOURCE
#include "stress.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CHILDREN = 4 };
enum state { NONE, RUNS, STOPPED, ENDED };
// An Android app stays in the process group and session it was started in, so as an app no step asks about them.
static struct { pid_t pid; int to, from; enum state state; int led; } child[CHILDREN];

static const char *who(pid_t pid) {
    static char text[16];
    if (pid == getpid()) return "parent";
    if (!as_app && pid == getpgid(0)) return "parent's";
    for (int i = 0; i < CHILDREN; ++i)
        if (child[i].pid && child[i].pid == pid) { snprintf(text, sizeof(text), "child%d", i); return text; }
    return pid == 0 ? "0" : pid < 0 ? "error" : "other";
}

// The child's side: one command byte and a number in, one long and errno out.
struct order { int what, value; };
struct answer { long result; int error; };
static _Noreturn void obey(int from, int to) {
    struct order order;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    while (read(from, &order, sizeof(order)) == sizeof(order)) {
        struct answer answer = {0, 0};
        errno = 0;
        switch (order.what) {
        case 'x': _exit(order.value);
        case 'k': kill(getpid(), order.value); answer.result = order.value; break;
        case 'p': answer.result = getppid(); break;
        case 'i': answer.result = getpid(); break;
        case 'g': answer.result = getpgid(0); break;
        case 's': answer.result = setsid(); break;
        case 'S': answer.result = getsid(0); break;
        case 'G': answer.result = setpgid(0, order.value); break;
        case 'f': {  // a grandchild that ends before the answer, or that this child leaves behind
            const pid_t grandchild = fork();
            if (!grandchild) _exit(order.value);
            int status = -1;
            answer.result = waitpid(grandchild, &status, 0) == grandchild ? status : -1;
            break;
        }
        case 'w': answer.result = waitpid(-1, NULL, WNOHANG); break;
        case 'e': {
            char in[12], out[12];
            snprintf(in, sizeof(in), "%d", from);
            snprintf(out, sizeof(out), "%d", to);
            char *arguments[] = {(char *)self_path, "child", in, out, NULL};
            char *environment[] = {"STRESS=1", NULL};
            execve(order.value ? "/nonexistent/program" : self_path, arguments, environment);
            answer.result = -1;
            break;
        }
        }
        answer.error = errno;
        if (write(to, &answer, sizeof(answer)) != sizeof(answer)) _exit(97);
    }
    _exit(0);
}
int processes_child(int argc, char **argv) {  // after execve: the first answer says it arrived
    if (argc != 4) return 96;
    const int to = atoi(argv[3]);
    const struct answer arrived = {getenv("STRESS") ? 4242 : -1, 0};
    if (write(to, &arrived, sizeof(arrived)) != sizeof(arrived)) return 95;
    obey(atoi(argv[2]), to);
}

static struct answer ask(int i, int what, int value) {
    struct answer answer = {-1, 0};
    const struct order order = {what, value};
    NEED(write(child[i].to, &order, sizeof(order)) == sizeof(order));
    if (read(child[i].from, &answer, sizeof(answer)) != sizeof(answer)) answer.error = -1;  // it ended
    errno = answer.error;
    return answer;
}
static void settle(int i, int events) {  // until the kernel reports it, without taking the report
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    NEED(!waitid(P_PID, (id_t)child[i].pid, &info, events | WNOWAIT));
    say(" [code%d status%d %s]", info.si_code, info.si_status, info.si_pid == child[i].pid ? "it" : "another");
}
static void forget(int i) { close(child[i].to); close(child[i].from); child[i].pid = 0; child[i].state = NONE; child[i].led = 0; }

static void begin(void) { signal(SIGPIPE, SIG_IGN); NEED(!setpgid(0, 0) || getpgid(0) == getpid()); }

static void step(void) {
    const int i = (int)pick(CHILDREN);
    if (child[i].state == NONE) {
        int down[2], up[2];
        NEED(!pipe2(down, 0) && !pipe2(up, 0));
        const pid_t pid = fork();
        if (!pid) {
            for (int k = 0; k < CHILDREN; ++k) if (child[k].pid) { close(child[k].to); close(child[k].from); }
            close(down[1]); close(up[0]);
            obey(down[0], up[1]);
        }
        NEED(pid > 0);
        close(down[0]); close(up[1]);
        child[i].pid = pid; child[i].to = down[1]; child[i].from = up[0]; child[i].state = RUNS;
        say(" start %d pid%s", i, ask(i, 'i', 0).result == pid ? " ok" : " differs");
        return;
    }
    const int ready = child[i].state == RUNS;
    int status = 0;
    switch (pick(16)) {
    case 0: case 1:
        if (!ready) { say(" ask skipped"); break; }
        say(" parent of %d is %s", i, who((pid_t)ask(i, 'p', 0).result));
        if (as_app) break;
        say(" group %s", who((pid_t)ask(i, 'g', 0).result));
        say(" session %s", ask(i, 'S', 0).result == getsid(0) ? "ours" : getsid(child[i].pid) == child[i].pid ? "its own" : "other");
        break;
    case 2:
        if (!ready) { say(" exec skipped"); break; }
        say(" exec %d", i);
        say_result(ask(i, 'e', chance(20)).result);
        say(" pid%s", ask(i, 'i', 0).result == child[i].pid ? " kept" : " changed");
        break;
    case 3: case 4: {
        if (!ready) { say(" exit skipped"); break; }
        const int code = (int)pick(300);
        say(" exit %d %d", i, code);
        ask(i, 'x', code);
        child[i].state = ENDED;
        settle(i, WEXITED);
        break;
    }
    case 5: case 6: {
        static const int ends[] = {SIGTERM, SIGKILL, SIGUSR1, SIGHUP, 40};
        if (child[i].state == ENDED) { say(" kill ended %d", i); say_result(kill(child[i].pid, chance(50) ? 0 : SIGTERM)); break; }
        const int signal = child[i].state == STOPPED ? SIGKILL : ends[pick(COUNT(ends))], group = child[i].led && chance(40);
        say(" kill%s %d %d", group ? " group" : "", i, signal);
        say_result(kill(group ? -child[i].pid : child[i].pid, signal));
        for (int k = 0; group && k < CHILDREN; ++k)
            if (k != i && child[k].state != NONE && child[k].state != ENDED && getpgid(child[k].pid) == child[i].pid) {
                if (child[k].state == STOPPED && signal != SIGKILL) kill(child[k].pid, SIGKILL);
                child[k].state = ENDED;
                siginfo_t info;
                NEED(!waitid(P_PID, (id_t)child[k].pid, &info, WEXITED | WNOWAIT));
                say(" and %d", k);
            }
        child[i].state = ENDED;
        settle(i, WEXITED);
        break;
    }
    case 7:
        if (!ready) { say(" stop skipped"); break; }
        say(" stop %d", i);
        say_result(kill(child[i].pid, SIGSTOP));
        child[i].state = STOPPED;
        settle(i, WSTOPPED);
        break;
    case 8:
        if (child[i].state != STOPPED) { say(" continue skipped"); break; }
        say(" continue %d", i);
        say_result(kill(child[i].pid, SIGCONT));
        child[i].state = RUNS;
        settle(i, WCONTINUED);
        say(" alive%s", ask(i, 'i', 0).result == child[i].pid ? "" : " differs");
        break;
    case 9:
        if (!ready) { say(" fork skipped"); break; }
        say(" grandchild of %d", i);
        say_result(ask(i, 'f', (int)pick(256)).result);
        say_result(ask(i, 'w', 0).result);
        break;
    case 10: {
        const int to = (int)pick(CHILDREN), own = chance(50);
        if (!child[to].pid || child[i].state == ENDED || as_app) { say(" group skipped"); break; }
        say(" setpgid %d to %s", i, own ? "itself" : who(child[to].pid));
        const int done = setpgid(child[i].pid, own ? 0 : child[to].pid);
        say_result(done);
        say(" now %s", who(getpgid(child[i].pid)));
        if (!done && own) child[i].led = 1;
        break;
    }
    case 11:
        if (!ready || as_app) { say(" session skipped"); break; }
        say(" setsid %d %s", i, who((pid_t)ask(i, 's', 0).result));
        say(" !%d", errno);
        if (getpgid(child[i].pid) == child[i].pid) child[i].led = 1;
        break;
    default: {  // wait, in every way that cannot block
        static const unsigned also[] = {WUNTRACED, WCONTINUED}, more[] = {WSTOPPED, WNOWAIT};
        static const int half[] = {50, 50};
        const int options = WNOHANG | (int)SOME(also, half), way = (int)pick(5);
        // Two children with news: the kernel takes its list in order, which is the order they were started in.
        if (way == 3) {
            siginfo_t info;
            memset(&info, 0, sizeof(info));
            const int events = WEXITED | WNOHANG | (int)SOME(more, half);
            say(" waitid %d options%x", i, events);
            say_result(waitid(P_PID, (id_t)child[i].pid, &info, events));
            say(" %s code%d status%d", who(info.si_pid), info.si_code, info.si_status);
            if (info.si_pid == child[i].pid && info.si_code != CLD_STOPPED && !(events & WNOWAIT)) forget(i);
            break;
        }
        if (way == 4) { say(" wait for a stranger"); say_result(waitpid(getppid(), &status, WNOHANG)); break; }
        const pid_t which = way == 0 ? -1 : way == 1 ? child[i].pid : child[i].led ? -child[i].pid : 0;
        const pid_t got = waitpid(which, &status, options);
        say(" wait way%d %d options%x %s", way, i, options, got < 0 ? "" : who(got));
        if (got < 0) { say(" !%d", errno); break; }
        if (got) say(" status%x", status);
        for (int k = 0; got && k < CHILDREN; ++k) if (child[k].pid == got && !WIFSTOPPED(status) && !WIFCONTINUED(status)) { forget(k); break; }
    }
    }
}
static void end(void) {
    for (int i = 0; i < CHILDREN; ++i) {
        if (!child[i].pid) continue;
        int status = -1;
        kill(child[i].pid, SIGKILL);
        while (waitpid(child[i].pid, &status, 0) == child[i].pid && !WIFEXITED(status) && !WIFSIGNALED(status)) {}
        say(" %d:%x", i, status);
        forget(i);
    }
    say_result(waitpid(-1, NULL, WNOHANG));
}
const struct pattern processes_pattern = {"processes", begin, step, end};
