// BlockCompiler.cpp — FrostJIT block translation.
//
// Holds translate_block(), which translates one ARM64 basic block to
// x86-64 code, and the publication of the result. translate_block:
//   1. Decodes ARM64 instructions via the shared decoder.
//   2. Translates each to IR ops (IR/Translate/).
//   3. Optimizes the IR (IR/Passes/Optimize.cpp).
//   4. Plans the frame and vector caches (BlockFrame.cpp), emits the
//      prologue and runs Lean's pre-scans (LeanPrescan.cpp; fold-ahead, FP-load,
//      lazy-load and scaled-add scans are inline here).
//   5. Compiles each IR op to x86 via compile_ir_inst() (FrostJIT.cpp,
//      CodeGen/).
//   6. Patches branch targets and block-chaining slots.
//   7. Returns a function pointer to the compiled block.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Carry/HotLoop.hpp"
#include "FrostJIT/Runtime/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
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
// BIFROST_PROF sampling-flag toggle (see Bifrost's System/Core/Emulator/JitBridge.cpp).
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
uint64_t (*FrostJIT::translate_block(ExecutionContext& emu, uint64_t start_pc))(CPU*, ExecutionContext*) {
    ProfTranslateGuard prof_g;
    BIFROST_ZONE("translate block");
    BIFROST_ZONE_CPU_TIME(start_pc);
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
    // The first lease of a parallel compiler can also arrive while a full cache drains.
    // Do not poison the entire generation for a temporary miss, or reuse a sealed tail.
    if (!code_lease_end_ && !recording_ && !take_code_lease()) {
        if (lease_waiting_) {
            core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        core_->code_budget_exhausted_ = true;
    }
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
    // Chain-skip is on by default, so BL_CALL runs only under
    // BIFROST_NO_CHAIN_SKIP=1; otherwise BL uses a chain slot unless Carry
    // follows it inside this frame.
    bl_call_disabled_ = chain_skip_enabled();
    // Bisection gates: BIFROST_NO_BL_CALL / BIFROST_NO_BLR_CALL disable the
    // native call-within-block for that form only (BL/BLR falls back to a
    // plain block-end dispatch, or CALL_INTERP for BLR).
    static const bool no_bl_call_ = dbg().no_bl_call;
    static const bool no_blr_call_ = dbg().no_blr_call;
    bl_call_disabled_ = bl_call_disabled_ || no_bl_call_;
    blr_call_disabled_ = no_blr_call_;
    // A block that spent its entry budget is compiled for good (Carry/HotSide.cpp), never taken from the disk cache again.
    const bool may_count = dbg().carry && dbg().carry_after > 0 && !recording_ && !dbg().jit_verify;
    const bool carry_hot = may_count && core_->carry_hot_starts_.may_contain(start_pc) &&
                           with_table([&](const FrostJIT& t) { return t.carry_hot_.count(start_pc) != 0; });
    // Persistent cache (CacheRecording.cpp): reuse a translation an earlier process recorded. A block without one is
    // compiled below as if there were no cache; the recorder makes the record on its own thread.
    if (!recording_ && !carry_hot && disk_cache_ready(emu)) {
        if (auto cached = install_cached(emu, start_pc)) return cached;
        // Installing a cached body can also seal the compiler's last chunk.
        if (!code_lease_end_) {
            if (lease_waiting_) core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
            else core_->renewal_wanted_.store(true, std::memory_order_relaxed);
            return nullptr;
        }
    }
    // W^X: toggle the code buffer to writable before emitting x86 code.
    // (No-op if W^X is disabled or the buffer is already writable.)
    make_writable();
    current_start_pc_ = start_pc;
    compile_edge_mark_ = mt_edges_.size();
    code_buf_overflow_ = false;
    // A guarded access exists only with fault sites and the window; a fault trace
    // needs each exit's block PC.
    if (!recording_ && !cold_stubs_ready_ && fault_sites_ && guest_memory_ && window_base_ && !dbg().fault_trace)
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
    countdown_pin_ = -1;
    selfloop_patch_off_ = 0;
    selfloop_target_off_ = 0;
    selfloop_reconcile_after_ = false;
    block_has_side_exit_ = false;
    carry_loop_side_reg_pass_ = false;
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
    carry_writes_.clear();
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
    vreg_slot_[32] = 0;  // XZR is not a scratch register; preserve its lazy sentinel
    vec_cache_reset();
    regalloc_stats_reset();
    allocation_events_.clear();
    allocation_profile_active_ = !dbg().regalloc_profile.empty();
    profile_sections_active_ = dbg().cpu_profile;
    profile_body_begin_ = SIZE_MAX;
    profile_ranges_.clear();
    // Only clear the vreg arrays up to the previous block's max_vreg_+1,
    // not all 4096 entries. Most blocks use only a few dozen vregs.
    int clear_limit = prev_max_vreg_ + 1;
    if (clear_limit > 4096) clear_limit = 4096;
    for (int i = 0; i < clear_limit; i++) {
        vreg_home_[i] = -1;
        vreg_dirty_[i] = false;
        vreg_last_use_[i] = 0;  // reset LRU timestamps
    }
    for (int i = 0; i < NUM_HOST_REGS; i++) reg_vreg_[i] = -1;
    max_vreg_ = 0;
    dirty_host_regs_ = 0;  // reset dirty-bitmask
    size_t block_start = code_buf_used_;
    // ── Translate ARM64 → IR ─────────────────────────────────────
    IRBlock ir_block;
    ir_block.keep_guest_pc = recording_;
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
    const int lean_limit = dbg().jit_block_limit ? dbg().jit_block_limit : 32;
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
    // Not in a recording compile: a block with a mid-block exit is not recordable.
    const bool side_exits_allowed = !dbg().no_side_exit && !dbg().no_selfloop && !dbg().jit_verify && !leaf_inline_enabled_ &&
                                    !(mt_active() && dbg().no_chain) && !recording_;
    bool side_exit_scanned = false;
    std::vector<uint64_t> side_exit_pcs;
    // Lean first, Carry when hot (Carry/HotSide.cpp): with BIFROST_CARRY_AFTER above 0 a block gets Carry's translation only after it ran
    // that many entries as a Lean block. Recording and verification compiles never use Carry, so they never count either.
    const bool lean_first = may_count;
    const bool carry_now = dbg().carry && (!lean_first || carry_hot);
    // On the timeline: which translation this is (its text names the guest pc; a pc seen again is a translation made again).
    BIFROST_ZONE_RENAME(carry_now ? "translate carry" : "translate lean");
    // Carry formation (on unless BIFROST_CARRY=0): past any forward conditional branch the block goes on along its fall-through, the taken side
    // becomes a mid-block exit, and the guest registers stay in host registers across what used to be a block edge.
    const bool carry_formation = carry_now && side_exits_allowed;
    // Only a promoted path can grow through more block boundaries. Keep
    // the original loop probe, IR density, call and side-exit limits.
    const int max_block_insts = carry_hot && carry_formation && !dbg().jit_block_limit ? 64 : lean_limit;
    int carry_exits = 0;
    // A block translated again after its profile (Carry/HotSide.cpp), or given Carry once it is hot, goes on through code that has a block of
    // its own by now, as a first translation does: otherwise the later translation, made when more of the code exists, comes out shorter.
    bool merge_known = carry_hot, profile_done = false, repeat_selected = false;
    if (carry_formation && core_->carry_tripped_.may_contain(start_pc)) with_table([&](const FrostJIT& t) {
        const auto found = t.carry_rounds_.find(start_pc);
        merge_known = merge_known || found != t.carry_rounds_.end();
        repeat_selected = found != t.carry_rounds_.end() && found->second == kCarryRepeatSelected;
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
    uint64_t first_run_end = 0;  // once a branch or jump was followed: the end of the run that starts at start_pc
    // Whether the block already holds the instruction at pc: the run from start_pc and each followed range, the current one up to cur_pc.
    auto block_holds = [&](uint64_t pc) {
        if (pc >= start_pc && pc < (followed_run ? first_run_end : cur_pc + 4)) return true;
        for (size_t i = 0; i < inlined_ranges_.size(); ++i) {
            const uint64_t from = inlined_ranges_[i].first;
            const uint64_t end = i + 1 == inlined_ranges_.size() && followed_run
                ? cur_pc + 4 : from + static_cast<uint64_t>(inlined_ranges_[i].second) * 4;
            if (pc >= from && pc < end) return true;
        }
        return false;
    };
    // Follow at most one direct call. The callee and continuation each
    // start a dependency range, including the RET in the callee's range.
    bool followed_call = false;
    uint64_t return_pc = 0;
    auto can_follow = [&](uint64_t pc) {
        if (!pc || block_holds(pc) || !window_base_ || !guest_memory_ ||
            (!dbg().no_native_libc && emu.native_libc_kind(pc) != NativeLibcKind::None) ||
            bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, pc)) return false;
        const uint64_t at = fetch_address(pc);
        if ((at & 3) || at > guest_memory_->window_size() - 4) return false;
        const auto flags = guest_memory_->direct_page_flags()[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
        constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
        return (flags & (need | Memory::GUEST_PAGE_UFFD_MISSING)) == need;
    };
    // A loop body up to twice the Lean cap stays one block (selfloop_extent).
    int block_cap = max_block_insts;
    bool loop_probed = false;
    auto within_cap = [&] {
        if (instr_count < block_cap) return true;
        if (loop_probed) return false;
        loop_probed = true;
        const int n = selfloop_extent(start_pc, cur_pc, instr_count, 2 * lean_limit);
        if (n > instr_count) block_cap = n;
        return instr_count < block_cap;
    };
    while (!block_ended && within_cap() &&
           !block_translation_budget_reached(ir_block, instr_count, g_alloc.next)) {
        // ── Block splitting at known entry points ──────────────────
        if (instr_count > 0 && cur_pc >= loop_tail_end && cur_pc != split_skip_pc && !merge_known) {
            // A previously compiled tail can make a short loop depend on entry order: splitting here hides its back-edge from the loop
            // optimizer. When that tail branches directly back to this block, recompile the bounded loop as one block (it may then
            // reach twice the Lean cap, as selfloop_extent allows). The table's facts are only a growth hint: the actual words are
            // translated as usual, with contiguous code_words_, instruction counts and all complexity caps.
            // The same holds when the loop is cut into more than two pieces, for instance by a block before the loop that ran into it
            // and stopped at the cap: then the words themselves must show the branch back to this block (selfloop_extent).
            const int32_t tail_len = block_at(cur_pc);
            if (tail_len != kNoBlock) {
                int loop_len = tail_len > 0 ? 0 : selfloop_extent(start_pc, cur_pc, instr_count, 2 * lean_limit);
                // A loop whose inner branches all leave it (they become mid-block exits) counts too.
                if (tail_len <= 0 && loop_len <= instr_count && side_exits_allowed && !side_exit_scanned) {
                    side_exit_scanned = true;
                    loop_len = side_exit_loop_extent(start_pc, 2 * lean_limit, side_exit_pcs);
                }
                if (tail_len > 0 && tail_len <= 2 * lean_limit - instr_count) {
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
            inst = fetch_code(cur_pc);
        } catch (...) { core_->block_profile.decode_fail++; break; }
        DecodedInst d;
        if (!decode(d, inst)) { core_->block_profile.decode_fail++; break; }
        // ── Leaf inlining (before the normal BL translation) ───────
        // The scan reads the callee in place, which only a guest thread may do (read_code).
        if (d.cls == InstClass::BL && leaf_inline_enabled_ && !bl_call_disabled_ && !recording_) {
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
        // ── Carry through an unconditional jump ──────────────────────
        // A `b` emits nothing and the block goes on at its target, as at a followed branch, so the edge joins the block and the
        // tail it jumps to is copied in. Only a short straight tail is: it must end (a return, call, indirect branch or backward
        // branch) within kCarryJumpTail instructions and the room the block has left, because every block that jumps there
        // translates its own copy (with no cap, Android start-up ran about 1% more instructions), and hold no forward conditional
        // branch (jump_tail_length says why). Not to the block's own start (that is the loop's back edge), code the block already
        // holds, a loop head (the block would copy its first pass), a path that branches back to the block's start (the jump would
        // close a loop, and a loop of a few passes per entry loses more at its entry and exits than it saves: bench_fib) or a
        // registered native libc routine (its native entry exists only at a block start).
        if (carry_formation && d.cls == InstClass::B && instr_count + 2 < block_cap) {
            const uint64_t target = cur_pc + static_cast<uint64_t>(d.imm);
            if (target != start_pc && !block_holds(target) &&
                (dbg().no_native_libc || emu.native_libc_kind(target) == NativeLibcKind::None) &&
                jump_tail_length(target, start_pc, std::min(kCarryJumpTail, block_cap - instr_count - 1)) >= 0) {
                block_words_.push_back(inst);
                instr_count++;
                ir_block.count = instr_count;
                if (followed_run) ++inlined_ranges_.back().second;
                else first_run_end = cur_pc + 4;
                cur_pc = target;
                split_skip_pc = target;
                followed_run = true;
                has_inlined_leaf = true;
                inlined_ranges_.emplace_back(target, 0);
                core_->carry_jumps_followed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // Carry if-conversion: TBZ/TBNZ; MOV Qd,Qa; B join; MOV Qd,Qb; B join.
        // Only two whole-register copies, no memory, no flags and a shared destination.
        if (carry_formation && carry_hot && !has_inlined_leaf && !block_stats_ && !dbg().need_store_pc() &&
            !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, cur_pc) && d.rt != 31 &&
            (d.cls == InstClass::TBZ || d.cls == InstClass::TBNZ) && d.imm == 12 &&
            instr_count + 5 < block_cap && g_alloc.next < 250 && ir_block.insts.size() < 506 &&
            (cur_pc & (Memory::PAGE_SIZE - 1)) <= Memory::PAGE_SIZE - 24 &&
            can_follow(cur_pc + 4) && can_follow(cur_pc + 8) && can_follow(cur_pc + 12) &&
            can_follow(cur_pc + 16) && can_follow(cur_pc + 20)) {
            uint32_t w[5] = {inst};
            bool valid = true;
            try {
                for (int j = 1; j < 5; ++j) w[j] = fetch_code(cur_pc + 4 * j);
            } catch (...) { valid = false; }
            auto copy = [](uint32_t op) {
                return (op & 0xffe0fc00u) == 0x4ea01c00u && ((op >> 5) & 31) == ((op >> 16) & 31);
            };
            const uint32_t dest = w[1] & 31, a = (w[1] >> 5) & 31, b = (w[3] >> 5) & 31;
            if (valid && copy(w[1]) && copy(w[3]) && (w[3] & 31) == dest &&
                w[2] == 0x14000003u && w[4] == 0x14000001u && dest != a && dest != b && a != b) {
                // Sign-extend the selected bit, broadcast the mask, and use
                // BSL (mask ? one : zero). Neither arm reads the destination.
                const uint16_t value = load_arm_reg(ir_block, d.rt);
                const uint16_t mask = g_alloc.alloc();
                BfParams bp{};
                bp.immr = bp.imms = d.imm_u & 63;
                bp.sf = true;
                emit_bf_typed(ir_block, IROp::SBFM, mask, value, bp, cur_pc);
                SimdDupParams dup{};
                dup.esize = 8;
                dup.q = true;
                emit_dup(ir_block, dest, mask, dup, cur_pc);
                const unsigned one = d.cls == InstClass::TBNZ ? b : a;
                const unsigned zero = d.cls == InstClass::TBNZ ? a : b;
                const uint32_t bsl = 0x6e601c00u | (zero << 16) | (one << 5) | dest;
                ir_block.insts.push_back(IRInst::make_native_simd(bsl, cur_pc));
                // Track the contiguous source span, including both arms, for
                // invalidation. As with other Carry branches, not for replay.
                for (uint32_t word : w) block_words_.push_back(word);
                instr_count += 5;
                ir_block.count = instr_count;
                cur_pc += 20;
                block_has_side_exit_ = true;
                continue;
            }
        }
        // A loop that sets bits with LDXR/ORR/STXR/CBNZ becomes one op (translate_exclusive_or).
        if ((d.cls == InstClass::LDXR || d.cls == InstClass::LDAXR) && instr_count + 4 <= block_cap &&
            guest_memory_ && !dbg().need_store_pc() && !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, cur_pc)) {
            uint32_t w[4] = {inst};
            bool readable = true;
            try {
                for (int j = 1; j < 4; ++j) w[j] = fetch_code(cur_pc + 4 * j);
            } catch (...) { readable = false; }
            if (readable && translate_exclusive_or(ir_block, w, cur_pc)) {
                return_pc = 0;  // as after any op carry_preserves_lr does not know
                for (uint32_t word : w) block_words_.push_back(word);
                instr_count += 4;
                ir_block.count = instr_count;
                if (followed_run) inlined_ranges_.back().second += 4;
                cur_pc += 16;
                continue;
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
                const int n = side_exit_loop_extent(start_pc, 2 * lean_limit, side_exit_pcs);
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
        const size_t before = ir_block.insts.size();
        const bool room = instr_count + 1 < block_cap;
        const bool take_call = d.cls == InstClass::BL && !followed_call && carry_hot && carry_formation &&
            chain_skip_enabled() && !no_bl_call_ && !dbg().no_chain && !dbg().need_store_pc() && room &&
            can_follow(cur_pc + static_cast<uint64_t>(d.imm));
        const bool take_return = return_pc && d.cls == InstClass::RET && d.rn == 30 && room && can_follow(return_pc);
        bool ends = false;
        if (take_return) {
            follow_to = return_pc;
            return_pc = 0;
            ir_block.insts.push_back(IRInst::make_brcond_fallthru(follow_to, cur_pc, FollowedEdge::Return));
            core_->carry_returns_followed.fetch_add(1, std::memory_order_relaxed);
        } else {
            ends = translate_to_ir(ir_block, d, cur_pc);
            if (take_call && ends && ir_block.insts.back().op == IROp::BRCOND_FALLTHRU) {
                // Chain-skip BL emits the architectural LR write followed by
                // a direct branch. Keep both, but continue at the target.
                follow_to = ir_block.insts.back().fallthru_params().target;
                ir_block.insts.back() = IRInst::make_brcond_fallthru(follow_to, cur_pc, FollowedEdge::Call);
                ends = ir_block.ends_with_branch = false;
                followed_call = true;
                return_pc = cur_pc + 4;
                core_->carry_calls_followed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (follow_to) block_has_side_exit_ = true;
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
        if (return_pc && !take_call) {
            for (size_t i = before; i < ir_block.insts.size(); ++i)
                if (!carry_preserves_lr(ir_block.insts[i])) { return_pc = 0; break; }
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
                if (!followed_run) first_run_end = cur_pc + 4;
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
        {
            const uint64_t off = emu.libc_object_relative_offset(start_pc);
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
    if (!no_opt_ && !has_brcond_skip) {
        optimize_ir(ir_block);
        sink_flag_setters(ir_block);
    }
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
    // Plan from the final IR, before Carry sets up its profile and the
    // prologue chooses between the block's frame and the shared chain frame.
    const uint32_t stack_bytes = prepare_block_frame(ir_block);
    // Profile only promoted, contiguous integer loops. A hot header
    // alone does not tell us how many passes execute per entry.
    static_assert(kCarryMaxExits < 8);  // high bit of flipped marks a loop probe
    const bool repeat_candidate = carry_hot && carry_formation && mt_active() &&
            !dbg().no_chain && !dbg().no_carry_follow &&
            !ir_block.insts.empty() && ir_block.insts.back().op == IROp::BRCOND_FALLTHRU &&
            !block_words_.empty() && (block_words_.back() & 0xfc000000u) == 0x14000000u &&  // B, not BL
            block_has_side_exit_ && !has_inlined_leaf && !block_stats_ && !dbg().no_pin &&
            !dbg().jit_slow_stores && !dbg().need_store_pc() && !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, start_pc) &&
            (dbg().no_native_libc || emu.native_libc_kind(start_pc) == NativeLibcKind::None) &&
            hot_carry_loop(ir_block.insts, start_pc);
    // The profile of a block with exits Carry formed (Carry/HotSide.cpp), unless it had its rounds.
    if (carry_formation && !dbg().no_carry_follow && block_has_side_exit_ && !profile_done) {
        int n = 0;
        bool fits = true;
        for (const CarryExit& e : carry_exits_)
            if (repeat_candidate || e.eligible) { ++n; fits &= static_cast<int64_t>(e.pc - start_pc) == static_cast<int32_t>(e.pc - start_pc); }
        if (n > 0 && n <= kCarryMaxExits && fits) {
            carry_profile_ = new_carry_profile();
            carry_profile_->block_pc = start_pc;
            if (repeat_candidate) carry_profile_->flipped = kCarryRepeatProfile;
            carry_profile_->budget = kCarryProfileBudget;
            for (const CarryExit& e : carry_exits_) {
                if (!repeat_candidate && !e.eligible) continue;
                carry_profile_->branch_off[carry_profile_->exits] = static_cast<int32_t>(e.pc - start_pc);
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
    // block are always ≤ its own max_vreg, and prepare_block_frame caps at
    // 4095. Disabled mode keeps the old per-block frame.
    emit_u32(chain_skip_enabled() ? kChainSkipFrameBytes : stack_bytes);
    emit_byte(0x48); emit_byte(0x8D); emit_modrm_disp(CPU_REG, RDI, kCpuBias);  // lea rbx, [rdi+kCpuBias]
    // Stash the ExecutionContext* in CPU::jit_emu. R14 is then FREE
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
    // the contract: a call needing the entry PC still gets a stub. A recorded
    // fault exit stores its own PC (see emit_memory_fault_exit).
    chain_entry_pc_off_ = SIZE_MAX;
    // Register passing (BIFROST_CARRY, RegisterPassing.cpp): a block that is not a loop (a loop's pins own their registers) and whose entry runs
    // nothing a register entry would skip (the block trace, a native libc diversion) loads the guest registers it
    // reads first at its entry, and a chain edge whose predecessor already holds them enters past those loads (statistics count past them).
    // Straight-line scalar copies often overwrite the same temporary for
    // each field. Let the existing pin path keep it across accesses: each
    // deferred guard snapshots its current value for a precise fault exit.
    // Decide BEFORE selecting register entry: it owns the same host regs.
    int copy_pin = -1;
    if (ir_block.insts.size() >= 24 && fault_sites_ && guest_memory_ && window_base_ &&
        !dbg().no_pin && !dbg().no_pin_inplace && !dbg().jit_verify && !dbg().jit_slow_stores &&
        !dbg().need_store_pc() && !recording_) {
        unsigned writes[31]{};
        for (size_t i = 0; i < ir_block.insts.size(); ++i) {
            const IRInst& op = ir_block.insts[i];
            if (op.op == IROp::BR && i + 1 == ir_block.insts.size()) break;
            if (op.op == IROp::LOAD_MEM || op.op == IROp::STORE_MEM ||
                (op.op == IROp::LOAD_REG && !op.is_fp_load())) continue;
            if (op.op != IROp::STORE_REG || op.is_fp_store() || op.dest >= 31 ||
                i == 0 || ir_block.insts[i - 1].op != IROp::LOAD_MEM ||
                op.src1 <= 32 || op.src1 >= 4096 || op.src1 != ir_block.insts[i - 1].dest) {
                copy_pin = -1;
                break;
            }
            if (++writes[op.dest] >= 6) copy_pin = op.dest;
        }
    }
    // Only hot, contiguous scalar regions can promote an unconditional
    // repeat. Decide once: pin ownership, register entry, and the stop
    // sentinel check must agree on which backedges skip the prologue.
    bool loop_block = false;
    if (!ir_block.insts.empty()) {
        const IRInst& last = ir_block.insts.back();
        loop_block = (last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT) &&
                     last.branch_target() == start_pc;
        if (repeat_selected && repeat_candidate) loop_block = true;
    }
    bool rp_possible = false;
    {
        const bool rp_eligible = !dbg().no_reg_pass && chain_skip_enabled() && !loop_block && !recording_ &&
                                 !dbg().jit_verify && !dbg().jit_slow_stores &&
                                 !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, start_pc) &&
                                 !(!dbg().no_native_libc && fault_sites_ && emu.native_libc_kind(start_pc) != NativeLibcKind::None);
        rp_possible = carry_now && rp_eligible && copy_pin < 0;
        if (rp_possible) {
            rp_prepare_hints(ir_block, start_pc);
            rp_select_entry(ir_block, start_pc);
            rp_entry_ = rp_entry_n_ > 0;
        }
        // A Lean block that Carry would translate differently (a register entry, or formation outside a loop: a loop that stays one
        // block comes out the same) counts its entries towards its Carry translation (emit_carry_budget_check, carry_promote).
        if (lean_first && !carry_hot && (rp_eligible || (side_exits_allowed && !loop_block))) {
            lean_budget_ = new_lean_budget();
            *lean_budget_ = static_cast<int32_t>(dbg().carry_after);
        }
    }
    if (defer_pc_store()) {
        bool may_call_out = false;
        for (const IRInst& inst : ir_block.insts) {
            switch (inst.op) {
                case IROp::NOP: case IROp::IMM: case IROp::GUEST_PC_IMM: case IROp::MOV:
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
    if (bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, start_pc)) {
        emit_cpu_address(RDI);
        emit_mov_imm64(RSI, start_pc);
        emit_mov_imm64(RDX, ir_block.fwd_enabled ? 1 : 0);
        emit_push(WIN_REG);
        emit_call_aligned(&jit_trace_block_entry, 1);
        emit_pop(WIN_REG);
    }
    // A guest memcpy/memmove/memset (recorded by the loader, NativeLibc.hpp): large calls leave for the host's routine.
    // Not under differential replay (the replay would re-run the guest routine for one block and diverge), store
    // tracing, or a recording compile (the recorder leaves such a block out).
    if (!dbg().no_native_libc && !dbg().jit_verify && !dbg().jit_slow_stores && !dbg().need_store_pc() &&
        fault_sites_ && !recording_) {
        const NativeLibcKind libc_kind = emu.native_libc_kind(start_pc);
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
    // our own start_pc), up to nine arch GPRs — first of all the loop-carried
    // ones, READ before they are WRITTEN in each iteration — are PINNED to fixed
    // host regs for the whole loop (select_arch_pins). The prologue preloads them from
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
    //   * the arch vreg is written ONLY via STORE_REG (FP_F2I_FIXED's GPR form
    //     and FMOV_F2G write arch dests directly through store_reg_to_vreg,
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
        tag_count_reg_ = -1;
        keep_store_dest_ = false;
        bool no_selfloop = (mt_active() && dbg().no_chain) ||
            dbg().no_selfloop;
        if (loop_block && !no_selfloop && !dbg().no_pin &&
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
        if (copy_pin >= 0) {
            arch_pin_[copy_pin] = PIN_REGS[0];
            pinned_host_regs_ = 1u << PIN_REGS[0];
            keep_store_dest_ = true;
        }
    }
    // A repeat owns its pinned layout. Only the side edges which publish
    // canonical GPRs may advertise that edge's surviving host copies.
    const bool loop_pass_allowed = loop_block && keep_store_dest_ && chain_skip_enabled() &&
        !dbg().no_reg_pass && !recording_ && !carry_profile_;
    if (loop_pass_allowed) {
        // The conditional class already repeats with pins. It receives no
        // new region formation: only its existing, promoted and short
        // scalar loops with ordinary side exits can pass those copies.
        const bool hot_conditional_loop = carry_hot && carry_formation && mt_active() &&
            block_has_side_exit_ && instr_count <= 40 && !block_stats_ &&
            !dbg().need_store_pc() && !dbg().jit_slow_stores &&
            ir_block.insts.back().op != IROp::BRCOND_FALLTHRU &&
            !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, start_pc) &&
            (dbg().no_native_libc || emu.native_libc_kind(start_pc) == NativeLibcKind::None) &&
            loop_allows_extra_pins(ir_block.insts);
        carry_loop_side_reg_pass_ = (repeat_selected && repeat_candidate) || hot_conditional_loop;
    }
    rp_mirrors_ = rp_possible && !keep_store_dest_;
    if (!rp_mirrors_) rp_clear_hints();
    // A loop owns its pins. Let a matching edge supply clean values in those
    // exact hosts, without installing ordinary register mirrors. Only skip
    // pin loads: any earlier work at the chain entry rules this out.
    uint64_t loop_layout = 0;
    uint32_t preloaded = 0;
    if (loop_pass_allowed && dbg().carry && copy_pin < 0 && !dbg().jit_slow_stores &&
        !dbg().need_store_pc() && !vec_cache_active_ && !fp_cache_active_ &&
        !block_stats_ && !lean_budget_ && code_buf_used_ == chain_entry_off_) {
        for (int a = 0; a <= 30; ++a) {
            const int host = arch_pin_[a];
            if (host < 0 || rp_host_index(host) < 0) continue;
            const uint64_t next = rp_layout_add(loop_layout, a, host);
            if (next == loop_layout) break;  // packed layout full
            loop_layout = next;
            emit_load_arm(host, a);
            preloaded |= 1u << a;
        }
    }
    const size_t loop_entry = code_buf_used_;
    // Both entries load every remaining pin (including R11, the MT jump
    // scratch) and run the stop check. Only repeats skip the whole prologue.
    // Register all clean mappings in guest order, including max_vreg_ so
    // the first body read sees the pin even before any other allocation.
    for (int a = 0; a <= 30; a++) {
        if (arch_pin_[a] >= 0) {
            if (!(preloaded & (1u << a))) emit_load_arm(arch_pin_[a], a);
            vreg_home_[a] = arch_pin_[a];
            reg_vreg_[arch_pin_[a]] = a;
            vreg_dirty_[a] = false;
            vreg_last_use_[a] = ++regalloc_lru_counter_;
            if (a > max_vreg_) max_vreg_ = a;
        }
    }
    if (loop_block && keep_store_dest_ && !mt_active() && !rp_entry_ && !carry_profile_ &&
        inlined_ranges_.empty() && carry_exits_.empty() &&
        !dbg().jit_slow_stores && !dbg().no_chain && cold_stubs_ready_)
        schedule_countdown(ir_block.insts);
    // A published MT self-loop checks the callback sentinel once per entry here, past the pin preloads and before
    // the body start the back edge jumps to, so an iteration pays no compare for it.
    if (loop_block && mt_active() && !dbg().no_selfloop && !dbg().no_chain) {
        emit_selfloop_stop_entry_check(start_pc);
        selfloop_stop_hoisted_ = true;
    }
    // Every entry loads the loop's BZHI count (select_arch_pins); a repeat keeps it.
    if (tag_count_reg_ >= 0) emit_mov_imm32_zext(tag_count_reg_, 56);
    // Record the block body start offset (after prologue). Used for
    // self-loop chaining: the selfloop slot is patched to jmp here.
    block_body_start_off_ = code_buf_used_;
    // Borrow a pinned, unchanged tagged guest base across a Q load / FP /
    // Q store. Keep both normalization operations and both memory guards;
    // only avoid copying the same base into a scratch vreg that can spill.
    if (loop_block && keep_store_dest_ && data_tbi() && !mt_active() &&
        !rp_entry_ && !rp_mirrors_ && !recording_ &&
        !dbg().jit_verify && !dbg().jit_slow_stores && !has_brcond_skip &&
        inlined_ranges_.empty() && carry_exits_.empty()) {
        auto& ops = ir_block.insts;
        for (size_t i = 0; i + 2 < ops.size(); ++i) {
            auto& seed = ops[i];
            auto& load = ops[i + 1];
            const uint16_t addr = seed.dest, arch = seed.src1;
            if (seed.op != IROp::LOAD_REG || seed.is_fp_load() || addr <= 32 ||
                arch >= 31 || arch_pin_[arch] < 0 || load.op != IROp::SIMD_LD16 ||
                load.src1 != addr || load.arm_pc != seed.arm_pc ||
                load.ld16_params().count > 1 || load.ld16_params().offset) continue;

            bool has_fp = false;
            size_t j = i + 2;
            const auto in_between = [&](const IRInst& op) {
                // These ops cannot update the base or enter the interval from
                // elsewhere. FP's semantic fallback keeps the guest pin layout.
                switch (op.op) {
                    case IROp::NOP:
                        return true;
                    case IROp::IMM: case IROp::ADD: case IROp::SUB:
                        return op.dest > 32;
                    case IROp::SUBS: case IROp::ADDS:
                        // Here zero is the discarded compare result, not a
                        // plain arithmetic write to architectural x0.
                        return op.dest == 0 || op.dest > 32;
                    case IROp::LOAD_REG:
                        return !op.is_fp_load() && op.dest > 32;
                    case IROp::STORE_REG:
                        return !op.is_fp_store() && op.dest != arch;
                    case IROp::SIMD_LOGICAL:
                        return true;
                    case IROp::SIMD_FP_ARITH: case IROp::SIMD_FP_FMA:
                        has_fp = true;
                        return true;
                    default:
                        return false;
                }
            };
            // Bound compile work; beyond this short window leave the original
            // vreg and its allocator decisions alone.
            while (j < ops.size() && j - i <= 16 && in_between(ops[j])) ++j;
            if (!has_fp || j >= ops.size() || j - i > 16) continue;
            auto& store = ops[j];
            if (store.op != IROp::SIMD_ST16 || store.src1 != addr ||
                store.st16_params().count > 1 || store.st16_params().offset) continue;

            // Clang can emit this same store with or without a writeback.
            size_t update = SIZE_MAX;
            if (j + 3 < ops.size()) {
                const auto& step = ops[j + 1];
                const auto& add = ops[j + 2];
                const auto& write = ops[j + 3];
                if (step.op == IROp::IMM && step.imm_value() == 16 &&
                    add.op == IROp::ADD && add.src1 == addr && add.src2 == step.dest &&
                    write.op == IROp::STORE_REG && !write.is_fp_store() &&
                    write.dest == arch && write.src1 == add.dest &&
                    step.arm_pc == store.arm_pc && add.arm_pc == store.arm_pc &&
                    write.arm_pc == store.arm_pc)
                    update = j + 2;
            }

            // Track actual scratch operands (including nonstandard operand
            // fields), not just src1/src2, before liveness is built.
            bool only_known_readers = true;
            visit_scratch_reads(ops, [&](uint16_t v, size_t k) {
                if (v == addr && k != i + 1 && k != j && k != update)
                    only_known_readers = false;
            });
            for (size_t k = 0; k < ops.size(); ++k)
                if (k != i && ops[k].dest == addr) only_known_readers = false;
            if (!only_known_readers) continue;
            load.src1 = store.src1 = arch;
            if (update != SIZE_MAX) ops[update].src1 = arch;
            seed = IRInst::make(IROp::NOP, 0, 0, 0, 0, seed.arm_pc);
        }
    }
    // ── Compute liveness: for each vreg, find the last op that uses it ──
    // This lets us free host regs of dead vregs immediately after their
    // last use, instead of keeping them cached until eviction. Without
    // this, the register allocator treats all vregs as live until the end
    // of the block, causing unnecessary spills when register pressure is
    // high (e.g., a few live vregs while dead ones occupy the rest of the
    // host regs).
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
        // Only pins and register mirrors need the full use lists before
        // emission. The last-use table itself is needed for every block.
        const bool eager_uses = rp_mirrors_ || pinned_host_regs_ != 0;
        int highest_used = 31;
        visit_scratch_reads(ir_block.insts, [&](uint16_t v, size_t i) {
            vreg_last_use_op_[v] = static_cast<int>(i);
            if (eager_uses) note_vreg_use(v, static_cast<uint16_t>(i));
            if (v > highest_used) highest_used = v;
        });
        // A straight-line block can also overwrite a register across a
        // faultable access. Its fault tail is the only observer in that case.
        if (rp_mirrors_ && !has_brcond_skip && !no_opt_ && fault_sites_)
            plan_carry_writes(ir_block.insts);
        vreg_last_use_high_ = highest_used;
        // Carry can extend a value to an implicit observer, and releasing
        // a mirror can rebind a register. Preserve ordered lists in that case.
        // Otherwise only an explicit input can die at this op.
        kill_ops_ = n;
        if (rp_mirrors_) {
            if (kills_per_op_.size() < n) kills_per_op_.resize(n);
            for (size_t i = 0; i < n; i++) kills_per_op_[i].clear();
            for (int v = 32; v <= highest_used; v++) {
                if (vreg_last_use_op_[v] >= 0) {
                    kills_per_op_[vreg_last_use_op_[v]].push_back(static_cast<uint16_t>(v));
                }
            }
        }
        // ── Fold-lookahead pre-scan ─────────────────────────────────
        // For each IMM whose dest's ONLY read is the immediately-following
        // op (and that op is a foldable ALU/shift consuming the dest as a
        // dead src2), classify it so the IMM codegen can skip emitting the
        // mov entirely — the consumer folds the const into an x86
        // immediate and never reads the vreg's host mapping or stack slot.
        // The conditions mirror the consumer's fold guards EXACTLY
        // (Arithmetic.cpp): the IMM case additionally checks immediate fit
        // for the ALU class, including plain AND's unsigned mask range.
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
                    fold_ahead_kind_[i] = 1;  // ALU fold — check immediate fit in the emitter
                    break;
                case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
                    fold_ahead_kind_[i] = 2;  // shift fold — any count folds
                    break;
                case IROp::SUBS: case IROp::ADDS: {
                    // CMP/SUBS/ADDS with an immediate (FrostJIT.cpp ADDS/SUBS): the
                    // 32-bit form takes any constant, the 64-bit one needs imm32 fit.
                    const bool no_result = nx.dest == 0 ||
                        (nx.dest > 32 && nx.dest < 4096 &&
                         vreg_last_use_op_[nx.dest] <= static_cast<int>(i + 1));
                    if (nx.op == IROp::ADDS && no_result && !jit_analysis::can_fold_cmn(im.imm_value())) break;
                    fold_ahead_kind_[i] = nx.addsub_params().bits == 32 ? 2 : 1;
                    break;
                }
                case IROp::TST:
                    fold_ahead_kind_[i] = nx.tst_params().sf ? 1 : 2;
                    break;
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
    scan_result_constraints(ir_block.insts);
    // A forward skip can bypass a predicted conflict.
    if (has_brcond_skip) gpr_clobbers_.clear();
    scan_covered_guards(ir_block.insts);
    scan_pin_inplace(ir_block.insts);
    scan_pin_dests(ir_block.insts);
    scan_pin_reads(ir_block.insts, loop_block && copy_pin < 0 && !has_brcond_skip);
    // Every write to a copy pin is an adjacent LOAD_MEM + STORE_REG
    // folded by scan_pin_dests. Keep all unpinned writes eager.
    if (copy_pin >= 0) keep_store_dest_ = false;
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
        fp_store_src_ = -1;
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
                // A synchronous fault exposes the incoming NZCV to the
                // signal handler even when the successful path overwrites
                // it before any explicit reader. Match emit_memory_guard.
                case IROp::LOAD_MEM: case IROp::STORE_MEM:
                case IROp::SIMD_LD16: case IROp::SIMD_ST16:
                case IROp::SIMD_STRUCT_MEM: case IROp::SIMD_STRUCT_LANE:
                case IROp::ATOMIC: case IROp::LDXR_FAST:
                case IROp::STXR_FAST: case IROp::STLR_FAST:
                    consumer = true;
                    break;
                // An interpreter step or a memory helper: the instruction can read NZCV or fault.
                case IROp::CALL_INTERP: case IROp::SIMD_NATIVE_STRUCT:
                    consumer = true;
                    break;
                case IROp::MRS:
                    consumer = inst.mrs_reg() == SystemOp::NZCV;
                    break;
                case IROp::MSR:
                    consumer = is_flag_op(inst.msr_reg());
                    break;
                case IROp::FP_CMP:
                    consumer = inst.fp_cmp_params().conditional;
                    break;
                case IROp::CSEL: case IROp::CSINC: case IROp::CSINV: case IROp::CSNEG:
                case IROp::ADCS: case IROp::SBCS: case IROp::CCMP:
                case IROp::FP_CSEL: case IROp::BRCOND: case IROp::BRCOND_SKIP:
                    consumer = true;
                    break;
                case IROp::BRCOND_FALLTHRU:
                    consumer = inst.fallthru_params().edge != FollowedEdge::None;  // a callback stop sees the flags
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
        // These adjacent vector ops have no GPR inputs, results or side exits.
        if ((inst.op == IROp::SIMD_FP_FMA || inst.op == IROp::SIMD_FP_ARITH) &&
            !dbg().need_store_pc() && !dbg().jit_verify &&
            !dbg().jit_slow_stores && !recording_ && !nzcv_lazy_.active) {
            const bool try_loop = inst.op == IROp::SIMD_FP_FMA && !i && loop_block &&
                                  !dbg().no_selfloop && !dbg().no_chain;
            if (unsigned count = compile_fp_group(inst, try_loop)) {
                i += count - 1;
                continue;
            }
        }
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
            const int handoff = pin_handoff_src_.empty() ? 0 : pin_handoff_src_[i];
            const int a1 = handoff ? handoff : (pin_in_place ? 0 : alias(to_compile->src1));
            const int a2 = alias(to_compile->src2);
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
        const int pin_written = pin_in_place ? pin_inplace_[i] - 1 : pin_dest;
        // An in-place update leaves its pin too when a helper call before it dropped the pin: the op then reloaded the register.
        if (pin_written >= 0) finish_pin_dest(pin_written);
        if (pin_written >= 0 && pin_result_[i]) {
            // The new value is read after the STORE_REG: those readers get a copy, off the loop-carried chain.
            const int copy = alloc_reg();
            emit_mov_reg(copy, arch_pin_[pin_written]);
            set_vreg_reg(pin_result_[i], copy);
        }
        // A non-IMM op defining a vreg invalidates any const entry for it
        // (defensive; the monotonic allocator makes collisions impossible).
        if (inst.op != IROp::IMM) jit_consts_.erase(inst.dest);
        // Free host regs of vregs whose last use was this op. Dead vregs
        // are freed immediately, making room for new vregs without eviction.
        if (rp_mirrors_) {
            for (uint16_t v : kills_per_op_[i])
                if (v != inst.dest) rp_release(v);
        } else {
            // Use the original inputs, not a rewritten pin or fold. Match
            // the liveness scan: LOAD_REG has an architectural register
            // number, not a scratch input. Keep in-place results alive.
            auto release = [&](uint16_t v) {
                if (v > 31 && v <= vreg_last_use_high_ && v != inst.dest &&
                    vreg_last_use_op_[v] == static_cast<int>(i))
                    kill_vreg(v);
            };
            if (inst.op != IROp::LOAD_REG) {
                release(inst.src1);
                if (inst.src2 != inst.src1) release(inst.src2);
            }
            if (inst.aux > 31 && (inst.op == IROp::LOAD_REG ||
                    (inst.aux != inst.src1 && inst.aux != inst.src2)))
                release(inst.aux);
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
    gpr_clobbers_.clear();
    next_clobber_ = 0;
    fold_ahead_kind_.clear();
    zext32_fused_.clear();
    sext_load_.clear();
    guard_cover_.clear();
    guard_checked_.clear();
    fp_load_.clear();
    fp_load_done_ = SIZE_MAX;
    fp_store_src_ = -1;
    lazy_load_.clear();
    scaled_add_.clear();
    pin_inplace_.clear();
    pin_skip_.clear();
    pin_result_.clear();
    pin_dest_.clear();
    pin_alias_.clear();
    pin_handoff_src_.clear();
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
        // Fall-through (the block limit hit before any block-ender): the next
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
    // prologue's `lea rbx` and the emulator store, and the MT slot and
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
        const size_t expired =
            mt ? SIZE_MAX : emit_st_slot_poll((unchainable_end_ || indirect_exit_) ? 0 : chain_target_pc_, CPU_REG, false);
        chain_patch_off = code_buf_used_;
        if (mt) emit_mt_chain_slot(unchainable_end_ ? 0 : chain_target_pc_);
        else emit_slot_nop5();
        if (expired != SIZE_MAX) patch_jcc_rel8(expired, static_cast<int8_t>(code_buf_used_ - (expired + 2)));
        // A register branch's slot is never patched (dynamic target); try
        // the indirect-branch table instead of returning to the dispatcher.
        if (indirect_exit_ && !dbg().no_chain) emit_indirect_branch_probe();
        // Cold exit (only reached when the slot above is unpatched).
        if (imm_after_slot) emit_mov_imm_to_rax(late_fall_pc_);
        if (pc_after_slot) emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(false);
    } else {
        // ── Chain-capable epilogue (original layout) ────────────────
        emit_cpu_address(RDI);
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
        if (!mt) emit_st_slot_poll(unchainable_end_ ? 0 : chain_target_pc_, RDI, true);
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
        // The chunk is full, not the buffer: once more in a fresh one. A block is far smaller than a chunk. The recorder
        // has only its own buffer.
        if ((core_ != this || recycles_code_) && !recording_ && code_lease_end_ - block_start < kCodeChunk && take_code_lease()) {
            discard_staged();
            make_executable();
            return translate_block(emu, start_pc);
        }
        // A recording that does not fit leaves the block unrecorded; the budget is not the reason. Recycling is freeing
        // chunks: interpret for now and translate again once one is free (no fallback entry, no renewal).
        if (recording_ || lease_waiting_) {
            discard_staged();
            if (!recording_) core_->recycle_waits.fetch_add(1, std::memory_order_relaxed);
            make_executable();
            return nullptr;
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
    auto fn = (uint64_t(*)(CPU*, ExecutionContext*))(code_buf_ + block_start);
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
        entry.chain_entry = (uint64_t(*)(CPU*, ExecutionContext*))(code_buf_ + chain_entry_publish);
    {
        RegPass info;
        if (rp_entry_ && chain_skip_enabled()) {
            info.regs_entry_off = static_cast<uint32_t>(regs_entry_publish);
            info.entry_layout = rp_entry_layout_;
            info.stub_first = rp_stub_first_;
            info.stub_count = static_cast<uint8_t>(rp_stub_n_);
        } else if (loop_layout && !block_calls_out_) {
            // No partial stubs or deferred PC store. An incomplete match
            // must take the plain entry and reload all pins.
            info.regs_entry_off = static_cast<uint32_t>(loop_entry);
            info.entry_layout = loop_layout;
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
            // Patch the selfloop slot, the epoch poll's `je rel32`: → block body
            // start, or the reconcile stub that precedes it when the loop layout needs one.
            patch_jcc_rel32(selfloop_patch_off_, static_cast<int32_t>(selfloop_target_off_ - (selfloop_patch_off_ + 6)));
        }
    }
    if (recording_) {  // publishes nothing
        capture_compile(*record_out_, start_pc, block_start, entry, has_inlined_leaf);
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
    if (mt_active()) { link_mt_block(start_pc, edge_target(start_pc), blocks_[start_pc]); return; }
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
    if (recording_) return;
    if (!staging_) { publish_block(pc, entry); return; }
    staged_entry_ = entry;
    staged_ = true;
    staged_linked_ = false;
}
} // namespace arm64emu
