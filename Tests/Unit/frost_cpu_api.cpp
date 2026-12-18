// frost_cpu_api.cpp — standalone frost::CPU library host test.
//
// Links only libfrostjit.a (no libbifrost, no OS layer) and checks JIT and
// interpreter execution, memory mapping, exit reasons and the C API.
#include "FrostJIT/FrostCPU.hpp"
#include "FrostJIT/frost_cpu.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

using namespace frost;

static int failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } \
} while (0)

static uint32_t movz_x(unsigned rd, uint16_t imm) { return 0xD2800000u | (uint32_t(imm) << 5) | rd; }
static uint32_t add_x_imm(unsigned rd, unsigned rn, uint16_t imm) {
    return 0x91000000u | (uint32_t(imm) << 10) | (rn << 5) | rd;
}
static uint32_t subs_x_imm(unsigned rd, unsigned rn, uint16_t imm) {
    return 0xF1000000u | (uint32_t(imm) << 10) | (rn << 5) | rd;
}
static uint32_t ldr_x(unsigned rt, unsigned rn) { return 0xF9400000u | (rn << 5) | rt; }
static uint32_t svc(unsigned imm = 0) { return 0xD4000001u | (imm << 5); }
static uint32_t brk(unsigned imm = 0) { return 0xD4200000u | (imm << 5); }
static uint32_t hlt(unsigned imm = 0) { return 0xD4400000u | (imm << 5); }
static uint32_t b_rel(int off_bytes) {
    return 0x14000000u | ((uint32_t(off_bytes) >> 2) & 0x03FFFFFFu);
}
static uint32_t bne_rel(int off_bytes) {
    return 0x54000000u | (((uint32_t(off_bytes) >> 2) & 0x7FFFFu) << 5) | 1u;
}
static uint32_t bl_rel(int off_bytes) {
    return 0x94000000u | ((uint32_t(off_bytes) >> 2) & 0x03FFFFFFu);
}

static void test_memory() {
    CPU cpu;
    CHECK(cpu.map(0x10000, 0x1000, ReadWrite));
    uint64_t val = 0x1122334455667788ULL, out = 0;
    CHECK(cpu.write(0x10000, &val, 8));
    CHECK(cpu.read(0x10000, &out, 8) && out == val);
    CHECK(cpu.protect(0x10000, 0x1000, Read));
    CHECK(!cpu.write(0x10000, &val, 8));
    CHECK(cpu.read(0x10000, &out, 8) && out == val);
    CHECK(cpu.protect(0x10000, 0x1000, ReadExec));
    CHECK(!cpu.write(0x10000, &val, 8));
    CHECK(!cpu.read(0x20000, &out, 8));  // unmapped
    CHECK(cpu.map(0x20000, 0x1000, ReadWrite));
    CHECK(cpu.unmap(0x20000, 0x1000));
    CHECK(!cpu.read(0x20000, &out, 8));
    CHECK(!cpu.map(0x10001, 0x1000, ReadWrite));  // unaligned
    CHECK(!cpu.map(0x30000, 0, ReadWrite));       // zero size
}

static void test_guest_abi() {
    CPU cpu;
    // An SVC at zero cannot use Bifrost's pending-syscall slot (zero = empty).
    // x8 = 0x1000 must not invoke a host thunk. Resume into guest TLS accesses.
    const uint32_t code[] = {
        svc(0xcafe), 0xd53bd040, 0xd53bd061, 0xd51bd042, // mrs x0,tpidr_el0; mrs x1,tpidrro_el0; msr tpidr_el0,x2
        svc(0xffff), brk(1000), hlt(0xf00d), movz_x(3, 5)
    };
    CHECK(cpu.map(0, sizeof(code)));
    CHECK(cpu.write(0, code, sizeof(code)));
    CHECK(cpu.protect(0, sizeof(code), ReadExec));
    CHECK(!cpu.unmap(UINT64_MAX - 4095, 4096));
    for (unsigned budget : {0u, 20u}) {
        cpu.reset();
        CpuState state{};
        state.tpidr_el0 = 0x1122334455667788ULL;
        state.tpidrro_el0 = 0xfedcba9876543210ULL;
        state.x[2] = 0x123456789abcdef0ULL;
        cpu.set_state(state);
        CHECK(cpu.run(budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_pc() == 4 && cpu.trap_immediate() == 0xcafe);
        cpu.set_x(8, 0x1000);
        CHECK(cpu.run(budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_pc() == 20 && cpu.trap_immediate() == 0xffff && cpu.get_x(8) == 0x1000);
        CHECK(cpu.get_x(0) == state.tpidr_el0 && cpu.get_x(1) == state.tpidrro_el0);
        cpu.get_state(state);
        CHECK(state.tpidr_el0 == state.x[2]);
        CHECK(cpu.run(budget) == ExitReason::Breakpoint);
        CHECK(cpu.get_pc() == 20 && cpu.trap_immediate() == 1000);
        cpu.set_pc(24);
        CHECK(cpu.run(budget) == ExitReason::Halt);
        CHECK(cpu.get_pc() == 28 && cpu.trap_immediate() == 0xf00d && cpu.get_x(3) == 0);
        CHECK(cpu.step() == ExitReason::None && cpu.trap_immediate() == 0);
    }
}

static void test_jit_and_events() {
    CPU cpu;
    CHECK(cpu.map(0x10000, 0x2000, ReadWrite));
    // movz x0,#42; add x0,x0,#1; svc #0
    const uint32_t prog[] = {movz_x(0, 42), add_x_imm(0, 0, 1), svc()};
    CHECK(cpu.write(0x10000, prog, sizeof(prog)));
    CHECK(cpu.protect(0x10000, 0x2000, ReadExec));
    cpu.set_pc(0x10000);
    cpu.set_x(8, 64);
    ExitReason r = cpu.run();
    CHECK(r == ExitReason::SupervisorCall);
    CHECK(cpu.get_x(0) == 43);
    CHECK(cpu.get_pc() == 0x1000C);
    CHECK(cpu.get_x(8) == 64);

    // run(budget) uses the interpreter and stops at the exact instruction count.
    CHECK(cpu.map(0x20000, 0x1000, ReadWrite));
    // loop: add x0,x0,#1; b -4
    const uint32_t loop[] = {add_x_imm(0, 0, 1), b_rel(-4)};
    CHECK(cpu.write(0x20000, loop, sizeof(loop)));
    CHECK(cpu.protect(0x20000, 0x1000, ReadExec));
    cpu.reset();
    cpu.set_pc(0x20000);
    r = cpu.run(10);
    CHECK(r == ExitReason::BudgetExpired);
    CHECK(cpu.get_x(0) == 5);
    CHECK(cpu.get_pc() == 0x20000);
    r = cpu.run(3);
    CHECK(r == ExitReason::BudgetExpired);
    CHECK(cpu.get_x(0) == 7);
    CHECK(cpu.get_pc() == 0x20004);

    // JIT backward branch loop: movz x1,#5; subs x1,x1,#1; b.ne loop; svc #0
    CHECK(cpu.map(0x30000, 0x1000, ReadWrite));
    const uint32_t jit_loop[] = {movz_x(1, 5), subs_x_imm(1, 1, 1), bne_rel(-4), svc()};
    CHECK(cpu.write(0x30000, jit_loop, sizeof(jit_loop)));
    CHECK(cpu.protect(0x30000, 0x1000, ReadExec));
    cpu.reset();
    cpu.set_pc(0x30000);
    r = cpu.run();
    CHECK(r == ExitReason::SupervisorCall);
    CHECK(cpu.get_x(1) == 0);

    // JIT call (BL) and RET via jit_call_helper: bl +0x10; svc; ... callee movz x0,#7; ret
    CHECK(cpu.map(0x40000, 0x1000, ReadWrite));
    const uint32_t call_prog[] = {bl_rel(0x10), svc()};
    CHECK(cpu.write(0x40000, call_prog, sizeof(call_prog)));
    const uint32_t callee[] = {movz_x(0, 7), 0xD65F03C0u};  // ret
    CHECK(cpu.write(0x40010, callee, sizeof(callee)));
    CHECK(cpu.protect(0x40000, 0x1000, ReadExec));
    cpu.reset();
    cpu.set_pc(0x40000);
    r = cpu.run();
    CHECK(r == ExitReason::SupervisorCall);
    CHECK(cpu.get_x(0) == 7);

    // Memory fault: ldr x1,[x2] with x2 unmapped; JIT slow path becomes MemoryFault.
    CHECK(cpu.map(0x50000, 0x1000, ReadWrite));
    const uint32_t fault_prog[] = {ldr_x(1, 2), svc()};
    CHECK(cpu.write(0x50000, fault_prog, sizeof(fault_prog)));
    CHECK(cpu.protect(0x50000, 0x1000, ReadExec));
    cpu.reset();
    cpu.set_pc(0x50000);
    cpu.set_x(2, 0x60000);
    r = cpu.run();
    CHECK(r == ExitReason::MemoryFault);
    CHECK(cpu.fault_address() == 0x60000);
    CHECK(cpu.exit_reason() == ExitReason::MemoryFault);

    // Breakpoint, HLT and illegal instruction through step()/run(budget).
    CHECK(cpu.map(0x70000, 0x1000, ReadWrite));
    const uint32_t brk_prog[] = {brk(1)};
    const uint32_t hlt_prog[] = {hlt(3)};
    const uint32_t udf_prog[] = {0x00000000u};
    CHECK(cpu.write(0x70000, brk_prog, sizeof(brk_prog)));
    CHECK(cpu.write(0x70010, hlt_prog, sizeof(hlt_prog)));
    CHECK(cpu.write(0x70020, udf_prog, sizeof(udf_prog)));
    CHECK(cpu.protect(0x70000, 0x1000, ReadExec));
    cpu.reset();
    cpu.set_pc(0x70000);
    r = cpu.step();
    CHECK(r == ExitReason::Breakpoint);
    CHECK(cpu.get_pc() == 0x70000);

    cpu.reset();
    cpu.set_pc(0x70010);
    r = cpu.run(4);
    CHECK(r == ExitReason::Halt);

    cpu.reset();
    cpu.set_pc(0x70020);
    r = cpu.step();
    CHECK(r == ExitReason::IllegalInstruction);
}

// stop() from another thread must end run() in a translated loop that never
// leaves on its own: the cycle's only way back to the dispatcher is the epoch
// poll on its backward edge (a self-loop back edge, a chained fall-through or
// taken slot), and a loop inside a BL callee also has generated frames to unwind.
static void test_stop_from_thread() {
    const uint32_t cbz_x2_self = 0xB4000002u;    // cbz x2, . (x2 stays 0)
    const uint32_t cbz_x2_back20 = 0xB4FFFF62u;  // cbz x2, .-0x14
    struct Case { const char* name; uint64_t entry; } cases[] = {
        {"unconditional loop", 0x10000}, {"cbz to itself", 0x10010}, {"loop in a BL callee", 0x10020},
        {"jump, then backward cbz", 0x10040}};
    CPU cpu;
    CHECK(cpu.map(0x10000, 0x1000, ReadWrite));
    const uint32_t loop[] = {add_x_imm(0, 0, 1), b_rel(-4)};
    const uint32_t call[] = {bl_rel(0x10), svc()};
    // 0x10040: add x0; b 0x10050   0x10050: add x1; cbz x2, 0x10040 (a taken slot back to another block)
    const uint32_t head[] = {add_x_imm(0, 0, 1), b_rel(0xC), brk(), brk()};
    const uint32_t tail[] = {add_x_imm(1, 1, 1), cbz_x2_back20};
    CHECK(cpu.write(0x10000, loop, sizeof(loop)));
    CHECK(cpu.write(0x10010, &cbz_x2_self, 4));
    CHECK(cpu.write(0x10020, call, sizeof(call)));
    CHECK(cpu.write(0x10030, &cbz_x2_self, 4));
    CHECK(cpu.write(0x10040, head, sizeof(head)));
    CHECK(cpu.write(0x10050, tail, sizeof(tail)));
    CHECK(cpu.protect(0x10000, 0x1000, ReadExec));
    for (const Case& c : cases) {
        cpu.reset();
        cpu.set_pc(c.entry);
        std::atomic<bool> returned{false};
        std::thread stopper([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            cpu.stop();
            for (int i = 0; i < 500 && !returned.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!returned.load()) {
                std::fprintf(stderr, "FAIL: %s: run() did not return 5 s after stop()\n", c.name);
                std::_Exit(1);
            }
        });
        const ExitReason r = cpu.run();
        returned = true;
        stopper.join();
        if (r != ExitReason::Stopped) std::fprintf(stderr, "FAIL: %s: reason %d\n", c.name, int(r));
        CHECK(r == ExitReason::Stopped);
    }
}

static void test_state() {
    CPU cpu;
    CpuState in{};
    for (int i = 0; i < 31; ++i) in.x[i] = 0x100 + i;
    in.sp = 0x7fff0000;
    in.pc = 0x12340;
    in.nzcv = 0xA0000000u;
    for (int i = 0; i < 32; ++i) { in.v[i][0] = 0x1000 + i; in.v[i][1] = 0x2000 + i; }
    in.fpcr = 0x03000000u;
    in.fpsr = 0x08000010u;
    cpu.set_state(in);
    CpuState out{};
    cpu.get_state(out);
    CHECK(std::memcmp(in.x, out.x, sizeof(in.x)) == 0);
    CHECK(out.sp == in.sp && out.pc == in.pc && out.nzcv == in.nzcv);
    CHECK(std::memcmp(in.v, out.v, sizeof(in.v)) == 0);
    CHECK(out.fpcr == in.fpcr && out.fpsr == in.fpsr);
    CHECK(cpu.get_pc() == in.pc);
    CHECK(cpu.get_x(5) == 0x105);
    cpu.set_x(5, 99);
    CHECK(cpu.get_x(5) == 99);
    CHECK(cpu.get_x(31) == 0);
    cpu.reset();
    CHECK(cpu.get_pc() == 0 && cpu.get_sp() == 0 && cpu.get_x(0) == 0);
    CHECK(cpu.get_nzcv() == 0);
}

static void test_c_api() {
    frost_cpu* c = frost_cpu_new();
    CHECK(c != nullptr);
    if (!c) return;
    CHECK(frost_cpu_map(c, 0x10000, 0x1000, FROST_PROT_READ_WRITE));
    const uint32_t prog[] = {movz_x(0, 9), svc(0x9876)};
    CHECK(frost_cpu_write(c, 0x10000, prog, sizeof(prog)));
    CHECK(frost_cpu_protect(c, 0x10000, 0x1000, FROST_PROT_READ_EXEC));
    frost_cpu_set_pc(c, 0x10000);
    int r = frost_cpu_run_budget(c, 100);
    CHECK(r == FROST_EXIT_SUPERVISOR_CALL);
    CHECK(frost_cpu_get_x(c, 0) == 9);
    CHECK(frost_cpu_exit_reason(c) == FROST_EXIT_SUPERVISOR_CALL);
    frost_cpu_set_x(c, 1, 0x55);
    CHECK(frost_cpu_get_x(c, 1) == 0x55);
    frost_cpu_state st{};
    frost_cpu_get_state(c, &st);
    CHECK(st.pc == 0x10008 && st.x[0] == 9);
    CHECK(frost_cpu_trap_immediate(c) == 0x9876);
    st.tpidr_el0 = 7;
    st.tpidrro_el0 = 9;
    frost_cpu_set_state(c, &st);
    st = {};
    frost_cpu_get_state(c, &st);
    CHECK(st.tpidr_el0 == 7 && st.tpidrro_el0 == 9);
    frost_cpu_free(c);
}

int main() {
    test_memory();
    test_guest_abi();
    test_jit_and_events();
    test_stop_from_thread();
    test_state();
    test_c_api();
    if (failures) {
        std::fprintf(stderr, "frost_cpu_api: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("frost_cpu_api: PASS\n");
    return 0;
}
