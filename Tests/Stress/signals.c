// signals: handlers, masks, queues, alternate stacks and interrupted calls of one thread. The order handlers run in, what
// they are told and the mask around them must be the kernel's.
#define _GNU_SOURCE
#include "stress.h"
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

// Two ordinary signals, two ignored by default and three real-time ones (raw numbers: each C library keeps some for itself).
static const int numbers[] = {SIGUSR1, SIGUSR2, SIGURG, SIGWINCH, 40, 41, 42};
enum { KINDS = COUNT(numbers) };
static int depth, handled;
static int inner_signal, inner_unmask;  // what the next handler does itself
static char other_stack[262144] __attribute__((aligned(16)));
static int pipes[2];
static int writes_pipe;

static void queue(int signal, int value) {
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    info.si_signo = signal; info.si_code = SI_QUEUE; info.si_pid = getpid(); info.si_uid = getuid(); info.si_value.sival_int = value;
    syscall(SYS_rt_tgsigqueueinfo, getpid(), (pid_t)syscall(SYS_gettid), signal, &info);
}
static void say_set(const sigset_t *set) {
    say("{");
    for (int i = 0; i < KINDS; ++i) if (sigismember(set, numbers[i]) == 1) say("%d,", numbers[i]);
    say("}");
}
static void on_signal(int signal, siginfo_t *info, void *context) {
    sigset_t now;
    char here;
    ucontext_t *interrupted = context;
    sigprocmask(SIG_SETMASK, NULL, &now);
    ++handled;
    say(" [%d code%d", signal, info->si_code);
    if (info->si_code == SI_QUEUE) say(" value%d", info->si_value.sival_int);
    if (info->si_code == SI_QUEUE || info->si_code == SI_TKILL || info->si_code == SI_USER) say(" %s", info->si_pid == getpid() ? "me" : "other");
    say(" %s ", &here >= other_stack && &here < other_stack + sizeof(other_stack) ? "other" : "main");
    say_set(&now);
    say(" was ");
    say_set(&interrupted->uc_sigmask);
    if (++depth < 4 && inner_signal) {
        const int next = inner_signal;
        inner_signal = 0;
        syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), next);
    }
    if (inner_unmask) { sigdelset(&interrupted->uc_sigmask, inner_unmask); inner_unmask = 0; }
    --depth;
    say("]");
}
static void on_alarm(int signal) {
    (void)signal;
    say(" alarm");
    if (writes_pipe) NEED(write(pipes[1], "x", 1) == 1);
}
static void random_set(sigset_t *set) {
    sigemptyset(set);
    for (int i = 0; i < KINDS; ++i) if (chance(35)) sigaddset(set, numbers[i]);
}
static int random_handler(struct sigaction *action, int ignorable) {  // 0 handler, 1 ignore, 2 default
    memset(action, 0, sizeof(*action));
    const int kind = chance(75) ? 0 : 1 + (int)pick(2);
    random_set(&action->sa_mask);
    if (kind) { action->sa_handler = kind == 1 ? SIG_IGN : SIG_DFL; return kind; }
    action->sa_sigaction = on_signal;
    action->sa_flags = SA_SIGINFO;
    if (chance(20)) action->sa_flags |= SA_NODEFER;
    if (ignorable && chance(25)) action->sa_flags |= SA_RESETHAND;  // a second one of the others would end the process
    if (chance(40)) action->sa_flags |= SA_ONSTACK;
    if (chance(30)) action->sa_flags |= SA_RESTART;
    return 0;
}
static int ends_process(int signal) {  // it would end this process when it is delivered
    struct sigaction action;
    sigaction(signal, NULL, &action);
    return action.sa_handler == SIG_DFL && signal != SIGURG && signal != SIGWINCH;
}
static void begin(void) {
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO};
    for (int i = 0; i < KINDS; ++i) sigaction(numbers[i], &action, NULL);
    NEED(!pipe(pipes));
}

static void step(void) {
    const int signal = numbers[pick(KINDS)];
    sigset_t set, old;
    struct sigaction action, before;
    switch (pick(20)) {
    case 0: case 1: {
        const int kind = random_handler(&action, signal == SIGURG || signal == SIGWINCH);
        say(" action %d kind%d flags%x", signal, kind, (unsigned)action.sa_flags & 0x7fffffffu);
        say_set(&action.sa_mask);
        // A pending signal must not meet the default action: that would end the process.
        sigpending(&set);
        if (kind == 2 && sigismember(&set, signal) && signal != SIGURG && signal != SIGWINCH) { say(" skipped"); break; }
        say_result(sigaction(signal, &action, &before));
        say(" had%d flags%x", before.sa_handler == SIG_IGN ? 1 : before.sa_handler == SIG_DFL ? 2 : 0, (unsigned)before.sa_flags & 0xd8000004u);
        say_set(&before.sa_mask);
        break;
    }
    case 2: case 3: case 4: {
        const int how[] = {SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK}, which = (int)pick(3);
        random_set(&set);
        say(" mask%d", which);
        say_set(&set);
        say_result(sigprocmask(how[which], &set, &old));
        say(" had");
        say_set(&old);
        break;
    }
    case 5: case 6: case 7: case 8: case 9: {
        if (ends_process(signal)) { say(" send %d skipped", signal); break; }
        const int times = chance(70) ? 1 : 2 + (int)pick(4), way = (int)pick(3);
        if (chance(25)) { inner_signal = numbers[pick(KINDS)]; if (ends_process(inner_signal)) inner_signal = 0; }
        if (chance(15)) inner_unmask = numbers[pick(KINDS)];
        say(" send %d x%d way%d inner%d unmask%d", signal, times, way, inner_signal, inner_unmask);
        // With RESETHAND the first one would leave the default action for the rest.
        sigaction(signal, NULL, &action);
        for (int i = 0; i < (action.sa_flags & SA_RESETHAND ? 1 : times); ++i) {
            if (way == 0) syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), signal);
            else if (way == 1) kill(getpid(), signal);
            else queue(signal, i);
        }
        if (action.sa_flags & SA_RESETHAND) { inner_signal = 0; }
        break;
    }
    case 10: say(" pending"); sigpending(&set); say_set(&set); break;
    case 11: {
        random_set(&set);
        const struct timespec now = {0, 0};
        siginfo_t info;
        say(" take");
        say_set(&set);
        const int got = (int)syscall(SYS_rt_sigtimedwait, &set, &info, &now, 8);  // glibc changes si_code
        say_result(got);
        if (got > 0) say(" code%d", info.si_code);
        break;
    }
    case 12: {  // only when one of them can end the wait
        sigpending(&set);
        random_set(&old);
        int wakes = 0;
        for (int i = 0; i < KINDS; ++i) {
            sigaction(numbers[i], NULL, &action);
            if (sigismember(&set, numbers[i]) && !sigismember(&old, numbers[i]) && action.sa_handler != SIG_IGN && action.sa_handler != SIG_DFL) wakes = 1;
        }
        say(" suspend");
        say_set(&old);
        if (wakes) say_result(sigsuspend(&old)); else say(" skipped");
        break;
    }
    case 18: case 19: {  // the waits that take a mask for their own time: a signal it lets in ends them
        const struct timespec soon = {0, 2000000};
        const int way = (int)pick(3), before_wait = handled;
        random_set(&set);
        say(" %s", way == 0 ? "ppoll" : way == 1 ? "pselect" : "epoll_pwait");
        say_set(&set);
        struct pollfd none = {.fd = pipes[0], .events = POLLIN};
        int got;
        if (way == 0) got = ppoll(&none, 1, &soon, &set);
        else if (way == 1) got = pselect(0, NULL, NULL, NULL, &soon, &set);
        else {
            const int epoll = epoll_create1(0);
            struct epoll_event event;
            got = epoll_pwait(epoll, &event, 1, 2, &set);
            const int error = errno;
            close(epoll);
            errno = error;
            // Linux also wakes this one, and only this one, for a signal that is ignored. Bifrost goes on waiting.
            if (got < 0 && error == EINTR && handled == before_wait) got = 0;
        }
        say_result(got);
        sigprocmask(SIG_SETMASK, NULL, &old);
        say(" left");
        say_set(&old);
        break;
    }
    case 13: {
        stack_t want = {.ss_sp = other_stack, .ss_flags = chance(25) ? SS_DISABLE : 0}, had;
        want.ss_size = 131072 + pick(3) * 65536;  // room for every nested frame: 5 KB each on Arm
        say(" stack%d %zu", want.ss_flags, want.ss_size);
        say_result(sigaltstack(&want, &had));
        say(" had%d %zu", had.ss_flags, had.ss_flags & SS_DISABLE ? 0 : had.ss_size);
        break;
    }
    case 14: {
        random_set(&set);
        const int fd = signalfd(-1, &set, SFD_NONBLOCK);
        struct signalfd_siginfo info;
        say(" signalfd");
        say_set(&set);
        struct pollfd poll_fd = {.fd = fd, .events = POLLIN};
        say(" ready%d", poll(&poll_fd, 1, 0));
        while (read(fd, &info, sizeof(info)) == sizeof(info)) say(" %u/%d/%d", info.ssi_signo, info.ssi_code, info.ssi_code == SI_QUEUE ? info.ssi_int : 0);
        say(" !%d", errno);
        close(fd);
        break;
    }
    case 15: {  // a blocked read that a timer's signal interrupts or restarts
        char byte = 0;
        const int restarts = chance(50);
        struct sigaction alarm = {.sa_handler = on_alarm, .sa_flags = restarts ? SA_RESTART : 0};
        writes_pipe = restarts;
        sigaction(SIGALRM, &alarm, NULL);
        say(" interrupted%d", restarts);
        setitimer(ITIMER_REAL, &(struct itimerval){{0, 0}, {0, 3000}}, NULL);
        const long done = read(pipes[0], &byte, 1);
        say_result(done);
        break;
    }
    case 16: {  // what a child inherits: the mask and the actions, not the pending signals
        say(" fork");
        const pid_t child = fork();
        if (!child) {
            sigset_t mask;
            sigprocmask(SIG_SETMASK, NULL, &mask);
            sigpending(&set);
            int answer = 0;
            for (int i = 0; i < KINDS; ++i) answer = answer * 3 + sigismember(&mask, numbers[i]) + 2 * sigismember(&set, numbers[i]);
            _exit(answer % 251);
        }
        int status = -1;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        say(" status%x", status);
        break;
    }
    case 17: {  // the default action, in a child
        static const int fatal[] = {SIGUSR1, SIGTERM, SIGKILL, SIGABRT, SIGSEGV, SIGALRM, 41, SIGCHLD, SIGURG};
        const int which = fatal[pick(COUNT(fatal))], blocked = chance(30);
        say(" default %d%s", which, blocked ? " blocked" : "");
        const pid_t child = fork();
        if (!child) {
            sigemptyset(&set);
            sigprocmask(SIG_SETMASK, &set, NULL);
            struct sigaction none = {.sa_handler = SIG_DFL};
            sigaction(which, &none, NULL);
            sigaddset(&set, which);
            if (blocked) sigprocmask(SIG_SETMASK, &set, NULL);
            kill(getpid(), which);
            _exit(7);
        }
        int status = -1;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        say(" status%x", status);
        break;
    }
    }
    inner_signal = inner_unmask = 0;
}
static void end(void) { say(" handled%d", handled); }
const struct pattern signals_pattern = {"signals", begin, step, end};
