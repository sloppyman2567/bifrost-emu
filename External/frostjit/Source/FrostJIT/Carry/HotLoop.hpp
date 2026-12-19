#pragma once

#include "FrostJIT/IR/IR.hpp"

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
                if (op.is_fp_load()) return false;
                read(op.src1);
                break;
            case IROp::STORE_REG:
                if (op.is_fp_store()) return false;
                read(op.src1);
                if (op.dest < 31) written |= uint32_t{1} << op.dest;
                break;
            case IROp::BRCOND: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                if (op.aux != 1 || ++exits > 6 ||
                    (op.branch_target() >= start_pc && op.branch_target() <= tail.arm_pc) ||
                    (op.op == IROp::BRCOND && op.brcond_params().cond >= 14)) return false;
                break;
            case IROp::NOP: case IROp::IMM: case IROp::MOV:
            case IROp::LOAD_MEM: case IROp::STORE_MEM:
            case IROp::ADD: case IROp::SUB: case IROp::MUL: case IROp::SMULH: case IROp::UMULH:
            case IROp::AND: case IROp::OR: case IROp::XOR: case IROp::NOT: case IROp::NEG:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
            case IROp::SEXT: case IROp::ZEXT: case IROp::UBFM: case IROp::SBFM:
            case IROp::ADDS: case IROp::SUBS: case IROp::TST: case IROp::TST_ZERO:
            case IROp::CSEL:
                break;
            default: return false;  // including calls, FP, SIMD and other control flow
        }
    }
    return exits && (live_in & written);
}

} // namespace arm64emu
