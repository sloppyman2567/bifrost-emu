// Share one IR scan between frame sizing and vector cache admission.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "Bifrost/Version.hpp"
#include <cstdio>

namespace arm64emu {

// The cache planners can only allocate registers for vector or scalar FP
// operands. Unknown operations take the full path. Register transfers
// share an opcode between the two register banks.
static bool may_use_vector_registers(const IRInst& inst) {
    switch (inst.op) {
        case IROp::LOAD_REG: return inst.is_fp_load();
        case IROp::STORE_REG: return inst.is_fp_store();
        case IROp::NOP: case IROp::MEMORY_BARRIER: case IROp::CLEAR_EXCLUSIVE:
        case IROp::GUEST_PC_IMM: case IROp::IMM: case IROp::MOV: case IROp::LOAD_MEM: case IROp::STORE_MEM:
        case IROp::ADD: case IROp::SUB: case IROp::MUL:
        case IROp::AND: case IROp::OR: case IROp::XOR:
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
        case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
        case IROp::CLZ: case IROp::CLS: case IROp::RBIT:
        case IROp::REV16: case IROp::REV32: case IROp::REV64: case IROp::CRC32:
        case IROp::ADDS: case IROp::SUBS: case IROp::ADCS: case IROp::SBCS:
        case IROp::TST: case IROp::TST_ZERO:
        case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
        case IROp::CSEL: case IROp::CSINC: case IROp::CSINV: case IROp::CSNEG:
        case IROp::CCMP: case IROp::BFM: case IROp::UBFM: case IROp::SBFM: case IROp::EXTR:
        case IROp::BR: case IROp::BRCOND: case IROp::BRCOND_FALLTHRU: case IROp::BRCOND_SKIP:
        case IROp::BL_CALL: case IROp::BLR_CALL: case IROp::CALL_INTERP: case IROp::SVC:
            return false;
        default: return true;
    }
}

uint32_t FrostJIT::prepare_block_frame(const IRBlock& ir_block) {
    // init_compiler_state fixes scratch offsets once. Check the extent even
    // when chain-skip supplies a shared frame: spills still use these slots.
    bool may_use_vectors = false;
    int max_vreg = 33;
    for (const auto& inst : ir_block.insts) {
        may_use_vectors |= may_use_vector_registers(inst);
        if (inst.dest > max_vreg) max_vreg = inst.dest;
        if (inst.src1 > max_vreg) max_vreg = inst.src1;
        if (inst.src2 > max_vreg) max_vreg = inst.src2;
        // Count aux too, so a future scratch operand there cannot land outside the frame.
        if (inst.aux > max_vreg) max_vreg = inst.aux;
    }
    // A long block can need hundreds of scratch registers. Only the
    // allocator's table limit bounds the frame, not the guest block length.
    static bool vreg_overflow_warned_ = false;
    if (max_vreg >= 4096) {
        if (!vreg_overflow_warned_) {
            fprintf(stderr, "[%s] frostJIT: vreg overflow (max=%d >= 4096) — "
                    "block will use interpreter fallback for overflowed vregs. "
                    "This is a bug; please report the guest binary.\n",
                    CODENAME, max_vreg);
            vreg_overflow_warned_ = true;
        }
        max_vreg = 4095;
    }
    // A failed emission can leave mappings behind. Only a successful
    // translation may narrow the next reset to the actual high-water mark.
    prev_max_vreg_ = 4095;
    llsc_bucket_slot_ = 0;
    num_stack_slots_ = max_vreg - 32;
    if (num_stack_slots_ < 1) num_stack_slots_ = 1;
    const uint32_t stack_bytes = static_cast<uint32_t>(num_stack_slots_ * 8 + 64) & ~15U;
    // vec_cache_reset left both caches inactive. Without an operand
    // neither planner can select any register, even across calls.
    if (may_use_vectors) {
        vec_cache_may_enable(ir_block);
        if (!vec_cache_active_) fp_cache_may_enable(ir_block);
    }
    return stack_bytes;
}

} // namespace arm64emu
