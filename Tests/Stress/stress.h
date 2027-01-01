// Random sequences of Linux calls, run by Scripts/Testing/linux_stress.py on the host kernel and on Bifrost.
//
// A pattern does one random thing per step and writes one line about it. The two transcripts must be equal, so a line holds
// only what the kernel promises: no address, pid, inode or time as such, but an offset, a slot or "same as". Every step's
// random numbers come from the seed and the step's own number, so the runner can leave steps out without changing the rest.
#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

struct pattern {
    const char *name;
    void (*begin)(void);
    void (*step)(void);
    void (*end)(void);
};
extern const struct pattern memory_pattern, files_pattern, signals_pattern, processes_pattern, descriptors_pattern,
        threads_pattern;

extern const char *self_path;          // this program, for execve
extern int as_app;                     // "app:PATTERN": only what an Android app may do
uint32_t pick(uint32_t limit);         // 0 .. limit-1, from this step's numbers
int chance(int percent);
// flags[i] with a chance of percent[i]. Two picks in one expression or initializer have no fixed order, and the two
// compilers choose differently: give each its own statement, or use this.
unsigned some_of(size_t count, const unsigned *flags, const int *percent);
#define SOME(flags, percent) some_of(COUNT(flags), flags, percent)
void say(const char *format, ...) __attribute__((format(printf, 1, 2)));  // adds to this step's line
void say_result(long result);          // "=N", or "!errno"
void flush_line(void);
uint32_t checksum(const void *data, size_t size);
_Noreturn void broken(const char *format, ...) __attribute__((format(printf, 1, 2)));  // the test itself cannot go on
#define NEED(x) do { if (!(x)) broken("%s:%d: %s (errno %d)", __FILE__, __LINE__, #x, errno); } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
