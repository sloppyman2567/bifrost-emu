// DeferredExits.hpp — code a block needs but emits after its hot part: checks and fault exits, interpreter steps for exceptional FP
// results, and mid-block exits. Each record keeps the register state where the hot path branched away.
#pragma once
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
struct DeferredExits {
    // NZCV left out of memory (Compiler/Flags.cpp): when clobber_flags finds that the next full flag setter of the block comes before
    // anything but guarded accesses can see NZCV, it skips the pack and records how to recompute the flags from guest registers that
    // nothing writes before the last of those accesses. Their fault exits recompute and store NZCV; anything else resolves it first.
    struct NzcvRecompute {
        bool active = false;
        uint8_t kind = 0;      // 0: cmp (SUBS), 1: add (ADDS), 2: test (TST), 3: known (known_nzcv), the stored image is in a_imm
        bool w64 = false;
        int8_t a = -1, b = -1;  // guest registers (0-30), or -1 for the constant in a_imm / b_imm
        int64_t a_imm = 0, b_imm = 0;
        int8_t moving = -1;  // before a loop's first setter (plan_loop_nzcv): recompute only if this pin moved since the loop was entered
    };
    NzcvRecompute nzcv_lazy_;
    size_t nzcv_lazy_until_ = 0;   // the last op whose fault exit needs the recompute
    bool nzcv_scan_ok_ = false;    // an IR op of cur_insts_ is being compiled (the look-ahead may run)
    // Recoverable Lean accesses keep only the bounds and sticky software-check
    // tests inline. The software page checks and the recoverable fault exit
    // are emitted after the block (flush_deferred_guards) from the GPR/vector
    // cache state captured where the access diverts, so the fast path takes
    // no branch.
    struct GuardState {
        size_t op_index;  // which Carry writes are visible on this exit
        int reg_vreg[16];
        uint16_t dirty_mask;
        NzcvRecompute nzcv;
        bool vec_dirty[32];
        bool vec_valid[32];
        int vec_cache[32], vec_owner[16], vec_pinned[32];
        int vec_count;
        bool vec_active;
    };
    // A run of float operations (FloatRuns.cpp), or its beginning: the first and last op, and the guest registers whose values from
    // before it are in XMM1 and XMM2.
    struct FpRunPart {
        size_t first = SIZE_MAX, last = 0;
        int8_t saved[2] = {-1, -1};
        explicit operator bool() const { return first != SIZE_MAX; }
    };
    struct DeferredGuard {
        IRInst inst;
        int effective, temp, page;
        uint8_t width, required, mask;
        size_t access, sw_jump, site_index;
        bool has_site;
        bool gated;  // sw_jump is the gate: the tail first checks the real bound
        std::vector<size_t> cold;  // jcc placeholders targeting the fault exit
        GuardState state;
        bool lazy_tag = false;  // `effective` may hold a tag at the gate: the tail strips it there and tests the gate again
        bool covered = false;  // no gate compare of its own: the tail is the fault exit alone
        size_t pair_end = 0;   // pair or adjacent Q access: normalized scratch is live only here
        // Scalar access: the code offset after it, 0 if it wrote `effective`. While nothing is emitted past it,
        // effective + disp is still its untagged address (compile_guarded_mem reuses it for a covered access).
        size_t end = 0;
        int32_t disp = 0;
        std::vector<size_t> more_sites{};  // of an instruction with several stores, which share this exit
        FpRunPart run{};  // the float operations before it in its run, whose results nothing has tested yet
    };
    std::vector<size_t> struct_store_sites_;  // of the ST2-ST4 being emitted
    bool defer_guards_ = false;
    std::vector<DeferredGuard> deferred_guards_;
    struct SimdFpGuard {
        size_t site = 0;
        bool deferred = false;
    };
    // The operands of a packed FADD, FSUB, FMUL or FDIV whose result is in XMM0, for emit_packed_nan_fix; none when a < 0.
    // With `acc` they are those of an FMLA or FMLS, all in cached registers.
    struct PackedNanFix {
        int a = -1, b = -1;
        bool is_double = false, q = false;
        int acc = -1, lane = -1;  // lane: the element of b that is used everywhere
        bool negate = false;      // FMLS
    };
    struct DeferredFpStep {
        IRInst inst;
        size_t branch, resume;
        GuardState state;
        size_t extra = 0;  // a second branch to the same step (scalar min/max), 0 when unused
        int restore_acc = -1; // an accumulator updated in place: its old value is in XMM0 (finish_accumulator)
        unsigned replay_count = 0; // replay the original guarded sequence on an exceptional result
        PackedNanFix nan_fix = {}; // tried before the step
        FpRunPart run{};
    };
    std::vector<DeferredFpStep> deferred_fp_steps_;
    struct DeferredF2I { FpF2IParams params; size_t branch, resume; };  // a float that did not fit the integer (emit_f2i_saturated)
    std::vector<DeferredF2I> deferred_f2i_;
    // A conditional exit out of the middle of a block (CBZ/CBNZ whose IR `aux` is 1): the test and a jcc stay in the hot path, and the
    // exit (commit every mapped guest register, then a chain slot to `target`) is emitted after the block from the captured layout.
    // Each exit's slot is recorded in side_exit_table_ and published as a stub entry of its own (publish_translation), so chaining,
    // unpatching and invalidation treat it like any block that has one successor.
    // The host-flag state at the jcc, for a b.cond exit: the tail commits NZCV from it (after undoing a CF inversion the test applied).
    struct DeferredSideExit {
        size_t branch; uint64_t target; GuardState state;
        bool flags_in_host = false, flags_from_sub = false, flags_match_pstate = false, need_cmc = false;
        int known_nzcv = -1;  // the image to store, if leaving here settles every flag
        int exit_index = -1;  // its position in carry_exits_
        int dynamic_target = -1;  // vreg with the pc a followed indirect branch goes to instead: no chain slot
        FollowedEdge dynamic_edge = FollowedEdge::None;
        uint64_t return_pc = 0;    // of a followed BLR
    };
    struct SideExitSlot { uint64_t target; size_t slot; uint64_t layout; };  // layout: RegLayout the exit passes (register passing)
    std::vector<DeferredSideExit> deferred_side_exits_;
    std::vector<SideExitSlot> compiled_side_exits_;                       // this compile
};
} // namespace arm64emu
