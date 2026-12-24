#pragma once

#include "FrostJIT/IR/IR.hpp"
#include <algorithm>
#include <cstdint>

namespace arm64emu {

// At most six exits use the low six bits. A repeat probe never changes
// branch direction. A completed probe records its decision in the
// existing per-PC round byte; ordinary profiles use only rounds 1..3.
inline constexpr uint8_t kCarryRepeatProfile = 0x80;
inline constexpr uint8_t kCarryRepeatSelected = 0x80;
inline bool frequent_carry_repeat(uint64_t passes, uint64_t exits) {
    // Require at least five passes per exit. The budget trips *before*
    // the last entry runs; do not credit that entry as a repeat.
    return passes > 1 && exits <= (passes - 1) / 5;
}

// Short loops (BlockFormer::copy_loop_body). One that takes time is found running by the preemption ticks (emit_selfloop_exit). Its next
// translation counts passes (the profile's budget) and entries (taken[0]), and the one after that holds the body once or twice.
inline constexpr uint8_t kLoopLengthProfile = 0x40;
inline constexpr int32_t kLoopLengthPasses = 16384;
// Whether a second copy pays. It halves the cost of the back edge, but the loop then leaves by two branches instead of one, and a loop of
// a few passes loses more to mispredicting them than it gains.
inline bool loop_runs_long(uint64_t passes, uint64_t entries) { return passes >= entries * 16; }
// What is known about a short loop (FrostJIT::loop_lengths_): how often it was found to run few passes, or one of these bits.
inline constexpr uint8_t kLoopLong = 0x80, kLoopCountNow = 0x40;
// The ticks that must find it running before it is counted (again): a list can be short while a game loads and long later.
inline int32_t loop_ticks_wanted(uint32_t first, uint8_t times_short) {
    return static_cast<int32_t>(std::min<uint64_t>(static_cast<uint64_t>(first) << std::min(2 * times_short, 30), INT32_MAX));
}

// The caller checks actual Lean -> Carry promotion, contiguous formation
// and chaining before asking. Do not promote an already pinned conditional
// loop again. A straight-line body with an unconditional backedge only
// qualifies if an architectural value crosses that edge in both directions:
// read before its first definition, then written before the repeat.
inline bool hot_carry_loop(const std::vector<IRInst>& ops, uint64_t start_pc) {
    if (ops.empty()) return false;
    const auto& tail = ops.back();
    if (tail.op != IROp::BRCOND_FALLTHRU || tail.aux != static_cast<uint16_t>(FollowedEdge::None) ||
        tail.branch_target() != start_pc || tail.arm_pc <= start_pc ||
        tail.arm_pc - start_pc >= 64 * 4) return false;

    unsigned exits = 0;
    uint32_t live_in = 0, written = 0;
    auto read = [&](unsigned reg) {
        if (reg < 31) live_in |= (uint32_t{1} << reg) & ~written;
    };
    for (size_t i = 0; i + 1 < ops.size(); ++i) {
        const auto& op = ops[i];
        switch (op.op) {
            case IROp::LOAD_REG:
                read(op.src1);
                break;
            case IROp::STORE_REG:
                read(op.src1);
                if (op.dest < 31) written |= uint32_t{1} << op.dest;
                break;
            case IROp::BRCOND: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                if (op.aux != 1 || ++exits > 6 ||
                    (op.branch_target() >= start_pc && op.branch_target() <= tail.arm_pc) ||
                    (op.op == IROp::BRCOND && op.brcond_params().cond >= 14)) return false;
                break;
            case IROp::SMULH: case IROp::UMULH: case IROp::CSEL:
                break;
            default:
                if (!has_trait(op.op, kInline)) return false;  // calls, FP, SIMD and other control flow
                break;
        }
    }
    return exits && (live_in & written);
}

} // namespace arm64emu
