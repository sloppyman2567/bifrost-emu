// BlockFormation.cpp — which guest instructions a block holds, and their IR.
//
// The first stage of translate_block (BlockCompiler.cpp): decodes from start_pc, translates each instruction (IR/Translate/) and decides
// where the block goes on or stops. A Lean block runs to a branch, a block that already exists or a limit. A Carry block also goes on past
// forward conditional branches, which become mid-block exits, through short jumps and through one call with its return. A region
// (BIFROST_REGIONS) is a longer Carry block that also follows several calls and the usual target of an indirect branch. Quick start
// decodes its blocks itself (QuickStart.cpp).
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "FrostJIT/Carry/HotLoop.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>
namespace arm64emu {
extern thread_local bool bl_call_disabled_;
class FrostJIT::BlockFormer {
public:
    BlockFormer(FrostJIT& j, BlockBuild& b);
    void run();
private:
    FrostJIT& jit;
    BlockBuild& build;
    ExecutionContext& emu;
    IRBlock& ir_block;
    const uint64_t start_pc;
    uint64_t& cur_pc;
    int& instr_count;
    bool& has_inlined_leaf;
    const bool carry_formation;
    // Grow simple blocks beyond the old fixed cap, but stop dense IR
    // before scratch/frame growth becomes excessive. Calls retain their
    // independent limits. The diagnostic cap permits matched A/B runs.
    const int lean_limit = dbg().jit_block_limit ? dbg().jit_block_limit : 32;
    // A region: a promoted block that kept running, and goes on through several calls, their returns and the usual target of an indirect
    // branch. Without one a block follows at most one direct call.
    const bool region;
    // Only a promoted path can grow through more block boundaries. Keep
    // the original loop probe, IR density, call and side-exit limits.
    const int max_block_insts;
    // Each interpreter step drops the cached registers, and many in one long block (__multf3 has about 10) make a cascade of reloads: after
    // this many the next instruction that needs one starts a new block.
    static constexpr int MAX_CALL_INTERP_PER_BLOCK = 2;
    // A native call drops them too. Two are enough for a short sequence of calls.
    static constexpr int MAX_BL_CALL_PER_BLOCK = 2;
    int call_interp_count = 0;
    int bl_call_count = 0;
    uint64_t loop_tail_end = 0;
    bool side_exit_scanned = false;
    std::vector<uint64_t> side_exit_pcs;
    int carry_exits = 0;
    // A block translated again after its profile (Carry/HotSide.cpp), or given Carry once it is hot, goes on through code that has a block of
    // its own by now, as a first translation does: otherwise the later translation, made when more of the code exists, comes out shorter.
    bool merge_known;
    uint64_t split_skip_pc = 0;  // a followed branch's target: its code is copied even when a block starts there
    bool followed_run = false;
    uint64_t first_run_end = 0;  // once a branch or jump was followed: the end of the run that starts at start_pc
    // The callee and continuation of a followed call each start a dependency range, including the RET in the callee's.
    const int max_exits;
    bool followed_call = false;
    // The calls the path is inside of. X30 still holds return_pc if `proven`: no op since the call may have written it (carry_preserves_lr).
    struct OpenCall { uint64_t entry, return_pc; bool proven; size_t first_range, index; };  // first_range: where its code starts in inlined_ranges_
    std::vector<OpenCall> open_calls;
    int followed_indirect = 0, followed_calls = 0;
    bool tail_known = false;  // the indirect branch that ends a block that is not a region has a usual target
    // A loop body up to twice the Lean cap stays one block (selfloop_extent).
    int block_cap = max_block_insts;
    bool loop_probed = false;

    static constexpr int32_t kNoBlock = -1;
    int32_t block_at(uint64_t pc) const;
    bool block_holds(uint64_t pc) const;
    bool holds_since(size_t first, uint64_t pc) const;
    bool can_follow(uint64_t pc) const { return !block_holds(pc) && followable(pc); }
    bool followable(uint64_t pc) const;
    bool can_call(uint64_t pc) const;
    bool can_return(uint64_t pc) const;
    bool within_cap();
    bool stops_at_known_block();
    // Each takes the instructions at cur_pc in its own way and moves past them, or returns false.
    bool inline_leaf(const DecodedInst& d);
    bool follow_jump(const DecodedInst& d, uint32_t inst);
    bool copy_loop_body(const DecodedInst& d, uint64_t& follow_to);
    bool convert_vector_select(const DecodedInst& d, uint32_t inst);
    bool fuse_exclusive_loop(const DecodedInst& d, uint32_t inst);
    bool may_side_exit(const DecodedInst& d, bool& carry_formed);
    bool leave_where_not_taken(IRInst& branch) const;
    void make_side_exit(const DecodedInst& d, bool carry_formed, uint64_t& follow_to);
    bool budget_reached() const;
    bool regions_allowed() const {
        return carry_formation && dbg().regions && !dbg().no_carry_follow && chain_skip_enabled() && !dbg().no_bl_call &&
               !dbg().no_chain && !dbg().need_store_pc();
    }
    bool block_words_end_in_call() const { return !jit.block_words_.empty() && (jit.block_words_.back() & 0xfc000000u) == 0x94000000u; }
    void lose_return_address();
    void enter_call(uint64_t entry);
    void leave_call();
    float reach = 1;            // the share of a region's passes that are still on its path
    bool go_taken = false;      // the side of the conditional branch at cur_pc that a region goes on along
    bool stays_likely(const DecodedInst& d);
    uint64_t expected_target(const DecodedInst& d) const;
    bool returns_into_loop(uint64_t pc) const;
    // The ordinary case: one instruction, and the branch it may follow. False: the block stops after it.
    bool translate_one(const DecodedInst& d, uint32_t inst);
};
void FrostJIT::form_block(BlockBuild& b) { BlockFormer(*this, b).run(); }
FrostJIT::BlockFormer::BlockFormer(FrostJIT& j, BlockBuild& b)
    : jit(j), build(b), emu(b.emu), ir_block(b.ir_block), start_pc(b.start_pc), cur_pc(b.cur_pc), instr_count(b.instr_count),
      has_inlined_leaf(b.has_inlined_leaf), carry_formation(b.carry_formation),
      region(b.region),
      max_block_insts(b.carry_hot && carry_formation && !dbg().jit_block_limit ? (region ? dbg().region_insts : 64) : lean_limit),
      merge_known(b.carry_hot),
      max_exits(region ? kRegionMaxExits : kCarryMaxExits) {
    cur_pc = start_pc;
    if (carry_formation && jit.core_->carry_tripped_.may_contain(start_pc)) jit.with_table([&](const FrostJIT& t) {
        const auto found = t.carry_rounds_.find(start_pc);
        merge_known = merge_known || found != t.carry_rounds_.end();
        build.repeat_selected = found != t.carry_rounds_.end() && found->second == kCarryRepeatSelected;
        build.no_region = found != t.carry_rounds_.end() && found->second == kCarryNoRegion;
        build.profile_done = t.carry_done_.count(start_pc) != 0;
    });
}
// What the table says about a pc: no block starts there, or one does, and is a loop tail of this block with that many
// instructions (0: it is not).
int32_t FrostJIT::BlockFormer::block_at(uint64_t pc) const {
    const uint64_t at = jit.fetch_address(pc);
    if (!jit.core_->block_starts_.may_contain(at)) return kNoBlock;
    return jit.with_table([&](const FrostJIT& t) -> int32_t {
        const auto known = t.blocks_.find(at);
        if (known == t.blocks_.end()) return kNoBlock;
        const BlockEntry& tail = known->second;
        const bool back_to_start = tail.chain_target_pc == start_pc ||
            (tail.has_taken_chain_slot && tail.taken_chain_target_pc == start_pc);
        return tail.fn && !tail.interp_only && !tail.has_call && !tail.has_svc && tail.ends_with_branch && back_to_start
            ? static_cast<int32_t>(tail.instr_count) : 0;
    });
}
// Whether the path already ran the instruction at pc since it entered the function it is in, so that going there would close a loop. A
// region can hold a function twice, once for each call; without calls it is the run from start_pc and each followed range.
bool FrostJIT::BlockFormer::block_holds(uint64_t pc) const {
    if (region && !open_calls.empty()) return holds_since(open_calls.back().first_range, pc);
    return (pc >= start_pc && pc < (followed_run ? first_run_end : cur_pc + 4)) || holds_since(0, pc);
}
bool FrostJIT::BlockFormer::holds_since(size_t first, uint64_t pc) const {
    for (size_t i = first; i < jit.inlined_ranges_.size(); ++i) {
        const uint64_t from = jit.inlined_ranges_[i].first;
        const uint64_t end = i + 1 == jit.inlined_ranges_.size() && followed_run
            ? cur_pc + 4 : from + static_cast<uint64_t>(jit.inlined_ranges_[i].second) * 4;
        if (pc >= from && pc < end) return true;
    }
    return false;
}
// A return goes on in the code around the call, which this path has not run yet unless it was inside the call at pc before.
bool FrostJIT::BlockFormer::can_return(uint64_t pc) const {
    if (open_calls.size() < 2) return can_follow(pc);
    return !holds_since(open_calls[open_calls.size() - 2].first_range, pc) && followable(pc);
}
// A call may copy a function the block already holds, so that each call goes on through a copy of its own. Not one it is inside of.
bool FrostJIT::BlockFormer::can_call(uint64_t pc) const {
    if (!region) return can_follow(pc);
    if (pc == start_pc) return false;
    for (const OpenCall& call : open_calls) if (call.entry == pc) return false;
    return followable(pc);
}
bool FrostJIT::BlockFormer::followable(uint64_t pc) const {
    if (pc < CPU::kStopPcLimit || !jit.window_base_ || !jit.guest_memory_ ||
        (jit.core_->has_code_stops_.load(std::memory_order_acquire) && jit.with_table([&](const FrostJIT& t) { return t.code_stops_.count(pc) != 0; })) ||
        (!dbg().no_native_libc && emu.native_libc_kind(pc) != NativeLibcKind::None) ||
        bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, pc)) return false;
    const uint64_t at = jit.fetch_address(pc);
    if ((at & 3) || at > jit.guest_memory_->window_size() - 4) return false;
    const auto flags = jit.guest_memory_->direct_page_flags()[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    return (flags & (need | Memory::GUEST_PAGE_UFFD_MISSING)) == need;
}
bool FrostJIT::BlockFormer::within_cap() {
    if (instr_count < block_cap) return true;
    if (loop_probed) return false;
    loop_probed = true;
    const int n = jit.selfloop_extent(start_pc, cur_pc, instr_count, 2 * lean_limit);
    if (n > instr_count) block_cap = n;
    return instr_count < block_cap;
}
// Whether the block ends here because another one starts at cur_pc.
bool FrostJIT::BlockFormer::stops_at_known_block() {
    if (instr_count == 0 || cur_pc < loop_tail_end || cur_pc == split_skip_pc || merge_known) return false;
    // A previously compiled tail can make a short loop depend on entry order: splitting here hides its back-edge from the loop
    // optimizer. When that tail branches directly back to this block, recompile the bounded loop as one block (it may then
    // reach twice the Lean cap, as selfloop_extent allows). The table's facts are only a growth hint: the actual words are
    // translated as usual, with contiguous code_words_, instruction counts and all complexity caps.
    // The same holds when the loop is cut into more than two pieces, for instance by a block before the loop that ran into it
    // and stopped at the cap: then the words themselves must show the branch back to this block (selfloop_extent).
    const int32_t tail_len = block_at(cur_pc);
    if (tail_len == kNoBlock) return false;
    int loop_len = tail_len > 0 ? 0 : jit.selfloop_extent(start_pc, cur_pc, instr_count, 2 * lean_limit);
    // A loop whose inner branches all leave it (they become mid-block exits) counts too.
    if (tail_len <= 0 && loop_len <= instr_count && build.side_exits_allowed && !side_exit_scanned) {
        side_exit_scanned = true;
        loop_len = jit.side_exit_loop_extent(start_pc, 2 * lean_limit, side_exit_pcs);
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
        jit.core_->block_profile.entry_point++;
        jit.chain_target_pc_ = cur_pc;
        return true;
    }
    return false;
}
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
// The scan reads the callee in place, which only a guest thread may do (read_code).
bool FrostJIT::BlockFormer::inline_leaf(const DecodedInst& d) {
    if (d.cls != InstClass::BL || !dbg().enable_leaf_inline || bl_call_disabled_ || jit.recording_) return false;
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
                build.has_brcond_skip = true;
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
            jit.inlined_ranges_.emplace_back(target, leaf_count);
            jit.core_->block_profile.leaf_inlined++;
            if (dbg().debug_inline)
                fprintf(stderr, "[leaf] INLINED bl@0x%llx -> 0x%llx (%d instrs)\n",
                        (unsigned long long)cur_pc, (unsigned long long)target,
                        leaf_count);
            cur_pc += 4;  // caller continuation after the BL
            return true;
        }
        if (dbg().debug_inline)
            fprintf(stderr, "[leaf] REJECTED bl@0x%llx -> 0x%llx leaf_ok=%d count=%d/%d\n",
                    (unsigned long long)cur_pc, (unsigned long long)target,
                    (int)leaf_ok, leaf_count, scan.size);
        // Fall through to the normal BL_CALL path (partial leaf
        // IR is discarded — it lived only in leaf_block).
    }
    return false;
}
// A `b` emits nothing and the block goes on at its target, as at a followed branch, so the edge joins the block and the
// tail it jumps to is copied in. Only a short straight tail is: it must end (a return, call, indirect branch or backward
// branch) within kCarryJumpTail instructions and the room the block has left, because every block that jumps there
// translates its own copy (with no cap, Android start-up ran about 1% more instructions), and hold no forward conditional
// branch (jump_tail_length says why). Not to the block's own start (that is the loop's back edge), code the block already
// holds, a loop head (the block would copy its first pass), a path that branches back to the block's start (the jump would
// close a loop, and a loop of a few passes per entry loses more at its entry and exits than it saves: bench_fib) or a
// registered native libc routine (its native entry exists only at a block start).
bool FrostJIT::BlockFormer::follow_jump(const DecodedInst& d, uint32_t inst) {
    if (!carry_formation || d.cls != InstClass::B || instr_count + 2 >= block_cap) return false;
    const uint64_t target = cur_pc + static_cast<uint64_t>(d.imm);
    // A region goes on through any jump: its branches have choices of their own, and it is made for blocks that are worth the copy.
    if (region ? target != start_pc && can_follow(target) : target != start_pc && !block_holds(target) &&
        (dbg().no_native_libc || emu.native_libc_kind(target) == NativeLibcKind::None) &&
        jit.jump_tail_length(target, start_pc, std::min(kCarryJumpTail, block_cap - instr_count - 1)) >= 0) {
        jit.block_words_.push_back(inst);
        instr_count++;
        ir_block.count = instr_count;
        if (followed_run) ++jit.inlined_ranges_.back().second;
        else first_run_end = cur_pc + 4;
        cur_pc = target;
        split_skip_pc = target;
        followed_run = true;
        has_inlined_leaf = true;
        jit.inlined_ranges_.emplace_back(target, 0);
        jit.core_->carry_jumps_followed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}
// Carry if-conversion: TBZ/TBNZ; MOV Qd,Qa; B join; MOV Qd,Qb; B join.
// Only two whole-register copies, no memory, no flags and a shared destination.
bool FrostJIT::BlockFormer::convert_vector_select(const DecodedInst& d, uint32_t inst) {
    if (carry_formation && build.carry_hot && !has_inlined_leaf && !jit.block_stats_ && !dbg().need_store_pc() &&
        !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, cur_pc) && d.rt != 31 &&
        (d.cls == InstClass::TBZ || d.cls == InstClass::TBNZ) && d.imm == 12 &&
        instr_count + 5 < block_cap && g_alloc.next < 250 && ir_block.insts.size() < 506 &&
        (cur_pc & (Memory::PAGE_SIZE - 1)) <= Memory::PAGE_SIZE - 24 &&
        can_follow(cur_pc + 4) && can_follow(cur_pc + 8) && can_follow(cur_pc + 12) &&
        can_follow(cur_pc + 16) && can_follow(cur_pc + 20)) {
        uint32_t w[5] = {inst};
        bool valid = true;
        try {
            for (int j = 1; j < 5; ++j) w[j] = jit.fetch_code(cur_pc + 4 * j);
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
            for (uint32_t word : w) jit.block_words_.push_back(word);
            instr_count += 5;
            ir_block.count = instr_count;
            cur_pc += 20;
            jit.block_has_side_exit_ = true;
            return true;
        }
    }
    return false;
}
// An LDXR/STXR/CBNZ loop that sets bits, adds, subtracts or swaps becomes one op (translate_exclusive_loop).
bool FrostJIT::BlockFormer::fuse_exclusive_loop(const DecodedInst& d, uint32_t inst) {
    if ((d.cls == InstClass::LDXR || d.cls == InstClass::LDAXR) && instr_count + 4 <= block_cap &&
        jit.guest_memory_ && !dbg().need_store_pc() && !bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, cur_pc)) {
        uint32_t w[4] = {inst};
        try {
            for (int j = 1; j < 4; ++j) w[j] = jit.fetch_code(cur_pc + 4 * j);
        } catch (...) {}  // a word that can't be read stays 0, which is in no such loop
        if (const unsigned taken = translate_exclusive_loop(ir_block, w, cur_pc)) {
            lose_return_address();  // as after any op carry_preserves_lr does not know
            jit.block_words_.insert(jit.block_words_.end(), w, w + taken);
            instr_count += static_cast<int>(taken);
            ir_block.count = instr_count;
            if (followed_run) jit.inlined_ranges_.back().second += taken;
            cur_pc += 4 * taken;
            return true;
        }
    }
    return false;
}
// A region goes on past a conditional branch along the side the profiles saw more often, while enough of its passes stay on the path:
// what comes after a branch that goes either way would be a copy that few passes run. A branch no profile saw counts as one of those.
// A backward branch ends every other block, and a region too: it closes a loop, so the code behind it is the rare side.
bool FrostJIT::BlockFormer::stays_likely(const DecodedInst& d) {
    if (d.imm < 0) return false;
    float taken = 0.5f;
    if (jit.core_->carry_tripped_.may_contain(cur_pc)) jit.with_table([&](const FrostJIT& t) {
        const auto seen = t.carry_bias_.find(cur_pc);
        if (seen != t.carry_bias_.end()) taken = static_cast<float>(seen->second) / 255;
        else if (t.carry_follow_taken_.count(cur_pc)) taken = 0.51f;
    });
    const uint64_t target = cur_pc + static_cast<uint64_t>(d.imm);
    go_taken = taken > 0.5f;
    if (target == start_pc || (go_taken && !can_follow(target))) return false;
    const float stay = go_taken ? taken : 1 - taken;
    if (reach * stay < kRegionMinReach) return false;
    reach *= stay;
    return true;
}
// Whether the branch at cur_pc becomes a mid-block exit: one of a loop that stays one block, or one that Carry forms.
bool FrostJIT::BlockFormer::may_side_exit(const DecodedInst& d, bool& carry_formed) {
    carry_formed = false;
    if (!build.side_exits_allowed ||
        (d.cls != InstClass::CBZ && d.cls != InstClass::CBNZ && d.cls != InstClass::TBZ && d.cls != InstClass::TBNZ &&
         d.cls != InstClass::Bcond)) return false;
    if (!side_exit_scanned) {
        side_exit_scanned = true;
        const int n = jit.side_exit_loop_extent(start_pc, 2 * lean_limit, side_exit_pcs);
        if (n > 0) {
            block_cap = std::max(block_cap, n);
            loop_probed = true;
        }
    }
    if (std::find(side_exit_pcs.begin(), side_exit_pcs.end(), cur_pc) != side_exit_pcs.end()) return true;
    if (carry_formation && (region ? stays_likely(d) : d.imm > 0) && carry_exits < max_exits && instr_count + 2 < max_block_insts) {
        carry_formed = true;
        ++carry_exits;
        return true;
    }
    return false;
}
// Turns the branch at cur_pc round, into a mid-block exit to the next instruction: the block goes on along the taken side.
bool FrostJIT::BlockFormer::leave_where_not_taken(IRInst& branch) const {
    if (branch.op == IROp::BRCOND_ZERO) {
        BrCondZeroParams p = branch.brcond_zero_params();
        p.cond ^= 1; p.target = cur_pc + 4;
        branch = IRInst::make_brcond_zero(branch.src1, p, branch.arm_pc);
    } else if (branch.op == IROp::BRCOND_BIT) {
        BrCondBitParams p = branch.brcond_bit_params();
        p.cond ^= 1; p.target = cur_pc + 4;
        branch = IRInst::make_brcond_bit(branch.src1, p, branch.arm_pc);
    } else if (branch.op == IROp::BRCOND && branch.brcond_params().cond < 14) {
        BrCondParams p = branch.brcond_params();
        p.cond ^= 1; p.target = cur_pc + 4;
        branch = IRInst::make_brcond(p, branch.arm_pc);
    } else {
        return false;
    }
    branch.aux = 1;
    return true;
}
// The branch just translated leaves the block on one side and the block goes on along the other, at follow_to if that is not the next
// instruction.
void FrostJIT::BlockFormer::make_side_exit(const DecodedInst& d, bool carry_formed, uint64_t& follow_to) {
    IRInst& branch = ir_block.insts.back();
    CarryExit exit{cur_pc, cur_pc + 4, carry_formed, false};
    // The profile said this branch is taken more often than not: the block goes on at its target, and the exit leaves on the other side.
    if (carry_formed && !dbg().no_carry_follow && (region ? go_taken : jit.core_->carry_tripped_.may_contain(cur_pc) &&
        jit.with_table([&](const FrostJIT& t) { return t.carry_follow_taken_.count(cur_pc) != 0; }))) {
        if (leave_where_not_taken(branch)) {
            exit.cont = follow_to = cur_pc + static_cast<uint64_t>(d.imm);
            exit.flipped = true;
        }
    }
    branch.aux = 1;  // a mid-block exit: the block goes on
    jit.carry_exits_.push_back(exit);
    jit.block_has_side_exit_ = true;
}
// The branch just translated closes a short loop: the block goes on with a second copy of the body and closes the loop after that, so one
// stop check, one jump back and at most one NZCV save serve two passes. A loop of a few instructions spends about half its time on them.
// Only a loop that runs long gains, so that is measured first (Carry/HotLoop.hpp).
// Only multithreaded code (ST back edges are cheaper, and their countdown wants the body once), and only plain integer work: loops over
// vectors and floats have shapes of their own (a sum kept in place, the vector allocator) that a second copy would hide.
bool FrostJIT::BlockFormer::copy_loop_body(const DecodedInst& d, uint64_t& follow_to) {
    constexpr int kLongestBody = 12;
    const int body = instr_count + 1;
    if (cur_pc + static_cast<uint64_t>(d.imm) != start_pc || jit.loop_copied_ || body > kLongestBody || has_inlined_leaf || followed_call ||
        carry_exits || !jit.mt_active() || jit.recording_ || jit.block_stats_ || dbg().no_loop_copy || dbg().no_selfloop || dbg().no_chain ||
        dbg().jit_verify || dbg().jit_slow_stores || dbg().need_store_pc() ||
        bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, start_pc)) return false;
    for (const IRInst& op : ir_block.insts) {
        const OpKind kind = op_info(op.op).kind;
        const bool plain = kind == OpKind::Alu || kind == OpKind::State || kind == OpKind::Flags || kind == OpKind::Branch ||
            op.op == IROp::NOP || op.op == IROp::LOAD_MEM || op.op == IROp::STORE_MEM || op.op == IROp::LOAD_PAIR_HI ||
            op.op == IROp::STORE_PAIR_HI;
        if (!plain) return false;
        // A loop with several ways back polls at each of them.
        if (&op != &ir_block.insts.back() && kind == OpKind::Branch && op.branch_target() == start_pc) return false;
    }
    if (dbg().loop_copy_after) {
        uint8_t known = 0;
        if (jit.core_->carry_tripped_.may_contain(start_pc)) known = jit.with_table([&](const FrostJIT& t) {
            const auto found = t.loop_lengths_.find(start_pc);
            return found == t.loop_lengths_.end() ? uint8_t{0} : found->second;
        });
        jit.loop_takes_time_ = known != 0;
        build.counts_loop_length = known & kLoopCountNow;
        if (known < kLoopCountNow) build.loop_ticks = loop_ticks_wanted(dbg().loop_copy_after, known);
        if (known != kLoopLong) return false;
    }
    if (!leave_where_not_taken(ir_block.insts.back())) return false;
    jit.carry_exits_.push_back(CarryExit{cur_pc, start_pc, false, true});
    jit.block_has_side_exit_ = true;
    jit.loop_copied_ = body;
    block_cap = std::max(block_cap, 2 * body);
    loop_tail_end = start_pc + static_cast<uint64_t>(body) * 4;
    follow_to = start_pc;
    return true;
}
// Dense code would need too many temporaries. A region is longer, so it gets more of them; the frame has room for 4,096.
bool FrostJIT::BlockFormer::budget_reached() const {
    if (region) return instr_count >= 32 && (g_alloc.next >= 1024 || ir_block.insts.size() >= 1536);
    return block_translation_budget_reached(ir_block, instr_count, g_alloc.next);
}
// The path goes on in the function a call at cur_pc enters, or behind the call it is inside of.
void FrostJIT::BlockFormer::enter_call(uint64_t entry) {
    if (!open_calls.empty()) open_calls.back().proven = false;
    open_calls.push_back({entry, cur_pc + 4, true, jit.inlined_ranges_.size(), jit.followed_calls_open_.size()});
    jit.followed_calls_open_.push_back(true);
}
void FrostJIT::BlockFormer::leave_call() {
    jit.followed_calls_open_[open_calls.back().index] = false;
    open_calls.pop_back();
}
void FrostJIT::BlockFormer::lose_return_address() {
    if (open_calls.empty()) return;
    if (region) open_calls.back().proven = false;
    else open_calls.clear();
}
// Whether the code a block returns to comes back to that place, nearly always. A region that follows a return out of the block takes its
// pair off the return ring without a host `ret`, so the CPU's return predictor keeps one entry too many, and a later return of the caller
// goes to the wrong place. That costs more than the region gains, except in a loop that runs long: there the caller hardly ever returns.
bool FrostJIT::BlockFormer::returns_into_loop(uint64_t pc) const {
    constexpr int kFarthest = 96;
    constexpr float kLeast = 0.99f;  // the predictor holds a few dozen entries: a loop has to outlast them
    const uint64_t back = pc;
    float stay = 1;
    for (int n = 0; n < kFarthest && stay >= kLeast; ++n) {
        if (n && pc == back) return true;
        DecodedInst d;
        try { if (!decode(d, jit.fetch_code(pc))) return false; } catch (...) { return false; }
        switch (d.cls) {
            case InstClass::RET: case InstClass::BR: return false;
            case InstClass::B: pc += static_cast<uint64_t>(d.imm); break;
            case InstClass::Bcond: case InstClass::CBZ: case InstClass::CBNZ: case InstClass::TBZ: case InstClass::TBNZ: {
                float taken = 0.5f;
                if (jit.core_->carry_tripped_.may_contain(pc)) jit.with_table([&](const FrostJIT& t) {
                    if (const auto seen = t.carry_bias_.find(pc); seen != t.carry_bias_.end()) taken = static_cast<float>(seen->second) / 255;
                });
                stay *= std::max(taken, 1 - taken);
                pc += taken > 0.5f ? static_cast<uint64_t>(d.imm) : 4;
                break;
            }
            default: pc += 4;  // a call comes back
        }
    }
    return false;
}
// Where a region goes on after the indirect branch at cur_pc: the return of the call the path is inside of, else the branch's usual target.
// 0: nowhere.
uint64_t FrostJIT::BlockFormer::expected_target(const DecodedInst& d) const {
    uint64_t known = kNoUsualTarget;
    bool decided = false;
    if (jit.core_->carry_tripped_.may_contain(cur_pc)) jit.with_table([&](const FrostJIT& t) {
        const auto found = t.carry_targets_.find(cur_pc);
        if (found != t.carry_targets_.end()) { known = found->second; decided = true; }
    });
    if (d.cls == InstClass::RET && d.rn == 30 && !open_calls.empty()) return open_calls.back().return_pc;
    if (d.cls == InstClass::RET && known && jit.uses_return_ring() && !returns_into_loop(known)) return kNoUsualTarget;
    // The block ends here, and its profile finds out, if there is room to use the answer.
    if (!decided && (!region || (instr_count + 8 < max_block_insts && carry_exits < max_exits))) build.tail_pc = cur_pc;
    return known;
}
bool FrostJIT::BlockFormer::translate_one(const DecodedInst& d, uint32_t inst) {
    bool carry_formed = false;
    const bool side_exit = may_side_exit(d, carry_formed);
    uint64_t follow_to = 0;
    const size_t before = ir_block.insts.size();
    const bool room = instr_count + 1 < block_cap;
    const bool take_call = d.cls == InstClass::BL && (region ? open_calls.size() < kRegionMaxDepth : !followed_call) && build.carry_hot &&
        carry_formation && chain_skip_enabled() && !dbg().no_bl_call && !dbg().no_chain && !dbg().need_store_pc() && room &&
        can_call(cur_pc + static_cast<uint64_t>(d.imm));
    const bool take_return = !open_calls.empty() && open_calls.back().proven && d.cls == InstClass::RET && d.rn == 30 && room &&
        can_return(open_calls.back().return_pc);
    const bool indirect = d.cls == InstClass::BR || d.cls == InstClass::BLR || d.cls == InstClass::RET;
    uint64_t expected = indirect && !take_return && regions_allowed() && build.carry_hot ? expected_target(d) : 0;
    if (!region) { tail_known = expected != 0; expected = 0; }  // it only learns the target
    const bool by_call = d.cls == InstClass::RET && d.rn == 30 && !open_calls.empty();
    if (expected && (!room || carry_exits >= max_exits || (d.cls == InstClass::BLR && open_calls.size() >= kRegionMaxDepth) ||
                     !(d.cls == InstClass::BLR ? can_call(expected) : by_call ? can_return(expected) : can_follow(expected)))) expected = 0;
    bool ends = false;
    if (take_return) {
        follow_to = open_calls.back().return_pc;
        leave_call();
        ir_block.insts.push_back(IRInst::make_brcond_fallthru(follow_to, cur_pc, FollowedEdge::Return));
        jit.core_->carry_returns_followed.fetch_add(1, std::memory_order_relaxed);
    } else {
        ends = translate_to_ir(ir_block, d, cur_pc);
        if (take_call && ends && ir_block.insts.back().op == IROp::BRCOND_FALLTHRU) {
            // Chain-skip BL emits the architectural LR write followed by
            // a direct branch. Keep both, but continue at the target.
            follow_to = ir_block.insts.back().fallthru_params().target;
            ir_block.insts.back() = IRInst::make_brcond_fallthru(follow_to, cur_pc, FollowedEdge::Call);
            ends = ir_block.ends_with_branch = false;
            ir_block.return_pc = 0;
            followed_call = true;
            ++followed_calls;
            enter_call(follow_to);
            jit.core_->carry_calls_followed.fetch_add(1, std::memory_order_relaxed);
        } else if (expected && ends && ir_block.insts.back().op == IROp::BR) {
            const bool call = d.cls == InstClass::BLR, ret = d.cls == InstClass::RET && d.rn == 30;
            follow_to = expected;
            ir_block.insts.back() = IRInst::make_br_expect(ir_block.insts.back().src1, expected, cur_pc,
                                                           call ? FollowedEdge::Call : !ret ? FollowedEdge::Jump : by_call ? FollowedEdge::Return : FollowedEdge::ReturnOut);
            ends = ir_block.ends_with_branch = ir_block.ends_in_ret = false;
            ir_block.return_pc = 0;
            ++carry_exits;
            ++followed_indirect;
            if (by_call) leave_call();
            if (call) enter_call(follow_to);
        }
    }
    const bool entered_call = follow_to && !open_calls.empty() && open_calls.back().return_pc == cur_pc + 4;
    if (follow_to) jit.block_has_side_exit_ = true;
    // A B.cond right after an FP_CMP is one only as an exit of a loop that then stays one block: the compare leaves
    // SUB-convention host flags for it instead of the raw ucomis flags it fuses with a block-ending branch (FP_CMP in
    // FloatArithmetic.cpp checks the branch's aux), which costs a few instructions per compare. Outside a loop that cost
    // is not won back (collide kernel +3.7% cycles), so a Carry-formed branch there stays a block end.
    const IROp last_op = ir_block.insts.empty() ? IROp::NOP : ir_block.insts.back().op;
    const bool after_fp_cmp = ir_block.insts.size() >= 2 && ir_block.insts[ir_block.insts.size() - 2].op == IROp::FP_CMP;
    if (side_exit && ends && (last_op == IROp::BRCOND_ZERO || last_op == IROp::BRCOND_BIT ||
                              (last_op == IROp::BRCOND && (!after_fp_cmp || !carry_formed)))) {
        make_side_exit(d, carry_formed, follow_to);
        ends = false;
    }
    if (ends && copy_loop_body(d, follow_to)) ends = false;
    if (!open_calls.empty() && open_calls.back().proven && !entered_call) {
        for (size_t i = before; i < ir_block.insts.size(); ++i)
            if (!carry_preserves_lr(ir_block.insts[i])) { lose_return_address(); break; }
    }
    if (jit_analysis::has_call_interp(ir_block, before)) call_interp_count++;
    // Track BL_CALL count for block splitting (BLR_CALL too — both
    // keep the block alive past the call and grow register pressure).
    if ((d.cls == InstClass::BL || d.cls == InstClass::BLR) && !(region && entered_call)) bl_call_count++;
    jit.block_words_.push_back(inst);
    instr_count++;
    ir_block.count = instr_count;
    if (followed_run) ++jit.inlined_ranges_.back().second;
    if (ends) {
        jit.core_->block_profile.natural_branch++;
        return false;
    }
    if (bl_call_count >= MAX_BL_CALL_PER_BLOCK) {
        jit.core_->block_profile.bl_call_cap++;
        // The block's next pc is the first untranslated instruction: a block that is not contiguous (an inlined leaf
        // or a followed branch) takes it from cur_pc, so move it past the call before leaving the loop.
        cur_pc = follow_to ? follow_to : cur_pc + 4;
        if (follow_to) has_inlined_leaf = true;
        jit.chain_target_pc_ = cur_pc;
        return false;
    }
    if (follow_to) {
        // The code from here is not contiguous with the block start: like an inlined leaf, it is a range of its own
        // for invalidation, and the block's next pc is where the last instruction left cur_pc.
        if (!followed_run) first_run_end = cur_pc + 4;
        cur_pc = follow_to;
        split_skip_pc = follow_to;
        followed_run = true;
        has_inlined_leaf = true;
        jit.inlined_ranges_.emplace_back(follow_to, 0);
    } else {
        cur_pc += 4;
    }
    return true;
}
void FrostJIT::BlockFormer::run() {
    while (within_cap() && !budget_reached()) {
        if (stops_at_known_block()) break;
        uint32_t inst;
        try {
            inst = jit.fetch_code(cur_pc);
        } catch (...) { jit.core_->block_profile.decode_fail++; break; }
        DecodedInst d;
        if (!decode(d, inst)) { jit.core_->block_profile.decode_fail++; break; }
        if (inline_leaf(d) || follow_jump(d, inst) || convert_vector_select(d, inst) || fuse_exclusive_loop(d, inst)) continue;
        if (call_interp_count >= MAX_CALL_INTERP_PER_BLOCK && instr_count > 0 && jit_analysis::instr_will_call_interp(d)) {
            // Split here — the next instruction starts a new block.
            jit.core_->block_profile.call_interp_cap++;
            jit.chain_target_pc_ = cur_pc;
            break;
        }
        if (!translate_one(d, inst)) break;
        // Behind an ISB the program may expect code that another thread wrote before it: leave through an edge, which a rewrite revokes.
        if ((inst & 0xfffff0ffu) == 0xd50330dfu) { jit.chain_target_pc_ = cur_pc; break; }
    }
    if (instr_count >= max_block_insts || budget_reached()) jit.core_->block_profile.max_size++;
    // A region would go on where this block ends: at a call, an indirect branch or the size limit. Not a loop, or one a branch closes.
    if (build.carry_hot && !region && !build.no_region && regions_allowed() && !ir_block.insts.empty()) {
        const IRInst& last = ir_block.insts.back();
        const bool conditional = last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT;
        build.wants_region = (last.op == IROp::BR && (build.tail_pc || tail_known)) || (last.op == IROp::BRCOND_FALLTHRU && last.branch_target() > start_pc && !last.aux) ||
                             (block_words_end_in_call() && last.branch_target() != start_pc) ||
                             (instr_count >= max_block_insts && !(conditional && last.aux != 1));
    }
    if (region && (followed_indirect || followed_calls > 1)) {
        jit.core_->regions_formed.fetch_add(1, std::memory_order_relaxed);
        jit.core_->region_instrs.fetch_add(static_cast<uint64_t>(instr_count), std::memory_order_relaxed);
        jit.core_->region_expects.fetch_add(static_cast<uint64_t>(followed_indirect), std::memory_order_relaxed);
    }
}
} // namespace arm64emu
