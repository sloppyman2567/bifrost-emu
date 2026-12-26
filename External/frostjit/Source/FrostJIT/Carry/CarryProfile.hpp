// CarryProfile.hpp — a mid-block exit Carry formed, and the counts that decide which side of it the block follows (HotSide.cpp).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
namespace arm64emu {
inline constexpr int kCarryMaxExits = 6;               // forward conditional exits outside a region
inline constexpr int kRegionMaxExits = 16;             // exits and followed indirect branches of a region
inline constexpr size_t kRegionMaxDepth = 8;           // calls a region is inside of at once
inline constexpr float kRegionMinReach = 0.5f;        // a region ends at the branch past which fewer of its passes would still be on it
// A block that fewer of its passes run to the end doesn't count towards a region. One branch that goes either way leaves it about half, and
// the next branch would end the region before it holds anything new.
inline constexpr float kRegionMinArrival = 0.55f;
inline constexpr uint64_t kNoUsualTarget = 0;          // carry_targets_: an indirect branch without a usual target
inline constexpr uint8_t kCarryNoRegion = 0x40;        // carry_rounds_: its counts say the block is better without a region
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
    bool to_region = false;               // no exit counts: the block becomes a region when the budget runs out
    // The indirect branch that ends the block, or 0. Its usual target is found by majority vote: the candidate, and its lead.
    uint64_t tail_pc = 0;
    uint64_t tail_target = 0;
    int32_t tail_lead = 0;
    uint32_t tail_reached = 0;            // passes that got to it: the others left through an exit before it
    std::atomic<bool> tripped{false};
};
} // namespace arm64emu
