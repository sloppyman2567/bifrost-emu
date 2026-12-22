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
