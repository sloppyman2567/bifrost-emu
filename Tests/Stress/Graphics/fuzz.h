// fuzz.h — what gles.c and vulkan.c share: the host's library, random numbers, the transcript and client memory.
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef __aarch64__  // a static program has no libraries: Bifrost's own calls hand out the thunks
static uint64_t host_call(uint64_t number, uint64_t a, uint64_t b) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static void *open_library(const char *name) { return (void *)host_call(0x1002, (uintptr_t)name, 2); }
static void *find(void *library, const char *name) { return (void *)host_call(0x1003, (uintptr_t)library, (uintptr_t)name); }
#else
#include <dlfcn.h>
static void *open_library(const char *name) { return dlopen(name, RTLD_NOW); }
static void *find(void *library, const char *name) { return dlsym(library, name); }
#endif

// ── Random numbers, output ──
// Every place in this file draws from a row of its own: in `f(below(3), below(5))` a compiler may ask for the second number first, and the
// one for AArch64 does not choose as the one for x86-64.
enum { PLACES = 1500, FIRST_PLACE = __COUNTER__ };
static uint64_t state;
static uint32_t drawn[PLACES];
static uint64_t mix(uint64_t z) {
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ z >> 27) * 0x94d049bb133111ebull;
    return z ^ z >> 31;
}
static void random_begin(uint64_t seed) {
    state = mix(seed);
    memset(drawn, 0, sizeof(drawn));
}
static uint64_t next_at(int place) { return mix(state + mix((uint64_t)place << 32 | ++drawn[place])); }
static int below_at(int place, int n) { return (int)(next_at(place) % (uint64_t)n); }
static int from_at(int place, int low, int high) { return low + below_at(place, high - low + 1); }
static float real_at(int place, float low, float high) { return low + (high - low) * (float)below_at(place, 4097) / 4096; }
#define PLACE (__COUNTER__ - FIRST_PLACE)
#define next() next_at(PLACE)
#define below(n) below_at(PLACE, n)
#define from(low, high) from_at(PLACE, low, high)
#define one_in(n) (below(n) == 0)
#define real(low, high) real_at(PLACE, low, high)
#define PICK(...) ((const int[]){__VA_ARGS__}[below(sizeof((const int[]){__VA_ARGS__}) / sizeof(int))])

static uint64_t hash(const void *data, size_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) h = (h ^ ((const uint8_t *)data)[i]) * 0x100000001b3ull;
    return h;
}
static void say(const char *format, ...) {
    va_list list;
    va_start(list, format);
    putchar(' ');
    vprintf(format, list);
    va_end(list);
}
static void say_hash(const char *what, const void *data, size_t size) { say("%s=%016llx", what, (unsigned long long)hash(data, size)); }

// ── Client memory ──
// It ends right at a page that can't be read, or lies in a read-only, shared or split mapping: what the thunk has to get right.
struct block { uint8_t *data, *map; size_t size, mapped; };
static size_t page;
// Memory for `size` bytes that ends right before a page nothing may touch. `kind`: 0 private, 1 shared, 2 in two mappings.
static struct block block_new(size_t size, int kind) {
    const size_t room = (size + page - 1) / page * page + (size ? 0 : page);
    struct block b = {.size = size, .mapped = room + page};
    b.map = mmap(NULL, b.mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (kind) {  // a file's pages, for all of it or for the last page
        const size_t start = kind == 1 ? 0 : room - page;
        const int fd = (int)syscall(SYS_memfd_create, "block", 0);
        if (ftruncate(fd, (off_t)(room - start)) || mmap(b.map + start, room - start, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) abort();
        close(fd);
    }
    mprotect(b.map + room, page, PROT_NONE);
    b.data = b.map + room - size;
    return b;
}
static struct block block_any(size_t size) { return block_new(size, one_in(3) ? from(1, 2) : 0); }
static void block_free(struct block *b) {
    if (b->map) munmap(b->map, b->mapped);
    *b = (struct block){0};
}
// Floats that are easy on every format, or any bytes.
static void fill(void *data, size_t size) {
    uint8_t *at = data;
    const bool floats = !one_in(4);
    for (size_t i = 0; i < size; i += 4) {
        const float f = real(-1.5f, 1.5f);
        uint32_t word = (uint32_t)next() & 0x7f7f7f7f;  // no NaN in there either, whatever it is read as
        if (floats) memcpy(&word, &f, 4);
        memcpy(at + i, &word, size - i < 4 ? size - i : 4);
    }
}
static struct block block_filled(size_t size) {
    struct block b = block_any(size);
    fill(b.data, size);
    if (one_in(3)) mprotect(b.map, b.mapped - page, PROT_READ);
    return b;
}
static struct block block_out(size_t size) {
    struct block b = block_any(size);
    memset(b.data, 0xa5, size);
    return b;
}

// The steps a command line leaves out: "3,4,17".
static bool *skipped_steps(char *list, int count) {
    bool *skipped = calloc((size_t)count + 1, 1);
    for (char *at = list ? strtok(list, ",") : NULL; at; at = strtok(NULL, ","))
        if (atoi(at) < count) skipped[atoi(at)] = true;
    return skipped;
}
