// linux_stress [app:]PATTERN SEED STEPS [SKIPPED,STEPS,...]: see stress.h.
#define _GNU_SOURCE
#include "stress.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

const char *self_path;
int as_app;
int processes_child(int argc, char **argv);

static uint64_t state;
static char line[8192];
static size_t used;

static uint64_t next(void) {  // splitmix64
    uint64_t z = (state += 0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
    z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
    return z ^ (z >> 31);
}
uint32_t pick(uint32_t limit) { return (uint32_t)((next() >> 32) * limit >> 32); }
int chance(int percent) { return pick(100) < (uint32_t)percent; }
unsigned some_of(size_t count, const unsigned *flags, const int *percent) {
    unsigned all = 0;
    for (size_t i = 0; i < count; ++i) if (chance(percent[i])) all |= flags[i];
    return all;
}

void say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line + used, sizeof(line) - used - 1, format, args);
    va_end(args);
    if (n > 0) used += (size_t)n < sizeof(line) - used - 1 ? (size_t)n : sizeof(line) - used - 2;
}
void say_result(long result) {
    if (result < 0) say(" !%d", errno); else say(" =%ld", result);
}
void flush_line(void) {  // written at once: a crash keeps what came before it
    line[used++] = '\n';
    for (size_t at = 0; at < used;) {
        ssize_t n = write(1, line + at, used - at);
        if (n < 0 && errno != EINTR) _exit(99);
        if (n > 0) at += (size_t)n;
    }
    used = 0;
}
uint32_t checksum(const void *data, size_t size) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ ((const uint8_t *)data)[i]) * 16777619u;
    return hash;
}
void broken(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    dprintf(2, "BROKEN %s\n", text);
    _exit(98);
}

int main(int argc, char **argv) {
    static const struct pattern *const patterns[] = {&memory_pattern, &files_pattern, &signals_pattern, &processes_pattern,
                                                     &descriptors_pattern, &threads_pattern};
    self_path = argv[0];
    setrlimit(RLIMIT_CORE, &(struct rlimit){1, 1});  // 0 still dumps where core_pattern names a program
    if (argc > 1 && !strcmp(argv[1], "child")) return processes_child(argc, argv);
    if (argc < 4) return 2;
    const struct pattern *pattern = NULL;
    if (!strncmp(argv[1], "app:", 4)) { as_app = 1; argv[1] += 4; }
    for (size_t i = 0; i < COUNT(patterns); ++i) if (!strcmp(patterns[i]->name, argv[1])) pattern = patterns[i];
    const uint64_t seed = strtoull(argv[2], NULL, 0);
    const long steps = atol(argv[3]);
    if (!pattern || steps < 1 || steps > 100000) return 2;
    char *skipped = calloc((size_t)steps, 1);
    NEED(skipped);
    if (argc > 4)
        for (char *at = argv[4]; *at;) {
            long n = strtol(at, &at, 10);
            if (n >= 0 && n < steps) skipped[n] = 1;
            if (*at) ++at;
        }
    state = seed;
    pattern->begin();
    for (long i = 0; i < steps; ++i) {
        if (skipped[i]) continue;
        state = (seed * 0x100000001b3) ^ ((uint64_t)i << 20);
        next();
        say("%ld", i);
        pattern->step();
        flush_line();
    }
    state = seed;
    say("end");
    pattern->end();
    flush_line();
    return 0;
}
