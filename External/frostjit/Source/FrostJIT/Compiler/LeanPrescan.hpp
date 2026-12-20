// LeanPrescan.hpp — the plan Lean's pre-scans make for one block before it compiles.
//
// The scans (FrostJIT members in Compiler/LeanPrescan.cpp) fill these per-op tables from the block's IR; the emitters
// read them while the block compiles. A table entry is a request; a `_done_` marker says what an emitter really did,
// because another path may compile the op. Every table is empty outside Lean and is cleared after each block
// (translate_block). FrostJIT inherits this struct privately, so the members keep their names everywhere.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
struct LeanPrescan {
    // Planning is advisory. Fixed operands, pins and the emitting path's
    // resolved flush always win. Only operations with scratch need entries.
    struct GprClobber { uint16_t index, mask; };
    std::vector<GprClobber> gpr_clobbers_;
    size_t next_clobber_ = 0;
    // fold_ahead_kind_[i] = fold-lookahead classification of IR op i:
    //   0 = no fold ahead
    //   1 = IMM whose dest's ONLY read is op i+1, and op i+1 is a foldable
    //       ALU (ADD/SUB/AND/OR/XOR) consuming it as a dead src2 — the
    //       IMM codegen may skip the mov if the const survives imm32
    //       sign-extension (the consumer's exact fold check).
    //   2 = same but the consumer is a shift (SHL/SHR/SAR/ROR) — any count
    //       folds, so the IMM mov is always skippable.
    //   3 = IMM 0 or 1 read only by a CSET-form CSEL at op i+1 or i+2 (only
    //       IMMs between): both CSEL operands are 0/1 constants, which it
    //       emits as setcc without reading either vreg.
    // The consumer's fold conditions are replicated EXACTLY so a skipped
    // mov never leaves a vreg unmapped that the consumer then reads (its
    // ensure_vreg would reload garbage from the stack slot).
    std::vector<uint8_t> fold_ahead_kind_;
    // zext32_fused_[i] = 1: op i (ADD/SUB/AND/OR/XOR/MUL/NOT, CSEL, SEXT 8/16,
    // BMI2-capable W-form SHL/SHR/SAR) defines a scratch vreg read only
    // by op i+1, a ZEXT 32 of it. Op i is emitted in
    // its 32-bit x86 form (bits 63:32 cleared) and the ZEXT emits nothing
    // when it keeps the same host register (scan_result_constraints).
    std::vector<uint8_t> zext32_fused_;
    // sext_load_[i] = 1: op i is a LOAD_MEM whose only reader is the SEXT of
    // its own width at i + 1 (LDRSB/LDRSH/LDRSW), so the load sign-extends
    // itself. Every LOAD_MEM emitter honours it (sext_load_requested) and sets
    // sext_load_done_, because a load into a pinned register (scan_pin_dests)
    // skips the SEXT. A compiled SEXT skips its own extension only when
    // sext_load_done_ names the op before it.
    std::vector<uint8_t> sext_load_;
    size_t sext_load_done_ = SIZE_MAX;
    // guard_cover_[i] = j: op i is a LOAD_MEM/STORE_MEM at the same base value and offset as the earlier access j,
    // of at least its width, with only straight-line scalar ops between (scan_covered_guards; empty for a block
    // with BRCOND_SKIP and outside Lean). guard_checked_[j] = 1 once op j's guarded access emitted its gate
    // compare or was covered itself; only then does op i skip its own compare. The access stays a registered
    // fault site with its fault exit.
    std::vector<uint32_t> guard_cover_;
    std::vector<uint8_t> guard_checked_;
    // fp_load_[i] = 1: op i is a 4- or 8-byte LOAD_MEM whose only reader is the
    // FMOV_G2F at i + 1 (LDR S/D). When the destination is in the vector cache
    // the guarded load is `movss/movsd xmm, [mem]` straight into its XMM and
    // sets fp_load_done_ = i; the FMOV_G2F then emits nothing.
    std::vector<uint8_t> fp_load_;
    size_t fp_load_done_ = SIZE_MAX;
    // An adjacent same-instruction FP-to-GPR bridge can leave a cached
    // scalar in its XMM until STORE_MEM. -1 means no deferred bridge.
    int fp_store_src_ = -1;
    uint16_t fp_store_temp_ = 0;
    // lazy_load_[i] = 1: op i is a LOAD_REG read only by the discarded SUBS
    // (a CMP) at i + 1, as its second operand. The load then emits nothing
    // and the compare reads cpu.regs[] as a memory operand. lazy_load_vreg_
    // is the pending vreg (-1: none); materialize_lazy_load() emits the load
    // after all for a consumer that does not fold it.
    std::vector<uint8_t> lazy_load_;
    int lazy_load_vreg_ = -1;
    int lazy_load_arch_ = -1;
    // scaled_add_[i] = 1: op i is a SHL read only by the next ADD (at i + 1,
    // or i + 2 past one LOAD_REG), as its second operand. For a 64-bit shift by a constant 1-3 the SHL then emits
    // no shift (its result vreg holds the unshifted value, scaled_vreg_ and
    // scaled_shift_ say so) and the ADD is `lea d, [a + b*2^n]`.
    // materialize_scaled() emits the shift after all.
    std::vector<uint8_t> scaled_add_;
    int scaled_vreg_ = -1;
    int scaled_shift_ = 0;
    // The register holding the unshifted value when that value is a pinned guest register: the fused
    // SHL then moves nothing, and the ADD names the pin as its SIB index (`lea d, [base + pin*2^n]`).
    // -1 when the SHL allocated a register of its own for the shifted value, as before.
    int scaled_index_reg_ = -1;
    // In-place updates of pinned registers (scan_pin_inplace; Lean self-loops with pins, empty elsewhere). A guest
    // `add x0, x0, #1` is LOAD_REG t <- x0; OP s <- t, y; [ZEXT 32 s']; STORE_REG x0 <- s'. With x0 pinned the generic
    // path computes into a scratch copy of the pin and copies the result back: three host instructions on the
    // loop-carried chain. For such a chain, pin_inplace_[i] = a + 1 on the OP: the compile loop emits it as `a <- a OP y`
    // (an IRInst copy with dest = src1 = a, the existing in-place form) on the pin itself, skips the ops folded into it
    // (pin_skip_[j] = 1: the LOAD_REG when the OP is its only reader, the ZEXT, the STORE_REG), and pin_result_[i] names
    // the vreg that later ops read when the new value has readers after the STORE_REG: they get a copy of the pin,
    // unless scan_pin_reads (below) lets them read the pin itself.
    std::vector<uint8_t> pin_inplace_;
    std::vector<uint8_t> pin_skip_;
    std::vector<uint16_t> pin_result_;
    // Results written into a pin (scan_pin_dests; the same loops): pin_dest_[i] = a + 1 on an op whose value the next STORE_REG
    // puts in a pinned register (through a fused SEXT/ZEXT). The compile loop compiles it with dest = a, skips the folded ops
    // and, when an emitter placed the result elsewhere, moves it to the pin (finish_pin_dest). pin_result_ as above.
    std::vector<uint8_t> pin_dest_;
    bool pin_dest_active_ = false;  // the op being compiled writes a pinned register: dest 0 is x0, not "no result"
    // Reads of a pin without a copy (scan_pin_reads; the same loops). A LOAD_REG of a pinned register copies the pin into a
    // scratch register. When every reader only reads (pin_readable) and nothing writes the register before the last one,
    // pin_alias_[t] = a + 1: the compile loop skips the LOAD_REG and gives the readers the register itself, which the
    // allocator maps to the pin. No scratch vreg is ever mapped to the pin (`reg_vreg_[vreg_home_[v]] == v` holds).
    // Likewise for the new value of an in-place update (pin_result_). Indexed by vreg; empty without pins.
    std::vector<uint8_t> pin_alias_;
    // An adjacent full-width LOAD_REG/STORE_REG can copy straight between two pins.
    // At the store, use the old pin (source guest register + 1); subsequent readers
    // use pin_alias_ for the new pin. Empty unless a handoff was proved.
    std::vector<uint8_t> pin_handoff_src_;
};
} // namespace arm64emu
