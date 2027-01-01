// frostinst.cpp — prints the x86-64 code that FrostJIT makes of short pieces of ARM64 code, and which of it runs, for
// Scripts/Testing/frostinst.py.
//
//     frostinst [app] [time]     "app": as in an Android app, with threads, tagged addresses and no checks before plain accesses
//
// stdin has one piece a line: its instruction words in hex, then what it starts with, as "x2=40" or "610008=610200" (a 64-bit word of
// memory). For each one this prints "piece N", then "block PC BYTES" for every block that was translated inside the piece, in the order
// they were made, then "ran BLOCK:OFFSET ..." with every instruction of those blocks that ran, in order.
//
// Every piece has a CPU of its own at the same guest address, so neither its place in the list nor its neighbours show in its code. It
// runs once, which translates it and links its blocks, and then again with the processor's trap flag set, which raises SIGTRAP after
// each instruction. The blocks come from the map for perf (BIFROST_PERF_MAP), whose addresses are this process's own memory; the other
// BIFROST_* switches choose the tier.
//
// With "time" every piece has "runs=N" too. A loop of ARM64 code around it sets x0 to x15 and runs it N times, and this prints
// "time NS HASH": the best time of a run of the piece in nanoseconds, and a hash of the registers at the end.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/FrostCPU.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <ucontext.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
constexpr uint64_t kCode = 0x400000, kGlobals = 0x405000, kDriver = 0x410000, kStop = 0x500000, kData = 0x600000, kDataSize = 0x40000;
constexpr uint32_t kHalt = 0xd4400000, kIsb = 0xd5033fdf;
bool app = false;

struct Block { uint64_t pc, start, size; };
struct Piece {
    std::vector<uint32_t> words;
    std::vector<std::pair<unsigned, uint64_t>> registers;
    std::vector<std::pair<uint64_t, uint64_t>> memory;
    uint64_t runs = 0;
};

// What the trap handler reads and writes: the piece's blocks and the instructions of them that ran.
constexpr size_t kMostSteps = 4096;
std::vector<Block> blocks;
uint64_t ran[kMostSteps];
size_t steps;

void on_step(int, siginfo_t*, void* context) {
    auto& registers = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    const uint64_t at = static_cast<uint64_t>(registers[REG_RIP]);
    for (const Block& block : blocks)
        if (at - block.start < block.size) {
            if (steps < kMostSteps) ran[steps++] = at;
            else registers[REG_EFL] &= ~0x100ll;  // a loop without end: the check for it is in run_piece
            return;
        }
}
void trap_flag(bool on) {
    asm volatile("lea -128(%%rsp), %%rsp\n pushfq\n andq $~0x100, (%%rsp)\n orq %0, (%%rsp)\n popfq\n lea 128(%%rsp), %%rsp"
                 : : "r"(on ? 0x100ull : 0ull) : "cc", "memory");
}

uint32_t branch(uint64_t from, uint64_t to) { return 0x14000000u | (static_cast<uint32_t>((to - from) / 4) & 0x3ffffffu); }

// The blocks inside the piece that the JIT has written to the map since the last call.
bool find_blocks(uint64_t end) {
    static std::FILE* map = nullptr;
    if (!map) {
        const std::string path = "/tmp/perf-" + std::to_string(getpid()) + ".map";
        map = std::fopen(path.c_str(), "r");
        unlink(path.c_str());
    }
    if (!map) return false;
    std::clearerr(map);  // it was read to its end before
    unsigned long long start, size, pc;
    while (std::fscanf(map, "%llx %llx aarch64:%llx%*[^\n]", &start, &size, &pc) == 3)
        if (pc >= kCode && pc < end) blocks.push_back({pc, start, size});
    return true;
}

// x0 to x15 point into the data, x16 to x28 are small numbers, and the link register leads to the end.
bool start(frost::CPU& cpu, const Piece& piece) {
    frost::CpuState state{};
    for (unsigned r = 0; r < 16; ++r) state.x[r] = kData + 0x10000 + r * 0x100;
    for (unsigned r = 16; r < 29; ++r) state.x[r] = r - 15;
    state.x[29] = state.sp = kData + 0x20000;
    state.x[30] = kStop;
    for (auto& v : state.v) v[0] = v[1] = 0x3f8000003f800000;  // 1.0f in every lane
    state.pc = kCode;
    state.tpidr_el0 = kData;
    for (const auto& [number, value] : piece.registers) state.x[number] = value;
    cpu.set_state(state);
    static const std::vector<uint8_t> zeros(kDataSize);
    bool ok = cpu.write(kData, zeros.data(), zeros.size());
    for (const auto& [address, value] : piece.memory) ok = ok && cpu.write(address, &value, sizeof value);
    return ok;
}

// Puts the piece in memory, with what follows it: a way to `next`.
bool load(frost::CPU& cpu, const Piece& piece, uint64_t next) {
    std::vector<uint32_t> code = piece.words;
    code.push_back(kIsb);  // every tier ends a block here, so none goes on into what follows
    code.push_back(branch(kCode + code.size() * 4, next));
    return cpu.map(kCode, 0x1000) && cpu.map(kGlobals, 0x1000) && cpu.map(kStop, 0x1000) && cpu.map(kData, kDataSize) &&
           cpu.write(kCode, code.data(), code.size() * 4) && cpu.write(kStop, &kHalt, 4) &&
           cpu.protect(kCode, 0x1000, frost::ReadExec) && cpu.protect(kStop, 0x1000, frost::ReadExec);
}

// The loop around a timed piece: x27 counts, and x28 points at the values of x0 to x15, in the data's last page.
const char* time_piece(const Piece& piece) {
    constexpr uint64_t kValues = kData + kDataSize - 0x1000;
    frost::CPU cpu;
    std::vector<uint32_t> driver;
    for (uint32_t r = 0; r < 16; r += 2) driver.push_back(0xa9400000u | r << 15 | (r + 1) << 10 | 28 << 5 | r);  // ldp xR, xR+1, [x28, #8*R]
    driver.push_back(branch(kDriver + driver.size() * 4, kCode));
    const uint64_t back = kDriver + driver.size() * 4;
    driver.push_back(0xf100077bu);                                                                     // subs x27, x27, #1
    driver.push_back(0x54000001u | (static_cast<uint32_t>(-static_cast<int32_t>(driver.size())) & 0x7ffffu) << 5);  // b.ne kDriver
    driver.push_back(branch(kDriver + driver.size() * 4, kStop));
    if (!load(cpu, piece, back) || !cpu.map(kDriver, 0x1000) || !cpu.write(kDriver, driver.data(), driver.size() * 4) ||
        !cpu.protect(kDriver, 0x1000, frost::ReadExec)) return "no memory for it";
    const auto sibling = app ? cpu.create_vcpu() : nullptr;
    double best = 1e18;
    uint64_t hash = 0;
    for (int sample = 0; sample < 6; ++sample) {  // the first one translates it
        if (!start(cpu, piece)) return "wrong start values";
        frost::CpuState state;
        cpu.get_state(state);
        if (!cpu.write(kValues, state.x, 16 * 8)) return "no memory for it";
        state.x[27] = piece.runs;
        state.x[28] = kValues;
        state.x[30] = back;
        state.pc = kDriver;
        cpu.set_state(state);
        const auto before = std::chrono::steady_clock::now();
        cpu.run();
        const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - before;
        cpu.get_state(state);
        if (state.x[27]) return "it did not run to its end";
        if (sample) best = std::min(best, took.count() / static_cast<double>(piece.runs));
        hash = 0;
        for (const uint64_t x : state.x) hash = (hash ^ x) * 0x100000001b3;
        for (const auto& v : state.v) hash = ((hash ^ v[0]) * 0x100000001b3 ^ v[1]) * 0x100000001b3;
    }
    std::printf("time %.4f %llx\n", best, static_cast<unsigned long long>(hash));
    return nullptr;
}

const char* run_piece(const Piece& piece) {
    frost::CPU cpu;
    const uint64_t end = kCode + piece.words.size() * 4;
    if (!load(cpu, piece, kStop)) return "no memory for it";
    const auto sibling = app ? cpu.create_vcpu() : nullptr;  // from here on the JIT expects threads
    if (!start(cpu, piece)) return "wrong start values";
    cpu.run();
    blocks.clear();
    if (!find_blocks(end)) return "no map (it needs BIFROST_PERF_MAP=1)";
    if (blocks.empty()) return "it was not translated";
    if (!start(cpu, piece)) return "wrong start values";
    steps = 0;
    const size_t translated = blocks.size();
    trap_flag(true);
    cpu.run();
    trap_flag(false);
    if (steps == kMostSteps) return "it runs too long";
    if (!find_blocks(end) || blocks.size() != translated) return "it was translated again";
    for (const Block& block : blocks) {
        std::printf("block %llx ", static_cast<unsigned long long>(block.pc));
        for (uint64_t i = 0; i < block.size; ++i) std::printf("%02x", reinterpret_cast<const uint8_t*>(block.start)[i]);
        std::printf("\n");
    }
    std::printf("ran");
    for (size_t step = 0; step < steps; ++step)
        for (size_t b = 0; b < blocks.size(); ++b)
            if (ran[step] - blocks[b].start < blocks[b].size)
                std::printf(" %zu:%llx", b, static_cast<unsigned long long>(ran[step] - blocks[b].start));
    std::printf("\n");
    return nullptr;
}
}  // namespace

// The linker sends the library's calls of these two functions here (--wrap in frostjit.mk).
namespace arm64emu {
// With threads a ticker interrupts loops every few milliseconds, and one that runs then is translated again. Without it the same
// code runs every time; the loops' checks for it stay.
void wrap_jit_start_preempt_ticker() asm("__wrap__ZN8arm64emu24jit_start_preempt_tickerEv");
void wrap_jit_start_preempt_ticker() {}
// The library makes each JIT here. For "app" the new one gets the settings of Bifrost's shared JIT in an Android app.
FrostJITPtr real_make_standalone_jit(Memory& memory) asm("__real__ZN8arm64emu19make_standalone_jitERNS_6MemoryE");
FrostJITPtr wrap_make_standalone_jit(Memory& memory) asm("__wrap__ZN8arm64emu19make_standalone_jitERNS_6MemoryE");
FrostJITPtr wrap_make_standalone_jit(Memory& memory) {
    if (app) {
        memory.set_late_tag_strip(true);
        memory.set_data_top_byte_ignore(true);
    }
    auto jit = real_make_standalone_jit(memory);
    if (app) jit->set_renewable(true);
    return jit;
}
}  // namespace arm64emu

int main(int argc, char** argv) {
    bool timed = false;
    for (int i = 1; i < argc; ++i) (std::string(argv[i]) == "app" ? app : timed) = true;
    struct sigaction action{};
    action.sa_sigaction = on_step;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGTRAP, &action, nullptr);
    std::string line;
    for (unsigned number = 0; std::getline(std::cin, line); ++number) {
        Piece piece;
        std::istringstream in(line);
        for (std::string part; in >> part;) {
            const size_t equals = part.find('=');
            if (equals == std::string::npos) piece.words.push_back(static_cast<uint32_t>(std::stoul(part, nullptr, 16)));
            else if (const uint64_t value = std::stoull(part.substr(equals + 1), nullptr, 16); part[0] == 'r') piece.runs = value;
            else if (part[0] == 'x')
                piece.registers.emplace_back(std::stoul(part.substr(1, equals - 1)), value);
            else piece.memory.emplace_back(std::stoull(part.substr(0, equals), nullptr, 16), value);
        }
        std::printf("piece %u\n", number);
        if (const char* error = timed ? time_piece(piece) : run_piece(piece)) {
            std::fprintf(stderr, "frostinst: piece %u: %s\n", number, error);
            return 1;
        }
    }
    return 0;
}
