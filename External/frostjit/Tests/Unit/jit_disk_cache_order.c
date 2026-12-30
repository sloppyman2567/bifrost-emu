/* Blocks that the persistent JIT cache loads before the program asks for them (test_jit_disk_cache.sh). argv[1] is a file to hold
 * 400 functions, argv[2] how to run them: `order` calls each once, `skip` every fifth, `threads` all of them on four threads at
 * once, `rewrite` changes the ones ahead halfway, `cut` shortens the file under the ones ahead. A block loaded early must be
 * neither the old code nor a crash. */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { COUNT = 400, STRIDE = 64, PAGE = 4096, BYTES = (COUNT * STRIDE + PAGE - 1) & ~(PAGE - 1) };
static uint8_t *code;

/* add x0, x0, #i + extra; eor x0, x0, #1; ret */
static void put(uint8_t *at, unsigned i, unsigned extra) {
    const uint32_t words[] = {0x91000000u | (i + extra) << 10, 0xd2400000u, 0xd65f03c0u};
    memcpy(at + i * STRIDE, words, sizeof words);
}
static uint64_t call(unsigned i, uint64_t x) { return ((uint64_t (*)(uint64_t))(code + i * STRIDE))(x); }
static int run(unsigned from, unsigned to, unsigned step, unsigned extra) {
    for (unsigned i = from; i < to; i += step) {
        const uint64_t want = ((uint64_t)i * 7 + i + extra) ^ 1, got = call(i, (uint64_t)i * 7);
        if (got != want) {
            printf("jit_disk_cache_order: FAIL function %u: %llu, want %llu\n", i, (unsigned long long)got, (unsigned long long)want);
            return 1;
        }
    }
    return 0;
}
static pthread_barrier_t start;
static void *thread(void *unused) {
    (void)unused;
    pthread_barrier_wait(&start);
    return (void *)(uintptr_t)run(0, COUNT, 1, 0);
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s FILE order|skip|threads|rewrite|cut\n", argv[0]); return 2; }
    static uint8_t image[BYTES];
    for (unsigned i = 0; i < COUNT; ++i) put(image, i, 0);
    const int fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, image, BYTES) != BYTES) { perror(argv[1]); return 2; }
    code = mmap(NULL, BYTES, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    if (code == MAP_FAILED) { perror("mmap"); return 2; }
    const char *how = argv[2];
    int bad = 0;
    if (!strcmp(how, "order")) {
        bad = run(0, COUNT, 1, 0);
    } else if (!strcmp(how, "skip")) {
        bad = run(0, COUNT, 5, 0);
    } else if (!strcmp(how, "threads")) {
        pthread_t threads[4];
        pthread_barrier_init(&start, NULL, 4);
        for (int i = 0; i < 4; ++i) if (pthread_create(&threads[i], NULL, thread, NULL)) return 2;
        for (int i = 0; i < 4; ++i) {
            void *failed;
            pthread_join(threads[i], &failed);
            bad |= failed != NULL;
        }
    } else if (!strcmp(how, "rewrite")) {
        bad = run(0, 200, 1, 0);
        if (mprotect(code, BYTES, PROT_READ | PROT_WRITE)) return 2;
        for (unsigned i = 200; i < COUNT; ++i) put(code, i, 1000);
        if (mprotect(code, BYTES, PROT_READ | PROT_EXEC)) return 2;
        __builtin___clear_cache((char *)code, (char *)code + BYTES);
        bad |= run(200, COUNT, 1, 1000);
    } else if (!strcmp(how, "cut")) {
        const unsigned kept = 3 * PAGE / STRIDE;
        bad = run(0, 100, 1, 0);
        if (ftruncate(fd, 3 * PAGE)) return 2;
        bad |= run(100, kept, 1, 0);
    } else return 2;
    if (!bad) puts("jit_disk_cache_order: ALL PASS");
    return bad;
}
