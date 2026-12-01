// Memory::allocation_room answers the thunks' writeback question (how many bytes at a guest address may be written)
// with one map lookup. It must give the same answer as the full-snapshot scan it replaced, which walked every
// allocation on each Vulkan and GL call that bounced an argument (a std::map walk that was about a fifth of each
// Unity job worker's time in Zenless Zone Zero). The reference below is that scan.
#include "System/Memory/Memory.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace arm64emu;

static void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "memory_allocation_room: FAIL %s\n", what);
    std::exit(1);
}

static size_t reference_room(const std::vector<std::pair<uint64_t, uint64_t>>& live, uint64_t g, size_t want,
                             bool allow_untracked) {
    if (!want) return 0;
    for (const auto& kv : live) {
        if (g >= kv.first && g - kv.first < kv.second) {
            uint64_t room = kv.second - (g - kv.first);
            return want <= room ? want : static_cast<size_t>(room);
        }
    }
    if (!allow_untracked) return 0;
    size_t allow = want;
    for (const auto& kv : live) {
        if (kv.first > g && kv.first - g < allow) allow = static_cast<size_t>(kv.first - g);
    }
    return allow;
}

static int compare_all(const Memory& memory) {
    const auto live = memory.allocations_snapshot();
    std::vector<uint64_t> probes = {0, 1, 0x1000, memory.window_size() - 1};
    for (const auto& kv : live) {
        const uint64_t end = kv.first + kv.second;
        for (uint64_t a : {kv.first - 4097, kv.first - 1, kv.first, kv.first + 1, kv.first + kv.second / 2,
                           end - 4, end - 1, end, end + 1, end + 0x10000})
            probes.push_back(a);
    }
    const size_t wants[] = {0, 1, 4, 8, 4096, 65536, 1u << 20, size_t{1} << 40};
    int checked = 0;
    for (uint64_t a : probes) {
        for (size_t want : wants) {
            for (bool untracked : {false, true}) {
                const size_t got = memory.allocation_room(a, want, untracked);
                const size_t ref = reference_room(live, a, want, untracked);
                if (got != ref) {
                    std::fprintf(stderr, "memory_allocation_room: addr 0x%llx want %zu untracked %d: %zu, expected %zu\n",
                                 (unsigned long long)a, want, untracked, got, ref);
                    std::exit(1);
                }
                ++checked;
            }
        }
    }
    return checked;
}

int main() {
    constexpr uint64_t MiB = 1ULL << 20, page = 4096;
    Memory memory(false, Memory::WINDOW_SIZE_MIN);

    // Allocations of several sizes with gaps between them, some touching.
    const uint64_t base = Memory::LOW_REGION_SIZE + 64 * MiB;
    const uint64_t layout[][2] = {{0, page}, {2 * page, 3 * page}, {5 * page, page}, {8 * page, MiB},
                                  {8 * page + 2 * MiB, 16 * MiB}};
    for (const auto& l : layout)
        check(memory.mmap_fixed_noreplace(base + l[0], l[1], true, 0) == base + l[0], "place a fixed mapping");
    check(memory.allocations_snapshot().size() >= 4, "the mappings are tracked");
    int checked = compare_all(memory);

    // An unmap in the middle of the 16 MiB allocation splits it in two.
    memory.untrack_allocation(base + 8 * page + 2 * MiB + 4 * MiB, 2 * MiB);
    checked += compare_all(memory);

    // Unhinted allocations from the allocator itself.
    for (int i = 0; i < 8; i++) check(memory.mmap_alloc((i + 1) * page, 0, true, 0) != 0, "allocate unhinted");
    checked += compare_all(memory);

    std::printf("memory_allocation_room: %d queries match the snapshot scan\n", checked);
    std::puts("memory_allocation_room: ALL PASS");
    return 0;
}
