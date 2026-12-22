// test_fd_translation.c — calls that take a guest descriptor act on the file it names, never on the emulator's own
// descriptor of the same number: preadv2, pwritev2, copy_file_range, sync_file_range, readahead and fadvise64.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)

static long vec(long nr, int fd, void *buf, size_t n, long offset, long high, int flags) {
    struct iovec v = {buf, n};
    errno = 0;
    return syscall(nr, fd, &v, 1, offset, high, flags);
}

int main(void) {
    char a[] = "/tmp/bifrost-fd-a-XXXXXX", b[] = "/tmp/bifrost-fd-b-XXXXXX", got[32] = "";
    int in = mkstemp(a), out = mkstemp(b), p[2];
    if (in < 0 || out < 0 || pipe(p)) { puts("FAIL setup"); return 1; }
    unlink(a);
    unlink(b);
    CHECK(vec(SYS_pwritev2, in, "0123456789", 10, 0, 0, 0) == 10, "pwritev2 writes");
    CHECK(pread(in, got, 10, 0) == 10 && !memcmp(got, "0123456789", 10), "pwritev2 wrote to its file");
    CHECK(vec(SYS_preadv2, in, got, 3, 4, 0, 0) == 3 && !memcmp(got, "456", 3), "preadv2 reads at an offset");
    if (sizeof(long) == 8) CHECK(vec(SYS_preadv2, in, got, 3, 4, 7, 0) == 3 && !memcmp(got, "456", 3), "pos_h is ignored");
    lseek(in, 8, SEEK_SET);
    CHECK(vec(SYS_preadv2, in, got, 9, -1, -1, 0) == 2 && !memcmp(got, "89", 2), "offset -1 is the current position");
    CHECK(vec(SYS_preadv2, in, got, 1, 0, 0, 0x8000) == -1 && errno == EOPNOTSUPP, "preadv2 refuses an unknown flag");
    CHECK(vec(SYS_preadv2, in, got, (size_t)-1, 0, 0, 0) == -1 && errno == EINVAL, "preadv2 refuses a negative length");
    CHECK(vec(SYS_pwritev2, 999, got, 1, 0, 0, 0) == -1 && errno == EBADF, "pwritev2 to a closed descriptor");
    long long from = 2;
    CHECK(syscall(SYS_copy_file_range, in, &from, out, NULL, 100, 0) == 8 && from == 10, "copy_file_range moves the offset");
    CHECK(pread(out, got, 10, 0) == 8 && !memcmp(got, "23456789", 8), "copy_file_range copied");
    errno = 0;
    CHECK(syscall(SYS_copy_file_range, in, &from, p[1], NULL, 1, 0) == -1 && errno == EINVAL, "copy_file_range to a pipe");
    CHECK(sync_file_range(in, 0, 10, SYNC_FILE_RANGE_WRITE) == 0, "sync_file_range");
    errno = 0;
    CHECK(sync_file_range(p[1], 0, 1, SYNC_FILE_RANGE_WRITE) == -1 && errno == ESPIPE, "sync_file_range on a pipe");
    CHECK(readahead(in, 0, 10) == 0, "readahead");
    errno = 0;
    CHECK(readahead(p[0], 0, 1) == -1 && errno == EINVAL, "readahead on a pipe");
    CHECK(posix_fadvise(in, 0, 0, POSIX_FADV_SEQUENTIAL) == 0, "fadvise");
    CHECK(posix_fadvise(p[0], 0, 0, POSIX_FADV_NORMAL) == ESPIPE, "fadvise on a pipe");
    CHECK(posix_fadvise(999, 0, 0, POSIX_FADV_NORMAL) == EBADF, "fadvise on a closed descriptor");
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
