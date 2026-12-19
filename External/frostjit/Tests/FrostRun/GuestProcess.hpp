// GuestProcess.hpp — frost-run: a static AArch64 Linux program on the public frost::CPU API.
//
// Enough of Linux for the JIT fixtures: a static or static-PIE ELF, the initial stack, threads through
// create_vcpu(), futexes on the guest words' host addresses, anonymous mmap and console output. Anything else
// ends the run with kUnsupportedExit, so a fixture never passes on behaviour the runner made up. Signal handlers
// are recorded but never run: a signal that would reach one ends the run the same way.
#pragma once
#include "FrostJIT/FrostCPU.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace frost_run {

// Exit status when the program needs something frost-run doesn't provide.
constexpr int kUnsupportedExit = 125;
constexpr uint64_t kPageSize = 4096;
// Below the smallest guest window (512 GiB), so the layout works on every host.
constexpr uint64_t kAddressLimit = 1ULL << 39;

inline uint64_t page_down(uint64_t v) { return v & ~(kPageSize - 1); }
inline uint64_t page_up(uint64_t v) { return (v + kPageSize - 1) & ~(kPageSize - 1); }

// Guest ranges the runner has mapped, so mmap can pick a vacant one (the core only maps vacant ranges).
class AddressMap {
public:
    void add(uint64_t lo, uint64_t hi);
    void remove(uint64_t lo, uint64_t hi);
    bool overlaps(uint64_t lo, uint64_t hi) const;
    // Lowest vacant page-aligned range of `size` bytes in [from, kAddressLimit), or 0.
    uint64_t find_free(uint64_t size, uint64_t from) const;

private:
    std::map<uint64_t, uint64_t> ranges_;  // start -> end, disjoint, merged
};

struct Image {
    uint64_t entry = 0;
    uint64_t phdr = 0;
    uint64_t phent = 0;
    uint64_t phnum = 0;
    uint64_t base = 0;       // load bias (0 for ET_EXEC)
    uint64_t brk_start = 0;  // first page after the highest segment
};

// Load a static ELF into fresh memory. On failure, returns false with a message in `error`.
bool load_image(frost::CPU& cpu, AddressMap& map, const std::string& path, Image& image, std::string& error);
// Map the main stack and write argc, argv, envp and auxv as Linux does; returns the initial SP, or 0.
uint64_t build_stack(frost::CPU& cpu, AddressMap& map, const Image& image, const std::vector<std::string>& argv,
                     const std::vector<std::string>& envp, std::string& error);

// Run the loaded program on `main_cpu` (PC and SP already set) until it exits; never returns.
[[noreturn]] void run_process(frost::CPU& main_cpu, AddressMap map, const Image& image, bool use_jit);

}  // namespace frost_run
