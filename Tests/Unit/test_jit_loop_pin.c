// test_jit_loop_pin.c — a self-loop whose body leaves the JIT for a helper or the interpreter must still count down.
//
// The loop keeps its counter in a fixed host register. A helper call in the body dropped that mapping, the decrement then
// wrote only cpu.regs[], and the back edge entered a body that wrote the stale host register over it: the loop never ended.
//
// Build: make setup-tests
// Run:   build/release-sdl1-gl1/bifrost-emu Tests/Unit/test_jit_loop_pin.elf
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int failures;

// `body` runs `count` times; x1 counts the passes that happened.
#define LOOP(name, body)                                                                                     \
    static void name(uint64_t count) {                                                                       \
        uint64_t passes;                                                                                     \
        __asm__ volatile("mov x12, %1\n mov x1, xzr\n 1:\n " body "\n add x1, x1, #1\n"                     \
                         " sub x12, x12, #1\n cbnz x12, 1b\n mov %0, x1"                                     \
                         : "=r"(passes) : "r"(count) : "x1", "x12", "v1", "v2", "v3", "v4", "cc", "memory"); \
        if (passes != count) { printf(#name ": %llu passes of %llu\n", (unsigned long long)passes,           \
                                      (unsigned long long)count); failures++; }                              \
    }

LOOP(across_vector_max, "smaxv s2, v1.4s")
LOOP(narrow, "sqxtn v3.2s, v4.2d")
LOOP(both, "sqxtn v3.2s, v4.2d\n smaxv s2, v1.4s")

int main(void) {
    alarm(20);  // the failure is a loop that never ends
    for (int round = 0; round < 3000; round++) {
        across_vector_max(1 + round % 5);
        narrow(1 + round % 5);
        both(4);
        if (failures) break;
    }
    puts(failures ? "jit_loop_pin: FAIL" : "jit_loop_pin: ALL PASS");
    return failures != 0;
}
