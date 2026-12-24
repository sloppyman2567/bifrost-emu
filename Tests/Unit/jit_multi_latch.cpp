// A guest oracle cannot observe register state at the exact return from a
// generated back edge. Test live carry, dead flags at the next iteration,
// and the vector-cache fallback. The epoch and callback-stop cases must
// leave after exactly one iteration, before any new header instruction.
#include "System/Core/Emulator.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include <cstdio>
#include <memory>
using namespace arm64emu;
static int run(uint32_t first, bool use_carry) {
    const uint64_t base = 0x7000040000, head = base + 4, stop = base + 0x10000;
    auto e = std::make_unique<Emulator>();
    if (!e->mem().map_range(base, 4096))
        return 4;
    // ret; head: first; add x2,x2,x1; subs x0,x0,#1; b.eq ret;
    // cmp x1,#3; b.lo head; cmp x1,#7; b.hs head; cmp x1,#5; b.ne head; ret
    uint32_t code[] = {0xd65f03c0, first,      0x8b010042, 0xf1000400, 0x54ffff80, 0xf1000c3f,
                       0x54ffff63, 0xf1001c3f, 0x54ffff22, 0xf100143f, 0x54fffee1, 0xd65f03c0};
    e->mem().write(base, code, sizeof(code));
    if (!e->mem().mprotect_guest(base, 4096, 5))
        return 5;
    e->set_data_top_byte_ignore(true);
    e->enable_jit();
    auto *j = e->jit();
    j->enter_multithreaded();
    int trials = 0;
    for (unsigned k : {2u, 8u, 4u, 6u, 7u, 5u}) {
        for (int mode = 0; mode < 3; mode++) {
            if (k == 5 && mode != 0)
                continue;
            int count = 0;
            const auto fn = j->lookup_call_target(*e, head, count);
            if (!fn || count != 10) {
                fprintf(stderr, "count %d\n", count);
                return 6;
            }
            CPU cpu;
            cpu.pc = head;
            cpu.regs[0] = 120000;
            cpu.regs[1] = k;
            cpu.regs[2] = 31;
            cpu.regs[4] = 11;
            cpu.regs[30] = stop;
            cpu.set_nzcv(0xa0000000);
            cpu.jit_stop_pc = stop;
            jit_grant_lease(cpu);
            if (mode == 1)
                cpu.jit_epoch_seen = g_jit_preempt_epoch.load() - 1;
            if (mode == 2)
                cpu.jit_stop_pc = head;
            auto pc = j->call_block(fn, &cpu, e.get());
            const auto iters = 120000 - cpu.regs[0];
            const bool early = iters < 120000 && k != 5;
            unsigned flags = early ? (k < 5 ? 8 : k == 7 ? 6 : 2) : 6;
            unsigned adds = use_carry ? 1 + (k >= 5 ? iters - 1 : 0) : 0;
            if (!iters || iters > 120000 || (k == 5 && iters != 1) || (mode != 0 && iters != 1) ||
                (early ? pc != head : pc != stop && pc != (k == 5 ? head + 40 : base)) ||
                cpu.regs[2] != 31 + iters * k || cpu.regs[4] != 11 + adds || cpu.nzcv() >> 28 != flags) {
                fprintf(stderr, "FAIL k=%u mode=%d n=%llu flags=%x/%x pc_d=%lld x2=%llu x4=%llu/%u\n", k, mode,
                        (unsigned long long)iters, cpu.nzcv() >> 28, flags, (long long)(pc - head),
                        (unsigned long long)cpu.regs[2], (unsigned long long)cpu.regs[4], 11 + adds);
                return 8;
            }
            trials++;
        }
    }
    return trials == 16 ? 0 : 14;
}
int main() {
    if (int rc = run(0x9a1f0084, true))
        return rc; // adc x4,x4,xzr
    if (int rc = run(0xaa0403e4, false))
        return rc; // mov x4,x4
    if (int rc = run(0x1e612800, false))
        return rc; // fadd d0,d0,d1
    puts("jit_multi_latch: 48 checks, 3 repeats, live/dead/FP NZCV, stop and epoch PASS");
}
