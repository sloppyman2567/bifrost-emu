/* A long constant that a block loads or reads back several times shares one host register (Pass 1.6 of the optimizer). Its readers must
 * see it after a call, after the guest register it came from has changed, and when every register is taken. */
#include <stdint.h>
#include <stdio.h>

#define K 0x7345678912345678ull
static int failures;
static void check(const char *what, uint64_t got, uint64_t want) {
    if (got == want) return;
    printf("FAIL %s: %#llx, not %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
    failures++;
}
uint64_t table[4] = {11, 22, 33, 44};
#define LOAD_K(r) " movz " r ", #0x5678\n movk " r ", #0x1234, lsl #16\n movk " r ", #0x6789, lsl #32\n movk " r ", #0x7345, lsl #48\n"
__asm__(".text\n.align 4\n.type helper,%function\nhelper: add x0, x0, #1\n mov x9, #3\n ret\n");

int main(void) {
    for (int pass = 0; pass < 3000 && !failures; pass++) {
        uint64_t a, b, c, d;
        /* The register is stored, read back, overwritten, and loaded again. */
        __asm__ volatile("adrp x8, table\n add x8, x8, :lo12:table\n ldr %0, [x8]\n mov x9, x8\n mov x8, #7\n ldr %1, [x9, #8]\n"
                         " adrp x10, table\n add x10, x10, :lo12:table\n ldr %2, [x10, #16]\n add %3, x8, #1\n"
                         : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d) :: "x8", "x9", "x10", "memory");
        check("an address read back", a * 10000 + b * 100 + c, 11 * 10000 + 22 * 100 + 33);
        check("the overwritten register", d, 8);
        /* Two registers with equal values, one of them changed; the value as both operands and as an operation's destination. */
        __asm__ volatile(LOAD_K("x8") LOAD_K("x9") " add x9, x9, #1\n sub %0, x9, x8\n eor %1, x8, x8\n add %2, x8, x8\n mov %3, x8\n add %3, %3, x9\n"
                         : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d) :: "x8", "x9");
        check("two registers", a, 1);
        check("both operands", b | (c ^ (K + K)), 0);
        check("a copy", d, K + K + 1);
        /* Across a call and a select. */
        __asm__ volatile(LOAD_K("x8") " mov x0, %4\n mov x9, x8\n bl helper\n" LOAD_K("x10") " cmp x0, #1\n csel %0, x10, x9, eq\n csel %1, x9, x10, eq\n sub %2, x8, x10\n"
                         : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d) : "r"((uint64_t)(pass & 1)) : "x0", "x8", "x9", "x10", "x30", "cc");
        check("a select", (pass & 1) ? (a ^ 3) | (b ^ K) : (a ^ K) | (b ^ 3), 0);
        check("after a call", c, 0);
        /* More live values than host registers, then the constant again. */
        __asm__ volatile(LOAD_K("x8") " add x0, %1, x8\n add x1, x0, #1\n add x2, x1, x0\n add x3, x2, x1\n add x4, x3, x2\n add x5, x4, x3\n add x6, x5, x4\n"
                         " add x7, x6, x5\n add x9, x7, x6\n add x10, x9, x7\n add x11, x10, x9\n add x12, x11, x10\n add x13, x12, x11\n add x14, x13, x12\n"
                         " add x0, x0, x1\n add x2, x2, x3\n add x4, x4, x5\n add x6, x6, x7\n add x9, x9, x10\n add x11, x11, x12\n add x13, x13, x14\n"
                         " add x0, x0, x2\n add x4, x4, x6\n add x9, x9, x11\n add x0, x0, x4\n add x9, x9, x13\n add x0, x0, x9\n" LOAD_K("x15") " eor x15, x15, x8\n add %0, x0, x15\n"
                         : "=&r"(a) : "r"((uint64_t)pass)
                         : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15");
        uint64_t v[14] = {pass + K}, sum = 0;
        v[1] = v[0] + 1;
        for (int i = 2; i < 14; i++) v[i] = v[i - 1] + v[i - 2];
        for (int i = 0; i < 14; i++) sum += v[i];
        check("under pressure", a, sum);
    }
    puts(failures ? "FAILED" : "jit_shared_constants: ALL PASS");
    return failures != 0;
}
