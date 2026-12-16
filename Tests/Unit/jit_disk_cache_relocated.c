/* The same file-backed code at different guest addresses, for the persistent
 * JIT cache (test_jit_disk_cache.sh). argv[1] is the address to map the code
 * at, argv[2] a file to hold it. The loop materializes the constant
 * 0x12345678 (MOVZ/MOVK), which lies within 4 GiB of a low mapping but not of
 * a high one: a translation recorded at one address must equal a fresh
 * compile at the other. The result is checked against the same loop in C. */
#include <fcntl.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* uint64_t kernel(uint64_t n): n iterations of acc = ror((acc ^ 0x12345678) + n, 7). */
static const uint32_t kernel_code[] = {
    0xd2800002,  /* mov  x2, #0 */
    0x528acf03,  /* movz w3, #0x5678 */
    0x72a24683,  /* movk w3, #0x1234, lsl #16 */
    0xca030042,  /* 1: eor x2, x2, x3 */
    0x8b000042,  /* add  x2, x2, x0 */
    0x93c21c42,  /* ror  x2, x2, #7 */
    0xf1000400,  /* subs x0, x0, #1 */
    0x54ffff81,  /* b.ne 1b */
    0xaa0203e0,  /* mov  x0, x2 */
    0xd65f03c0,  /* ret */
};

static uint64_t reference(uint64_t n) {
    uint64_t acc = 0;
    for (; n; --n) {
        acc = (acc ^ 0x12345678u) + n;
        acc = (acc >> 7) | (acc << 57);
    }
    return acc;
}

static int park_pipe[2];
static void* park(void* unused) {
    (void)unused;
    char value;
    if (read(park_pipe[0], &value, 1) != 1) abort();
    return NULL;
}

int main(int argc, char** argv) {
    const int mt = argc == 4 && !strcmp(argv[3], "mt");
    if (argc != 3 && !mt) { fprintf(stderr, "usage: %s ADDRESS FILE [mt]\n", argv[0]); return 2; }
    pthread_t parked;
    if (mt && (pipe(park_pipe) || pthread_create(&parked, NULL, park, NULL))) return 2;
    const uintptr_t at = strtoull(argv[1], NULL, 0);
    const int fd = open(argv[2], O_RDWR | O_CREAT | O_TRUNC, 0600);
    const size_t size = 8192;
    uint8_t page[8192] = {0};
    memcpy(page, kernel_code, sizeof kernel_code);
    // Typed path: a fault PC, both exits of a CBZ and a return.
    static const uint32_t checked_load[] = {
        0xf9400000, 0xb4000060,  // ldr x0,[x0]; cbz x0,1f
        0x91001c00, 0xd65f03c0,  // add x0,x0,#7; ret
        0xd28001a0, 0xd65f03c0,  // 1: mov x0,#13; ret
    };
    // Fallback: PC as data and a raw scalar equal to the low mapping.
    static const uint32_t address_data[] = {
        0xaa1e03e9, 0x94000007,  // mov x9,x30; bl 2f
        0xaa0903fe, 0xd65f03c0,  // mov x30,x9; ret
        0, 0, 0, 0,
        0x10000000, 0x90000001,  // 2: adr x0,.; adrp x1,.
        0x8b010000, 0x58000061,  // add x0,x0,x1; ldr x1,3f
        0x8b010000, 0xd65f03c0,  // add x0,x0,x1; ret
        0x10000000, 0,          // 3: .quad 0x10000000
    };
    // Separate typed blocks for direct and indirect links. The latter
    // uses x30 as both the old target register and the new link register.
    static const uint32_t direct_link[] = {
        0xaa1e03e9, 0x94000003,  // mov x9,x30; bl at+0x210
        0xaa0903fe, 0xd65f03c0,  // mov x30,x9; ret
        0xaa1e03e0, 0xd65f03c0,  // mov x0,x30; ret
    };
    static const uint32_t indirect_link[] = {
        0xaa1e03e9, 0x1000009e, 0xd63f03c0,  // mov x9,x30; adr x30,at+0x234; blr x30
        0xaa0903fe, 0xd65f03c0,              // mov x30,x9; ret
        0xaa1e03e0, 0xd65f03c0,              // mov x0,x30; ret
    };
    // Cross the 4 KiB boundary: ADRP uses the first instruction's page;
    // ADR targets an odd address on the preceding page, not a scalar.
    static const uint32_t page_address[] = {
        0xb0000000, 0x30ffffe1,  // adrp x0,at+0x1000; adr x1,at+0xffd
        0x8b010000, 0xd65f03c0,  // add x0,x0,x1; ret
    };
    memcpy(page + 0x200, direct_link, sizeof direct_link);
    memcpy(page + 0x220, indirect_link, sizeof indirect_link);
    memcpy(page + 0xffc, page_address, sizeof page_address);
    memcpy(page + 0x80, checked_load, sizeof checked_load);
    memcpy(page + 0xa0, address_data, sizeof address_data);
    if (fd < 0 || write(fd, page, size) != (ssize_t)size) { perror("kernel file"); return 1; }
    void* code = mmap((void*)at, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0);
    if (code != (void*)at) { perror("mmap"); return 1; }
    uint64_t (*kernel)(uint64_t) = (uint64_t (*)(uint64_t))code;
    for (uint64_t n = 1; n <= 200000; n += 9973) {
        if (kernel(n) != reference(n)) {
            printf("jit_disk_cache_relocated: FAIL n=%llu\n", (unsigned long long)n);
            return 1;
        }
    }
    uint64_t (*load)(const uint64_t*) = (void*)(at + 0x80);
    uint64_t (*addresses)(void) = (void*)(at + 0xa0);
    const uint64_t zero = 0, value = 35;
    if (load(&zero) != 13 || load(&value) != 42 || addresses() != 2 * at + 0xc0 + 0x10000000) {
        fprintf(stderr, "jit_disk_cache_relocated: FAIL at %#lx\n", (unsigned long)at);
        return 1;
    }
    uint64_t (*direct)(void) = (void*)(at + 0x200);
    uint64_t (*indirect)(void) = (void*)(at + 0x220);
    uint64_t (*boundary)(void) = (void*)(at + 0xffc);
    if (direct() != at + 0x208 || indirect() != at + 0x22c || boundary() != 2 * at + 0x1ffd) {
        fprintf(stderr, "jit_disk_cache_relocated: wrong link or page-relative address at %#lx\n",
                (unsigned long)at);
        return 1;
    }
    close(fd);
    if (mt && (write(park_pipe[1], "x", 1) != 1 || pthread_join(parked, NULL))) return 2;
    printf("jit_disk_cache_relocated: ALL PASS at %#lx\n", (unsigned long)at);
    return 0;
}
