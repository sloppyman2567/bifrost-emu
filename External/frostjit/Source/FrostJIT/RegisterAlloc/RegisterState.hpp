// RegisterState.hpp — the register allocator's view of the block being compiled: where each vreg is, which guest registers are pinned,
// when each value is read last, and which vregs are constants.
//
// reset_block_state (Compiler/BlockCompiler.cpp) clears it; RegisterAllocator.cpp works on it.
#pragma once
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
struct RegisterState {
    // vreg → x86 reg (or -1 if spilled to stack).
    int vreg_home_[4096];
    // x86 reg → vreg currently in it (or -1).
    int reg_vreg_[16];
    // vreg → dirty (needs writeback to cpu.regs[]/stack on spill/flush).
    bool vreg_dirty_[4096];
    // vreg → monotonic timestamp of last access (for LRU eviction).
    // Updated on every ensure_vreg / set_vreg_reg / alloc_reg_for /
    // force_vreg_to_reg / force_two_vregs_to call. When all alloc regs are
    // occupied, alloc_reg picks the vreg with the smallest timestamp to
    // evict — true LRU instead of the old FIFO (always evict ALLOC_REGS[0]).
    uint32_t vreg_last_use_[4096];
    // Global LRU counter — incremented on each vreg access. Wraps at 2^32
    // (takes ~4 billion accesses per block — effectively never wraps).
    uint32_t regalloc_lru_counter_ = 0;
    // Fixed RBP offsets for scratch v33+; XZR (v32) keeps the per-block lazy sentinel.
    int32_t vreg_slot_[4096];
    // Number of stack slots used.
    int num_stack_slots_ = 0;
    int32_t llsc_bucket_slot_ = 0;  // nonzero only for the paired STXR at the retry tail
    // Phase 2 loop-carried pinning (per-compile, reset at block start):
    //   arch_pin_[a]   — host reg pinned to arch GPR vreg a (0-30), -1 if not
    //                    pinned. The pinned vreg's value lives in that reg for
    //                    the WHOLE loop; STORE_REG refreshes it, the back-edge
    //                    preserves it, and body_start reuses it (no reload).
    //   pinned_host_regs_ — bitmask of host registers reserved this
    //                    compile; the allocator skips them, so they can never
    //                    be claimed by scratch vregs.
    //   keep_store_dest_  — when true, STORE_REG keeps `dest` cached after the
    //                    store (transferring the stored scratch's reg, or
    //                    refreshing the pin) so later reads of `dest` reuse the
    //                    cached value instead of reloading cpu.regs[dest].
    //                    Enabled for self-loop blocks only.
    //   tag_count_reg_ — a callee-saved pin register holding BZHI's bit count
    //                    (56) for the whole loop, or -1 (select_arch_pins).
    //                    Loaded once before the body, never stored or passed.
    int8_t   arch_pin_[32];
    uint16_t pinned_host_regs_ = 0;
    uint16_t reserved_gprs_ = 0;
    uint16_t unavailable_gprs() const { return pinned_host_regs_ | reserved_gprs_; }

    int8_t   tag_count_reg_ = -1;
    bool     keep_store_dest_ = false;
    // Max vreg used in this block.
    int max_vreg_ = 0;
    // Max vreg from the previous block — used to bound the array-clearing
    // in reset_block_state() so we don't zero all 4096 entries every time.
    int prev_max_vreg_ = 0;
    // ── Dirty host-reg bitmask (unique flush-reduction scheme) ───────
    // Bit `r` is set iff reg_vreg_[r] holds a dirty vreg (i.e.
    // vreg_dirty_[reg_vreg_[r]] == true). Maintained in lockstep with
    // set_vreg_reg / alloc_reg_for / evict_vreg / kill_vreg / drop_vreg /
    // clobber_host_reg / invalidate_all_vregs. Lets us do O(popcount(mask))
    // targeted flushes instead of O(max_vreg_) scans — critical for FP
    // heavy blocks where max_vreg_ can be 256+.
    //
    // Invariant:
    //   dirty_host_regs_ & (1u << r)  ⇔  reg_vreg_[r] >= 0 &&
    //                                     vreg_dirty_[reg_vreg_[r]]
    uint16_t dirty_host_regs_ = 0;
    // Register mirrors need an ordered list of values to release at each
    // op. A side-exit observer can extend liveness beyond the last named
    // input, and release can rebind a value to an architectural register.
    // Without mirrors, use the original explicit inputs and last-use table.
    // Both paths exclude the destination at release, not during lookup.
    // kill_ops_ counts active IR ops in either case (zero outside emission).
    // Only the mirror path builds and reads these lists.
    std::vector<std::vector<uint16_t>> kills_per_op_;
    size_t kill_ops_ = 0;
    // vreg_last_use_op_[v] = index of the IR op that LAST reads scratch
    // vreg `v` as a source (src1/src2), or -1 if `v` is never read as
    // a source in this block. Carry can extend it to a side-exit observer.
    // The compile loop also uses it for the dead-scratch-dest
    // drop: a dest whose last use is at-or-before its own defining op is
    // dead immediately, so its host mapping can be dropped without a spill.
    // Exact because IR scratch vregs are block-local with unique-per-
    // definition numbers (VregAlloc monotonic).
    std::vector<int> vreg_last_use_op_ = std::vector<int>(4096, -1);
    int vreg_last_use_high_ = -1;  // the highest entry a block wrote
    // Read scratch operands from the original IR, before emitter rewrites.
    // LOAD_REG names an architectural register, not a scratch value.
    template<class Visit>
    static void visit_scratch_reads(const std::vector<IRInst>& insts, Visit visit) {
        for (size_t i = 0; i < insts.size(); ++i) {
            const IRInst& inst = insts[i];
            if (inst.op != IROp::LOAD_REG) {
                if (inst.src1 > 31 && inst.src1 < 4096) visit(inst.src1, i);
                if (inst.src2 > 31 && inst.src2 < 4096) visit(inst.src2, i);
            }
        }
    }
    // Pins and mirrors need their use lists during planning. Other blocks
    // build them only at the first eviction query. Powers Belady's-optimal
    // eviction (alloc_reg/alloc_reg_excluding): when a host reg is needed,
    // evict the cached vreg whose NEXT use is furthest in the future — dead
    // vregs (no remaining read) are evicted first since a dead eviction
    // costs at most a spill store and never a reload. For straight-line
    // basic blocks this provably minimizes reloads, unlike the old LRU
    // timestamps which can evict a hot vreg needed on the very next op.
    // Indexed by any vreg in [0, 4096). Each compile's use-scan starts with
    // reset_vreg_uses(), which empties only the lists the previous scan
    // filled (vreg_uses_touched_) and keeps their capacity; rebuilding all
    // 4096 lists per block was a measurable share of Lean compile time.
    std::vector<std::vector<uint16_t>> vreg_uses_;
    std::vector<uint16_t> vreg_uses_touched_;
    void note_vreg_use(uint16_t v, uint16_t op_index) {
        std::vector<uint16_t>& uses = vreg_uses_[v];
        if (uses.empty()) vreg_uses_touched_.push_back(v);
        uses.push_back(op_index);
    }
    // ── Block-local constant tracking ────────────────────────────────
    // jit_consts_[v] = constant value of scratch vreg `v`, populated when
    // the IMM op that defines it is compiled. The IMM itself emits nothing:
    // the op that reads the constant takes it as an x86 immediate when it
    // can and the vreg is dead after it, and any other reader gets it into a
    // register from ensure_vreg, load_vreg_to_reg or the force_ pair (rematerialize_vreg).
    // Read a scratch operand only through those. Safe because IR scratch vregs are
    // allocated monotonically (VregAlloc::next++) and defined exactly once
    // per block, so a vreg keyed here is always an IMM result. Defensively
    // erased when any non-IMM op writes the same dest vreg.
    // Cleared per block in O(1) and without a hash node per constant.
    class VregConstants {
        struct Entry { uint64_t second; uint32_t block; };
        std::vector<Entry> entries_ = std::vector<Entry>(4096, Entry{0, 0});
        uint32_t block_ = 1;
    public:
        static constexpr const Entry* end() { return nullptr; }
        const Entry* find(size_t v) const { return v < entries_.size() && entries_[v].block == block_ ? &entries_[v] : nullptr; }
        size_t count(size_t v) const { return find(v) != nullptr; }
        uint64_t at(size_t v) const { return entries_.at(v).second; }
        void set(size_t v, uint64_t value) { if (v < entries_.size()) entries_[v] = {value, block_}; }
        void erase(size_t v) { if (v < entries_.size()) entries_[v].block = 0; }
        void clear() {
            if (++block_ != 0) return;
            for (Entry& e : entries_) e.block = 0;
            block_ = 1;
        }
    };
    VregConstants jit_consts_;
};
} // namespace arm64emu
