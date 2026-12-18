// test_alarm_spin.c — a host signal must reach a single-thread guest that
// spins in a translated loop.
//
// The loop `while (!flag) {}` is one block that branches to itself. Under the
// JIT it returns to the dispatcher only when the preemption epoch moves, which
// the host signal handler does after queueing the signal; without that the
// alarm never runs its handler and the program hangs. The second spin sits in
// a function called through a pointer, so the loop also runs below a call.
//
// Build: make cross SRC=Tests/Apps/test_alarm_spin.c OUT=Tests/Apps/test_alarm_spin.elf
// Run:   ./bifrost-emu Tests/Apps/test_alarm_spin.elf
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile sig_atomic_t alarms = 0;

static void on_alarm(int signo) {
    (void)signo;
    alarms++;
}

__attribute__((noinline)) static void spin_until(int count) {
    while (alarms < count) {}
}

int main(void) {
    struct sigaction sa = {0};
    sa.sa_handler = on_alarm;
    if (sigaction(SIGALRM, &sa, NULL) != 0) {
        puts("FAIL: sigaction");
        return 1;
    }
    alarm(1);
    while (alarms < 1) {}
    void (*volatile spin)(int) = spin_until;
    alarm(1);
    spin(2);
    printf("PASS: alarm ended both spins (%d alarms)\n", (int)alarms);
    return 0;
}
