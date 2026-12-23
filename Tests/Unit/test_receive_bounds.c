// test_receive_bounds.c — a receive writes what fits into the program's buffers, and one readv is one read.
//
// recvfrom with MSG_TRUNC answers with the message's whole length: 2.2.3 copied that many bytes into the smaller buffer. It
// also made one read for every buffer of a readv, so it waited, or failed, with data already in hand.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)
static void too_long(int s) { (void)s; (void)!write(1, "FAIL readv waits with data in hand\n", 35); _exit(1); }

int main(void) {
    char big[4096], small[64];
    int s[2];
    memset(big, 'x', sizeof big);
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == 0, "socketpair");

    // What is behind the buffer stays as it was, for a buffer of 16 bytes and for none at all.
    memset(small, 'k', sizeof small);
    CHECK(send(s[0], big, sizeof big, 0) == sizeof big, "send");
    CHECK(recv(s[1], small, 0, MSG_PEEK | MSG_TRUNC) == sizeof big, "the length of the next message");
    CHECK(small[0] == 'k', "nothing is written into no buffer");
    CHECK(recv(s[1], small, 16, MSG_TRUNC) == sizeof big, "the whole length of a cut message");
    CHECK(small[15] == 'x' && small[16] == 'k' && small[63] == 'k', "only 16 bytes are written");

    // A sender's address that doesn't fit: cut, with its real length.
    struct sockaddr_un name = {.sun_family = AF_UNIX}, from;
    socklen_t length = sizeof from.sun_family + 1 + 12;
    memcpy(name.sun_path, "\0bounds-test", 12);
    snprintf(name.sun_path + 7, 20, "%d", (int)getpid());
    CHECK(bind(s[0], (struct sockaddr *)&name, sizeof name.sun_family + 13) == 0, "bind");
    CHECK(send(s[0], "hello", 5, 0) == 5, "send with a name");
    length = 4;
    memset(&from, 'k', sizeof from);
    CHECK(recvfrom(s[1], small, 5, 0, (struct sockaddr *)&from, &length) == 5, "recvfrom");
    CHECK(length == sizeof name.sun_family + 13, "the address's real length");
    CHECK(((char *)&from)[4] == 'k', "only 4 bytes of the address are written");

    // The first buffer is filled and there is no more: an ordinary pipe must not wait, and one that never waits must not
    // answer EAGAIN and lose what it read.
    int p[2];
    signal(SIGALRM, too_long);
    for (int flags = 0; flags <= O_NONBLOCK; flags += O_NONBLOCK) {
        CHECK(pipe2(p, flags) == 0 && write(p[1], "12345678", 8) == 8, "a pipe");
        memset(small, 'k', sizeof small);
        struct iovec v[2] = {{small, 8}, {small + 32, 8}};
        alarm(10);
        CHECK(readv(p[0], v, 2) == 8 && !memcmp(small, "12345678k", 9) && small[32] == 'k', "readv returns what there is");
        alarm(0);
        close(p[0]);
        close(p[1]);
    }
    // One datagram is one read: the second one is still there afterwards.
    int d[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, d) == 0 && send(d[0], "abcd", 4, 0) == 4 && send(d[0], "efgh", 4, 0) == 4, "two datagrams");
    struct iovec v[2] = {{small, 4}, {small + 32, 4}};
    CHECK(readv(d[1], v, 2) == 4 && recv(d[1], small, 8, MSG_DONTWAIT) == 4 && !memcmp(small, "efgh", 4), "readv takes one datagram");

    // A signal that is ignored from now on is no longer waiting, and the lowest number comes first.
    sigset_t set, waiting;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, 0);
    raise(SIGUSR1);
    kill(getpid(), SIGUSR1);
    signal(SIGUSR1, SIG_IGN);
    sigpending(&waiting);
    CHECK(!sigismember(&waiting, SIGUSR1), "an ignored signal is dropped");
    signal(SIGUSR1, too_long);
    raise(SIGUSR2);
    raise(SIGUSR1);
    struct timespec none = {0, 0};
    CHECK(sigtimedwait(&set, 0, &none) == SIGUSR1 && sigtimedwait(&set, 0, &none) == SIGUSR2, "the lowest signal first");

    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
