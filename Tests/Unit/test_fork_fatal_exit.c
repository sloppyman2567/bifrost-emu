// test_fork_fatal_exit.c — a fork child made by a worker thread that dies on a signal must end as a process.
//
// The child runs on the worker's host thread, so a cooperative group exit ended only that thread and the emulator's
// own threads kept the dead child alive: the parent's wait never returned (a game's crash reporter froze the game).
//
// Build: make setup-tests
// Run:   build/release-sdl1-gl1/bifrost-emu Tests/Unit/test_fork_fatal_exit.elf
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void* fork_and_reap(void* signal_number) {
    const int expected = (int)(long)signal_number;
    const pid_t child = fork();
    if (child == 0) {
        if (expected == SIGABRT) abort();
        // An unhandled fault. Page zero is writable for Linux guests, so fault on a page with no access.
        *(volatile char*)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) = 1;
        _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != expected) {
        printf("signal %d: child %d status 0x%x\n", expected, (int)child, status);
        failures++;
    }
    return NULL;
}

int main(void) {
    const struct rlimit no_core = {0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    alarm(10);  // the failure is a wait that never returns
    const int signals[] = {SIGABRT, SIGSEGV};
    for (unsigned i = 0; i < 2; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, fork_and_reap, (void*)(long)signals[i]) || pthread_join(thread, NULL))
            return 1;
    }
    puts(failures ? "fork_fatal_exit: FAIL" : "fork_fatal_exit: ALL PASS");
    return failures != 0;
}
