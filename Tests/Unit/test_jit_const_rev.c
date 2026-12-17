// test_jit_const_rev.c — byte reverses of values the JIT knows at translation time, at both widths.
//
// The optimizer folds them. It once folded the 32-bit `rev w` with a 64-bit swap, so `mvn w8, w2; rev w8, w8` with a
// constant zero in w2 gave 0 instead of 0xffffffff: a game's CRC32 started from the wrong seed and it crashed.
//
// Build: make setup-tests
// Run:   build/release-sdl1-gl1/bifrost-emu Tests/Unit/test_jit_const_rev.elf
#include <stdint.h>
#include <stdio.h>

static int failures;

static void check(const char* what, uint64_t got, uint64_t want) {
    if (got != want) {
        printf("%s: got %016llx want %016llx\n", what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

int main(void) {
    uint64_t a, b, c, d;
    // Each sequence is one block, so the constants are visible to the reverse.
    __asm__ volatile("mov w2, wzr\n mvn w8, w2\n rev w8, w8\n mov %0, x8" : "=r"(a) : : "x2", "x8");
    __asm__ volatile("mov w2, #-1\n rev w2, w2\n mov %0, x2" : "=r"(b) : : "x2");
    __asm__ volatile("mov w2, #0x3344\n movk w2, #0x1122, lsl #16\n rev w2, w2\n mov %0, x2" : "=r"(c) : : "x2");
    __asm__ volatile("mov x2, #0x3344\n movk x2, #0x1122, lsl #16\n rev x2, x2\n mov %0, x2" : "=r"(d) : : "x2");
    check("rev w of mvn wzr", a, 0x00000000ffffffffull);
    check("rev w of all ones", b, 0x00000000ffffffffull);
    check("rev w", c, 0x0000000044332211ull);
    check("rev x", d, 0x4433221100000000ull);
    puts(failures ? "jit_const_rev: FAIL" : "jit_const_rev: ALL PASS");
    return failures != 0;
}
