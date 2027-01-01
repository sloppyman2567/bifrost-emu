// descriptors: pipes, socket pairs, counters and epoll sets, all non-blocking, filled, drained, shut, copied and passed on.
#define _GNU_SOURCE
#include "stress.h"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

enum { SLOTS = 10 };
static int slot[SLOTS];
static int set;

static int kind_of(int fd) {  // 0 none, 1 pipe, 2 socket, 3 other
    int type;
    socklen_t size = sizeof(type);
    if (fd < 0) return 0;
    if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size)) return 2;
    return fcntl(fd, F_GETPIPE_SZ) > 0 ? 1 : 3;
}
static void put(int at, int fd) {
    if (slot[at] >= 0) close(slot[at]);
    slot[at] = fd;
}
static void begin(void) {
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < SLOTS; ++i) slot[i] = -1;
    set = epoll_create1(0);
    NEED(set >= 0);
}

static void say_events(uint32_t events) {
    static const struct { uint32_t bit; char letter; } letters[] = {{EPOLLIN, 'i'}, {EPOLLOUT, 'o'}, {EPOLLERR, 'e'}, {EPOLLHUP, 'h'}, {EPOLLRDHUP, 'r'}, {EPOLLPRI, 'p'}};
    for (size_t i = 0; i < COUNT(letters); ++i) if (events & letters[i].bit) say("%c", letters[i].letter);
}

static void step(void) {
    const int at = (int)pick(SLOTS), other = (at + 1 + (int)pick(SLOTS - 1)) % SLOTS, fd = slot[at];
    char data[70000];
    switch (pick(22)) {
    case 0: case 1: {
        int pair[2] = {-1, -1};
        static const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
        const int which = (int)pick(6);
        say(" new%d %d %d", which, at, other);
        if (which == 5) {
            const int flags = EFD_NONBLOCK | (chance(40) ? EFD_SEMAPHORE : 0);
            put(at, eventfd(pick(3), flags));
            break;
        }
        if (which >= 3) { NEED(!pipe2(pair, O_NONBLOCK | (which == 4 ? O_DIRECT : 0))); }
        else NEED(!socketpair(AF_UNIX, types[which] | SOCK_NONBLOCK, 0, pair));
        put(at, pair[0]);
        put(other, pair[1]);
        break;
    }
    case 2: say(" close %d", at); say_result(fd < 0 ? 0 : close(fd)); slot[at] = -1; break;
    case 3: case 4: case 5: case 6: {
        const size_t size = pick(chance(70) ? 200 : sizeof(data));
        memset(data, 'a' + (int)pick(26), size);
        if (kind_of(fd) == 3) { const uint64_t add = pick(5); say(" add %d %d", at, (int)add); say_result(write(fd, &add, 8)); break; }
        say(" write %d %zu", at, size);
        // How much of a big write a socket takes depends on its memory accounting; a pipe's is its pages.
        const long done = write(fd, data, size);
        if (kind_of(fd) == 2 && size > 4096 && done > 0) say(" some"); else say_result(done);
        if (kind_of(fd) == 2 && size > 4096 && done > 0) {  // empty it again, so that both sides agree from here on
            for (int i = 0; i < SLOTS; ++i) if (kind_of(slot[i]) == 2) while (recv(slot[i], data, sizeof(data), MSG_DONTWAIT) > 0) {}
            say(" drained");
        }
        break;
    }
    case 7: case 8: case 9: case 10: {
        const size_t size = pick(chance(70) ? 300 : sizeof(data));
        const int peek = kind_of(fd) == 2 && chance(25);
        memset(data, 0, 8);
        const long done = peek ? recv(fd, data, size, MSG_PEEK) : read(fd, data, kind_of(fd) == 3 ? 8 : size);
        say(" read%s %d %zu", peek ? " peek" : "", at, size);
        say_result(done);
        if (done > 0) say(" %08x", checksum(data, (size_t)done));
        break;
    }
    case 11: {
        int waiting = -1;
        say(" size %d", at);
        say_result(kind_of(fd) == 3 ? 0 : ioctl(fd, FIONREAD, &waiting));
        say(" %d", waiting);
        break;
    }
    case 12: say(" shutdown %d", at); say_result(shutdown(fd, (int)pick(3))); break;
    case 13: {
        say(" copy %d to %d", at, other);
        const int copy = fcntl(fd, chance(50) ? F_DUPFD : F_DUPFD_CLOEXEC, 30);
        if (copy < 0) { say(" !%d", errno); break; }
        say(" flags%d", fcntl(copy, F_GETFD));
        put(other, copy);
        break;
    }
    case 14: case 15: {
        static const int how[] = {EPOLL_CTL_ADD, EPOLL_CTL_ADD, EPOLL_CTL_MOD, EPOLL_CTL_DEL};
        static const unsigned events[] = {EPOLLIN, EPOLLOUT, EPOLLRDHUP, EPOLLET, EPOLLONESHOT};
        static const int percent[] = {70, 50, 30, 30, 20};
        struct epoll_event event = {.events = SOME(events, percent), .data.u32 = (uint32_t)at};
        const int which = how[pick(4)];
        say(" watch%d %d ", which, at);
        say_events(event.events);
        say("%s%s", event.events & EPOLLET ? "E" : "", event.events & EPOLLONESHOT ? "1" : "");
        say_result(epoll_ctl(set, which, fd, &event));
        break;
    }
    case 16: case 17: {
        struct epoll_event events[32];
        const int count = epoll_wait(set, events, 32, 0);
        say(" ready");
        say_result(count);
        for (int i = 1; i < count; ++i)  // the order among descriptors is not promised
            for (int j = i; j && (events[j - 1].data.u32 > events[j].data.u32 ||
                    (events[j - 1].data.u32 == events[j].data.u32 && events[j - 1].events > events[j].events)); --j) {
                const struct epoll_event t = events[j]; events[j] = events[j - 1]; events[j - 1] = t;
            }
        for (int i = 0; i < count; ++i) { say(" %u", events[i].data.u32); say_events(events[i].events); }
        break;
    }
    case 18: {
        struct pollfd polled[SLOTS];
        for (int i = 0; i < SLOTS; ++i) polled[i] = (struct pollfd){slot[i], POLLIN | POLLOUT | POLLRDHUP, 0};
        say(" poll");
        say_result(poll(polled, SLOTS, 0));
        for (int i = 0; i < SLOTS; ++i) if (polled[i].revents) say(" %d:%x", i, (unsigned)polled[i].revents);
        break;
    }
    case 19: {  // pass a descriptor over a socket and use what arrives
        char byte = 'F', control[CMSG_SPACE(sizeof(int))];
        struct iovec part = {&byte, 1};
        struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        memset(control, 0, sizeof(control));
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS; header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &slot[other], sizeof(int));
        // Not a socket: Linux takes sockets that were passed in a circle apart at a time of its own.
        if (slot[other] < 0 || kind_of(slot[other]) == 2) { say(" pass skipped"); break; }
        say(" pass %d over %d", other, at);
        say_result(sendmsg(fd, &message, 0));
        break;
    }
    case 20: {
        char byte[4], control[CMSG_SPACE(4 * sizeof(int))];
        struct iovec part = {byte, sizeof(byte)};
        struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        const long done = recvmsg(fd, &message, MSG_CMSG_CLOEXEC);
        say(" receive %d", at);
        say_result(done);
        if (done < 0) break;
        say(" flags%x", (unsigned)message.msg_flags & (MSG_TRUNC | MSG_CTRUNC | MSG_EOR));
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        if (!header || header->cmsg_type != SCM_RIGHTS) break;
        int got;
        memcpy(&got, CMSG_DATA(header), sizeof(got));
        say(" a descriptor kind%d flags%d", kind_of(got), fcntl(got, F_GETFD));
        put(other, got);
        break;
    }
    case 21: {
        const size_t size = pick(5000);
        const int whole = chance(50);
        say(" %s %d to %d %zu", whole ? "splice" : "tee", at, other, size);
        say_result(whole ? splice(fd, NULL, slot[other], NULL, size, SPLICE_F_NONBLOCK) : tee(fd, slot[other], size, SPLICE_F_NONBLOCK));
        break;
    }
    }
}
static void end(void) {
    for (int i = 0; i < SLOTS; ++i) {
        char data[4096];
        uint32_t hash = 0;
        long total = 0;
        for (long n; kind_of(slot[i]) && kind_of(slot[i]) != 3 && (n = read(slot[i], data, sizeof(data))) > 0; total += n) hash = hash * 31 + checksum(data, (size_t)n);
        if (total) say(" %d:%ld", i, total);
    }
}
const struct pattern descriptors_pattern = {"descriptors", begin, step, end};
