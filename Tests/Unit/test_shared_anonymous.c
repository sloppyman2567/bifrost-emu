// test_shared_anonymous.c — MAP_SHARED|MAP_ANONYMOUS memory is one set of pages for a process and its forked children:
// writes both ways, atomics, a futex wait across processes, MADV_DONTNEED, MAP_FIXED and mremap.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
enum { PAGE = 4096, SIZE = 5 * PAGE };

static uint32_t *shared(void *at, int flags) {
    return mmap(at, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | flags, -1, 0);
}
static int ends_well(pid_t pid) {
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(void) {
    uint32_t *m = shared(NULL, 0);
    CHECK(m != MAP_FAILED, "mmap");
    if (m == MAP_FAILED) return 1;
    int zero = 1;
    for (int i = 0; i < SIZE / 4; i++) zero &= m[i] == 0;
    CHECK(zero, "starts as zeros");
    m[0] = 1;
    uint32_t *last = &m[SIZE / 4 - 1];
    pid_t pid = fork();
    if (!pid) {
        if (m[0] != 1) _exit(1);
        *last = 7;
        for (int i = 0; i < 20000; i++) __atomic_fetch_add(&m[1], 1, __ATOMIC_SEQ_CST);
        struct timespec limit = {5, 0};
        while (__atomic_load_n(&m[2], __ATOMIC_SEQ_CST) == 0)
            if (syscall(SYS_futex, &m[2], FUTEX_WAIT, 0, &limit, NULL, 0) == -1 && errno == ETIMEDOUT) _exit(2);
        _exit(m[2] == 5 ? 0 : 3);
    }
    for (int i = 0; i < 20000; i++) __atomic_fetch_add(&m[1], 1, __ATOMIC_SEQ_CST);
    usleep(20000);
    __atomic_store_n(&m[2], 5, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, &m[2], FUTEX_WAKE, 1, NULL, NULL, 0);
    CHECK(ends_well(pid), "the child sees the parent's writes and its futex wake");
    CHECK(*last == 7, "the parent sees the child's write");
    CHECK(m[1] == 40000, "atomic adds from both processes count");
    CHECK(madvise(m, SIZE, MADV_DONTNEED) == 0 && *last == 7, "MADV_DONTNEED keeps shared contents");
    uint32_t *f = shared(m, MAP_FIXED);
    CHECK(f == m && *last == 0 && m[0] == 0, "MAP_FIXED replaces it with zeros");
    m[3] = 9;
    uint32_t *moved = mremap(m, SIZE, SIZE, MREMAP_MAYMOVE | MREMAP_FIXED, shared(NULL, 0));
    CHECK(moved != MAP_FAILED && moved[3] == 9, "mremap keeps contents");
    if (moved != MAP_FAILED) {
        if (!(pid = fork())) { moved[3] = 10; _exit(0); }
        CHECK(ends_well(pid) && moved[3] == 10, "still shared after mremap");
        CHECK(munmap(moved, SIZE) == 0, "munmap");
    }
    uint32_t *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[0] = 1;
    if (!(pid = fork())) { p[0] = 2; _exit(0); }
    CHECK(ends_well(pid) && p[0] == 1, "private memory stays private");
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
