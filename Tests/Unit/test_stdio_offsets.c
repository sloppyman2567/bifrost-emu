// Host redirection (not guest open/dup2) leaves the inherited fds in StdioNode.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #test, errno); return 1; } \
} while (0)

static int regular_files(void) {
    char byte;
    CHECK(pread(-1, &byte, 1, 0) == -1 && errno == EBADF);
    CHECK(pwrite(-1, "?", 1, 0) == -1 && errno == EBADF);
    // Linux validates the signed offset before checking the descriptor.
    CHECK(pread(-1, &byte, 1, -1) == -1 && errno == EINVAL);
    CHECK(pwrite(-1, "?", 1, -1) == -1 && errno == EINVAL);
    // A synthetic file can have a real host backing fd without StdioNode's semantics.
    int proc = open("/proc/self/cmdline", O_RDONLY);
    CHECK(proc >= 0 && lseek(proc, 1, SEEK_SET) == 1);
    CHECK(pread(proc, &byte, 0, 4) == 0 && lseek(proc, 0, SEEK_CUR) == 1);
    CHECK(pread(proc, &byte, 1, 2) == 1 && lseek(proc, 0, SEEK_CUR) == 1);
    CHECK(close(proc) == 0);
    CHECK(lseek(0, 1, SEEK_SET) == 1);
    CHECK(pread(0, &byte, 1, 2) == 1 && byte == 'c');
    CHECK(pread(0, &byte, 0, 0) == 0);
    CHECK(pread(0, &byte, 1, -1) == -1 && errno == EINVAL);
    CHECK(lseek(0, 0, SEEK_CUR) == 1);
    CHECK(read(0, &byte, 1) == 1 && byte == 'b');
    int copy = dup(0);
    CHECK(copy >= 0 && lseek(copy, 3, SEEK_SET) == 3 && close(copy) == 0);
    CHECK(read(0, &byte, 1) == 1 && byte == 'd');
    CHECK(lseek(1, 0, SEEK_CUR) == 0 && lseek(2, 0, SEEK_CUR) == 0);
    CHECK(pwrite(1, "!", 1, 2) == 1);
    CHECK(pwrite(1, "?", 0, 0) == 0);
    CHECK(pwrite(1, "?", 1, -1) == -1 && errno == EINVAL);
    CHECK(lseek(1, 0, SEEK_CUR) == 0);
    CHECK(write(1, "X", 1) == 1);
    return 0;
}

static int reject_positioned_io(void) {
    char byte;
    CHECK(lseek(0, 0, SEEK_CUR) == -1 && errno == ESPIPE);
    CHECK(lseek(1, 0, SEEK_CUR) == -1 && errno == ESPIPE);
    CHECK(pread(0, &byte, 1, 0) == -1 && errno == ESPIPE);
    CHECK(pread(0, &byte, 0, 0) == -1 && errno == ESPIPE);
    CHECK(pwrite(1, "!", 1, 0) == -1 && errno == ESPIPE);
    CHECK(pwrite(1, "!", 0, 0) == -1 && errno == ESPIPE);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "file")) return regular_files();
    if (reject_positioned_io()) return 1;
    char input[2];
    if (!strcmp(argv[1], "pipe")) {
        CHECK(!isatty(0) && read(0, input, 2) == 2 && !memcmp(input, "ab", 2));
        CHECK(write(1, "X", 1) == 1);
        return 0;
    }
    if (!strcmp(argv[1], "pty")) {
        struct termios settings;
        CHECK(isatty(0) && isatty(1) && tcgetattr(0, &settings) == 0);
        struct pollfd ready = {0, POLLIN, 0};
        CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
        CHECK(read(0, input, 2) == 2 && !memcmp(input, "z\n", 2));
        CHECK(write(1, "X", 1) == 1);
        return 0;
    }
    return 2;
}
