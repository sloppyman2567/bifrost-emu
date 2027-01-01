// frost_cpu_api.cpp — standalone frost::CPU library host test.
//
// Links only libfrostjit.a (no libbifrost, no OS layer) and checks JIT and
// interpreter execution, memory mapping, exit reasons and the C API.
#include "FrostJIT/FrostCPU.hpp"
#include "FrostJIT/frost_cpu.h"
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include "FrostJIT/Runtime/Dispatch/PollPage.hpp"
#include <atomic>
#include <barrier>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <iterator>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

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

static void test_shared_vcpus() {
    auto first = std::make_unique<CPU>();
    CHECK(first->map(0x10000, 4096, ReadWriteExec));
    CHECK(first->map(0x20000, 4096));
    const uint32_t code[] = {
        0xc85ffc02, add_x_imm(2, 2, 1), // ldaxr x2,[x0]; add x2,x2,#1
        0xc803fc02, 0x35ffffa3,         // stlxr w3,x2,[x0]; cbnz w3,retry
        subs_x_imm(1, 1, 1), bne_rel(-20), svc(0x1234)
    };
    CHECK(first->write(0x10000, code, sizeof(code)));
    first->set_pc(0x10000);
    first->set_x(0, 0x20000);
    first->set_x(1, 1);
    CHECK(first->run() == ExitReason::SupervisorCall);  // warm ST translations
    auto second = first->create_vcpu();
    CHECK(second != nullptr);
    if (!second) return;
    CHECK(second->get_x(0) == 0 && second->get_pc() == 0 && second->exit_reason() == ExitReason::None);
    CHECK(first->get_pc() == 0x1001c && first->trap_immediate() == 0x1234);
    std::barrier start(2);
    auto increment = [&start](CPU& cpu, unsigned id) {
        cpu.set_pc(0x10000);
        cpu.set_x(0, 0x20000);
        cpu.set_x(1, 10000);
        cpu.set_x(4, id);
        start.arrive_and_wait();
        cpu.run();
    };
    std::thread worker(increment, std::ref(*second), 2);
    increment(*first, 1);
    worker.join();
    CHECK(first->exit_reason() == ExitReason::SupervisorCall && second->exit_reason() == ExitReason::SupervisorCall);
    CHECK(first->get_x(4) == 1 && second->get_x(4) == 2);
    uint64_t value = 0;
    CHECK(first->read(0x20000, &value, sizeof(value)) && value == 20001);
    // Don't let STXR succeed against a replacement page containing the same value.
    second->set_pc(0x10000);
    CHECK(second->step() == ExitReason::None);
    CHECK(first->unmap(0x20000, 4096) && first->map(0x20000, 4096));
    CHECK(first->write(0x20000, &value, sizeof(value)));
    second->set_pc(0x10008);
    CHECK(second->step() == ExitReason::None && second->get_x(3) == 1);

    const uint32_t patch = svc(0xabcd);
    CHECK(first->write(0x10000, &patch, sizeof(patch)));
    first.reset();
    second->set_pc(0x10000);
    CHECK(second->run() == ExitReason::SupervisorCall && second->trap_immediate() == 0xabcd);
    CHECK(second->unmap(0x20000, 4096) && second->map(0x20000, 4096));
    CHECK(second->read(0x20000, &value, sizeof(value)) && value == 0);
}

static void test_host_mapping() {
    std::FILE* file = std::tmpfile();
    CHECK(file != nullptr);
    if (!file) return;
    const int fd = fileno(file);
    CHECK(ftruncate(fd, 3 * 4096) == 0);
    CPU cpu;
    CHECK(!cpu.map_shared(0, 4096, fd, 1));
    CHECK(!cpu.map_shared(0, 4097, fd, 8192));  // beyond EOF after rounding
    CHECK(cpu.map_shared(0, 8192, fd, 4096));
    uint32_t from_host = 0xabcdef01, seen = 0;
    CHECK(pwrite(fd, &from_host, 4, 4096) == 4);
    CHECK(cpu.read(0, &seen, 4) && seen == from_host);
    ++from_host;
    CHECK(cpu.write(0, &from_host, 4));
    CHECK(pread(fd, &seen, 4, 4096) == 4 && seen == from_host);
    CHECK(!cpu.map(4096, 8192));
    CHECK(!cpu.map_shared(4096, 8192, fd));
    CHECK(!cpu.host_read_ptr(8192, 1));
    CHECK(cpu.map_shared(0x10000, 4096, fd, 8192, ReadExec));
    auto peer = cpu.create_vcpu();
    CHECK(peer != nullptr);
    std::fclose(file);
    if (!peer) return;
    CHECK(!peer->host_write_ptr(0x10000, 4));
    CHECK(!peer->host_read_ptr(8191, 2));
    CHECK(!peer->host_read_ptr(0, 0));
    const uint32_t prog[] = {movz_x(0, 1), svc()};
    CHECK(cpu.write(4096, prog, sizeof(prog)));
    auto execute = [&] {
        peer->set_pc(0x10000);
        CHECK(peer->run() == ExitReason::SupervisorCall);
        return peer->get_x(0);
    };
    CHECK(execute() == 1);
    const uint32_t patch = movz_x(0, 2);
    CHECK(cpu.write(4096, &patch, sizeof(patch)));
    CHECK(execute() == 2);  // invalidate through the other file alias
    void* ptr = cpu.host_write_ptr(4096, 4);
    CHECK(ptr != nullptr);
    if (ptr) {
        std::memcpy(ptr, prog, 4);
        cpu.invalidate(4096, 4);
        CHECK(execute() == 1);
    }
    CHECK(peer->protect(4096, 4096, Read));
    CHECK(!cpu.host_write_ptr(4095, 2) && cpu.host_read_ptr(4095, 2));
    CHECK(peer->unmap(4096, 4096));
    CHECK(!cpu.host_read_ptr(4096, 1) && cpu.host_read_ptr(0, 1));
    CHECK(cpu.map(4096, 4096));
    CHECK(cpu.write(4096, &patch, 4) && execute() == 1);
    CHECK(cpu.protect(0x10000, 4096, Read));
    peer->set_pc(0x10000);
    CHECK(peer->run() == ExitReason::MemoryFault);

#if defined(F_SEAL_FUTURE_WRITE) && defined(MFD_ALLOW_SEALING)
    // The file is open for writing, but a new shared alias cannot gain write access.
    const int sealed = memfd_create("frost-pages", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (sealed >= 0) {
        if (ftruncate(sealed, 4096) == 0 && fcntl(sealed, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0) {
            CHECK(cpu.map_shared(0x11000, 4096, sealed, 0, Read));
            CHECK(!peer->protect(0x10000, 8192, ReadWrite));
            CHECK(!cpu.host_write_ptr(0x11000, 4) && !cpu.host_write_ptr(0x10000, 4));
            CHECK(cpu.host_read_ptr(0x10000, 8192));
        }
        close(sealed);
    }
#endif
}

static void test_partial_last_page() {
    std::FILE* file = std::tmpfile();
    CHECK(file != nullptr);
    if (!file) return;
    const int fd = fileno(file);
    CHECK(ftruncate(fd, 4096 + 100) == 0);
    CPU cpu;
    CHECK(!cpu.map_shared(0, 8193, fd));  // a whole page beyond EOF
    CHECK(!cpu.map_shared(0, 4096, fd, 8192));
    CHECK(cpu.map_shared(0, 8192, fd));
    const uint8_t mark = 0x5a;
    uint8_t seen = 0;
    CHECK(cpu.write(4096 + 99, &mark, 1));
    CHECK(pread(fd, &seen, 1, 4096 + 99) == 1 && seen == mark);
    CHECK(cpu.read(4096 + 100, &seen, 1) && seen == 0);
    CHECK(cpu.write(8191, &mark, 1));
    CHECK(lseek(fd, 0, SEEK_END) == 4096 + 100);
    // An empty file has no page to map.
    CHECK(ftruncate(fd, 0) == 0);
    CPU other;
    CHECK(!other.map_shared(0, 4096, fd));
    std::fclose(file);
}

// A file that gets shorter than its mapping faults in the guest and fails in read/write; the host process lives on.
static void test_truncated_file() {
    std::FILE* file = std::tmpfile();
    CHECK(file != nullptr);
    if (!file) return;
    const int fd = fileno(file);
    CHECK(ftruncate(fd, 3 * 4096) == 0);
    CPU cpu;
    CHECK(cpu.map_shared(0x20000, 3 * 4096, fd));
    const uint32_t code[] = {
        0xf9400020, svc(),              // ldr x0, [x1]
        0xf9000020, svc(),              // str x0, [x1]
        0x4c400020, svc(),              // ld4 {v0.16b-v3.16b}, [x1]
        0xc85f7c20, svc(),              // ldxr x0, [x1]
        0x4866fc24, svc(),              // caspal x6, x7, x4, x5, [x1]
        0xad400420, svc(),              // ldp q0, q1, [x1]
        0xa9400c22, svc(),              // ldp x2, x3, [x1]
        0x4c004020, svc(),              // st3 {v0.16b-v2.16b}, [x1]
        0x4d608420, svc(),              // ld2 {v0.d-v1.d}[1], [x1]
        0xd50b7421, svc(),              // dc zva, x1
        0x4c402020, svc(),              // ld1 {v0.16b-v3.16b}, [x1]
        0x4c00a020, svc(),              // st1 {v0.16b-v1.16b}, [x1]
    };
    CHECK(cpu.map(0x10000, 4096));
    CHECK(cpu.write(0x10000, code, sizeof(code)));
    CHECK(cpu.protect(0x10000, 4096, ReadExec));
    std::vector<uint8_t> bytes(3 * 4096, 0x5a);
    CHECK(cpu.write(0x20000, bytes.data(), bytes.size()));
    CHECK(ftruncate(fd, 4096) == 0);
    CHECK(cpu.read(0x20000, bytes.data(), 4096));
    for (size_t len : {size_t{1}, size_t{16}, size_t{4096}}) {
        CHECK(!cpu.read(0x21000, bytes.data(), len));
        CHECK(!cpu.write(0x21000, bytes.data(), len));
    }
    CHECK(!cpu.read(0x20ff8, bytes.data(), 16));  // crosses into the lost page
    CHECK(!cpu.write(0x20000, bytes.data(), bytes.size()));
    auto run = [&](size_t index, uint64_t budget) {
        cpu.set_pc(0x10000 + index * 4);
        cpu.set_x(1, 0x21000);
        return cpu.run(budget);
    };
    for (uint64_t budget : {0u, 20u})  // JIT, interpreter
        for (size_t i = 0; i < std::size(code); i += 2) {
            CHECK(run(i, budget) == ExitReason::MemoryFault);
            CHECK(cpu.fault_address() == 0x21000 && cpu.get_pc() == 0x10000 + i * 4);
        }
    // A structure or register list that starts in the file and ends past it.
    for (uint64_t start : {0x10010u, 0x10050u})  // the ld4, the ld1
        for (uint64_t budget : {0u, 20u}) {
            cpu.set_pc(start);
            cpu.set_x(1, 0x20fe0);
            CHECK(cpu.run(budget) == ExitReason::MemoryFault);
            CHECK(cpu.fault_address() >= 0x21000 && cpu.fault_address() < 0x21020);
        }
    // Their stores: the part in the file may be done, the registers are those from before the instruction. Each is the end
    // of a loop that has kept its vectors in registers for thousands of passes.
    // ld3 {v1.8h-v3.8h}, [x14], #48; add v4.8h, v1.8h, v0.8h; subs x16, x16, #8; two more adds; the store; b.ne; svc
    const uint32_t loop[] = {0x4cdf45c1, 0x4e608424, 0xf1002210, 0x4e608445, 0x4e608466, 0, 0x54ffff41, svc()};
    // Post-indexed on x15: st3 .8h, st1 of four .16b, st4 .4s, st2 .8b, stp q4, q4, st2 of a .d lane.
    const uint32_t stores[] = {0x4c9f45e4, 0x4c9f21e4, 0x4c9f09e4, 0x0c9f81e4, 0xac8111e4, 0x4dbf85e4};
    const unsigned spans[] = {48, 64, 64, 16, 32, 16};
    CHECK(cpu.map(0x30000, 0x4000) && cpu.map(0x18000, 4096));
    for (size_t i = 0; i < 0x4000; i += 4096) CHECK(cpu.write(0x30000 + i, bytes.data(), 4096));
    for (size_t k = 0; k < std::size(stores); ++k) {
        uint32_t body[std::size(loop)];
        std::memcpy(body, loop, sizeof(loop));
        body[5] = stores[k];
        CHECK(cpu.write(0x18000, body, sizeof(body)) && cpu.protect(0x18000, 4096, ReadExec));
        CpuState end[2];
        for (int engine = 0; engine < 2; ++engine) {
            auto start = [&](uint64_t to, uint64_t count) {
                CpuState state{};
                state.pc = 0x18000; state.x[14] = 0x30000; state.x[15] = to; state.x[16] = 8 * count;
                for (unsigned v = 0; v < 32; ++v) std::memset(&state.v[v], int(v + 1), sizeof(state.v[v]));
                cpu.set_state(state);
            };
            if (engine == 0)
                for (int pass = 0; pass < 100; ++pass) {
                    start(0x20000, 4096 / spans[k]);
                    CHECK(cpu.run(0) == ExitReason::SupervisorCall);
                }
            const uint64_t first = 0x21000 - 2 * spans[k] - spans[k] / 2;  // the third pass crosses
            start(first, 40);
            CHECK(cpu.run(engine ? 1000 : 0) == ExitReason::MemoryFault);
            CHECK(cpu.fault_address() >= 0x21000 && cpu.fault_address() < 0x21000 + spans[k] && cpu.get_pc() == 0x18014);
            cpu.get_state(end[engine]);
            CHECK(end[engine].x[15] == first + 2 * spans[k]);
        }
        CHECK(std::memcmp(end[0].x, end[1].x, sizeof(end[0].x)) == 0 && std::memcmp(end[0].v, end[1].v, sizeof(end[0].v)) == 0 &&
              end[0].nzcv == end[1].nzcv);
        CHECK(cpu.protect(0x18000, 4096, ReadWrite));
    }
    // Code on a lost page, and code that jumps there: the JIT reads past the jump to see whether the flags are still needed.
    const uint32_t jump[] = {0xf100045f, 0x140023ff};  // cmp x2, #1; b 0x21000
    CHECK(cpu.write(0x18000, jump, sizeof(jump)) && cpu.protect(0x18000, 4096, ReadExec) && cpu.protect(0x21000, 4096, ReadExec));
    for (uint64_t from : {0x21000u, 0x18000u})
        for (uint64_t budget : {0u, 20u}) {
            cpu.set_pc(from);
            CHECK(cpu.run(budget) == ExitReason::MemoryFault);
            CHECK(cpu.get_pc() == 0x21000 && cpu.fault_address() == 0x21000);
        }
    CHECK(cpu.protect(0x21000, 4096, ReadWrite));
    // Fresh memory in the place of the file no longer depends on it.
    CHECK(cpu.unmap(0x22000, 4096) && cpu.map(0x22000, 4096));
    CHECK(cpu.write(0x22000, bytes.data(), 4096) && cpu.read(0x22000, bytes.data(), 4096));
    // The mapping works again when the file grows back.
    CHECK(ftruncate(fd, 3 * 4096) == 0);
    for (uint64_t budget : {0u, 20u})
        for (size_t i = 0; i < std::size(code); i += 2) CHECK(run(i, budget) == ExitReason::SupervisorCall);
    CHECK(cpu.write(0x20000, bytes.data(), bytes.size()));
    std::fclose(file);
}

// DC ZVA zeroes the 64-byte block around its address, and DCZID_EL0 says so.
static void test_zero_block() {
    CPU cpu;
    const uint32_t code[] = {
        0xd53b00e0,         // mrs x0, dczid_el0
        0xd50b7421,         // dc zva, x1
        0xd2800021, svc(),  // mov x1, #1
        0xd50b743f, svc(),  // dc zva, xzr
    };
    CHECK(cpu.map(0x10000, 4096) && cpu.map(0x20000, 4096));
    CHECK(cpu.write(0x10000, code, sizeof(code)));
    CHECK(cpu.protect(0x10000, 4096, ReadExec));
    for (uint64_t budget : {0u, 20u}) {  // JIT, interpreter
        std::vector<uint8_t> bytes(256, 0xff);
        CHECK(cpu.write(0x20000, bytes.data(), bytes.size()));
        cpu.set_pc(0x10000);
        cpu.set_x(1, 0x2007f);
        CHECK(cpu.run(budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_x(0) == 4 && cpu.get_x(1) == 1);
        CHECK(cpu.read(0x20000, bytes.data(), bytes.size()));
        for (size_t i = 0; i < bytes.size(); ++i) CHECK(bytes[i] == (i / 64 == 1 ? 0 : 0xff));
        CHECK(cpu.protect(0x20000, 4096, Read));
        cpu.set_pc(0x10004);
        cpu.set_x(1, 0x20085);
        CHECK(cpu.run(budget) == ExitReason::MemoryFault);
        CHECK(cpu.fault_address() == 0x20080 && cpu.get_pc() == 0x10004);
        CHECK(cpu.protect(0x20000, 4096, ReadWrite));
        cpu.set_pc(0x10010);
        CHECK(cpu.run(budget) == ExitReason::MemoryFault && cpu.fault_address() == 0);
    }
}

static void test_system_instructions() {
    CPU cpu;
    CHECK(cpu.map(0x10000, 4096) && cpu.map(0x20000, 4096));
    auto run = [&](const std::vector<uint32_t>& code, uint64_t budget) {
        CHECK(cpu.protect(0x10000, 4096, ReadWrite));
        CHECK(cpu.write(0x10000, code.data(), code.size() * 4));
        CHECK(cpu.protect(0x10000, 4096, ReadExec));
        cpu.set_pc(0x10000);
        return cpu.run(budget);
    };
    auto monotonic = [] {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
    };
    for (uint64_t budget : {0u, 20u}) {  // JIT, interpreter
        // mrs x0, cntvct_el0; mrs x1, cntvctss_el0; mrs x2, cntfrq_el0
        const uint64_t before = monotonic();
        CHECK(run({0xd53be040, 0xd53be0c1, 0xd53be002, svc()}, budget) == ExitReason::SupervisorCall);
        CHECK(before <= cpu.get_x(0) && cpu.get_x(0) <= cpu.get_x(1) && cpu.get_x(1) <= monotonic());
        CHECK(cpu.get_x(2) == 1000000000);
        for (uint32_t flags = 0; flags < 16; ++flags) {
            const bool z = flags & 4, c = flags & 2, v = flags & 1;
            cpu.set_x(1, uint64_t(flags) << 28);
            // msr nzcv, x1; cfinv | axflag | xaflag; mrs xN, nzcv
            CHECK(run({0xd51b4201, 0xd500401f, 0xd53b4202, 0xd51b4201, 0xd500405f, 0xd53b4203,
                       0xd51b4201, 0xd500403f, 0xd53b4204, svc()}, budget) == ExitReason::SupervisorCall);
            CHECK(cpu.get_x(2) >> 28 == (flags ^ 2));
            CHECK(cpu.get_x(3) >> 28 == ((z || v) * 4u + (c && !v) * 2u));
            CHECK(cpu.get_x(4) >> 28 == ((!c && !z) * 8u + (z && c) * 4u + (c || z) * 2u + (!c && z) * 1u));
        }
        // cmp x1, x1; cfinv; cset x5, cs; cmp x1, x1; cset x6, cs
        CHECK(run({0xeb01003f, 0xd500401f, 0x9a9f37e5, 0xeb01003f, 0x9a9f37e6, svc()}, budget) ==
              ExitReason::SupervisorCall);
        CHECK(cpu.get_x(5) == 0 && cpu.get_x(6) == 1);
        // Loops whose first instruction reads the flags of the previous pass (N and V before the first one):
        // 0: mrs x2, nzcv; add x3, x3, x2, lsr #28; subs x0, x0, #1; b.ne 0b
        const uint64_t loop_budget = budget * 100;
        cpu.set_x(0, 50);
        cpu.set_x(3, 0);
        cpu.set_nzcv(0x90000000);
        CHECK(run({0xd53b4202, 0x8b427063, 0xf1000400, 0x54ffffa1, svc()}, loop_budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_x(3) == 9 + 49 * 2);
        // 0: axflag | xaflag | cfinv; adc x3, x3, xzr; subs x0, x0, #1; b.ne 0b
        const uint32_t flag_ops[] = {0xd500405f, 0xd500403f, 0xd500401f};
        const uint64_t carries[] = {49, 49, 1};
        for (int i = 0; i < 3; ++i) {
            cpu.set_x(0, 50);
            cpu.set_x(3, 0);
            cpu.set_nzcv(0x90000000);
            CHECK(run({flag_ops[i], 0x9a1f0063, 0xf1000400, 0x54ffffa1, svc()}, loop_budget) ==
                  ExitReason::SupervisorCall);
            CHECK(cpu.get_x(3) == carries[i]);
        }
        // msr dit, #1; mrs x1, dit; msr dit, xzr; mrs x2, dit
        CHECK(run({0xd503415f, 0xd53b42a1, 0xd51b42bf, 0xd53b42a2, svc()}, budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_x(1) == 1 << 24 && cpu.get_x(2) == 0);
        // stllr x1, [x2]; ldlar x3, [x2]
        cpu.set_x(1, 0x1122334455667788);
        cpu.set_x(2, 0x20000);
        CHECK(run({0xc89f7c41, 0xc8df7c43, svc()}, budget) == ExitReason::SupervisorCall);
        CHECK(cpu.get_x(3) == 0x1122334455667788);
        const uint32_t undefined[] = {
            0xd53be020,  // mrs x0, cntpct_el0
            0xd51bd060,  // msr tpidrro_el0, x0
            0xd51be040,  // msr cntvct_el0, x0
            0xd518c000,  // msr vbar_el1, x0
            0xd508871f,  // tlbi vmalle1
            0xd50b7460,  // dc gva, x0
            0xdac10020,  // pacia x0, x1
        };
        for (uint32_t inst : undefined) {
            CHECK(run({inst, svc()}, budget) == ExitReason::IllegalInstruction);
            CHECK(cpu.get_pc() == 0x10000);
        }
    }
}

static void test_rounding_modes() {
    CPU cpu;
    const uint32_t code[] = {
        0xd51b4400,           // msr fpcr, x0
        0x1e611802,           // fdiv d2, d0, d1
        0x1e6118c3,           // fdiv d3, d6, d1
        0x1e603804,           // fsub d4, d0, d0
        0x9e6000a6,           // fcvtns x6, d5
        0x1e6440a7,           // frintn d7, d5
        0x1e63c14b,           // fcvt h11, d10
        0x1e6e09ac,           // fmul d12, d13, d14
        0x1e702a0f,           // fadd d15, d16, d16
        0x1e605a11,           // fmin d17, d16, d0
        0x4ee0f612,           // fmin v18.2d, v16.2d, v0.2d
        svc(),
        0x1e611808,           // fdiv d8, d0, d1
        bl_rel(12),           // the callee changes the mode for its caller, as fesetround does
        0x1e611809, svc(),    // fdiv d9, d0, d1
        0xd51b4401, 0xd65f03c0,  // msr fpcr, x1; ret
    };
    CHECK(cpu.map(0x10000, 4096));
    CHECK(cpu.write(0x10000, code, sizeof(code)));
    CHECK(cpu.protect(0x10000, 4096, ReadExec));
    // By FPCR.RMode: nearest, +infinity, -infinity, zero. The values are QEMU's.
    const uint64_t third[] = {0x3fd5555555555555, 0x3fd5555555555556, 0x3fd5555555555555, 0x3fd5555555555555};
    const uint64_t minus_third[] = {0xbfd5555555555555, 0xbfd5555555555555, 0xbfd5555555555556, 0xbfd5555555555555};
    const uint64_t half[] = {0x3c00, 0x3c01, 0x3c00, 0x3c00};
    const int caller_modes[] = {FE_TONEAREST, FE_UPWARD};
    for (uint64_t budget : {0u, 40u}) {  // JIT, interpreter
        for (unsigned setting = 0; setting < 8; ++setting) {
            const unsigned mode = setting & 3, next = (mode + 1) & 3;
            const bool flush = setting & 4;
            CpuState state{};
            state.pc = 0x10000;
            state.x[0] = uint64_t(setting) << 22;
            state.x[1] = uint64_t(next) << 22;
            state.v[0][0] = 0x3ff0000000000000;   // 1.0
            state.v[1][0] = 0x4008000000000000;   // 3.0
            state.v[5][0] = 0x4004000000000000;   // 2.5
            state.v[6][0] = 0xbff0000000000000;   // -1.0
            state.v[10][0] = 0x3ff0000100000000;  // 1 + 2^-20
            state.v[13][0] = 0x0010000000000000;  // the smallest normal
            state.v[14][0] = 0x3fe0000000000000;  // 0.5
            state.v[16][0] = 1;                   // the smallest subnormal
            cpu.set_state(state);
            // The calling program's own mode has no effect on the guest and is there afterwards.
            const int caller = caller_modes[setting & 1];
            std::fesetround(caller);
            const ExitReason first = cpu.run(budget);
            const int caller_after = std::fegetround();
            cpu.get_state(state);
            const ExitReason second = cpu.run(budget);
            std::fesetround(FE_TONEAREST);
            CHECK(first == ExitReason::SupervisorCall && second == ExitReason::SupervisorCall);
            CHECK(caller_after == caller);
            CHECK(state.v[2][0] == third[mode] && state.v[3][0] == minus_third[mode]);
            CHECK(state.v[4][0] == (mode == 2 ? 0x8000000000000000 : 0));
            CHECK(state.x[6] == 2 && state.v[7][0] == 0x4000000000000000);
            CHECK(state.v[11][0] == half[mode]);
            CHECK(state.v[12][0] == (flush ? 0 : 0x0008000000000000));
            CHECK(state.v[15][0] == (flush ? 0 : 2));
            CHECK(state.v[17][0] == (flush ? 0 : 1) && state.v[18][0] == (flush ? 0 : 1));
            cpu.get_state(state);
            CHECK(state.v[8][0] == third[mode] && state.v[9][0] == third[next]);
        }
    }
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
// leaves on its own: the cycle's only way back to the dispatcher is its backward
// edge (a self-loop back edge, a chained fall-through or taken slot), and a loop
// inside a BL callee also has generated frames to unwind. The loops:
static constexpr uint64_t kStopLoops[] = {0x10000, 0x10010, 0x10020, 0x10040};
static void map_stop_loops(CPU& cpu) {
    const uint32_t cbz_x2_self = 0xB4000002u;    // cbz x2, . (x2 stays 0)
    const uint32_t cbz_x2_back20 = 0xB4FFFF62u;  // cbz x2, .-0x14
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
}

static void test_stop_from_thread() {
    struct Case { const char* name; uint64_t entry; } cases[] = {
        {"unconditional loop", kStopLoops[0]}, {"cbz to itself", kStopLoops[1]}, {"loop in a BL callee", kStopLoops[2]},
        {"jump, then backward cbz", kStopLoops[3]}};
    CPU cpu;
    map_stop_loops(cpu);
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

// Many stops at random moments of a run, from its first instruction on, so that they meet every step of the dispatcher's own
// request handling.
static void test_stop_races() {
    constexpr uint64_t kStops = 20000;
    const uint32_t stub[] = {0xF9000083, 0xD61F00A0};  // str x3, [x4] (the guest runs from here on); br x5
    CPU cpu;
    map_stop_loops(cpu);
    CHECK(cpu.map(0x20000, 0x2000, ReadWrite));
    CHECK(cpu.write(0x20000, stub, sizeof(stub)));
    CHECK(cpu.protect(0x20000, 0x1000, ReadExec));
    auto* const running = static_cast<std::atomic<uint64_t>*>(cpu.host_write_ptr(0x21000, 8));
    CHECK(running);
    if (!running) return;
    std::atomic<uint64_t> stopped{0};
    std::thread stopper([&] {
        uint32_t random = 1;
        for (uint64_t run = 1; run <= kStops; ++run) {
            while (running->load(std::memory_order_acquire) != run) std::this_thread::yield();
            random = random * 1664525 + 1013904223;
            for (uint32_t n = (random >> 16) % (run % 2 ? 64 : 8192); n; --n) std::atomic_signal_fence(std::memory_order_seq_cst);
            cpu.stop();
            for (int i = 0; i < 5000 && stopped.load() < run; ++i) {
                if (i < 1000) std::this_thread::yield();
                else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (stopped.load() < run) {
                std::fprintf(stderr, "FAIL: run() did not return after stop() number %llu\n", (unsigned long long)run);
                std::_Exit(1);
            }
        }
    });
    // Protecting the poll page waits behind other changes of the address space, which makes the gaps that a stop can fall into wider.
    std::thread mapper([&] {
        while (stopped.load() < kStops) {
            constexpr size_t kBytes = 256 << 10;
            void* p = ::mmap(nullptr, kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
            if (p != MAP_FAILED) ::munmap(p, kBytes);
            std::this_thread::sleep_for(std::chrono::microseconds(20));  // or the others hardly get a turn
        }
    });
    for (uint64_t run = 1; run <= kStops; ++run) {
        cpu.reset();
        cpu.set_x(3, run);
        cpu.set_x(4, 0x21000);
        cpu.set_x(5, kStopLoops[run % 4]);
        cpu.set_pc(0x20000);
        const ExitReason r = cpu.run();
        stopped = run;
        if (r != ExitReason::Stopped) { CHECK(r == ExitReason::Stopped); break; }
    }
    if (stopped.load() < kStops) std::_Exit(1);  // the threads still wait
    stopper.join();
    mapper.join();
}

// A loop whose first instruction the interpreter steps. A stop that lands in the step leaves the block there, and the registers the
// loop keeps in host registers must be as the pass before left them.
static void test_stop_in_interpreted_loop() {
    constexpr uint64_t kPasses = 20000;
    const uint32_t code[] = {
        0x4F7F0420, subs_x_imm(1, 1, 1),  // sshr v0.2d, v1.2d, #1, which has no native form; subs x1, x1, #1
        0x4F7F0420, add_x_imm(2, 2, 1),   // the same (writes x1 back, so only x2 can be behind); add x2, x2, #1
        bne_rel(-16), svc()
    };
    CPU cpu;
    CHECK(cpu.map(0x10000, 4096, ReadWriteExec));
    CHECK(cpu.write(0x10000, code, sizeof(code)));
    auto second = cpu.create_vcpu();  // both layouts of the loop: alone, and beside another CPU
    CHECK(second != nullptr);
    if (!second) return;
    std::atomic<bool> done{false};
    std::thread stopper([&] {
        while (!done.load()) {
            cpu.stop();
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });
    uint64_t wrong = 0;
    for (int run = 0; run < 100; ++run) {
        cpu.reset();
        cpu.set_pc(0x10000);
        cpu.set_x(1, kPasses);
        ExitReason r;
        while ((r = cpu.run()) == ExitReason::Stopped) {}
        CHECK(r == ExitReason::SupervisorCall);
        if (cpu.get_x(1) != 0 || cpu.get_x(2) != kPasses) ++wrong;
    }
    done = true;
    stopper.join();
    if (wrong) std::fprintf(stderr, "FAIL: %llu of 100 runs lost a pass\n", (unsigned long long)wrong);
    CHECK(wrong == 0);
}

// The same stop between two writes of one register. What follows the step reads the first write, so the block may not leave it out
// although the second overwrites it.
static void test_stop_between_two_writes() {
    constexpr uint64_t kPasses = 20000;
    const uint32_t code[] = {
        add_x_imm(3, 1, 0), 0x4F7F0420,   // mov x3, x1 (as add); sshr v0.2d, v1.2d, #1
        0x8B030084, movz_x(3, 0),         // add x4, x4, x3; mov x3, #0
        subs_x_imm(1, 1, 1), bne_rel(-20), svc()
    };
    CPU cpu;
    CHECK(cpu.map(0x10000, 4096, ReadWriteExec));
    CHECK(cpu.write(0x10000, code, sizeof(code)));
    std::atomic<bool> done{false};
    std::thread stopper([&] {
        while (!done.load()) {
            cpu.stop();
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });
    uint64_t wrong = 0;
    for (int run = 0; run < 100; ++run) {
        cpu.reset();
        cpu.set_pc(0x10000);
        cpu.set_x(1, kPasses);
        ExitReason r;
        while ((r = cpu.run()) == ExitReason::Stopped) {}
        CHECK(r == ExitReason::SupervisorCall);
        if (cpu.get_x(4) != kPasses * (kPasses + 1) / 2) ++wrong;
    }
    done = true;
    stopper.join();
    if (wrong) std::fprintf(stderr, "FAIL: %llu of 100 runs read an old value\n", (unsigned long long)wrong);
    CHECK(wrong == 0);
}

// The page itself: a request protects an attached page and leaves a detached one alone, also one it was about to protect. By then
// the memory belongs to something else.
static void test_poll_page() {
    using arm64emu::PollPage;
    int fds[2];
    CHECK(::pipe(fds) == 0);
    void* const memory = ::mmap(nullptr, PollPage::kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED);
    auto* const page = static_cast<uint8_t*>(memory);
    const auto readable = [&] {  // the kernel reads it, so a protected page is an error here and not a fault
        char byte;
        return ::write(fds[1], page, 1) == 1 && ::read(fds[0], &byte, 1) == 1;
    };
    {
        PollPage poll;
        CHECK(poll.attach(page));
        CHECK(readable() && !poll.armed());
        PollPage::arm_all();
        CHECK(!readable() && poll.armed());
        poll.disarm();
        CHECK(readable() && !poll.armed());
        poll.hold();
        CHECK(!readable());
    }
    std::atomic<bool> done{false};
    std::vector<std::thread> requests;
    for (int i = 0; i < 3; ++i) requests.emplace_back([&] { while (!done.load()) PollPage::arm_all(); });
    int touched = 0;
    for (int i = 0; i < 20000; ++i) {
        {
            PollPage poll;
            CHECK(poll.attach(page));
        }
        CHECK(::mprotect(page, PollPage::kBytes, PROT_READ | PROT_WRITE) == 0);
        for (int look = 0; look < 3; ++look) touched += !readable();
    }
    done = true;
    for (auto& t : requests) t.join();
    CHECK(touched == 0);
    ::munmap(memory, PollPage::kBytes);
    ::close(fds[0]);
    ::close(fds[1]);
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
    CHECK(std::strcmp(frost_cpu_version(), FROST_VERSION_STRING) == 0);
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
    CHECK(frost_cpu_before_fork(c));
    const pid_t pid = fork();
    if (pid == 0) {
        frost_cpu_after_fork_child(c);
        frost_cpu_free(c);
        _exit(0);
    }
    frost_cpu_after_fork_parent(c);
    int status = -1;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    frost_cpu* peer = frost_cpu_create_vcpu(c);
    CHECK(peer != nullptr && frost_cpu_host_read_ptr(peer, 0x10000, 4));
    CHECK(!frost_cpu_host_write_ptr(peer, 0x10000, 4));
    frost_cpu_free(c);
    if (peer) {
        frost_cpu_set_pc(peer, 0x10000);
        CHECK(frost_cpu_run(peer) == FROST_EXIT_SUPERVISOR_CALL);
        CHECK(frost_cpu_trap_immediate(peer) == 0x9876);
        frost_cpu_free(peer);
    }
}

// Every listed feature has an instruction that both engines run.
static void test_features() {
    static constexpr struct { uint64_t feature; uint32_t word; } kCases[] = {
        {FROST_FEAT_LSE, 0xf8210002},      // ldadd x1, x2, [x0]
        {FROST_FEAT_CRC32, 0x9ac34c41},    // crc32x w1, w2, x3
        {FROST_FEAT_AES, 0x4e284820},      // aese v0.16b, v1.16b
        {FROST_FEAT_PMULL, 0x0ee2e020},    // pmull v0.1q, v1.1d, v2.1d
        {FROST_FEAT_SHA1, 0x5e280820},     // sha1h s0, s1
        {FROST_FEAT_SHA256, 0x5e024020},   // sha256h q0, q1, v2.4s
        {FROST_FEAT_SHA512, 0xce628020},   // sha512h q0, q1, v2.2d
        {FROST_FEAT_SHA3, 0xce020c20},     // eor3 v0.16b, v1.16b, v2.16b, v3.16b
        {FROST_FEAT_RDM, 0x6e828420},      // sqrdmlah v0.4s, v1.4s, v2.4s
        {FROST_FEAT_DOTPROD, 0x6e829420},  // udot v0.4s, v1.16b, v2.16b
        {FROST_FEAT_FP16, 0x4e421420},     // fadd v0.8h, v1.8h, v2.8h
        {FROST_FEAT_FHM, 0x4e22ec20},      // fmlal v0.4s, v1.4h, v2.4h
        {FROST_FEAT_FCMA, 0x6e82cc20},     // fcmla v0.4s, v1.4s, v2.4s, #90
        {FROST_FEAT_JSCVT, 0x1e7e0001},    // fjcvtzs w1, d0
        {FROST_FEAT_LRCPC, 0xf8bfc001},    // ldapr x1, [x0]
        {FROST_FEAT_LRCPC2, 0xd9408001},   // ldapur x1, [x0, #8]
        {FROST_FEAT_FLAGM, 0xba01842f},    // rmif x1, #3, #15
        {FROST_FEAT_FLAGM2, 0xd500405f},   // axflag
        {FROST_FEAT_FRINTTS, 0x1e684020},  // frint32z d0, d1
    };
    CPU cpu;
    CHECK(cpu.map(0x10000, 4096) && cpu.map(0x20000, 4096));
    uint64_t covered = 0;
    uint64_t pc = 0x10000;
    for (const auto& c : kCases) {
        covered |= c.feature;
        const uint32_t code[] = {c.word, svc()};
        CHECK(cpu.write(pc, code, sizeof(code)));
        pc += sizeof(code);
    }
    CHECK(covered == frost_cpu_features());
    CHECK(cpu.protect(0x10000, 4096, ReadExec));
    pc = 0x10000;
    for (const auto& c : kCases) {
        for (const bool interpreted : {false, true}) {
            cpu.set_pc(pc);
            cpu.set_x(0, 0x20000);
            const ExitReason reason = interpreted ? cpu.run(2) : cpu.run();
            if (reason != ExitReason::SupervisorCall) {
                std::fprintf(stderr, "FAIL feature word %08x, %s\n", c.word, interpreted ? "interpreter" : "JIT");
                ++failures;
            }
        }
        pc += 8;
    }
}

// A fork while siblings run and translate. The child goes on with the inherited code, translates new code, and has
// siblings of its own.
static void test_fork() {
    CPU cpu;
    map_stop_loops(cpu);
    CHECK(cpu.map(0x20000, 4096));
    const int fd = memfd_create("frost-fork", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, 4096) == 0 && cpu.map_shared(0x30000, 4096, fd));
    close(fd);
    std::vector<std::unique_ptr<CPU>> loops;
    for (int i = 0; i < 2; ++i) loops.push_back(cpu.create_vcpu());
    std::atomic<bool> done{false};
    std::atomic<int> running{static_cast<int>(loops.size())};
    std::vector<std::thread> threads;
    for (auto& loop : loops)
        threads.emplace_back([&cpu = *loop, &done, &running] {
            while (!done.load(std::memory_order_acquire)) { cpu.set_pc(0x10040); cpu.run(); }
            --running;
        });
    threads.emplace_back([&] {  // takes the translator's locks and has the loops translated again and again
        while (!done.load(std::memory_order_acquire)) {
            loops[0]->invalidate(0x10000, 4096);
            std::this_thread::yield();
        }
    });
    auto child = [&] {
        loops.clear();  // their threads are gone
        const uint32_t code[] = {add_x_imm(0, 0, 1), svc(7)};
        if (!cpu.write(0x20000, code, sizeof(code)) || !cpu.protect(0x20000, 4096, ReadExec)) return 1;
        cpu.set_pc(0x20000);
        cpu.set_x(0, 41);
        if (cpu.run() != ExitReason::SupervisorCall || cpu.get_x(0) != 42) return 2;
        const uint64_t mark = 0x1234;
        if (!cpu.write(0x30000, &mark, sizeof(mark))) return 3;
        auto sibling = cpu.create_vcpu();
        if (!sibling) return 4;
        sibling->set_pc(0x10040);
        std::atomic<bool> stopped{false};
        std::thread runner([&] { sibling->run(); stopped = true; });
        while (!stopped) { sibling->stop(); std::this_thread::yield(); }
        runner.join();
        return sibling->exit_reason() == ExitReason::Stopped ? 0 : 5;
    };
    for (int i = 0; i < 25 && !failures; ++i) {
        CHECK(cpu.before_fork());
        const pid_t pid = fork();
        if (pid == 0) {
            alarm(20);  // a lock nobody will release ends the child here
            cpu.after_fork_child();
            _exit(child());
        }
        cpu.after_fork_parent();
        int status = -1;
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        if (status) { std::fprintf(stderr, "FAIL fork child %d: status %#x\n", i, status); ++failures; }
        uint64_t word = 0;
        CHECK(cpu.read(0x20000, &word, sizeof(word)) && word == 0);  // the child's own copy
        CHECK(cpu.read(0x30000, &word, sizeof(word)) && word == 0x1234);
    }
    done.store(true, std::memory_order_release);
    while (running.load()) { for (auto& loop : loops) loop->stop(); std::this_thread::yield(); }
    for (auto& thread : threads) thread.join();
}

// The loop scans and the block splitter ask the translator which instructions the interpreter steps.
static void test_interpreter_fallback() {
    using namespace arm64emu;
    auto steps = [](uint32_t word) {
        DecodedInst d;
        CHECK(decode(d, word));
        const uint16_t next = g_alloc.next;
        const bool interpreted = jit_analysis::instr_will_call_interp(d);
        CHECK(g_alloc.next == next);  // the block being translated keeps its numbers
        return interpreted;
    };
    CHECK(!steps(0x7EA1D402));  // fabd s2, s0, s1
    CHECK(!steps(0x7EE1D402));  // fabd d2, d0, d1
    CHECK(!steps(0x5EA1B800));  // fcvtzs s0, s0
    CHECK(!steps(0x1E212800));  // fadd s0, s0, s1
    CHECK(!steps(0x0F1C9400));  // sqshrn v0.4h, v0.4s, #4
    CHECK(steps(0x0F3C9400));   // sqshrn v0.2s, v0.2d, #4
    CHECK(!steps(0xC87F0440));  // ldxp x0, x1, [x2]
    CHECK(!steps(0x882A0480));  // stxp w10, w0, w1, [x4]
    CHECK(steps(0x48207C82));   // casp x0, x1, x2, x3, [x4]
}

// Guest threads count a block's entries without a lock. One that read the count just before it ran out writes a small number over the 0,
// and the block must get its second translation all the same. The linker sends quick start's call here (--wrap in frostjit.mk).
static bool late_count = false;
static int spent_counts = 0, promoted_blocks = 0;
namespace arm64emu {
extern "C" void __real_jit_carry_promote(FrostJIT* jit, int32_t* budget, uint64_t pc);
extern "C" void __wrap_jit_carry_promote(FrostJIT* jit, int32_t* budget, uint64_t pc);
extern "C" void __wrap_jit_carry_promote(FrostJIT* jit, int32_t* budget, uint64_t pc) {
    if (!late_count) return __real_jit_carry_promote(jit, budget, pc);
    ++spent_counts;
    *budget = 4;
    const uint64_t before = jit->carry_promotions;
    __real_jit_carry_promote(jit, budget, pc);
    promoted_blocks += static_cast<int>(jit->carry_promotions - before);
}
}  // namespace arm64emu

static void test_late_count_still_promotes() {
    CPU cpu;
    const uint32_t code[] = {add_x_imm(0, 0, 1), subs_x_imm(1, 1, 1), bne_rel(-8), hlt()};
    CHECK(cpu.map(0x10000, 0x1000, ReadWrite) && cpu.write(0x10000, code, sizeof(code)) && cpu.protect(0x10000, 0x1000, ReadExec));
    CpuState state{};
    state.pc = 0x10000;
    state.x[1] = 10000;
    cpu.set_state(state);
    late_count = true;
    cpu.run();
    late_count = false;
    cpu.get_state(state);
    CHECK(state.x[0] == 10000);
    CHECK(promoted_blocks == spent_counts);
    // Without quick start, and that needs chain skipping, no call comes this way.
    CHECK(spent_counts > 0 || std::getenv("BIFROST_QUICK_START") || std::getenv("BIFROST_NO_CHAIN_SKIP"));
}

int main() {
    test_memory();
    test_guest_abi();
    test_jit_and_events();
    test_stop_from_thread();
    test_stop_races();
    test_stop_in_interpreted_loop();
    test_stop_between_two_writes();
    test_poll_page();
    test_state();
    test_shared_vcpus();
    test_host_mapping();
    test_partial_last_page();
    test_truncated_file();
    test_zero_block();
    test_system_instructions();
    test_rounding_modes();
    test_late_count_still_promotes();
    test_interpreter_fallback();
    test_features();
    test_fork();
    test_c_api();
    if (failures) {
        std::fprintf(stderr, "frost_cpu_api: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("frost_cpu_api: PASS\n");
    return 0;
}
