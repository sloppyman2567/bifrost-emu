// CarryProfile.hpp — a mid-block exit Carry formed, and the counts that decide which side of it the block follows (HotSide.cpp).
#pragma once
#include <atomic>
#include <cstdint>
namespace arm64emu {
inline constexpr int kCarryMaxExits = 6;
inline constexpr int32_t kCarryProfileBudget = 1024;  // passes a profiled block runs before its decision (entries and back edges)
inline constexpr int kCarryJumpTail = 16;             // longest tail a Carry block copies in through an unconditional jump
struct CarryExit {
    uint64_t pc;      // the guest branch
    uint64_t cont;    // where the code goes on after the exit (pc + 4, or the branch target when the exit was flipped)
    bool eligible;    // formed by BIFROST_CARRY (a loop's own exits are not profiled or flipped)
    bool flipped;
};
struct CarryProfile {
    int32_t budget = 0;                   // passes left: each entry, and each back edge of a block that loops to itself
    uint32_t taken[kCarryMaxExits] = {};  // times each exit was taken; a short loop's profile counts its entries in the first
    int32_t branch_off[kCarryMaxExits] = {};   // each exit's branch pc minus the block's (negative past a call after a backward jump)
    uint64_t block_pc = 0;
    uint8_t exits = 0;
    uint8_t flipped = 0;                  // bit i: exit i is already a flipped one; the two high bits mark a loop's profile (HotLoop.hpp)
    std::atomic<bool> tripped{false};
};
} // namespace arm64emu
