// VectorCache.hpp — which guest vector or scalar FP registers a block keeps in XMM registers.
//
// Reset per block (vec_cache_reset); VectorCache.cpp decides and emits.
#pragma once
#include <cstdint>
#include <vector>
namespace arm64emu {
// What one instruction reads, writes and clobbers, as the cache planner sees it.
struct InstructionEffects {
    uint32_t reads = 0, writes = 0;
    // Old destinations remain observable on a scalar FP cold exit even
    // when the arithmetic itself does not read them.
    uint32_t recovery_reads = 0;
    bool forward_acc = false; // a scalar accumulator whose upper lanes are known to be zero: updated in place
    bool memory_operands = false;
    uint16_t xmm_clobbers = 0;
    // Fixed host scratch belongs to the selected inline body only. A
    // guard, helper or unconverted emitter manages its own clobbers.
    uint16_t gpr_clobbers = 0;
    bool clobbers_flags = false;
};
// One operation's part in a run of float arithmetic (FloatRuns.cpp).
struct FpRunOp {
    bool member = false, first = false, last = false;
    uint8_t save = 0;         // XMM1 or XMM2 keeps the destination's value from before the run
    uint32_t zero_above = 0;  // the registers with zeros above a value of this operation's width
    uint32_t untested = 0;    // of the last: the results to test for a NaN
    bool is_double = false;   // of the last: how to test them
    bool repeats = false;     // of the first: the run ends in such a test
};
struct VectorCacheState {
    // ── XMM vector register cache ───────────────────
    // Lean assigns a fixed hot loop core and, under pressure, a
    // demand-allocated tail in XMM3-15. Unsupported instructions synchronize
    // locally.
    // XMM0-2 remain instruction scratch. Deferred fault guards snapshot the
    // live vector mapping; exits commit all architectural dirty values.
    static constexpr int VEC_XMM_START = 3;
    static constexpr int VEC_XMM_END   = 15;
    int  vec_cache_[32];      // vector reg → host XMM index, or -1
    int  vec_xmm_owner_[16];  // host XMM index → vector reg, or -1
    bool vec_dirty_[32];      // XMM holds newer value than cpu.v_lo/v_hi
    bool vec_valid_[32];      // reserved destinations need not contain a value yet
    bool vec_written_this_block_[32];  // pinned reg written by ANY op in this block (fp-cache pre-scan)
    bool vec_cache_active_ = false;
    bool vec_packed_fp_ = false;  // block mixes in packed FP arithmetic
    int  vec_pinned_count_ = 0;
    int  vec_pinned_[32];     // pinned vector regs, in assignment order
    // Lean keeps a stable loop core and uses the remaining XMMs on
    // demand. Loop edges reconcile the initial demand layout explicitly.
    bool vec_allocator_active_ = false;
    int vec_fixed_count_ = 0;
    int vec_entry_cache_[32]; // canonical loop-head layout, including demand values
    // The loop's accumulators that count on the previous pass for their zero upper lanes, by the width of their first update.
    // The entry checks them for the first pass (emit_accumulator_check).
    uint32_t loop_acc_s_ = 0, loop_acc_d_ = 0;
    std::vector<uint16_t> vec_uses_[32];
    std::vector<FpRunOp> fp_runs_;             // by op index
    size_t fp_run_first_ = 0;                  // of the run being compiled
    size_t fp_run_last_ = SIZE_MAX;            // its latest operation so far, while it has results nothing has tested; else SIZE_MAX
    int8_t fp_run_saved_[2] = {-1, -1};        // the guest registers in XMM1 and XMM2
    uint64_t vec_evictions_ = 0;
    uint64_t vec_reloads_ = 0;
    uint64_t vec_spills_ = 0;
    // Scalar-FP cache: the same XMM3-15 pinning machinery
    // reused for scalar FP regs (s0-s31 / d0-d31), which share cpu.v[0..31].lo
    // with NEON vectors. A block is EITHER a vec-cache block OR an fp-cache
    // block (never both — the gates are exclusive), so the pinned XMMs and
    // dirty tracking are shared. The fp cache is LO-ONLY:
    //   - prologue loads only v[vreg].lo (movsd)
    //   - v[vreg].hi is NEVER pinned; hi writes go straight to memory
    //     (every scalar FP write zeroes it except FP_MOV double which
    //     copies it, both done inline in the op codegen)
    //   - writeback stores only v[vreg].lo
    // Scalar FP regs also overlap the GPR vreg space in the allocator:
    // vregs 0-31 are guest GPRs, so the FP operands use the raw ARM reg
    // indices (0-31) directly, never allocator vregs.
    bool fp_cache_active_ = false;
    // fp_store_operand zeroed this pinned register's bits 127:64 in the current op (vector
    // cache only), so the op's fp_zero_hi emits nothing. Reset at every op.
    int fp_hi_zeroed_vreg_ = -1;
    // Returns the host XMM reg pinning guest vector `vreg`, or -1.
    int  vec_xmm(int vreg) const {
        return (vec_cache_active_ && vreg >= 0 && vreg < 32)
                   ? vec_cache_[vreg] : -1;
    }
};
} // namespace arm64emu
