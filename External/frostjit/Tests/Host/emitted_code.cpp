// emitted_code.cpp — prints the x86-64 code that FrostJIT makes of short pieces of ARM64 code, for Scripts/Testing/emitted_code.py.
//
// stdin has one piece a line, its instruction words in hex. For each one it prints "piece N", then a line "PC BYTES" for every block that
// was translated inside the piece, in the order they were made. Every piece runs once, at the same guest address in a CPU of its own, so
// neither its place in the list nor its neighbours show in its code. The blocks come from the map for perf (BIFROST_PERF_MAP), whose
// addresses are this process's own memory; the other BIFROST_* switches choose the tier.
#include "FrostJIT/FrostCPU.hpp"
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
constexpr uint64_t kCode = 0x400000, kStop = 0x500000, kData = 0x600000, kDataSize = 0x40000;
constexpr uint32_t kHalt = 0xd4400000, kIsb = 0xd5033fdf;

// A branch from `from` to the page that stops the CPU.
uint32_t branch_to_stop(uint64_t from) { return 0x14000000u | (static_cast<uint32_t>((kStop - from) / 4) & 0x3ffffffu); }

// The blocks that the JIT has written to the map since the last call.
bool print_blocks(uint64_t end) {
    static std::FILE* map = nullptr;
    if (!map) {
        const std::string path = "/tmp/perf-" + std::to_string(getpid()) + ".map";
        map = std::fopen(path.c_str(), "r");
        unlink(path.c_str());
    }
    if (!map) return false;
    std::clearerr(map);  // it was read to its end before
    unsigned long long start, size, pc;
    while (std::fscanf(map, "%llx %llx aarch64:%llx%*[^\n]", &start, &size, &pc) == 3) {
        if (pc < kCode || pc >= end) continue;
        std::printf("%llx ", pc);
        for (unsigned long long i = 0; i < size; ++i) std::printf("%02x", reinterpret_cast<const uint8_t*>(start)[i]);
        std::printf("\n");
    }
    return true;
}

bool run_piece(const std::vector<uint32_t>& words) {
    frost::CPU cpu;
    const uint64_t end = kCode + words.size() * 4;
    std::vector<uint32_t> code = words;
    code.push_back(kIsb);  // every tier ends a block here, so none goes on into what follows
    code.push_back(branch_to_stop(end + 4));
    if (!cpu.map(kCode, 0x1000) || !cpu.map(kStop, 0x1000) || !cpu.map(kData, kDataSize) ||
        !cpu.write(kCode, code.data(), code.size() * 4) || !cpu.write(kStop, &kHalt, 4) ||
        !cpu.protect(kCode, 0x1000, frost::ReadExec) || !cpu.protect(kStop, 0x1000, frost::ReadExec)) return false;
    // x0 to x15 point into the data, x16 to x28 are small numbers, and the link register leads to the end.
    frost::CpuState state{};
    for (unsigned r = 0; r < 16; ++r) state.x[r] = kData + 0x10000 + r * 0x100;
    for (unsigned r = 16; r < 29; ++r) state.x[r] = r - 15;
    state.x[29] = state.sp = kData + 0x20000;
    state.x[30] = kStop;
    for (auto& v : state.v) v[0] = v[1] = 0x3f8000003f800000;  // 1.0f in every lane
    state.pc = kCode;
    state.tpidr_el0 = kData;
    cpu.set_state(state);
    cpu.run();
    return print_blocks(end);  // while the CPU, and so its code, is there
}
}  // namespace

int main() {
    std::string line;
    for (unsigned piece = 0; std::getline(std::cin, line); ++piece) {
        std::vector<uint32_t> words;
        std::istringstream in(line);
        for (uint32_t word; in >> std::hex >> word;) words.push_back(word);
        std::printf("piece %u\n", piece);
        if (!run_piece(words)) {
            std::fprintf(stderr, "emitted_code: no code for piece %u (it needs BIFROST_PERF_MAP=1)\n", piece);
            return 1;
        }
    }
    return 0;
}
