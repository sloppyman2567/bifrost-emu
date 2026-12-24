// test_proc_memory_usage.c — /proc/self/{smaps,smaps_rollup,statm,limits} describe this program: the same mappings as
// /proc/self/maps, with what each one uses, and its own limits. Never the emulator's.
// Plain C: build it natively as well to compare with the host kernel.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)
static char maps[1 << 20], smaps[8 << 20], text[1 << 16];
static size_t slurp(const char *path, char *to, size_t size) {
    int fd = open(path, O_RDONLY);
    size_t n = 0;
    ssize_t k;
    while (fd >= 0 && n + 1 < size && (k = read(fd, to + n, size - 1 - n)) > 0) n += k;
    to[n] = 0;
    if (fd >= 0) close(fd);
    return n;
}
// The kB value of `field` in the smaps entry that starts at `at`, or -1.
static long field(const void *at, const char *name) {
    char head[32], key[64];
    snprintf(head, sizeof head, "\n%08lx-", (unsigned long)at);
    snprintf(key, sizeof key, "\n%s:", name);
    const char *entry = strstr(smaps, head);
    const char *value = entry ? strstr(entry + 1, key) : 0;
    return value ? atol(value + strlen(key)) : -1;
}
// The sizes in statm, status and stat against the sum of /proc/self/maps. Read into static buffers, so nothing is mapped in
// between. Emulated only: the kernel's text and data are the program's segments, without the stack.
static void check_totals(const char *when) {
    const long page = sysconf(_SC_PAGESIZE);
    long size = 0, resident, shared, exec = 0, data = 0, want = 0, want_exec = 0, want_data = 0;
    slurp("/proc/self/statm", text, sizeof text);
    CHECK(sscanf(text, "%ld %ld %ld %ld 0 %ld", &size, &resident, &shared, &exec, &data) == 5, when);
    slurp("/proc/self/status", text, sizeof text);
    const char *at = strstr(text, "VmSize:");
    const long status_size = at ? atol(at + 7) * 1024 / page : -1;
    slurp("/proc/self/stat", text, sizeof text);
    at = strrchr(text, ')');
    for (int field = 2; at && field < 23; field++) at = strchr(at + 1, ' ');  // vsize is field 23
    const long stat_size = at ? atol(at + 1) / page : -1;
    slurp("/proc/self/maps", maps, sizeof maps);
    for (char *line = strtok(maps, "\n"); line; line = strtok(0, "\n")) {
        unsigned long start, end;
        char perms[5];
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) != 3 || strstr(line, "[vsyscall]")) continue;
        const long pages = (end - start) / page;
        want += pages;
        if (perms[2] == 'x') want_exec += pages;
        else if (perms[1] == 'w' && perms[3] == 'p') want_data += pages;
    }
#ifdef __aarch64__
    if (exec != want_exec || data != want_data) {
        printf("FAIL %s: text %ld of %ld, data %ld of %ld\n", when, exec, want_exec, data, want_data);
        failures++;
    }
    if (size != want || status_size != want || stat_size != want) {
        printf("FAIL %s: statm %ld, status %ld, stat %ld of %ld\n", when, size, status_size, stat_size, want);
        failures++;
    }
#else
    (void)want_exec; (void)want_data; (void)want; (void)status_size; (void)stat_size;
#endif
}
// Shared and private file mappings, whole and with parts replaced, unmapped and reprotected.
static void check_file_totals(void) {
    const long page = sysconf(_SC_PAGESIZE);
    int fd = memfd_create("totals", 0);
    CHECK(fd >= 0 && ftruncate(fd, 32 * page) == 0, "a file");
    char *shared = mmap(0, 32 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *private = mmap(0, 32 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(shared != MAP_FAILED && private != MAP_FAILED, "mapping it twice");
    check_totals("whole file mappings");
    mprotect(shared + 2 * page, 3 * page, PROT_READ);
    check_totals("part of a shared mapping read-only");
    munmap(shared + 8 * page, 4 * page);
    check_totals("a hole in a shared mapping");
    CHECK(mmap(shared + 16 * page, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED, "replace");
    CHECK(mmap(shared + 24 * page, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED, "a second view inside");
    check_totals("private and shared pages inside a shared mapping");
    munmap(shared, 32 * page);
    munmap(private, 32 * page);
    close(fd);
    check_totals("all of it gone");
}
// Many changes in random order inside one range, checked against the whole list as they go.
static void check_changes(void) {
    enum { PAGES = 256 };
    const long page = sysconf(_SC_PAGESIZE);
    int fd = memfd_create("changes", 0);
    CHECK(fd >= 0 && ftruncate(fd, PAGES * page) == 0, "a file");
    char *area = mmap(0, PAGES * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned seed = 12345;
    for (int i = 0; i < 600; i++) {
        unsigned r[5];
        for (int k = 0; k < 5; k++) r[k] = (seed = seed * 1103515245u + 12345u) >> 16;
        const long first = r[0] % PAGES, count = 1 + r[1] % (PAGES - first < 40 ? PAGES - first : 40);
        const int prot = (int[]){PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE, PROT_READ | PROT_EXEC}[r[2] % 4];
        char *at = area + first * page;
        switch (r[3] % 5) {
            case 0: munmap(at, count * page); break;
            case 1: mprotect(at, count * page, prot); break;  // fails half-way where there is a hole, as on Linux
            case 2: mmap(at, count * page, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); break;
            case 3: mmap(at, count * page, prot, (r[4] & 1 ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, fd, first * page); break;
            default: {  // away and back
                char *moved = mremap(at, page, 2 * page, MREMAP_MAYMOVE);
                if (moved != MAP_FAILED) munmap(moved, 2 * page);
            }
        }
        if (i % 20 == 19) check_totals("random changes");
        if (failures) return;
    }
    munmap(area, PAGES * page);
    close(fd);
    check_totals("after random changes");
}
// What statm, stat and status call resident, in kB. Reserving memory must not raise it, and using memory must.
static void resident_kb(long kb[3]) {
    const long page = sysconf(_SC_PAGESIZE);
    long pages = 0;
    slurp("/proc/self/statm", text, sizeof text);
    sscanf(text, "%*d %ld", &pages);
    kb[0] = pages * (page / 1024);
    slurp("/proc/self/stat", text, sizeof text);
    const char *at = strrchr(text, ')');
    for (int field = 2; at && field < 24; field++) at = strchr(at + 1, ' ');
    kb[1] = at ? atol(at) * (page / 1024) : -1;
    slurp("/proc/self/status", text, sizeof text);
    at = strstr(text, "VmRSS:");
    kb[2] = at ? atol(at + 6) : -1;
}
static void check_resident(void) {
    enum { MB = 1024 };
    static const char *const names[] = {"statm", "stat", "status"};
    long before[3], reserved[3], used[3];
    resident_kb(before);
    char *area = mmap(0, 256 * MB * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(area != MAP_FAILED, "reserving 256 MB");
    if (area == MAP_FAILED) return;
    resident_kb(reserved);
    memset(area, 1, 64 * MB * MB);
    resident_kb(used);
    for (int i = 0; i < 3; i++) {
        const long idle = reserved[i] - before[i], grown = used[i] - reserved[i];
        if (before[i] <= 0 || idle > 8 * MB || grown < 56 * MB || grown > 80 * MB || labs(used[i] - used[0]) > 8 * MB) {
            printf("FAIL %s: %ld kB, %+ld after reserving 256 MB, %+ld after using 64 MB\n", names[i], before[i], idle, grown);
            failures++;
        }
    }
    munmap(area, 256 * MB * MB);
}
int main(void) {
    const long page = sysconf(_SC_PAGESIZE);
    // Its own mapping: different protections on both sides.
    char *m = mmap(0, 18 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(m != MAP_FAILED && mprotect(m + page, 16 * page, PROT_READ | PROT_WRITE) == 0, "a mapping");
    memset(m + page, 1, 16 * page);
    CHECK(mlock(m + page, 16 * page) == 0, "locking it");
    CHECK(slurp("/proc/self/maps", maps, sizeof maps) && slurp("/proc/self/smaps", smaps, sizeof smaps), "reading both");
    CHECK(field(m + page, "Size") == 16 * page / 1024, "its size");
    CHECK(field(m + page, "Rss") == 16 * page / 1024, "all of it is in memory");
    CHECK(field(m + page, "Locked") == 16 * page / 1024, "and locked");
    int lines = 0, missing = 0;
    for (char *line = strtok(maps, "\n"); line; line = strtok(0, "\n")) {
        char range[40];
        sscanf(line, "%39s", range);
        lines++;
        if (!strstr(smaps, range) && !strstr(line, "[heap]") && !strstr(line, "[stack]")) missing++;
    }
    CHECK(lines > 3 && missing == 0, "every mapping is in both files");
    CHECK(slurp("/proc/self/smaps_rollup", text, sizeof text) && strstr(text, "[rollup]") && strstr(text, "\nRss:"), "smaps_rollup");
    long size = 0, resident = 0;
    CHECK(slurp("/proc/self/statm", text, sizeof text) && sscanf(text, "%ld %ld", &size, &resident) == 2, "statm");
    CHECK(resident > 0 && resident <= size && size < (4L << 30) / page, "a believable size");
    check_file_totals();
    check_changes();
    check_resident();
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = 77;
    setrlimit(RLIMIT_NOFILE, &limit);
    char *files = slurp("/proc/self/limits", text, sizeof text) ? strstr(text, "Max open files") : 0;
    CHECK(files && atol(files + 25) == 77, "limits follow setrlimit");
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    puts("ALL PASS");
    return 0;
}
