// BlockCompiler.cpp — FrostJIT block translation.
//
// split out of FrostJIT.cpp. Holds the
// translate_block() method, which translates one ARM64 basic block to
// x86-64 code. The method:
//   1. Decodes ARM64 instructions via the shared decoder.
//   2. Translates each to IR ops (Integer.cpp).
//   3. Optimizes the IR (Optimize.cpp).
//   4. Compiles each IR op to x86 via compile_ir_inst() (FrostJIT.cpp
//      + Dispatch.cpp).
//   5. Patches branch targets and block-chaining slots.
//   6. Returns a function pointer to the compiled block.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Loader/DynamicLinker.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "Generated/SIMDTable.hpp"
#include "Generated/FixedPointTable.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>
namespace arm64emu {
// BIFROST_PROF sampling-flag toggle (see EmulatorBridge.cpp).
extern thread_local bool prof_in_translate;
bool bifrost_prof_active();
struct ProfTranslateGuard {
    bool active_, saved_;
    ProfTranslateGuard() : active_(bifrost_prof_active()), saved_(prof_in_translate) {
        if (active_) prof_in_translate = true;
    }
    ~ProfTranslateGuard() { if (active_) prof_in_translate = saved_; }
};
// (end block) instead of BL_CALL (call within block).
extern thread_local bool bl_call_disabled_;
extern thread_local bool blr_call_disabled_;
// ── translate_block ───────────────────────────────────────────────
uint64_t (*FrostJIT::translate_block(Emulator& emu, uint64_t start_pc))(CPU*, Emulator*) {
    ProfTranslateGuard prof_g;
    BIFROST_ZONE("translate block");
    struct CompileTimer {
        FrostJIT* jit;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~CompileTimer() {
            if (!jit) return;
            const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
            jit->lean_compile_ns.fetch_add(ns, std::memory_order_relaxed);
            uint64_t max = jit->lean_compile_max_ns.load(std::memory_order_relaxed);
            while (ns > max && !jit->lean_compile_max_ns.compare_exchange_weak(
                       max, ns, std::memory_order_relaxed)) {}
        }
    } compile_timer{core_};
    block_words_.clear();
    if (!code_buf_) return nullptr;
    if (core_->code_budget_exhausted_.load(std::memory_order_relaxed)) {
        core_->renewal_wanted_.store(true, std::memory_order_relaxed);  // retried: a renewal may have been refused
        BlockEntry fallback;
        fallback.interp_only = true;
        fallback.interp_only_count = fallback.instr_count = 1;
        fallback.verified_once = true;
        publish_or_stage(start_pc, fallback);
        core_->code_cache_budget_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    // BL_CALL (native call-within-block) does NOT compose with chain-skip:
    // a callee block entered at fn() inside jit_call_helper eventually
    // reaches the chain-skip cold exit (`mov rsp,rbp; pop×6; ret`), which
    // resets rsp to the chain root's frame and discards the BL_CALL /
    // jit_call_helper return address on the stack — corrupting the host
    // call chain (busybox id hung in do_wait after printing its output).
    // Chain-skip is opt-in (the game doesn't use it), so under chain-skip
    // fall back to the block-end-at-BL behavior (BL ends the block, the
    // call edge dispatches via chain slots — the pre-1.5.3 path).
    bl_call_disabled_ = chain_skip_enabled();
    // Bisection gates: BIFROST_NO_BL_CALL / BIFROST_NO_BLR_CALL disable the
    // native call-within-block for that form only (BL/BLR falls back to a
    // plain block-end dispatch, or CALL_INTERP for BLR).
    static const bool no_bl_call_ = dbg().no_bl_call;
    static const bool no_blr_call_ = dbg().no_blr_call;
    bl_call_disabled_ = bl_call_disabled_ || no_bl_call_;
    blr_call_disabled_ = no_blr_call_;
    // Persistent cache (CacheRecording.cpp): reuse a translation an earlier
    // process recorded, or record this one. The proof compile inherits its
    // caller's recording state, which every exit restores.
    struct RecordingScope { bool& flag; bool saved; ~RecordingScope() { flag = saved; } }
        recording_scope{recording_, recording_};
    if (!record_oracle_ && disk_cache_ready(emu)) {
        if (auto cached = install_cached(emu, start_pc)) return cached;
        begin_recording(start_pc);
    }
    // W^X: toggle the code buffer to writable before emitting x86 code.
    // (No-op if W^X is disabled or the buffer is already writable.)
    make_writable();
    current_start_pc_ = start_pc;
    compile_edge_mark_ = mt_edges_.size();
    code_buf_overflow_ = false;
    // A guarded access exists only with fault sites and the window; a fault trace
    // needs each exit's block PC.
    if (!cold_stubs_ready_ && fault_sites_ && guest_memory_ && window_base_ && !dbg().fault_trace)
        emit_cold_stubs();
    call_interp_branch_patches_.clear();
    branch_target_patches_.clear();
    skip_fixups_.clear();
    rax_holds_next_pc_ = false;
    flags_in_host_ = false;
    flags_match_pstate_ = false;
    flags_from_sub_ = false;
    fp_raw_flags_op_ = kNoFpRawFlags;
    nzcv_lazy_ = NzcvRecompute{};
    nzcv_scan_ok_ = false;
    chain_target_pc_ = 0;
    unchainable_end_ = false;
    indirect_exit_ = false;
    has_selfloop_slot_ = false;
    selfloop_stop_hoisted_ = false;
    selfloop_patch_off_ = 0;
    selfloop_jcc_off_ = 0;
    selfloop_target_off_ = 0;
    selfloop_reconcile_after_ = false;
    block_has_side_exit_ = false;
    carry_exits_.clear();
    carry_profile_ = nullptr;
    lean_budget_ = nullptr;
    carry_trip_jcc_ = SIZE_MAX;
    compiled_side_exits_.clear();
    deferred_side_exits_.clear();
    has_taken_chain_slot_ = false;
    taken_chain_patch_off_ = 0;
    taken_chain_target_pc_ = 0;
    inlined_ranges_.clear();
    struct FlagScanScope {
        bool& active;
        ~FlagScanScope() { active = false; }
    } flag_scan_scope{flag_scan_active_};
    flag_scan_active_ = true;
    flag_deps_scratch_.clear();
    flag_store_skipped_ = false;
    chain_entry_off_ = 0;
    chain_entry_pc_off_ = 0;
    block_calls_out_ = false;
    rp_mirrors_ = false;
    rp_entry_ = false;
    rp_entry_layout_ = 0;
    rp_entry_n_ = 0;
    rp_stub_n_ = 0;
    regs_entry_off_ = 0;
    regs_entry_pc_off_ = SIZE_MAX;
    rp_taken_layout_ = 0;
    rp_target_pc_[0] = rp_target_pc_[1] = 0;
    rp_target_entry_[0] = rp_target_entry_[1] = 0;
    rp_unbind_all();
    late_fall_pc_ = 0;
    frame_return_off_ = SIZE_MAX;
    num_stack_slots_ = 0;
    vec_cache_reset();
    regalloc_stats_reset();
    allocation_events_.clear();
    allocation_profile_active_ = !dbg().regalloc_profile.empty();
    profile_sections_active_ = dbg().cpu_profile;
    profile_body_begin_ = SIZE_MAX;
    profile_ranges_.clear();
    // Only clear the vreg arrays up to the previous block's max_vreg_+1,
    // not all 4096 entries. This saves ~12KB of writes per block
    // translation when blocks are small (typical: max_vreg_ ≈ 33-100).
    int clear_limit = prev_max_vreg_ + 1;
    if (clear_limit > 4096) clear_limit = 4096;
    for (int i = 0; i < clear_limit; i++) {
        vreg_home_[i] = -1;
        vreg_dirty_[i] = false;
        vreg_slot_[i] = 0;
        vreg_last_use_[i] = 0;  // reset LRU timestamps
    }
    for (int i = 0; i < NUM_HOST_REGS; i++) reg_vreg_[i] = -1;
    max_vreg_ = 0;
    dirty_host_regs_ = 0;  // reset dirty-bitmask
    size_t block_start = code_buf_used_;
    // ── Translate ARM64 → IR ─────────────────────────────────────
    IRBlock ir_block;
    struct ReuseInsts {  // a block's IR keeps the memory of the one before
        std::vector<IRInst>& kept; std::vector<IRInst>& used;
        ReuseInsts(std::vector<IRInst>& k, std::vector<IRInst>& u) : kept(k), used(u) { used.swap(kept); used.clear(); }
        ~ReuseInsts() { used.swap(kept); }
    } reuse_insts{ir_insts_scratch_, ir_block.insts};
    ir_block.start_pc = start_pc;
    ir_reset_vreg_alloc();
    // Grow simple blocks beyond the old fixed cap, but stop dense IR
    // before scratch/frame growth becomes excessive. Calls retain their
    // independent limits. The diagnostic cap permits matched A/B runs.
    const int max_block_insts = dbg().jit_block_limit;
    // limit the number of CALL_INTERP fallbacks per
    // block. Each CALL_INTERP invalidates all cached vregs, and each
    // subsequent clobber_flags() drops non-dirty vregs from RAX/RCX/RDX.
    // In long blocks with many CALL_INTERPs (e.g., __multf3's 82-instr
    // multiply block with ~10 CSINC/CCMP/CSEL fallbacks), this creates
    // a cascade of stale reloads that corrupt register values.
    //
    // Fix: after MAX_CALL_INTERP_PER_BLOCK interpreter fallbacks, force
    // a block boundary. The next instruction becomes the start of a new
    // block, which gets a fresh register allocator state. This trades a
    // small perf cost (one extra block dispatch per split) for
    // correctness in complex blocks.
    constexpr int MAX_CALL_INTERP_PER_BLOCK = 2;
    // invalidates all cache mappings, so too many in one block kills perf.
    // Cap at 2 — enough for small function call sequences, low enough to
    // keep register pressure manageable and avoid excessive vreg flushes.
    constexpr int MAX_BL_CALL_PER_BLOCK = 2;
    int call_interp_count = 0;
    int bl_call_count = 0;
    uint64_t cur_pc = start_pc;
    int instr_count = 0;
    bool block_ended = false;
    // leaf inlining. When a BL targets a small leaf (no calls/
    // memory/stack, ≤16 instrs), its body is translated inline instead of
    // emitting a BL_CALL — the caller block continues past the leaf's RET.
    // The inlined body may contain ONE forward conditional branch (flattened
    // via BRCOND_SKIP).
    //
    // DISABLED BY DEFAULT (opt-in via BIFROST_ENABLE_LEAF_INLINE=1): the
    // 2026-08-15 measurement was a NET LOSS. Inlining the 15-instr grad3 leaf
    // into the minecraft game's noise3 caller blocks grew the x86 ~2x (7370
    // vs 3541 bytes for the same loop region) because the leaf's FP regs
    // (s0-s3) contend with the caller's live set inside the 10-host-reg pool —
    // a BL_CALL flushes once around the call, but an inlined body spills
    // throughout. Game heightmap: 26.5ms/column → 37.4ms/column (-41%). Even
    // the ideal mirror workload (pure-ALU leaf, dedicated loop) was ~6%
    // slower. The correctness is proven (BRCOND_SKIP + the cur_pc
    // next_pc/verify/interp_only accounting), so it stays available for a
    // future regalloc change that can run the leaf with a fresh register
    // context.
    static const bool leaf_inline_enabled_ = dbg().enable_leaf_inline;
    bool has_inlined_leaf = false;  // cannot use contiguous interpreter step counts
    bool has_brcond_skip = false;   // blocks with BRCOND_SKIP skip optimize_ir (op-count stability)
    uint64_t loop_tail_end = 0;
    // A loop whose only inner branches are CBZ/CBNZ exits stays one block: the exits become mid-block exits (SideExit.cpp).
    // Not while the persistent cache records (or checks a recording): a block with a mid-block exit is not recordable, so the cache would
    // lose it, and the recording compile and its shifted proof compile must form blocks the same way.
    const bool side_exits_allowed = !dbg().no_side_exit && !dbg().no_selfloop && !dbg().jit_verify && !leaf_inline_enabled_ &&
                                    !(mt_active() && dbg().no_chain) && !recording_ && !record_oracle_;
    bool side_exit_scanned = false;
    std::vector<uint64_t> side_exit_pcs;
    // Lean first, Carry when hot (Carry/HotSide.cpp): with BIFROST_CARRY_AFTER above 0 a block gets Carry's translation only after it ran
    // that many entries as a Lean block. Recording and verification compiles never use Carry, so they never count either.
    const bool lean_first = dbg().carry && dbg().carry_after > 0 && !recording_ && !record_oracle_ && !dbg().jit_verify;
    const bool carry_hot = lean_first && core_->carry_hot_starts_.may_contain(start_pc) &&
                           with_table([&](const FrostJIT& t) { return t.carry_hot_.count(start_pc) != 0; });
    const bool carry_now = dbg().carry && (!lean_first || carry_hot);
    // Carry formation (on unless BIFROST_CARRY=0): past any forward conditional branch the block goes on along its fall-through, the taken side
    // becomes a mid-block exit, and the guest registers stay in host registers across what used to be a block edge.
    const bool carry_formation = carry_now && side_exits_allowed;
    int carry_exits = 0;
    // A block translated again after its profile (Carry/HotSide.cpp), or given Carry once it is hot, goes on through code that has a block of
    // its own by now, as a first translation does: otherwise the later translation, made when more of the code exists, comes out shorter.
    bool merge_known = carry_hot, profile_done = false;
    if (carry_formation && core_->carry_tripped_.may_contain(start_pc)) with_table([&](const FrostJIT& t) {
        merge_known = merge_known || t.carry_rounds_.count(start_pc) != 0;
        profile_done = t.carry_done_.count(start_pc) != 0;
    });
    // What the table says about a pc: no block starts there, or one does, and is a loop tail of this block with that many
    // instructions (0: it is not).
    enum { kNoBlock = -1 };
    auto block_at = [&](uint64_t pc) -> int32_t {
        const uint64_t at = fetch_address(pc);
        if (!core_->block_starts_.may_contain(at)) return kNoBlock;
        return with_table([&](const FrostJIT& t) -> int32_t {
            const auto known = t.blocks_.find(at);
            if (known == t.blocks_.end()) return kNoBlock;
            const BlockEntry& tail = known->second;
            const bool back_to_start = tail.chain_target_pc == start_pc ||
                (tail.has_taken_chain_slot && tail.taken_chain_target_pc == start_pc);
            return tail.fn && !tail.interp_only && !tail.has_call && !tail.has_svc && tail.ends_with_branch && back_to_start
                ? static_cast<int32_t>(tail.instr_count) : 0;
        });
    };
    uint64_t split_skip_pc = 0;  // a followed branch's target: its code is copied even when a block starts there
    bool followed_run = false;
    // A loop body up to twice the cap stays one block (selfloop_extent).
    int block_cap = max_block_insts;
    bool loop_probed = false;
    auto within_cap = [&] {
        if (instr_count < block_cap) return true;
        if (loop_probed) return false;
        loop_probed = true;
        const int n = selfloop_extent(start_pc, cur_pc, instr_count, 2 * max_block_insts);
        if (n > instr_count) block_cap = n;
        return instr_count < block_cap;
    };
    while (!block_ended && within_cap() &&
           !block_translation_budget_reached(ir_block, instr_count, g_alloc.next)) {
        // ── Block splitting at known entry points ──────────────────
        if (instr_count > 0 && cur_pc >= loop_tail_end && cur_pc != split_skip_pc && !merge_known) {
            // A previously compiled tail can make a short loop depend on entry order: splitting here hides its back-edge from the loop
            // optimizer. When that tail branches directly back to this block, recompile the bounded loop as one block (it may then
            // reach twice the cap, as selfloop_extent allows). The table's facts are only a growth hint: the actual words are
            // translated as usual, with contiguous code_words_, instruction counts and all complexity caps.
            // The same holds when the loop is cut into more than two pieces, for instance by a block before the loop that ran into it
            // and stopped at the cap: then the words themselves must show the branch back to this block (selfloop_extent).
            const int32_t tail_len = block_at(cur_pc);
            if (tail_len != kNoBlock) {
                int loop_len = tail_len > 0 ? 0 : selfloop_extent(start_pc, cur_pc, instr_count, 2 * max_block_insts);
                // A loop whose inner branches all leave it (they become mid-block exits) counts too.
                if (tail_len <= 0 && loop_len <= instr_count && side_exits_allowed && !side_exit_scanned) {
                    side_exit_scanned = true;
                    loop_len = side_exit_loop_extent(start_pc, 2 * max_block_insts, side_exit_pcs);
                }
                if (tail_len > 0 && tail_len <= 2 * max_block_insts - instr_count) {
                    loop_tail_end = cur_pc + static_cast<uint64_t>(tail_len) * 4;
                    block_cap = std::max(block_cap, instr_count + tail_len);
                    loop_probed = true;
                } else if (loop_len > instr_count) {
                    loop_tail_end = cur_pc + static_cast<uint64_t>(loop_len - instr_count) * 4;
                    block_cap = std::max(block_cap, loop_len);
                    loop_probed = true;
                } else {
                    core_->block_profile.entry_point++;
                    chain_target_pc_ = cur_pc;
                    break;
                }
            }
        }
        uint32_t inst;
        try {
            inst = emu.mem().fetch_inst(fetch_address(cur_pc));
        } catch (...) { core_->block_profile.decode_fail++; break; }
        DecodedInst d;
        if (!decode(d, inst)) { core_->block_profile.decode_fail++; break; }
        // ── Leaf inlining (before the normal BL translation) ───────
        if (d.cls == InstClass::BL && leaf_inline_enabled_ && !bl_call_disabled_) {
            uint64_t target = cur_pc + static_cast<uint64_t>(d.imm);
            jit_analysis::LeafScanResult scan = jit_analysis::leaf_scan(emu, target);
            if (dbg().debug_inline) {
                fprintf(stderr, "[leaf] pc=0x%llx bl->0x%llx scan.size=%d has_branch=%d\n",
                        (unsigned long long)cur_pc, (unsigned long long)target,
                        scan.size, (int)scan.has_branch);
            }
            if (scan.size > 0) {
                // Translate the leaf body into a temp block first; splice
                // into ir_block only on success (keeps the LR store + partial
                // leaf out of the block if anything goes wrong).
                IRBlock leaf_block;
                leaf_block.start_pc = target;
                uint64_t lp = target;
                uint64_t lend = target + static_cast<uint64_t>(scan.size) * 4;
                int leaf_count = 0;
                bool leaf_ok = true;
                while (lp < lend && leaf_ok) {
                    uint32_t li;
                    try {
                        li = emu.mem().fetch_inst(lp);
                    } catch (...) { leaf_ok = false; break; }
                    DecodedInst ld;
                    if (!decode(ld, li)) { leaf_ok = false; break; }
                    if (ld.cls == InstClass::RET) break;  // leaf end (not translated)
                    if (ld.cls == InstClass::Bcond) {
                        // d.imm is the full relative offset in bytes
                        // (target = pc + imm, mirroring the interp).
                        uint64_t bt = lp + static_cast<uint64_t>(ld.imm);
                        size_t skip_idx = leaf_block.insts.size();
                        size_t region_start = skip_idx + 1;
                        emit_brcond_skip(leaf_block,
                                           static_cast<uint8_t>(ld.cond & 0xF),
                                           lp);
                        has_brcond_skip = true;
                        // Translate the not-taken region [lp+4, bt) inline.
                        uint64_t rp = lp + 4;
                        while (rp < bt && leaf_ok) {
                            uint32_t ri;
                            try {
                                ri = emu.mem().fetch_inst(rp);
                            } catch (...) { leaf_ok = false; break; }
                            DecodedInst rd;
                            if (!decode(rd, ri)) { leaf_ok = false; break; }
                            translate_to_ir(leaf_block, rd, rp);
                            leaf_count++;
                            rp += 4;
                        }
                        if (!leaf_ok) break;
                        // Patch the skip's region size (in IR ops) now that
                        // the region has been translated.
                        uint64_t region_ops = leaf_block.insts.size() - region_start;
                        leaf_block.insts[skip_idx].set_skip_count(region_ops);
                        leaf_count++;  // the branch instruction itself
                        lp = bt;
                        continue;
                    }
                    translate_to_ir(leaf_block, ld, lp);
                    leaf_count++;
                    lp += 4;
                }
                if (leaf_ok && leaf_count == scan.size) {
                    // Inline: LR = bl_pc+4, then the leaf body, then continue
                    // the caller at cur_pc+4.
                    uint16_t lr = load_imm(ir_block, cur_pc + 4);
                    store_arm_reg(ir_block, 30, lr);
                    ir_block.insts.insert(ir_block.insts.end(),
                                          leaf_block.insts.begin(),
                                          leaf_block.insts.end());
                    instr_count += leaf_count;
                    ir_block.count = instr_count;
                    has_inlined_leaf = true;
                    inlined_ranges_.emplace_back(target, leaf_count);
                    core_->block_profile.leaf_inlined++;
                    if (dbg().debug_inline)
                        fprintf(stderr, "[leaf] INLINED bl@0x%llx -> 0x%llx (%d instrs)\n",
                                (unsigned long long)cur_pc, (unsigned long long)target,
                                leaf_count);
                    cur_pc += 4;  // caller continuation after the BL
                    continue;
                }
                if (dbg().debug_inline)
                    fprintf(stderr, "[leaf] REJECTED bl@0x%llx -> 0x%llx leaf_ok=%d count=%d/%d\n",
                            (unsigned long long)cur_pc, (unsigned long long)target,
                            (int)leaf_ok, leaf_count, scan.size);
                // Fall through to the normal BL_CALL path (partial leaf
                // IR is discarded — it lived only in leaf_block).
            }
        }
        bool will_call_interp = jit_analysis::instr_will_call_interp(d);
        if (will_call_interp && call_interp_count >= MAX_CALL_INTERP_PER_BLOCK && instr_count > 0) {
            // Split here — the next instruction starts a new block.
            core_->block_profile.call_interp_cap++;
            chain_target_pc_ = cur_pc;
            break;
        }
        bool side_exit_here = false;
        bool carry_formed_here = false;
        uint64_t follow_to = 0;
        if (side_exits_allowed && (d.cls == InstClass::CBZ || d.cls == InstClass::CBNZ || d.cls == InstClass::TBZ ||
                                   d.cls == InstClass::TBNZ || d.cls == InstClass::Bcond)) {
            if (!side_exit_scanned) {
                side_exit_scanned = true;
                const int n = side_exit_loop_extent(start_pc, 2 * max_block_insts, side_exit_pcs);
                if (n > 0) {
                    block_cap = std::max(block_cap, n);
                    loop_probed = true;
                }
            }
            side_exit_here = std::find(side_exit_pcs.begin(), side_exit_pcs.end(), cur_pc) != side_exit_pcs.end();
            if (!side_exit_here && carry_formation && d.imm > 0 && carry_exits < kCarryMaxExits && instr_count + 2 < max_block_insts) {
                side_exit_here = true;
                carry_formed_here = true;
                ++carry_exits;
            }
        }
        bool ends = translate_to_ir(ir_block, d, cur_pc);
        // A B.cond right after an FP_CMP is one only as an exit of a loop that then stays one block: the compare leaves
        // SUB-convention host flags for it instead of the raw ucomis flags it fuses with a block-ending branch (FP_CMP in
        // FloatArithmetic.cpp checks the branch's aux), which costs a few instructions per compare. Outside a loop that cost
        // is not won back (collide kernel +3.7% cycles), so a Carry-formed branch there stays a block end.
        const IROp last_op = ir_block.insts.empty() ? IROp::NOP : ir_block.insts.back().op;
        const bool after_fp_cmp = ir_block.insts.size() >= 2 && ir_block.insts[ir_block.insts.size() - 2].op == IROp::FP_CMP;
        if (side_exit_here && ends && (last_op == IROp::BRCOND_ZERO || last_op == IROp::BRCOND_BIT ||
                                       (last_op == IROp::BRCOND && (!after_fp_cmp || !carry_formed_here)))) {
            IRInst& branch = ir_block.insts.back();
            CarryExit exit{cur_pc, cur_pc + 4, carry_formed_here, false};
            // The profile said this branch is taken more often than not: the block goes on at its target, and the exit leaves on the other side.
            if (carry_formed_here && !dbg().no_carry_follow && core_->carry_tripped_.may_contain(cur_pc) &&
                with_table([&](const FrostJIT& t) { return t.carry_follow_taken_.count(cur_pc) != 0; })) {
                const uint64_t taken_pc = cur_pc + static_cast<uint64_t>(d.imm);
                bool flipped = false;
                if (branch.op == IROp::BRCOND_ZERO) {
                    BrCondZeroParams p = branch.brcond_zero_params();
                    p.cond ^= 1; p.target = cur_pc + 4;
                    branch = IRInst::make_brcond_zero(branch.src1, p, branch.arm_pc);
                    flipped = true;
                } else if (branch.op == IROp::BRCOND_BIT) {
                    BrCondBitParams p = branch.brcond_bit_params();
                    p.cond ^= 1; p.target = cur_pc + 4;
                    branch = IRInst::make_brcond_bit(branch.src1, p, branch.arm_pc);
                    flipped = true;
                } else if (branch.op == IROp::BRCOND && branch.brcond_params().cond < 14) {
                    BrCondParams p = branch.brcond_params();
                    p.cond ^= 1; p.target = cur_pc + 4;
                    branch = IRInst::make_brcond(p, branch.arm_pc);
                    flipped = true;
                }
                if (flipped) { exit.cont = taken_pc; exit.flipped = true; follow_to = taken_pc; }
            }
            branch.aux = 1;  // a mid-block exit: the block goes on
            carry_exits_.push_back(exit);
            ends = false;
            block_has_side_exit_ = true;
        }
        if (will_call_interp) call_interp_count++;
        // Track BL_CALL count for block splitting (BLR_CALL too — both
        // keep the block alive past the call and grow register pressure).
        if (d.cls == InstClass::BL || d.cls == InstClass::BLR) bl_call_count++;
        block_words_.push_back(inst);
        instr_count++;
        ir_block.count = instr_count;
        if (followed_run) ++inlined_ranges_.back().second;
        if (ends) {
            core_->block_profile.natural_branch++;
            block_ended = true;
        }
        else {
            if (bl_call_count >= MAX_BL_CALL_PER_BLOCK) {
                core_->block_profile.bl_call_cap++;
                // The block's next pc is the first untranslated instruction: a block that is not contiguous (an inlined leaf
                // or a followed branch) takes it from cur_pc, so move it past the call before leaving the loop.
                cur_pc = follow_to ? follow_to : cur_pc + 4;
                if (follow_to) has_inlined_leaf = true;
                chain_target_pc_ = cur_pc;
                break;
            }
            if (follow_to) {
                // The code from here is not contiguous with the block start: like an inlined leaf, it is a range of its own
                // for invalidation, and the block's next pc is where the last instruction left cur_pc.
                cur_pc = follow_to;
                split_skip_pc = follow_to;
                followed_run = true;
                has_inlined_leaf = true;
                inlined_ranges_.emplace_back(follow_to, 0);
            } else {
                cur_pc += 4;
            }
        }
    }
    const bool size_limited = instr_count >= max_block_insts ||
        block_translation_budget_reached(ir_block, instr_count, g_alloc.next);
    if (size_limited) core_->block_profile.max_size++;
    if (instr_count == 0) {
        make_executable();  // W^X: balance the make_writable() at entry
        return nullptr;
    }
    // ── glibc malloc/free freelist quarantine (Track A) ────────────
    // The JIT has a known register-state corruption entering glibc's
    // malloc/free safe-linked freelist code (PROTECT_PTR head reads as 0,
    // corrupting the heap). Blocks inside glibc's allocator hot region
    // run via the interpreter, which is the correct baseline. The region
    // is matched by name + file offset so it survives ASLR.
    static const bool qt_quarantine_ = dbg().malloc_interp;
    if (qt_quarantine_) {
        if (emu.dyn_linker()) {
            uint64_t off = emu.dyn_linker()->object_relative_offset(start_pc, "libc");
            // malloc/free/calloc/realloc + internal _int_malloc/_int_free.
            if (off != ~uint64_t(0) && off >= 0x90480 && off <= 0x92800) {
                BlockEntry entry;
                entry.fn = nullptr;
                entry.interp_only = true;
                entry.interp_only_count = instr_count;
                entry.ends_with_branch = ir_block.ends_with_branch;
                entry.chain_target_pc = 0;
                entry.chained = false;
                entry.instr_count = instr_count;
                entry.verified_once = true;  // interp-only: no verify
                attach_code_words(entry, !has_inlined_leaf);
                publish_or_stage(start_pc, entry);
                core_->blocks_translated++;
                core_->block_profile.interp_only++;
                make_executable();  // W^X: balance the make_writable() at entry
                return nullptr;
            }
        }
    }
    // ── Heuristic: skip JIT for CALL_INTERP-heavy blocks ──────────
    // The JIT's per-CALL_INTERP overhead (flush all vregs + push 2 regs +
    // call interpreter + pop 2 regs + reload) is ~20 instructions. For
    // blocks where CALL_INTERP dominates (more than half the instructions
    // are interpreter fallbacks), the pure interpreter is faster — it
    // skips the prologue/epilogue/dispatch entirely.
    //
    // refined from "any CALL_INTERP → interp_only" to
    // "CALL_INTERP-heavy → interp_only". The old heuristic was too
    // aggressive — a block with 10 native ops and 1 CALL_INTERP would
    // skip JIT entirely, losing the 10 native ops' speedup. Now we only
    // fall back to interpreter when CALL_INTERP is the majority.
    //
    // This fixes the long-double multiply/divide hang: __multf3/__divtf3
    // are ~82-instruction soft-float routines split into ~20 tiny blocks
    // by the MAX_CALL_INTERP_PER_BLOCK=2 splitter. The JIT was 100-200x
    // slower than the interpreter for these, causing effective hangs on
    // jit_block_split.elf and jit_fp_scalar.elf with --jit.
    //
    // Interp-only blocks are cached (so we skip the re-decode cost on
    // cache hits) and run exactly instr_count interpreter steps.
    // ── interp_only decision ────────────────────────────────────────
    // Blocks whose instructions are mostly CALL_INTERP fallbacks
    // run entirely via the interpreter — cached, so the
    // decode cost is skipped on hits. The heuristic call_interp_count
    // OVER-predicts (it fires for FP_SCALAR/SIMD_DP ops that the IR
    // translator actually handles natively, e.g. FMOV/FCVT/FADD), which
    // demoted tiny native FP blocks to the interpreter (~2x slower) and
    // split FP-heavy blocks every 2 instructions. base the
    // decision on the ACTUAL number of CALL_INTERP ops in the generated
    // IR instead — only blocks that genuinely run the interpreter get
    // demoted. Native FP blocks now stay in the JIT.
    int actual_call_interp = 0;
    for (auto& ir_inst : ir_block.insts) {
        if (ir_inst.op == IROp::CALL_INTERP) actual_call_interp++;
    }
    // Inlined-leaf blocks stay in the JIT: their instr_count is NOT a
// contiguous guest-pc count (the inlined leaf body + implicit BL/RET
// break the start_pc + count*4 model), so the interp_only step-count
// semantics don't apply. The
// inlined body is native by construction (leaf scan rejects memory,
// calls, stack, and system ops); CALL_INTERP-heavy caller code still
// splits naturally via MAX_CALL_INTERP_PER_BLOCK. If the block is
// nonetheless demoted (defensive), the count below would run the wrong
// number of interpreter steps — so never demote inline blocks.
bool demote_interp = false;
if (!has_inlined_leaf) {
    demote_interp = actual_call_interp > 0 && actual_call_interp * 2 > instr_count;
}
if (demote_interp) {
        if (dbg().class_prof) {
            static uint64_t dump_ct = 0;
            if (++dump_ct <= 300) {
                std::string cls_list;
                for (int k = 0; k < instr_count; k++) {
                    try {
                        uint32_t raw = emu.mem().fetch_inst(start_pc + 4ull * k);
                        DecodedInst dd;
                        decode(dd, raw);
                        char buf[64];
                        snprintf(buf, sizeof(buf), " %d:%d/%08x", k, (int)dd.cls, raw);
                        cls_list += buf;
                    } catch (...) {
                        cls_list += " X";
                    }
                }
                fprintf(stderr, "[interp_only] pc=0x%llx n=%d aci=%d heur=%d%s\n",
                        (unsigned long long)start_pc, instr_count, actual_call_interp,
                        call_interp_count, cls_list.c_str());
            }
        }
        BlockEntry entry;
        entry.fn = nullptr;
        entry.interp_only = true;
        entry.interp_only_count = instr_count;
        entry.ends_with_branch = ir_block.ends_with_branch;
        entry.chain_target_pc = 0;
        entry.chained = false;
        entry.instr_count = instr_count;
        entry.verified_once = true;  // skip verify for interp-only
        attach_code_words(entry, !has_inlined_leaf);
        publish_or_stage(start_pc, entry);
        core_->blocks_translated++;
        core_->block_profile.interp_only++;
        make_executable();  // W^X: balance the make_writable() at entry
        return nullptr;
    }
    // mode (which re-runs the interpreter for instr_count steps). With
    // BL_CALL, the JIT block executes MORE ARM instructions than
    // instr_count (the called functions run inside jit_call_helper).
    // The interpreter re-run would only do instr_count steps, missing
    // the called functions, causing false divergences. Mark as
    // verified_once to skip verify for BL_CALL blocks.
    // IR ops (not just BL instructions). When BL_CALL is disabled,
    // BL ends the block (like before), so verify is safe.
    // CALL_INTERP blocks can't be verified because the JIT flushes vregs
    // to cpu.regs[] before calling the interpreter, but the verify mode
    // restores the pre-JIT state for the interpreter re-run. This causes
    // false-positive divergences that compound and break programs like
    // curl. The JIT's output is correct — the verify mode's re-run is wrong.
    bool has_bl_call = false;
    bool has_call_interp = false;
    bool has_svc = false;
    for (auto& ir_inst : ir_block.insts) {
        if (ir_inst.op == IROp::BL_CALL || ir_inst.op == IROp::BLR_CALL) { has_bl_call = true; break; }
        if (ir_inst.op == IROp::CALL_INTERP) { has_call_interp = true; }
    }
    // SVC must be scanned in its own loop: the loop above breaks on the first
    // BL_CALL/BLR_CALL, so a block that ends `bl foo; ...; svc #0` (BL_CALL
    // does not end the block, SVC does) would leave has_svc false and let
    // verify re-execute a non-idempotent syscall on the interp re-run.
    for (auto& ir_inst : ir_block.insts) {
        if (ir_inst.op == IROp::SVC) { has_svc = true; break; }
    }
    // ── Optimize the IR ──────────────────────────────────────────
    // Skip optimization for blocks containing BRCOND_SKIP: optimize_ir's
    // DCE could erase pure-dead ops inside the skip region, which would
    // invalidate the region's op count stored in the BRCOND_SKIP imm (the
    // compile-loop fixup target is an IR op index). The inlined bodies are
    // already tight native FP/GPR code; skipping the pass costs little.
    static bool no_opt_ = dbg().no_opt;
    if (!no_opt_ && !has_brcond_skip) optimize_ir(ir_block);
    // Per-op IR parameter contract check (only migrated ops; see IR.hpp).
    // Validates what codegen is about to consume, after the optimizer.
    if (dbg().ir_validate) validate_ir_block(ir_block);
    if (profile_sections_active_ && dbg().pc_hist) note_carry_block(start_pc, ir_block);
    static bool dump_ir_ = dbg().jit_dump;
    // BIFROST_DUMP_PC=0x... restricts the IR dump to a single block pc
    // (useful when BIFROST_JIT_DUMP would flood with thousands of blocks).
    static const uint64_t dump_pc_ = dbg().dump_pc;
    if ((dump_ir_ && (!dump_pc_ || start_pc == dump_pc_)) || start_pc == force_dump_pc_.load()) {
        fprintf(stderr, "══ Block @ 0x%llx (%d ARM instrs) ══\n",
                static_cast<unsigned long long>(start_pc), instr_count);
        dump_ir(ir_block);
    }
    // ── Compute stack size and pre-allocate vreg slots ────────────
    // Pre-scan IR to find all scratch vregs (33+) and assign each a
    // fixed stack slot. This avoids the lazy allocation mismatch between
    // the pre-computed stack size and the runtime slot counter.
    //
    // max_vreg is not capped: blocks with many ARM instructions (e.g., __multf3's 82-instr block) have vregs up to 317+,
    // and a vreg whose slot is allocated lazily beyond the pre-allocated stack frame would corrupt the stack.
    int max_vreg = 33;
    for (auto& inst : ir_block.insts) {
        if (inst.dest > max_vreg) max_vreg = inst.dest;
        if (inst.src1 > max_vreg) max_vreg = inst.src1;
        if (inst.src2 > max_vreg) max_vreg = inst.src2;
        // No op keeps a vreg in aux today (SIMD ops store element and lane numbers there), but a vreg the
        // pre-scan misses gets a LAZY slot (-8 * num_stack_slots_++) past the pre-allocated frame
        // (vreg_stack_slot in RegisterAllocator.cpp), and under chain-skip's fixed 32 KB frame that writes past
        // the frame. Defensive: cover it, so an op that does put a vreg in aux needs no new scan.
        if (inst.aux > max_vreg) max_vreg = inst.aux;
    }
    // Bounds-check: vreg arrays are fixed-size (4096). A pathological block
    // could exceed this, silently overflowing vreg_slot_[] / vreg_home_[] /
    // vreg_dirty_[]. Cap max_vreg and emit a warning to stderr the first
    // time this happens (the block will still run via CALL_INTERP fallback
    // for the overflowed vregs, which is correct but slow).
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
    prev_max_vreg_ = 4095;  // until this compile ends well: one that stops early leaves mappings the next must clear
    // Pre-assign stack slots: vreg 33 → slot -8, vreg 34 → slot -16, etc.
    for (int v = 33; v <= max_vreg; v++) {
        vreg_slot_[v] = -8 * (v - 32);
    }
    num_stack_slots_ = max_vreg - 32;
    if (num_stack_slots_ < 1) num_stack_slots_ = 1;
    uint32_t stack_bytes = static_cast<uint32_t>(num_stack_slots_ * 8 + 64) & ~15U;
    // ── Vector register cache pre-scan ─────────────────────────────
    // Lean allocates vectors on demand under pressure, with a stable hot
    // loop core. Incompatible operations synchronize the vector file locally.
    vec_cache_may_enable(ir_block);
    // Scalar-FP cache (lo-only): only when the vec cache is NOT active for
    // this block — the two are exclusive (both pin into XMM3-15 and share
    // cpu.v_lo, so a block is either vector-cached or scalar-FP-cached).
    if (!vec_cache_active_) fp_cache_may_enable(ir_block);
    // The profile of a block with exits Carry formed (Carry/HotSide.cpp), unless it had its rounds.
    if (carry_formation && !dbg().no_carry_follow && block_has_side_exit_ && !profile_done) {
        int n = 0;
        bool fits = true;
        for (const CarryExit& e : carry_exits_)
            if (e.eligible) { ++n; fits &= e.pc >= start_pc && e.pc - start_pc < UINT32_MAX; }
        if (n > 0 && n <= kCarryMaxExits && fits) {
            carry_profiles_.emplace_back();
            core_->carry_profiled.fetch_add(1, std::memory_order_relaxed);
            carry_profile_ = &carry_profiles_.back();
            carry_profile_->block_pc = start_pc;
            carry_profile_->budget = kCarryProfileBudget;
            for (const CarryExit& e : carry_exits_) {
                if (!e.eligible) continue;
                carry_profile_->branch_off[carry_profile_->exits] = static_cast<uint32_t>(e.pc - start_pc);
                if (e.flipped) carry_profile_->flipped |= static_cast<uint8_t>(1u << carry_profile_->exits);
                ++carry_profile_->exits;
            }
        }
    }
    // ── Prologue ─────────────────────────────────────────────────
    emit_push(RBX); emit_push(RBP); emit_push(R12);
    emit_push(R13); emit_push(R14); emit_push(R15);
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xE5); // mov rbp, rsp
emit_byte(0x48); emit_byte(0x81); emit_byte(0xEC);
    // Chain-skip (BIFROST_CHAIN_SKIP=1): allocate ONE unified 32 KB frame
    // instead of a per-block stack_bytes frame. Chain successors jump to
    // this block's body WITHOUT pushing/allocating, so they reuse this
    // block's frame — and this block may itself have been chained into
    // from a predecessor whose frame is identical. The 32 KB ceiling
    // (max_vreg 4095 × 8 B) is never exceeded: vreg_slot_ offsets for a
    // block are always ≤ its own max_vreg, and the pre-scan below caps at
    // 4095. Disabled mode keeps the old per-block frame.
    emit_u32(chain_skip_enabled() ? kChainSkipFrameBytes : stack_bytes);
    emit_byte(0x48); emit_byte(0x89); emit_byte(0xFB); // mov rbx, rdi
    // Stash the Emulator* in CPU::jit_emu. R14 is then FREE
    // for vreg allocation in every block — all emu-consuming codegen sites
    // load emu from there instead of R14. RSI still holds
    // emu at this point (entry arg), untouched since the prologue started.
    emit_store_emu(RSI);
    // R10 holds the window base for the whole chain: loaded here, by the cold entry only. A chain edge enters past this
    // point, so every path that continues in generated code after a call must leave R10 intact (the call sites push and pop it).
    if (window_base_)
        emit_mov_imm64(WIN_REG, reinterpret_cast<uint64_t>(window_base_)), note_host_reloc(HostReloc::Window);
    // Chain-skip entry (BIFROST_CHAIN_SKIP=1): recorded here, BEFORE the
    // vector-cache prologue loads. Chain edges jump to
    // this offset, skipping the predecessor's frame teardown and THIS
    // block's push/frame/reg-setup (~17 instructions) while still
    // re-running the vec loads: a chain successor must pin the CURRENT
    // guest vectors (the predecessor's epilogue wrote its dirty vectors
    // back to cpu.v_lo/v_hi). R10 is not reloaded: it is the window base
    // from the cold entry (loaded above). RBX needs no
    // setup — it holds cpu persistently across the chain edge (reserved
    // reg). R14 is allocatable, so emu does NOT flow through
    // a register: the predecessor's epilogue set RSI=emu from CPU::jit_emu,
    // and a successor that skips its own prologue still reads it. Disabled mode leaves
    // chain_entry_off_ unused (chain slots patch to fn instead).
    //
    // A predecessor's patched slot skips its PC store (defer_pc_store), so
    // the entry published for a block that calls out of generated code sets
    // cpu.pc itself; RAX is free here on every entry. The dispatcher's entry
    // falls through it with the same value.
    // Only blocks expected to call out get it inline: these ops' emitters
    // stay inside generated code (guarded accesses reach helpers only through
    // exits that set cpu.pc themselves). The list is a size prediction, not
    // the contract: a block that calls out without the inline store gets the
    // same store in a stub after its code (see block_calls_out_ below).
    chain_entry_pc_off_ = SIZE_MAX;
    // Register passing (BIFROST_CARRY, RegisterPassing.cpp): a block that is not a loop (its pins own R12-R15) and whose entry runs
    // nothing a register entry would skip (the block trace, a native libc diversion) loads the guest registers it
    // reads first at its entry, and a chain edge whose predecessor already holds them enters past those loads (statistics count past them).
    bool rp_possible = false;
    {
        bool loop_block = false;
        if (!ir_block.insts.empty()) {
            const IRInst& last = ir_block.insts.back();
            loop_block = (last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT) &&
                         last.branch_target() == start_pc;
        }
        const bool rp_eligible = !dbg().no_reg_pass && chain_skip_enabled() && !loop_block && !recording_ && !record_oracle_ &&
                                 !dbg().jit_verify && !dbg().jit_slow_stores &&
                                 !bifrost::DebugFlags::in_ranges(dbg().block_trace, start_pc) &&
                                 !(!dbg().no_native_libc && fault_sites_ && emu.native_libc().find(start_pc) != NativeLibcKind::None);
        rp_possible = carry_now && rp_eligible;
        if (rp_possible) {
            rp_prepare_hints(ir_block, start_pc);
            rp_select_entry(ir_block, start_pc);
            rp_entry_ = rp_entry_n_ > 0;
        }
        // A Lean block that Carry would translate differently (a register entry, or formation outside a loop: a loop that stays one
        // block comes out the same) counts its entries towards its Carry translation (emit_carry_budget_check, carry_promote).
        if (lean_first && !carry_hot && (rp_eligible || (side_exits_allowed && !loop_block))) {
            lean_budgets_.push_back(static_cast<int32_t>(dbg().carry_after));
            lean_budget_ = &lean_budgets_.back();
            core_->lean_budgeted.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (defer_pc_store()) {
        bool may_call_out = false;
        for (const IRInst& inst : ir_block.insts) {
            switch (inst.op) {
                case IROp::NOP: case IROp::IMM: case IROp::MOV:
                case IROp::LOAD_REG: case IROp::STORE_REG:
                case IROp::LOAD_MEM: case IROp::STORE_MEM:
                case IROp::ADD: case IROp::SUB: case IROp::MUL:
                case IROp::AND: case IROp::OR: case IROp::XOR:
                case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
                case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
                case IROp::ADDS: case IROp::SUBS: case IROp::TST:
                case IROp::CSEL: case IROp::UBFM: case IROp::SBFM:
                case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                case IROp::BR: case IROp::BRCOND: case IROp::BRCOND_FALLTHRU:
                    break;
                default:
                    may_call_out = true;
                    break;
            }
            if (may_call_out) break;
        }
        // A register-entry block stores the pc after its entry loads, so both entries run it once.
        rp_pc_store_ = may_call_out && rp_entry_;
        if (may_call_out && !rp_entry_) {
            chain_entry_pc_off_ = code_buf_used_;
            emit_mov_imm_to_rax(start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
        }
    } else {
        rp_pc_store_ = false;
    }
    chain_entry_off_ = code_buf_used_;
    if (rp_pc_store_) chain_entry_pc_off_ = chain_entry_off_;
    current_block_instr_count_ = ir_block.count;
    // -v / BIFROST_STATS_PERIOD: count this entry's guest instructions, after chain_entry_off_ so chain-skip
    // edges count too.
    if (!rp_entry_) {  // a register-entry block counts past its entry loads
        emit_carry_budget_check();
        emit_guest_stat(static_cast<uint32_t>(ir_block.count));
    }
    // BIFROST_BLOCK_TRACE: log every cold and chained entry. It runs before anything is cached, so the
    // caller-saved vreg registers are free; WIN_REG is not (the cold prologue loaded it above and a memory guard
    // reads it), so the call saves it like every other call site that continues in generated code.
    // Self-loop iterations re-enter past the prologue and are not logged.
    if (bifrost::DebugFlags::in_ranges(dbg().block_trace, start_pc)) {
        emit_mov_reg(RDI, CPU_REG);
        emit_mov_imm64(RSI, start_pc);
        emit_mov_imm64(RDX, ir_block.fwd_enabled ? 1 : 0);
        emit_push(WIN_REG);
        emit_call_aligned(&jit_trace_block_entry, 1);
        emit_pop(WIN_REG);
    }
    // A guest memcpy/memmove/memset (recorded by the loader, NativeLibc.hpp): large calls leave for the host's routine.
    // Not under differential replay (the replay would re-run the guest routine for one block and diverge), store
    // tracing, or a shifted proof compile (its pc is not the registered one, so the block is not cached).
    if (!dbg().no_native_libc && !dbg().jit_verify && !dbg().jit_slow_stores && !dbg().need_store_pc() &&
        fault_sites_ && !record_oracle_) {
        const NativeLibcKind libc_kind = emu.native_libc().find(start_pc);
        if (libc_kind != NativeLibcKind::None) emit_native_libc_entry(start_pc, static_cast<uint32_t>(libc_kind));
    }
    // Vector cache prologue loads MUST be emitted before block_body_start_off_
    // is recorded: self-loop re-entry jumps directly to the body start, so
    // these loads run only on cold entry (dispatcher / chain entry) and the
    // pinned XMM regs persist as loop-carried state across iterations.
    if (rp_entry_) {
        // The loads of the registers a predecessor may pass, then the register entry: the pc store (a block that calls out) and the
        // vector loads run on both entries.
        rp_emit_entry_loads();
        regs_entry_off_ = code_buf_used_;
        emit_carry_budget_check();
        emit_guest_stat(static_cast<uint32_t>(ir_block.count));
        if (rp_pc_store_) {
            emit_mov_imm_to_rax(start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
        }
    }
    vec_emit_prologue_loads();
    // ── Phase 2 loop-carried arch GPR pinning (self-loop blocks) ──────
    // For a self-loop block (last op BRCOND/BRCOND_ZERO/BRCOND_BIT taken to
    // our own start_pc), up to four arch GPRs — first of all the loop-carried
    // ones, READ before they are WRITTEN in each iteration — are PINNED to fixed
    // callee-saved regs (R12-R15) for the whole loop (select_arch_pins). The prologue preloads them from
    // cpu.regs[] once (cold/chain entry); STORE_REG refreshes the pin each
    // iteration; the self-loop back-edge jumps to block_body_start_off_ PAST
    // these preloads, so the pinned values survive in the registers —
    // eliminating the store→cpu.regs[]→load round trip every iteration pays
    // for its loop-carried state (bench_mips: x1/x2/x3/x4). The pinned regs
    // are excluded from the allocator pool (pinned_host_regs_), so nothing
    // else can claim them mid-loop.
    //
    // Eligibility (conservative — an un-pinned vreg is just a missed
    // optimization; an incorrectly pinned one is a miscompile):
    //   * the block actually gets the self-loop slot (is_selfloop &&
    //     !BIFROST_NO_SELFLOOP, plus chaining enabled in MT — mirrors Branch.cpp).
    //   * no call-like ops (CALL_INTERP/BL_CALL/BLR_CALL/SVC/BR): those run
    //     interpreter/guest code that writes cpu.regs[] DIRECTLY without a
    //     STORE_REG, so the pin would hold a stale value and a later
    //     LOAD_REG would read it.
    //   * the arch vreg is written ONLY via STORE_REG (FP_F2I_FIXED /
    //     FMOV_F2G write arch dests directly through store_reg_to_vreg,
    //     bypassing pin maintenance).
    //   * any register qualifies: READ (LOAD_REG src1 or STORE_REG src1) before
    //     its first write (loop-carried), never written (loop-invariant), or
    //     written first. The last needs no value across the back edge, but a
    //     fault before the write must show the previous iteration's value, so
    //     without a pin it costs a store per iteration. BIFROST_NO_PIN_INPLACE
    //     leaves the written-first ones out.
    {
        for (int i = 0; i < 32; i++) arch_pin_[i] = -1;
        pinned_host_regs_ = 0;
        keep_store_dest_ = false;
        bool no_selfloop = (mt_active() && dbg().no_chain) ||
            dbg().no_selfloop;
        bool is_selfloop = false;
        if (!ir_block.insts.empty()) {
            const IRInst& last = ir_block.insts.back();
            is_selfloop = (last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO ||
                           last.op == IROp::BRCOND_BIT) && last.branch_target() == start_pc;
        }
        if (is_selfloop && !no_selfloop && !dbg().no_pin &&
            !dbg().jit_verify) {
            // Pinning is disabled under BIFROST_JIT_VERIFY: verify mode
            // un-patches the self-loop slot, so the taken back-edge returns
            // to the dispatcher and re-runs the prologue — whose preloads
            // would read STALE cpu.regs[] for the DEFERRED pins (the
            // deferral assumes the tight jmp-to-body loop). Compiling the
            // block without pins restores the eager-store behavior the
            // verifier compares against.
            bool has_call = false;
            for (const IRInst& inst : ir_block.insts) {
                if (inst.op == IROp::SVC || inst.op == IROp::BR ||
                    inst.op == IROp::BL_CALL || inst.op == IROp::BLR_CALL ||
                    inst.op == IROp::CALL_INTERP) {
                    has_call = true;
                    break;
                }
            }
            if (!has_call) {
                select_arch_pins(ir_block.insts);
                keep_store_dest_ = true;
            }
        }
    }
    rp_mirrors_ = rp_possible && !keep_store_dest_;
    if (!rp_mirrors_) rp_clear_hints();
    // Emit the pin preloads (cpu.regs[a] → pin reg) right after the vec
    // prologue loads — after chain_entry_off_ (so chain entries run them)
    // but before block_body_start_off_ (the self-loop back-edge jumps there,
    // preserving the pins as loop-carried state). Register the mapping so
    // body reads of the pinned vreg (LOAD_REG/STORE_REG src1) reuse the pin
    // directly. The value is CLEAN: it mirrors cpu.regs[a] exactly. Raise
    // max_vreg_ too: readers trust vreg_home_[v] only for v <= max_vreg_,
    // and a pin read before any allocation (scvtf of a counter as the first
    // op) would otherwise load cpu.regs[a], which a back-edge leaves stale.
    for (int a = 0; a <= 30; a++) {
        if (arch_pin_[a] >= 0) {
            emit_load_arm(arch_pin_[a], a);
            vreg_home_[a] = arch_pin_[a];
            reg_vreg_[arch_pin_[a]] = a;
            vreg_dirty_[a] = false;
            vreg_last_use_[a] = ++regalloc_lru_counter_;
            if (a > max_vreg_) max_vreg_ = a;
        }
    }
    // A published MT self-loop checks the callback sentinel once per entry here, past the pin preloads and before
    // the body start the back edge jumps to, so an iteration pays no compare for it.
    if (!ir_block.insts.empty() && mt_active() && !dbg().no_selfloop && !dbg().no_chain) {
        const IRInst& last = ir_block.insts.back();
        if ((last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT) &&
            last.branch_target() == start_pc) {
            emit_selfloop_stop_entry_check(start_pc);
            selfloop_stop_hoisted_ = true;
        }
    }
    // Record the block body start offset (after prologue). Used for
    // self-loop chaining: the selfloop slot is patched to jmp here.
    block_body_start_off_ = code_buf_used_;
    // ── Compute liveness: for each vreg, find the last op that uses it ──
    // This lets us free host regs of dead vregs immediately after their
    // last use, instead of keeping them cached until eviction. Without
    // this, the register allocator treats all vregs as live until the end
    // of the block, causing unnecessary spills when register pressure is
    // high (e.g., 5+ live vregs but 10 host regs, with 4+ dead vregs
    // occupying the other regs).
    //
    // Only scratch vregs (33+) are tracked for killing. ARM reg vregs
    // (0-31) represent architectural state that must be flushed to
    // cpu.regs[] at the epilogue — killing a dirty ARM reg vreg early
    // would lose its value before flush_all_vregs can write it back.
    //
    // Special cases for the use-scan:
    //   - LOAD_REG: src1 is the ARM reg index (0-31), NOT a vreg. Don't
    //     treat it as a use.
    //   - STORE_REG: dest is the ARM reg index, src1 is the vreg being
    //     stored. src1 IS a use.
    //   - dest of any op is a definition (not a use). If dest == src1
    //     (in-place modify), the vreg is still live after this op (as
    //     dest), so we don't kill it (handled in the compile loop below).
    {
        size_t n = ir_block.insts.size();
        std::fill_n(vreg_last_use_op_.begin(), vreg_last_use_high_ + 1, -1);
        reset_vreg_uses();
        int highest_used = 31;  // highest vreg the scan below recorded
        for (size_t i = 0; i < n; i++) {
            const IRInst& inst = ir_block.insts[i];
            if (inst.op != IROp::LOAD_REG) {
                // src1/src2 are vregs (for LOAD_REG, src1 is ARM reg index).
                // Bounds-check: vreg space is 0-4095. A block with vregs
                // >=4096 indicates a translator bug; cap to avoid OOB.
                if (inst.src1 > 31 && inst.src1 < 4096) {
                    vreg_last_use_op_[inst.src1] = static_cast<int>(i);
                    note_vreg_use(inst.src1, static_cast<uint16_t>(i));
                    if (inst.src1 > highest_used) highest_used = inst.src1;
                }
                if (inst.src2 > 31 && inst.src2 < 4096) {
                    vreg_last_use_op_[inst.src2] = static_cast<int>(i);
                    note_vreg_use(inst.src2, static_cast<uint16_t>(i));
                    if (inst.src2 > highest_used) highest_used = inst.src2;
                }
            }
            // No op keeps a vreg in aux today; SIMD ops store a small element index (< 33, filtered out).
            if (inst.aux > 31 && inst.aux < 4096) {
                vreg_last_use_op_[inst.aux] = static_cast<int>(i);
                note_vreg_use(inst.aux, static_cast<uint16_t>(i));
                if (inst.aux > highest_used) highest_used = inst.aux;
            }
        }
        vreg_last_use_high_ = highest_used;
        // Build kills_per_op_: for each op i, the list of scratch vregs
        // whose last use is i (dest is excluded at kill time in the loop).
        // Only slots up to highest_used were written: scanning all 4096 per
        // block was about half of this function's own time.
        if (kills_per_op_.size() < n) kills_per_op_.resize(n);
        for (size_t i = 0; i < n; i++) kills_per_op_[i].clear();
        kill_ops_ = n;
        for (int v = 32; v <= highest_used; v++) {
            if (vreg_last_use_op_[v] >= 0) {
                kills_per_op_[vreg_last_use_op_[v]].push_back(static_cast<uint16_t>(v));
            }
        }
        // ── Fold-lookahead pre-scan ─────────────────────────────────
        // For each IMM whose dest's ONLY read is the immediately-following
        // op (and that op is a foldable ALU/shift consuming the dest as a
        // dead src2), classify it so the IMM codegen can skip emitting the
        // mov entirely — the consumer folds the const into an x86
        // immediate and never reads the vreg's host mapping or stack slot.
        // The conditions mirror the consumer's fold guards EXACTLY
        // (Arithmetic.cpp): the IMM case additionally verifies the
        // imm32 sign-extension fit for the ALU class before skipping.
        fold_ahead_kind_.assign(n, 0);
        for (size_t i = 0; i + 1 < n; i++) {
            const IRInst& im = ir_block.insts[i];
            if (im.op != IROp::IMM) continue;
            if (!(im.dest > 32 && im.dest < 4096)) continue;
            if (vreg_last_use_op_[im.dest] != static_cast<int>(i + 1)) continue;
            const IRInst& nx = ir_block.insts[i + 1];
            if (nx.src2 != im.dest || nx.dest == nx.src2 || nx.src1 == nx.src2) continue;
            switch (nx.op) {
                case IROp::ADD: case IROp::SUB: case IROp::AND:
                case IROp::OR:  case IROp::XOR: case IROp::MUL:
                    fold_ahead_kind_[i] = 1;  // ALU fold — const must survive imm32 sign-extend
                    break;
                case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
                    fold_ahead_kind_[i] = 2;  // shift fold — any count folds
                    break;
                case IROp::SUBS: case IROp::ADDS: {
                    // CMP/SUBS/ADDS with an immediate (FrostJIT.cpp ADDS/SUBS): the
                    // 32-bit form takes any constant, the 64-bit one needs imm32 fit.
                    // CMN (ADDS without a result) keeps the generic path.
                    const bool no_result = nx.dest == 0 ||
                        (nx.dest > 32 && nx.dest < 4096 &&
                         vreg_last_use_op_[nx.dest] <= static_cast<int>(i + 1));
                    if (nx.op == IROp::ADDS && no_result) break;
                    fold_ahead_kind_[i] = nx.addsub_params().bits == 32 ? 2 : 1;
                    break;
                }
                case IROp::CCMP:  // CCMP/CCMN #imm (Arithmetic.cpp): same widths
                    fold_ahead_kind_[i] = nx.ccmp_params().sf ? 1 : 2;
                    break;
                default:
                    break;
            }
        }
        // CSET-form CSEL (its setcc path in Arithmetic.cpp): the IMMs that only
        // it reads need no mov. Its runtime test is "both operands XZR or in
        // jit_consts_, values 0 and 1"; 0 and 1 are never wide guest PCs, so
        // every IMM here does reach jit_consts_.
        auto block_const = [&](uint16_t v, size_t before, uint64_t& out) {
            if (v == 32) { out = 0; return true; }
            if (v <= 32 || v >= 4096) return false;
            for (size_t k = before; k-- > 0;) {
                const IRInst& d = ir_block.insts[k];
                if (d.dest != v) continue;
                if (d.op != IROp::IMM) return false;
                out = d.imm_value();
                return true;
            }
            return false;
        };
        for (size_t i = 0; i + 1 < n; i++) {
            const IRInst& im = ir_block.insts[i];
            if (im.op != IROp::IMM || fold_ahead_kind_[i]) continue;
            if (!(im.dest > 32 && im.dest < 4096)) continue;
            size_t j = i + 1;
            if (j < n && ir_block.insts[j].op == IROp::IMM) ++j;
            if (j >= n || vreg_last_use_op_[im.dest] != static_cast<int>(j)) continue;
            const IRInst& cs = ir_block.insts[j];
            if (cs.op != IROp::CSEL || cs.src1 == cs.src2) continue;
            if (cs.src1 != im.dest && cs.src2 != im.dest) continue;
            uint64_t c1, c2;
            if (block_const(cs.src1, j, c1) && block_const(cs.src2, j, c2) &&
                c1 <= 1 && c2 <= 1 && c1 != c2)
                fold_ahead_kind_[i] = 3;
        }
    }
    // A constant that only the next op reads, and that op is an eager STORE_REG of a guest register (every block but a loop that defers its
    // stores): the store takes the immediate (`mov qword [reg slot], imm32`) and the constant is never put in a register. The guards mirror
    // the STORE_REG case (Memory.cpp): not a deferred store, not an FP store, and the constant fits a sign-extended imm32.
    if (!keep_store_dest_) {
        const size_t count = ir_block.insts.size();
        for (size_t i = 0; i + 1 < count && i < fold_ahead_kind_.size(); i++) {
            const IRInst& im = ir_block.insts[i];
            if (im.op != IROp::IMM || fold_ahead_kind_[i]) continue;
            if (!(im.dest > 32 && im.dest < 4096) || wide_guest_pc(im.imm_value())) continue;
            if (vreg_last_use_op_[im.dest] != static_cast<int>(i + 1)) continue;
            const IRInst& nx = ir_block.insts[i + 1];
            if (nx.op != IROp::STORE_REG || nx.is_fp_store() || nx.dest > 31 || nx.src1 != im.dest) continue;
            const int64_t c = static_cast<int64_t>(im.imm_value());
            if (static_cast<int64_t>(static_cast<int32_t>(c)) != c) continue;
            fold_ahead_kind_[i] = 4;
        }
    }
    scan_w32_and_sext_loads(ir_block.insts);
    scan_covered_guards(ir_block.insts);
    scan_pin_inplace(ir_block.insts);
    scan_pin_dests(ir_block.insts);
    scan_pin_reads(ir_block.insts);
    // A clean copy of a guest register is read at the LOAD_REGs of it: the allocator must see those uses, or it evicts the copy first.
    // A register loaded only to be handed on is wanted until the exit, which keeps a result's hint from taking its host register.
    if (rp_mirrors_) {
        for (int e = 0; e < rp_entry_n_; e++)
            if (rp_entry_pass_[e] && !ir_block.insts.empty())
                note_vreg_use(static_cast<uint16_t>(rp_entry_guest_[e]), static_cast<uint16_t>(ir_block.insts.size() - 1));
        for (size_t i = 0; i < ir_block.insts.size(); i++) {
            const IRInst& inst = ir_block.insts[i];
            if (inst.op == IROp::LOAD_REG && !inst.is_fp_load() && inst.src1 <= 30)
                note_vreg_use(inst.src1, static_cast<uint16_t>(i));
        }
    }
    // Loads into cached XMMs and compares against a register's memory home
    // (see fp_load_ and lazy_load_). They read the last-use table as it
    // stands and change nothing; both need this compile loop's materializers.
    {
        const size_t n = ir_block.insts.size();
        fp_load_.assign(n, 0);
        fp_load_done_ = SIZE_MAX;
        lazy_load_.assign(n, 0);
        scaled_add_.assign(n, 0);
        lazy_load_vreg_ = -1;
        scaled_vreg_ = -1;
        scaled_index_reg_ = -1;
        for (size_t i = 0; i + 1 < n; i++) {
            const IRInst& op = ir_block.insts[i];
            const IRInst& nx = ir_block.insts[i + 1];
            if (!(op.dest > 32 && op.dest < 4096)) continue;
            if (op.op == IROp::SHL && op.dest != op.src1) {
                // The translator loads the base register between the shift
                // and the add of `[xN, xM, lsl #s]`: one LOAD_REG may sit there.
                size_t j = i + 1;
                if (ir_block.insts[j].op == IROp::LOAD_REG && ir_block.insts[j].dest != op.dest &&
                    j + 1 < n) ++j;
                const IRInst& add = ir_block.insts[j];
                if (add.op == IROp::ADD && add.src2 == op.dest && add.src1 != op.dest &&
                    vreg_last_use_op_[op.dest] == static_cast<int>(j))
                    scaled_add_[i] = 1;  // the emitter checks the count and width
                continue;
            }
            if (vreg_last_use_op_[op.dest] != static_cast<int>(i + 1)) continue;
            if (op.op == IROp::LOAD_MEM && nx.op == IROp::FMOV_G2F && nx.src1 == op.dest &&
                       (op.load_mem_params().width == 4 || op.load_mem_params().width == 8)) {
                fp_load_[i] = 1;  // the emitter checks the cache
            } else if (op.op == IROp::LOAD_REG && !op.is_fp_load() && op.src1 <= 30 &&
                       nx.op == IROp::SUBS && nx.src2 == op.dest && nx.src1 != op.dest &&
                       (nx.dest == 0 || (nx.dest > 32 && nx.dest < 4096 && nx.dest != op.dest &&
                                         vreg_last_use_op_[nx.dest] <= static_cast<int>(i + 1)))) {
                lazy_load_[i] = 1;
            }
        }
    }
    // ── Flag-loop-carry pre-scan ────────────────────────────────────
    // Decides whether a self-loop back-edge may skip the taken-path
    // pstate materialization (Branch.cpp BRCOND case). A
    // block is "flag loop-carried" if any flag-CONSUMING op (one that
    // reads guest NZCV, or a mid-block exit whose target may) appears
    // before the first flag-SETTING op. If a
    // consumer runs first, the flags it reads come from the PREVIOUS
    // iteration, so the loop-back edge must still materialize host flags
    // to pstate for the loop top to reload. Consumers are checked BEFORE
    // the setter mark for ops that are both (ADCS/SBCS read C, CCMP reads
    // cond): an ADCS at the block head reads loop-carried C.
    flags_loop_carried_ = false;
    {
        bool flag_setter_seen = false;
        for (const IRInst& inst : ir_block.insts) {
            bool consumer = false;
            switch (inst.op) {
                case IROp::FP_CMP:
                    consumer = inst.fp_cmp_params().conditional;
                    break;
                case IROp::CSEL: case IROp::CSINC: case IROp::CSINV: case IROp::CSNEG:
                case IROp::ADCS: case IROp::SBCS: case IROp::CCMP:
                case IROp::FP_CSEL: case IROp::BRCOND: case IROp::BRCOND_SKIP:
                    consumer = true;
                    break;
                case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                    // A mid-block exit leaves with NZCV visible to its target; the branch that ends the block is the loop's own edge.
                    consumer = inst.aux == 1 && !flag_setter_seen && !exit_flags_dead(inst.branch_target());
                    break;
                default:
                    break;
            }
            if (consumer && !flag_setter_seen) {
                flags_loop_carried_ = true;
                break;
            }
            switch (inst.op) {
                case IROp::ADDS: case IROp::SUBS:
                case IROp::ADCS: case IROp::SBCS:
                case IROp::TST: case IROp::TST_ZERO:
                case IROp::CCMP: case IROp::FP_CMP:
                    flag_setter_seen = true;
                    break;
                default:
                    break;
            }
        }
    }
    // ── Compile IR ───────────────────────────────────────────────
    jit_consts_.clear();
    // Guarded-access cold paths are emitted after the block (see below).
    deferred_guards_.clear();
    deferred_fp_steps_.clear();
    defer_guards_ = true;
    struct InstsScope {
        const std::vector<IRInst>*& slot;
        ~InstsScope() { slot = nullptr; }
    } insts_scope{cur_insts_};
    cur_insts_ = &ir_block.insts;
    for (size_t i = 0; i < ir_block.insts.size(); i++) {
        const IRInst& inst = ir_block.insts[i];
        cur_op_index_ = i;
        // NZCV left out of memory (Flags.cpp): only the ops of its window may run before the next setter; anything else stores it first.
        if (nzcv_lazy_.active && !nzcv_lazy_safe_op(inst) && inst.op != IROp::ADDS && inst.op != IROp::SUBS && inst.op != IROp::TST)
            resolve_nzcv_lazy();
        // Patch pending BRCOND_SKIP forward jumps: when the op AFTER the
        // skip region is reached, its code starts at the current offset, so
        // a region's jcc (emitted at the branch's position) must target it.
        // The fixup fires exactly once per skip (single-pass match).
        for (auto& f : skip_fixups_) {
            if (f.target_op == static_cast<int>(i)) {
                int32_t rel = static_cast<int32_t>(code_buf_used_ - (f.jcc_offset + 6));
                patch_jcc_rel32(f.jcc_offset, rel);
            }
        }
        if (lazy_load_vreg_ >= 0 && inst.op != IROp::SUBS) materialize_lazy_load();
        if (scaled_vreg_ >= 0 && inst.op != IROp::ADD && inst.op != IROp::LOAD_REG) materialize_scaled();
        // Folded into an in-place update of a pinned register (scan_pin_inplace): the producer emits it all.
        if (i < pin_skip_.size() && pin_skip_[i]) continue;
        IRInst in_place;
        const IRInst* to_compile = &inst;
        const bool pin_in_place = i < pin_inplace_.size() && pin_inplace_[i];
        if (pin_in_place) {
            in_place = inst;
            in_place.dest = in_place.src1 = static_cast<uint16_t>(pin_inplace_[i] - 1);
            to_compile = &in_place;
        }
        const int pin_dest = !pin_in_place && i < pin_dest_.size() ? pin_dest_[i] - 1 : -1;
        if (pin_dest >= 0) {
            in_place = inst;
            in_place.dest = static_cast<uint16_t>(pin_dest);
            to_compile = &in_place;
        }
        if (!pin_alias_.empty() && inst.op != IROp::LOAD_REG) {
            // Operands that are a pinned register's value read the pin (scan_pin_reads).
            const auto alias = [&](uint16_t v) -> int { return v > 32 && v < 4096 ? pin_alias_[v] : 0; };
            const int a1 = pin_in_place ? 0 : alias(to_compile->src1), a2 = alias(to_compile->src2);
            if (a1 || a2) {
                if (to_compile == &inst) in_place = inst;
                if (a1) in_place.src1 = static_cast<uint16_t>(a1 - 1);
                if (a2) in_place.src2 = static_cast<uint16_t>(a2 - 1);
                to_compile = &in_place;
            }
        }
        if (rp_mirrors_ && inst.dest > 32 && inst.dest < 4096) {
            rp_unbind_temp(inst.dest);
            rp_dest_hint_ = rp_pref_[inst.dest] ? rp_pref_[inst.dest] - 1 : -1;
        }
        pin_dest_active_ = pin_dest >= 0;
        nzcv_scan_ok_ = true;
        const bool compile_ended = compile_ir_inst(*to_compile);
        nzcv_scan_ok_ = false;
        // Past the last access whose fault exit needs the recompute, nothing sees NZCV before the setter.
        if (nzcv_lazy_.active && i >= nzcv_lazy_until_) nzcv_lazy_.active = false;
        pin_dest_active_ = false;
        rp_dest_hint_ = -1;
        if (compile_ended) break;
        if (pin_dest >= 0) finish_pin_dest(pin_dest);
        if ((pin_in_place || pin_dest >= 0) && pin_result_[i]) {
            // The new value is read after the STORE_REG: those readers get a copy, off the loop-carried chain.
            const int copy = alloc_reg();
            emit_mov_reg(copy, arch_pin_[pin_in_place ? pin_inplace_[i] - 1 : pin_dest]);
            set_vreg_reg(pin_result_[i], copy);
        }
        // A non-IMM op defining a vreg invalidates any const entry for it
        // (defensive; the monotonic allocator makes collisions impossible).
        if (inst.op != IROp::IMM) jit_consts_.erase(inst.dest);
        // Free host regs of vregs whose last use was this op. Dead vregs
        // are freed immediately, making room for new vregs without eviction.
        if (i < kill_ops_) {
            for (uint16_t v : kills_per_op_[i]) {
                // Don't kill the dest of this op — it's a new definition
                // and still live (handles dest == src1 in-place modify).
                if (v != inst.dest) {
                    rp_release(v);
                }
            }
        }
        // Dead-scratch-dest drop: if THIS op's dest is a scratch vreg
        // (33+) whose last use is at-or-before this op — never read as a
        // source, or read only in-place (dest == src1) — the value is dead
        // once the op has been emitted. Drop its host mapping NOW (no
        // spill) so it neither occupies a host reg for the rest of the
        // block nor gets written back by the epilogue's flush. Exact
        // because vreg numbers are block-local unique-per-definition
        // (VregAlloc monotonic) and the use-scan covers src1/src2/aux.
        if (inst.dest > 32 && inst.dest < 4096 &&
            vreg_last_use_op_[inst.dest] <= static_cast<int>(i)) {
            kill_vreg(inst.dest);
        }
    }
    kill_ops_ = 0;
    fold_ahead_kind_.clear();
    zext32_fused_.clear();
    sext_load_.clear();
    guard_cover_.clear();
    guard_checked_.clear();
    fp_load_.clear();
    fp_load_done_ = SIZE_MAX;
    lazy_load_.clear();
    scaled_add_.clear();
    pin_inplace_.clear();
    pin_skip_.clear();
    pin_result_.clear();
    pin_dest_.clear();
    pin_alias_.clear();
    sext_load_done_ = SIZE_MAX;
    lazy_load_vreg_ = -1;
    scaled_vreg_ = -1;
    reset_vreg_uses();
    // ── Epilogue ─────────────────────────────────────────────────
    resolve_nzcv_lazy();  // never active here (the window ends at a setter inside the block); kept as the last guard
    size_t epilogue_off = code_buf_used_;
    // Materialize pending host flags to cpu.pstate before returning.
    // If a flag-setting op (ADDS/SUBS/TST) was the last to touch flags
    // and no subsequent BRCOND consumed them, the flags are still in
    // the host CPU's RFLAGS but haven't been written to pstate. The
    // next block (or the interpreter) would see stale pstate.
    // clobber_flags() handles the flush+materialize+invalidate pattern.
    // When the exit target is static and overwrites NZCV before anything can
    // observe it (a block-limit fall-through or a direct B), the store is dead.
    bool exit_flags_are_dead = false;
    if (flags_in_host_ && !unchainable_end_ && !indirect_exit_) {
        if (!rax_holds_next_pc_)
            exit_flags_are_dead = exit_flags_dead(
                has_inlined_leaf ? cur_pc : start_pc + ir_block.count * 4);
        else if (!ir_block.insts.empty() && ir_block.insts.back().op == IROp::BRCOND_FALLTHRU)
            exit_flags_are_dead = exit_flags_dead(ir_block.insts.back().fallthru_params().target);
    }
    clobber_flags(exit_flags_are_dead);
    // Write back dirty architectural vregs before returning (so cpu.regs[]
    // is up to date); dead scratch values need no stack store at the exit.
    flush_all_vregs_exit();
    // Write back dirty vectors at the exit. Retained self-loops keep the
    // fixed loop core in XMM; their demand-allocated tail was committed
    // before the backedge so body-entry loads see the current values.
    vec_cache_writeback_all();
    if (!rax_holds_next_pc_) {
        // inline blocks' instr_count is not a contiguous
        // guest-pc count (the inlined leaf body + implicit BL/RET break
        // the linear model), so the fall-through next_pc is the builder's
        // cur_pc — the first untranslated instruction (BL+4 or the cap
        // point). Blocks without inlined leaves keep the cheap formula.
        uint64_t next_pc = has_inlined_leaf ? cur_pc : start_pc + ir_block.count * 4;
        late_fall_pc_ = next_pc;  // loaded below, on the right side of the slot
        // Fall-through (the block limit, dbg().jit_block_limit, hit before any block-ender): the next
        // PC is statically known, so this block is chainable to it.
        if (!unchainable_end_ && chain_target_pc_ == 0) {
            chain_target_pc_ = next_pc;
        }
    }
    // ── PC store point ───────────────────────────────────────────
    // At this point, flags are materialized and vregs are flushed.
    // RAX holds the next PC (either from rax_holds_next_pc_ or the
    // static fall-through).
    // A static chain-skip exit stores it after the slot instead: a patched
    // slot jumps past the store, and every other way out of the slot (still
    // unpatched, an empty or revoked MT cell, the backward-edge checks) falls
    // into it. Indirect and unchainable exits keep the store here.
    const bool pc_after_slot = defer_pc_store() && !unchainable_end_ && !indirect_exit_;
    // A next pc not yet in RAX (late_fall_pc_) follows the slot with the store,
    // unless the slot reads RAX: an MT backward edge compares it with the stop
    // sentinel. mt_active() is read once; it can change during this compile.
    const bool mt = mt_active();
    const bool imm_after_slot = late_fall_pc_ && pc_after_slot &&
                                !(mt && chain_target_pc_ <= current_start_pc_);
    if (late_fall_pc_ && !imm_after_slot) emit_mov_imm_to_rax(late_fall_pc_);
    if (!pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
    // ── Chain-capable epilogue ────────────────────────────────────
    // For block chaining we jump directly from one block's epilogue to
    // the next block's prologue. The next prologue reloads RBX from
    // RDI (the System-V arg register) and stashes emu from RSI into its
    // frame slot, so before restoring our own callee-saved regs we copy
    // the live CPU/EMU pointers into RDI/RSI (emu re-read from the frame
    // slot — R14 is a free vreg register now).
    // When the block returns (unchained `ret`), clobbering RDI/RSI is
    // fine — they're caller-saved and the dispatcher doesn't read them
    // after the call. Under chain-skip nothing reads them: every chain
    // target (block, IBL hit) enters past its
    // prologue's `mov rbx, rdi` and the emulator store, and the MT slot and
    // IBL probe address the CPU through RBX. Only the ordinary layout's
    // slots jump to fn, whose prologue reads RDI=cpu / RSI=emu.
    size_t chain_patch_off;
    uint64_t rp_exit_layout = 0;
    if (chain_skip_enabled()) {
        // ── Chain-skip epilogue ─────────────────────────────────────
        // Chain edge layout: [slot] [cold exit]. The 5-byte slot is all
        // NOPs initially; patch_chain() overwrites it with `jmp rel32` →
        // successor's chain_entry (past its push/frame/reg-setup). The
        // successor reuses THIS block's 32 KB frame, so the callee-saved
        // regs are NOT restored on the chain edge — the cold exit
        // (`mov rsp,rbp; pop×6; ret`) is only reached when the slot is
        // still unpatched, at which point it restores the frame exactly as
        // the old `ret`+NOPs layout did. RBX/R14 already went to RDI/RSI
        // for the successor's prologue-agnostic body (it reads cpu/emu
        // from RDI/RSI at chain_entry just like fn does).
        // The fix-ups for the successor's register entry go in front of the slot (rp_fixup_exit).
        rp_exit_layout = (unchainable_end_ || indirect_exit_) ? 0 : rp_fixup_exit(chain_target_pc_);
        chain_patch_off = code_buf_used_;
        if (mt) emit_mt_chain_slot(unchainable_end_ ? 0 : chain_target_pc_);
        else emit_slot_nop5();
        // A register branch's slot is never patched (dynamic target); try
        // the indirect-branch table instead of returning to the dispatcher.
        if (indirect_exit_ && !dbg().no_chain) emit_indirect_branch_probe();
        // Cold exit (only reached when the slot above is unpatched).
        if (imm_after_slot) emit_mov_imm_to_rax(late_fall_pc_);
        if (pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(false);
    } else {
        // ── Chain-capable epilogue (original layout) ────────────────
        emit_mov_reg(RDI, CPU_REG);   // mov rdi, rbx
        emit_load_emu(RSI);
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        // ── Chain slot ──
        // 5 bytes reserved at the end of every block. Initially `ret` + 4
        // NOPs (acts as a plain return to the C dispatcher). When the
        // block's chain target has been translated, patch_chain() overwrites
        // all 5 bytes with `jmp rel32` → target block's entry, skipping the
        // dispatcher entirely for straight-line / unconditional-branch code.
        chain_patch_off = code_buf_used_;
        if (mt) emit_mt_chain_slot(unchainable_end_ ? 0 : chain_target_pc_, false, RDI);
        emit_ret();                                  // 0xC3
        emit_nop(); emit_nop(); emit_nop(); emit_nop();  // 4 × 0x90
    }
    // Patch branch targets to epilogue.
    for (auto& p : branch_target_patches_) {
        int32_t rel = static_cast<int32_t>(epilogue_off - (p.patch_off + 5));
        patch_jmp_rel32(p.patch_off, rel);
    }
    if (!call_interp_branch_patches_.empty()) {
        // ── Dynamic CALL_INTERP exit ────────────────────────────────
        // The interpreter changed the PC (signal delivery, exception
        // return, ...): RAX holds that dynamic PC. It must return to the
        // dispatcher, never pass through the chain slot above — once
        // patched (or in MT, once its target cell is set) that slot jumps
        // to the STATIC successor and drops the new PC. emit_call_interp
        // already materialized flags and flushed vregs before the JNE.
        size_t dyn_exit_off = code_buf_used_;
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        emit_ret();
        for (size_t off : call_interp_branch_patches_) {
            int32_t rel = static_cast<int32_t>(dyn_exit_off - (off + 6));
            patch_jcc_rel32(off, rel);
        }
    }
    // Cold software page checks and fault exits of guarded accesses, after
    // all hot code; their registered fault sites get the real stub offsets.
    const size_t recovery_start = code_buf_used_;
    flush_deferred_guards();
    flush_deferred_fp_steps();
    flush_deferred_side_exits();
    emit_carry_trip_stub(start_pc);
    // The chain entry to publish (see chain_entry_pc_off_). A block that
    // called out without the inline PC store gets it here, ahead of a jump
    // to the plain entry.
    size_t chain_entry_publish = chain_entry_off_;
    if (defer_pc_store() && block_calls_out_) {
        if (chain_entry_pc_off_ == SIZE_MAX) {
            chain_entry_pc_off_ = code_buf_used_;
            emit_mov_imm_to_rax(start_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
            const size_t jump = emit_jmp_rel32_placeholder();
            patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(chain_entry_off_) -
                                                       static_cast<int64_t>(jump + 5)));
        }
        chain_entry_publish = chain_entry_pc_off_;
    }
    // The register entry of a block that calls out stores the pc too: inline when the call-out was predicted (rp_pc_store_), else
    // through a stub like the plain entry's.
    size_t regs_entry_publish = regs_entry_off_;
    if (rp_entry_ && defer_pc_store() && block_calls_out_ && !rp_pc_store_) {
        regs_entry_pc_off_ = code_buf_used_;
        emit_mov_imm_to_rax(start_pc);
        emit_store(CPU_REG, PC_OFF, RAX);
        const size_t jump = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(regs_entry_off_) - static_cast<int64_t>(jump + 5)));
        regs_entry_publish = regs_entry_pc_off_;
    }
    rp_stub_first_ = static_cast<uint32_t>(reg_stubs_.size());
    if (rp_entry_) rp_emit_stubs(regs_entry_publish);
    // ── Regalloc bloat diagnostic (BIFROST_REGALLOC_STATS=1) ─────
    // Counts the spill/reload instruction density of THIS block. A high
    // reload:spill ratio for the same vreg within a block is the bloat
    // signal (stack round-trips the allocator should have avoided).
    if (dbg().regalloc_stats) {
        const auto& rs = regalloc_stats_get();
        uint64_t spills = rs.spill_stack + rs.spill_arm;
        uint64_t reloads = rs.reload_stack + rs.reload_arm;
        fprintf(stderr, "[regalloc] pc=%#llx insts=%zu spill=%llu(%llu/arm %llu) reload=%llu(%llu/arm %llu) evict=%llu vec-spill=%llu vec-reload=%llu vec-evict=%llu remat=%llu remat-spill-avoided=%llu hot-bytes=%zu cold-bytes=%zu\n",
                (unsigned long long)start_pc, ir_block.insts.size(),
                (unsigned long long)spills, (unsigned long long)rs.spill_stack,
                (unsigned long long)rs.spill_arm, (unsigned long long)reloads,
                (unsigned long long)rs.reload_stack, (unsigned long long)rs.reload_arm,
                (unsigned long long)rs.evicts, (unsigned long long)vec_spills_,
                (unsigned long long)vec_reloads_, (unsigned long long)vec_evictions_,
                (unsigned long long)rs.rematerialized,
                (unsigned long long)rs.rematerializable_spills_avoided,
                recovery_start - block_start, code_buf_used_ - recovery_start);
    }

    defer_guards_ = false;
    write_allocation_profile(block_start, epilogue_off, recovery_start);
    note_profile_sections(block_start, epilogue_off, recovery_start);
    if (code_buf_overflow_) {
        rewind_codegen(block_start);
        // The chunk is full, not the buffer: once more in a fresh one. A block is far smaller than a chunk.
        if (core_ != this && code_lease_end_ - block_start < kCodeChunk && take_code_lease()) {
            discard_staged();
            make_executable();
            return translate_block(emu, start_pc);
        }
        // The budget is fixed for this JIT. Cache the failure so every
        // subsequent call does not repeat decode/IR/codegen before stepping.
        BlockEntry fallback;
        fallback.interp_only = true;
        fallback.interp_only_count = 1;
        fallback.instr_count = 1;
        fallback.verified_once = true;
        publish_or_stage(start_pc, fallback);
        core_->code_cache_overflows.fetch_add(1, std::memory_order_relaxed);
        core_->code_budget_exhausted_ = true;
        core_->renewal_wanted_.store(true, std::memory_order_relaxed);
        // W^X: make the buffer executable again before returning (we may
        // have written partial code before the overflow was detected).
        make_executable();
        return nullptr;
    }
    if (dump_ir_ || start_pc == force_dump_pc_.load()) {
        size_t code_len = code_buf_used_ - block_start;
        fprintf(stderr, "  → %zu bytes of x86 code @ %p:\n    ",
                code_len, static_cast<void*>(code_buf_ + block_start));
        for (size_t i = 0; i < code_len; i++) {
            fprintf(stderr, "%02x ", code_buf_[block_start + i]);
            if ((i & 31) == 31 && i + 1 < code_len) fprintf(stderr, "\n    ");
        }
        fprintf(stderr, "\n");
    }
    auto fn = (uint64_t(*)(CPU*, Emulator*))(code_buf_ + block_start);
    // If the block ended with an unchainable op (BR/BRCOND/SVC), force
    // chain_target_pc_ to 0 so try_chain_block() skips it.
    if (unchainable_end_) chain_target_pc_ = 0;
    BlockEntry entry;
    entry.fn = fn;
    entry.emitted_bytes = code_buf_used_ - block_start;
    // Chain-skip entry point (BIFROST_CHAIN_SKIP=1): chain slots patch to
    // the body start past the push/frame/reg-setup prologue instead of fn.
    // Only set when the gate is on; otherwise chain slots target fn and
    // try_chain_block ignores this field.
    if (chain_skip_enabled())
        entry.chain_entry = (uint64_t(*)(CPU*, Emulator*))(code_buf_ + chain_entry_publish);
    {
        RegPass info;
        if (rp_entry_ && chain_skip_enabled()) {
            info.regs_entry_off = static_cast<uint32_t>(regs_entry_publish);
            info.entry_layout = rp_entry_layout_;
            info.stub_first = rp_stub_first_;
            info.stub_count = static_cast<uint8_t>(rp_stub_n_);
        }
        info.exit_layout = rp_exit_layout;
        info.taken_layout = has_taken_chain_slot_ ? rp_taken_layout_ : 0;
        if (info.regs_entry_off || info.exit_layout || info.taken_layout) entry.reg_pass = add_reg_pass(info);
    }
    entry.ends_with_branch = ir_block.ends_with_branch;
    entry.chain_patch_off = chain_patch_off;
    entry.chain_target_pc = chain_target_pc_;
    entry.chained = false;
    // Taken-path chain info (BRCOND/CBZ/CBNZ/TBZ/TBNZ emit a second chain
    // slot on the taken path; see emit_taken_path_epilogue).
    entry.has_taken_chain_slot = has_taken_chain_slot_;
    entry.taken_chain_patch_off = taken_chain_patch_off_;
    entry.taken_chain_target_pc = taken_chain_target_pc_;
    entry.taken_chained = false;
    entry.instr_count = instr_count;
    // Runtime hot-interp promotion uses the same post-optimization IR count
    // as the translate-time interp_only decision. The pre-translation
    // predictor is intentionally only a block-splitting heuristic and may
    // overestimate native FP/SIMD instructions.
    entry.call_interp_count = actual_call_interp;
    entry.verified_once = has_bl_call || has_call_interp || has_inlined_leaf || block_has_side_exit_;
    // SVC presence: the verify-mode interp re-run re-executes the syscall —
    // non-idempotent syscalls (read/poll/...) return different values the
    // second time, so verify quarantines SVC blocks (see run_block gate).
    entry.has_svc = has_svc;
    // Calls mid-block break the fixed-step re-run the same way (it steps
    // INTO the callee while the JIT called-and-continued), so they share
    // the quarantine.
    // A block with a mid-block exit runs a different number of instructions per entry, so differential replay (a fixed count) skips it
    // as it skips a block with a call; formation is off under BIFROST_JIT_VERIFY, so verify never meets one.
    entry.has_call = has_bl_call || has_call_interp || block_has_side_exit_;
    // Local input analysis is used only to limit verification comparisons;
    // cross-block exits always preserve NZCV for transitive consumers.
    entry.reads_pstate_before_set = flags_loop_carried_;
    entry.inlined_ranges_ = std::move(inlined_ranges_);
    inlined_ranges_.clear();
    if (!flag_deps_scratch_.empty() && flag_deps_scratch_.size() <= UINT16_MAX &&
        flag_dep_table_.size() < UINT32_MAX - flag_deps_scratch_.size()) {
        entry.flag_deps_off = static_cast<uint32_t>(flag_dep_table_.size());
        entry.flag_deps_count = static_cast<uint16_t>(flag_deps_scratch_.size());
        for (const auto& dep : flag_deps_scratch_)
            flag_dep_table_.push_back({dep.pc, static_cast<uint32_t>(dep.words.size()), UINT32_MAX});
    }
    entry.skips_dead_flag_store = flag_store_skipped_;
    // Record self-loop info: if the block has a selfloop slot, patch it
    // to jump back to the block body start (skipping epilogue+dispatcher+
    // prologue). This is the single biggest win for tight loops.
    if (has_selfloop_slot_) {
        entry.has_selfloop_slot = true;
        entry.selfloop_patch_off = selfloop_patch_off_;
        // MT body edges were emitted immutable (an epoch-polled jump, or a
        // data cell in timed sampling code). Never patch their instructions
        // or redirect them to a different prologue.
        if (!mt_active()) {
            // Patch the selfloop slot: `jmp rel32` → block body start, or the
            // reconcile stub that precedes it when the loop layout needs one.
            size_t body_off = selfloop_target_off_;
            int32_t self_rel = static_cast<int32_t>(body_off - (selfloop_patch_off_ + 5));
            code_buf_[selfloop_patch_off_] = 0xE9;  // jmp rel32
            code_buf_[selfloop_patch_off_ + 1] = self_rel & 0xFF;
            code_buf_[selfloop_patch_off_ + 2] = (self_rel >> 8) & 0xFF;
            code_buf_[selfloop_patch_off_ + 3] = (self_rel >> 16) & 0xFF;
            code_buf_[selfloop_patch_off_ + 4] = (self_rel >> 24) & 0xFF;
            // The conditional jump that lands on the slot goes to the same place directly.
            if (selfloop_jcc_off_) {
                patch_jcc_rel32(selfloop_jcc_off_, static_cast<int32_t>(body_off - (selfloop_jcc_off_ + 6)));
                entry.selfloop_jcc_back = static_cast<uint16_t>(selfloop_patch_off_ - selfloop_jcc_off_);
            }
        }
    }
    if (record_oracle_) {  // the shifted proof compile publishes nothing
        if (oracle_out_) capture_compile(*oracle_out_, start_pc, block_start, entry, has_inlined_leaf);
        prev_max_vreg_ = max_vreg_;
        make_executable();
        return nullptr;
    }
    // Store footprints serve differential replay alone (Dispatch.cpp, gated by the same flag); building them cost two
    // 4096-entry tables (36 KB cleared) per translated block.
    if (dbg().jit_verify) record_verification_stores(ir_block, start_pc, entry);
    attach_code_words(entry, !has_inlined_leaf);
    collect_edges(entry);
    if (!compiled_side_exits_.empty()) ++core_->side_exit_blocks;
    if (!mt_active()) {
        if (!compiled_side_exits_.empty()) side_exit_table_[start_pc] = compiled_side_exits_;
        else side_exit_table_.erase(start_pc);
    }
    // Save max_vreg_ so the next translate_block only clears what's needed.
    prev_max_vreg_ = max_vreg_;
    // Verify dirty_host_regs_ invariant (active in debug or with
    // BIFROST_REGALLOC_CHECK=1 — catches regalloc maintenance bugs).
    verify_dirty_host_regs_();
    if (recording_) finish_recording(emu, start_pc, block_start, entry, has_inlined_leaf);
    if (staging_) {
        staged_entry_ = std::move(entry);
        staged_ = staged_linked_ = true;
    } else {
        publish_translation(start_pc, entry);
    }
    // W^X: toggle the code buffer back to executable before returning.
    // The block is fully emitted and patched; execution will read from it.
    make_executable();
    return fn;
}
// Publishes a native Lean translation and links it with the table: back
// references, chaining in both directions and pending direct calls. The
// caller holds blocks_mutex_ exclusively.
void FrostJIT::publish_translation(uint64_t start_pc, const BlockEntry& entry) {
    publish_block(start_pc, entry);
    blocks_translated++;
    if (mt_active()) { link_mt_block(start_pc, mt_targets_.at(start_pc), blocks_[start_pc]); return; }
    // Maintain the back-reference index: this block's fall-through and
    // taken slots target T, so chain_back_references(T) finds it in O(k)
    // when T is translated later (e.g. a loop whose back-edge target is
    // only translated on the second iteration).
    const uint64_t target = entry.chain_target_pc, taken = entry.taken_chain_target_pc;
    if (target != 0) add_back_ref(target, start_pc);
    if (taken != 0 && taken != target) add_back_ref(taken, start_pc);
    // Try to chain this block to its already-translated target, and
    // also patch any existing blocks whose chain target is this block.
    // BIFROST_NO_CHAIN disables chaining for debugging.
    if (!dbg().no_chain) {
        try_chain_block(blocks_[start_pc]);
        chain_back_references(start_pc);
    }
    // Patch any direct BL call slots (from already-translated callers)
    // that target this block to call `fn` directly.
    if (direct_call_enabled())
        patch_pending_calls(start_pc, reinterpret_cast<const uint8_t*>(entry.fn));
    register_side_exit_stubs(start_pc);
}
void FrostJIT::publish_or_stage(uint64_t pc, const BlockEntry& entry) {
    if (record_oracle_) return;
    if (!staging_) { publish_block(pc, entry); return; }
    staged_entry_ = entry;
    staged_ = true;
    staged_linked_ = false;
}
// W-form fusion and sign-extending loads, for Lean blocks
// alike: both are decided from op i and its only reader at i + 1, through the
// last-use table of the unit being compiled, and need no materializer.
void FrostJIT::scan_w32_and_sext_loads(const std::vector<IRInst>& insts) {
    const size_t n = insts.size();
    // W-form fusion: the translator follows each 32-bit ALU result with
    // ZEXT 32. When that ZEXT is the result's only reader, the op can
    // write the 32-bit x86 form instead (low 32 bits are identical for
    // ADD/SUB/AND/OR/XOR/IMUL, and the 32-bit write clears bits 63:32).
    zext32_fused_.assign(n, 0);
    for (size_t i = 0; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        switch (op.op) {
            case IROp::ADD: case IROp::SUB: case IROp::AND:
            case IROp::OR:  case IROp::XOR: case IROp::MUL: break;
            // CMOV r32 clears bits 63:32 even when it does not move; the
            // CSET form's movzx always does.
            case IROp::CSEL: break;
            // MOVSX r32 sign-extends into the low 32 bits only.
            case IROp::SEXT:
                if (op.sext_bits() != 8 && op.sext_bits() != 16) continue;
                break;
            default: continue;
        }
        if (!(op.dest > 32 && op.dest < 4096)) continue;
        if (vreg_last_use_op_[op.dest] != static_cast<int>(i + 1)) continue;
        const IRInst& nx = insts[i + 1];
        if (nx.op == IROp::ZEXT && nx.src1 == op.dest && nx.zext_bits() == 32)
            zext32_fused_[i] = 1;
    }
    // emit_load_mem's sign-extending forms: MOVSXD for 4 bytes (to 64 bits),
    // MOVSX r32 for 1 and 2, which is the value only when the SEXT itself is
    // the 32-bit fused form.
    sext_load_.assign(n, 0);
    sext_load_done_ = SIZE_MAX;
    for (size_t i = 0; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        const IRInst& nx = insts[i + 1];
        if (op.op != IROp::LOAD_MEM || nx.op != IROp::SEXT || nx.src1 != op.dest) continue;
        if (!(op.dest > 32 && op.dest < 4096)) continue;
        if (vreg_last_use_op_[op.dest] != static_cast<int>(i + 1)) continue;
        const int width = op.load_mem_params().width;
        if (nx.sext_bits() != width * 8) continue;
        if (width == 4 || ((width == 1 || width == 2) && zext32_fused_[i + 1]))
            sext_load_[i] = 1;
    }
}
// A loop-carried update of a pinned register, `add x0, x0, #1` and its kind: the ALU op reads the pin's LOAD_REG copy and the
// result is copied back by STORE_REG. Marks the op so the compile loop emits it on the pin itself (see pin_inplace_). Only
// the exact adjacent shape qualifies, so that no op can fault or exit between the pin's rewrite and the end of the guest
// instruction: OP, an optional ZEXT 32 fused into it (zext32_fused_), then the STORE_REG to the same register. The
// register's old value may be read by earlier ops (they use the LOAD_REG copy) but not after the OP, and no STORE_REG to
// the register sits between the LOAD_REG and the OP.
void FrostJIT::scan_pin_inplace(const std::vector<IRInst>& insts) {
    pin_inplace_.clear();
    pin_skip_.clear();
    pin_result_.clear();
    if (!keep_store_dest_ || pinned_host_regs_ == 0 || dbg().no_pin_inplace) return;
    const size_t n = insts.size();
    pin_inplace_.assign(n, 0);
    pin_skip_.assign(n, 0);
    pin_result_.assign(n, 0);
    for (size_t i = 1; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        switch (op.op) {
            case IROp::ADD: case IROp::SUB: case IROp::AND:
            case IROp::OR:  case IROp::XOR: case IROp::MUL: break;
            default: continue;
        }
        const uint16_t t = op.src1, y = op.src2;
        if (!(op.dest > 32 && op.dest < 4096 && t > 32 && t < 4096 && y > 32 && y < 4096) || t == y) continue;
        // t is the LOAD_REG copy of a pinned register, read last by this op.
        if (vreg_last_use_op_[t] != static_cast<int>(i)) continue;
        size_t j = i;
        while (j-- > 0 && insts[j].dest != t) {}
        if (j >= i || insts[j].op != IROp::LOAD_REG || insts[j].is_fp_load() || insts[j].src1 > 30) continue;
        const int a = insts[j].src1;
        if (arch_pin_[a] < 0) continue;
        bool rewritten = false;
        for (size_t k = j + 1; k < i; k++)
            if (insts[k].op == IROp::STORE_REG && !insts[k].is_fp_store() && insts[k].dest == a) rewritten = true;
        if (rewritten) continue;
        // The chain: [ZEXT 32 fused into the op], then STORE_REG a <- result.
        size_t k = i + 1;
        uint16_t result = op.dest;
        if (insts[k].op == IROp::ZEXT) {
            if (!zext32_fused_[i] || insts[k].src1 != op.dest) continue;
            result = insts[k].dest;
            if (!(result > 32 && result < 4096) || ++k >= n) continue;
        }
        const IRInst& st = insts[k];
        if (st.op != IROp::STORE_REG || st.is_fp_store() || st.dest != a || st.src1 != result) continue;
        // A copy of the new value is needed only for readers after the STORE_REG.
        const bool later_reader = vreg_last_use_op_[result] > static_cast<int>(k);
        // The LOAD_REG needs no copy when this op is its only reader.
        bool only_reader = true;
        for (uint16_t u : vreg_uses_[t]) if (u != i) only_reader = false;
        pin_inplace_[i] = static_cast<uint8_t>(a + 1);
        if (later_reader) pin_result_[i] = result;
        if (only_reader) pin_skip_[j] = 1;
        for (size_t m = i + 1; m <= k; m++) pin_skip_[m] = 1;
        i = k;  // the chain's ops are consumed
    }
}
// An op whose result goes into a pinned register next: the exact adjacent shape OP, the SEXT and ZEXT 32 fused into it
// (sext_load_, zext32_fused_), STORE_REG a <- result. The OP is compiled with dest = a, so a load that faults leaves the pin
// alone (x86 writes a load's destination only when it succeeds) and nothing sits between the write and the end of the guest
// instruction. An op the in-place pass took already writes its pin.
void FrostJIT::scan_pin_dests(const std::vector<IRInst>& insts) {
    pin_dest_.clear();
    if (pin_inplace_.empty()) return;  // no pins, or BIFROST_NO_PIN_INPLACE
    const size_t n = insts.size();
    pin_dest_.assign(n, 0);
    for (size_t i = 0; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        if (pin_inplace_[i] || pin_skip_[i] || !(op.dest > 32 && op.dest < 4096)) continue;
        switch (op.op) {
            case IROp::ADD: case IROp::SUB: case IROp::AND: case IROp::OR: case IROp::XOR: case IROp::MUL:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
            case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
            case IROp::UBFM: case IROp::SBFM: case IROp::ADDS: case IROp::SUBS:
            case IROp::LOAD_MEM: break;
            default: continue;
        }
        size_t k = i + 1;
        uint16_t result = op.dest;
        if (op.op == IROp::LOAD_MEM && sext_load_[i]) {
            result = insts[k].dest;
            if (++k >= n) continue;
        }
        if (insts[k].op == IROp::ZEXT && zext32_fused_[k - 1] && insts[k].src1 == result) {
            result = insts[k].dest;
            if (++k >= n) continue;
        }
        const IRInst& st = insts[k];
        if (st.op != IROp::STORE_REG || st.is_fp_store() || st.dest > 30 || st.src1 != result) continue;
        if (!(result > 32 && result < 4096) || arch_pin_[st.dest] < 0) continue;
        pin_dest_[i] = static_cast<uint8_t>(st.dest + 1);
        if (vreg_last_use_op_[result] > static_cast<int>(k)) pin_result_[i] = result;
        for (size_t m = i + 1; m <= k; m++) pin_skip_[m] = 1;
        i = k;
    }
}
// Put the result of a pin_dest_ op in its pin, wherever the emitter left it.
void FrostJIT::finish_pin_dest(int a) {
    const int pin = arch_pin_[a], home = vreg_home_[a];
    if (home != pin) {
        if (home >= 0) {
            emit_mov_reg(pin, home);
            reg_vreg_[home] = -1;
            dirty_host_regs_ &= ~(1u << home);
        } else {
            emit_load_arm(pin, a);  // the emitter committed it to cpu.regs[]
        }
        vreg_home_[a] = pin;
        reg_vreg_[pin] = a;
        if (a > max_vreg_) max_vreg_ = a;
    }
    vreg_dirty_[a] = true;
    dirty_host_regs_ |= 1u << pin;
    vreg_last_use_[a] = ++regalloc_lru_counter_;
}
// Whether `inst` takes vreg `v` as a plain operand that its emitter leaves where it is, so a pinned register can stand in for
// it. Every emitter below reuses an operand's register only for a dead scratch vreg (> 32) or when dest == src1, and none moves
// an operand to a fixed register; the count of a variable shift, which goes to RCX, is the exception and is left out.
bool FrostJIT::pin_readable(const IRInst& inst, uint16_t v) {
    if (inst.aux == v || inst.dest == v) return false;
    switch (inst.op) {
        case IROp::ADD: case IROp::SUB: case IROp::AND: case IROp::OR: case IROp::XOR: case IROp::MUL:
        case IROp::ADDS: case IROp::SUBS: case IROp::TST:
        case IROp::CSEL: case IROp::CCMP:
        case IROp::STORE_MEM:
            return true;
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
        case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
        case IROp::UBFM: case IROp::SBFM:
        case IROp::LOAD_MEM: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
            return inst.src2 != v;
        case IROp::STORE_REG:
            return !inst.is_fp_store() && inst.src2 != v;
        default:
            return false;
    }
}
// Readers of a pinned register take the pin instead of a LOAD_REG copy, and readers of a value an op wrote into the pin
// (scan_pin_inplace, scan_pin_dests) take it instead of the copy made after the op (pin_alias_). All readers of the value must qualify: one that does not needs the
// copy anyway. Order is by op index, so a write inside a BRCOND_SKIP region counts as a write.
void FrostJIT::scan_pin_reads(const std::vector<IRInst>& insts) {
    pin_alias_.clear();
    if (pin_inplace_.empty()) return;  // no pins, or BIFROST_NO_PIN_INPLACE
    const size_t n = insts.size();
    pin_alias_.assign(4096, 0);
    // Every read of `v` after op `from` is a plain operand, and register `a` keeps its value until the last of them.
    const auto can_alias = [&](uint16_t v, int a, size_t from) {
        size_t last = from;
        for (uint16_t u : vreg_uses_[v]) {
            if (u <= from) continue;
            // An in-place update of `a` reads its old value as the pin; as its other operand `v` is a plain one.
            const bool updates = pin_inplace_[u] && insts[u].src1 == v;
            if (!updates && !pin_readable(insts[u], v)) return false;
            last = std::max<size_t>(last, u);
        }
        for (size_t k = from + 1; k < last; k++)
            if (pin_inplace_[k] == a + 1 || pin_dest_[k] == a + 1 ||
                (insts[k].op == IROp::STORE_REG && !insts[k].is_fp_store() && insts[k].dest == a)) return false;
        return true;
    };
    for (size_t i = 0; i < n; i++) {
        const IRInst& inst = insts[i];
        if (inst.op == IROp::LOAD_REG && !inst.is_fp_load() && inst.src1 <= 30 && arch_pin_[inst.src1] >= 0 && !pin_skip_[i]) {
            if (!(inst.dest > 32 && inst.dest < 4096) || !can_alias(inst.dest, inst.src1, i)) continue;
            pin_alias_[inst.dest] = static_cast<uint8_t>(inst.src1 + 1);
            pin_skip_[i] = 1;
        } else if (pin_result_[i]) {
            const uint8_t written = pin_inplace_[i] ? pin_inplace_[i] : pin_dest_[i];
            size_t end = i + 1;  // the ops folded into this one: extensions, the STORE_REG
            while (insts[end].op != IROp::STORE_REG) end++;
            if (!can_alias(pin_result_[i], written - 1, end)) continue;
            pin_alias_[pin_result_[i]] = written;
            pin_result_[i] = 0;
        }
    }
}
// A guarded scalar access whose address an earlier access of the same block already checked (the same base value
// and offset, a width no smaller) needs no gate compare of its own: `ldr x3, [x19]; str x4, [x19]`. Only
// straight-line scalar ops may sit between the two, and none may redefine the base: the check compares the address
// the earlier access used. A branch, call, fallback or barrier ends the search, except a mid-block exit (its taken side
// leaves the block, so the path that reaches the second access has passed the first), and a block with BRCOND_SKIP is not
// scanned because a skip can land between the two. The gate is raised without a handshake, so an access already
// past its check can run after it closes; skipping the second compare lengthens that window by the straight-line
// ops between the accesses and nothing else.
void FrostJIT::scan_covered_guards(const std::vector<IRInst>& insts) {
    const size_t n = insts.size();
    guard_cover_.assign(n, UINT32_MAX);
    guard_checked_.assign(n, 0);
    for (const IRInst& op : insts)
        if (op.op == IROp::BRCOND_SKIP) return;
    const auto straight_line = [](IROp op) {
        switch (op) {
            case IROp::NOP: case IROp::IMM: case IROp::MOV: case IROp::LOAD_REG: case IROp::STORE_REG:
            case IROp::ADD: case IROp::SUB: case IROp::MUL: case IROp::AND: case IROp::OR: case IROp::XOR:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::NOT: case IROp::NEG:
            case IROp::SEXT: case IROp::ZEXT: case IROp::UBFM: case IROp::SBFM:
            case IROp::ADDS: case IROp::SUBS: case IROp::TST:
                return true;
            default:
                return false;
        }
    };
    for (size_t i = 1; i < n; i++) {
        const IRInst& cur = insts[i];
        const bool cur_load = cur.op == IROp::LOAD_MEM;
        if (!cur_load && cur.op != IROp::STORE_MEM) continue;
        const int base = cur.src1;
        if (!(base > 32 && base < 4096)) continue;  // a scratch value: an architectural vreg can change under it
        const MemParams mp = cur_load ? cur.load_mem_params() : cur.store_mem_params();
        for (size_t j = i; j-- > 0;) {
            const IRInst& prev = insts[j];
            const bool prev_mem = prev.op == IROp::LOAD_MEM || prev.op == IROp::STORE_MEM;
            if (prev.aux == 1 && (prev.op == IROp::BRCOND_ZERO || prev.op == IROp::BRCOND_BIT || prev.op == IROp::BRCOND)) continue;
            if (!prev_mem && !straight_line(prev.op)) break;
            // A load into the base moves the address under every later access; so does any other write to it.
            if (prev.dest == base && prev.op != IROp::STORE_MEM) break;
            if (!prev_mem) continue;
            const MemParams pm = prev.op == IROp::LOAD_MEM ? prev.load_mem_params() : prev.store_mem_params();
            if (prev.src1 == base && pm.offset == mp.offset && pm.width >= mp.width) {
                guard_cover_[i] = static_cast<uint32_t>(j);
                break;
            }
        }
    }
}
} // namespace arm64emu
