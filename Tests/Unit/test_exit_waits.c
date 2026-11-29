// test_exit_waits.c — the process exits while other threads are blocked in waits.
//
// exit_group must end every thread whatever it waits in. Threads sit in pause() (musl: ppoll with no descriptors),
// select() with no descriptors (pselect6), poll() on a pipe nobody writes, sigsuspend() and a condition variable; then
// the process exits, from main or (argument "worker") from a worker while main is in pause(). A wait that swallows the
// emulator's exit kick keeps the process alive, and the suite's timeout fails it. Linux and QEMU exit at once.
//
// Build: make setup-tests. Exit 0 + "ALL PASS" = pass.
#define _GNU_SOURCE
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

static int pipe_fds[2];
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t never = PTHREAD_COND_INITIALIZER;

static void* in_pause(void* arg) { (void)arg; pause(); return NULL; }
static void* in_select(void* arg) { (void)arg; select(0, NULL, NULL, NULL, NULL); return NULL; }
static void* in_poll(void* arg) {
    (void)arg;
    struct pollfd p = {.fd = pipe_fds[0], .events = POLLIN};
    poll(&p, 1, -1);
    return NULL;
}
static void* in_sigsuspend(void* arg) {
    (void)arg;
    sigset_t none;
    sigemptyset(&none);
    sigsuspend(&none);
    return NULL;
}
static void* in_cond(void* arg) {
    (void)arg;
    pthread_mutex_lock(&mutex);
    pthread_cond_wait(&never, &mutex);
    pthread_mutex_unlock(&mutex);
    return NULL;
}
static void* exits_process(void* arg) {
    (void)arg;
    usleep(300000);  // let main reach pause()
    puts("exit_waits: ALL PASS");
    fflush(stdout);
    exit(0);
}

int main(int argc, char** argv) {
    const int from_worker = argc > 1 && strcmp(argv[1], "worker") == 0;
    if (pipe(pipe_fds) != 0) { puts("exit_waits: FAIL pipe"); return 1; }
    void* (*waits[])(void*) = {in_pause, in_select, in_poll, in_sigsuspend, in_cond};
    for (size_t i = 0; i < sizeof(waits) / sizeof(waits[0]); i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, waits[i], NULL) != 0) { puts("exit_waits: FAIL pthread_create"); return 1; }
    }
    usleep(200000);  // let every thread block
    if (from_worker) {
        pthread_t t;
        pthread_create(&t, NULL, exits_process, NULL);
        pause();
        puts("exit_waits: FAIL main returned from pause");
        return 1;
    }
    puts("exit_waits: ALL PASS");
    fflush(stdout);
    exit(0);
}
