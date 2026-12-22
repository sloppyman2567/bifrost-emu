// test_close_range.c — close_range(2): its ends are unsigned (~0U is "to the last one"), CLOSE_RANGE_CLOEXEC marks
// descriptors instead of closing them, and bad arguments are EINVAL.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
static long range(unsigned first, unsigned last, unsigned flags) { errno = 0; return syscall(436, first, last, flags); }
static int is_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }

int main(void) {
    int a = dup(1), b = dup(1), c = dup(1);
    CHECK(range(a, b, 0) == 0 && !is_open(a) && !is_open(b) && is_open(c), "closes the range only");
    a = dup(1);
    CHECK(range(a, ~0u, 0) == 0 && !is_open(a) && !is_open(c), "closes up to the last one");
    a = dup(1);
    b = dup(1);
    CHECK(range(a, ~0u, 4) == 0 && fcntl(a, F_GETFD) == FD_CLOEXEC && fcntl(b, F_GETFD) == FD_CLOEXEC, "CLOEXEC marks them");
    CHECK(fcntl(1, F_GETFD) == 0, "CLOEXEC leaves the others");
    CHECK(range(a, a, 2) == 0 && !is_open(a) && is_open(b), "UNSHARE closes in a process with one thread");
    CHECK(range(b, b - 1, 0) == -1 && errno == EINVAL, "a reversed range");
    CHECK(range(b, b, 1) == -1 && errno == EINVAL && is_open(b), "an unknown flag");
    CHECK(range(0x80000000u, ~0u, 0) == 0 && is_open(b), "a range above every descriptor");
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
