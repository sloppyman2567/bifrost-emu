// HotSide.cpp — Carry follows the hot side of a mid-block exit.
//
// Carry formation continues a block past a forward conditional branch along its fall-through and makes the branch's taken side an exit.
// When the branch is taken more often than not, the common path leaves through an exit tail (stores, an NZCV commit, a chain slot) and
// the code it goes on to runs in a block of its own. A block that Carry formed exits in therefore starts with a short profile: a budget
// of passes (kCarryProfileBudget: entries, and the back edges of a block that loops to itself, which skip the entry) and a count of
// how often each exit was taken. When the budget runs out the block leaves for the dispatcher before it runs (nothing is dirty at an
// entry; a back edge that spends it leaves through its own exit first), carry_trip picks the first exit taken more than half of the
// time, and the block is retired. The next translation follows that branch's target instead (BlockFormation.cpp): the exit leaves on the fall-through
// side, and the hot code is copied in even where a block already starts, so the register state stays in host registers across it.
//
// The same budget and trip serve Lean first, Carry when hot (BIFROST_CARRY_AFTER): a new Lean block that Carry would translate differently
// has a budget of carry_after entries, and carry_promote then retires it so it is translated with Carry. A quick start block always has
// such a budget, with a check of its own (QuickStart.cpp).
// Code that runs a few times never pays for Carry's translation.
//
// Most blocks need no such profile: the quick start blocks on their path have counted the same branches already. carry_promote reads
// those counts (learn_quick_branches_locked), so the first Carry translation follows the right side, and it has no profile if every one
// of its exits is known (exits_foreseen).
//
// A short loop of multithreaded code has a third profile (kLoopLengthProfile, Carry/HotLoop.hpp): it counts passes and entries, and
// decide_loop_copy picks whether the next translation holds the body twice.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "FrostJIT/Carry/HotLoop.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <algorithm>
#include <cstddef>

namespace arm64emu {

extern "C" void jit_carry_trip(FrostJIT* jit, CarryProfile* profile) { jit->carry_trip(profile); }
extern "C" void jit_carry_promote(FrostJIT* jit, int32_t* budget, uint64_t pc) { jit->carry_promote(budget, pc); }

// The entry budget, an exit profile's or a Lean block's (a block has one or the other): `sub dword [rax], 1; jle trip`. RAX is free at an entry.
// A Lean block counts where quick start's blocks do, if they are on: `sub dword [rip + budget], 1`, and its trip is a call to their stub.
// A self-loop's back edge spends an exit profile's budget too (emit_selfloop_backedge, Branch.cpp), since it skips the entry.
void FrostJIT::emit_carry_budget_check() {
    if (!carry_profile_ && !lean_counts_) return;
    if (!carry_profile_ && core_->quick_tail_ && shared_entry() && code_lease_end_ - code_buf_used_ >= kQuickGranule) {
        near_budget_at_ = code_buf_used_;
        int32_t* const near = core_->quick_budgets_ + near_budget_at_ / kQuickGranule;
        *near = lean_entries_;
        core_->lean_near.fetch_add(1, std::memory_order_relaxed);
        emit_byte(0x83); emit_byte(0x2D);
        emit_u32(static_cast<uint32_t>(reinterpret_cast<uint8_t*>(near) - (code_buf_ + near_budget_at_ + 7)));
        emit_byte(0x01);
        carry_trip_jcc_ = emit_jcc_rel32_placeholder(0xE);
        return;
    }
    if (!carry_profile_) {
        lean_budget_ = new_lean_budget();
        *lean_budget_ = lean_entries_;
    }
    emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(carry_profile_ ? &carry_profile_->budget : lean_budget_));
    emit_byte(0x83); emit_byte(0x28); emit_byte(0x01);
    carry_trip_jcc_ = emit_jcc_rel32_placeholder(0xE);
    if (carry_profile_ && (carry_profile_->flipped & kLoopLengthProfile)) {  // add dword [rax+taken],1: an entry
        emit_byte(0x83); emit_byte(0x40);
        emit_byte(static_cast<uint8_t>(offsetof(CarryProfile, taken) - offsetof(CarryProfile, budget))); emit_byte(0x01);
    }
}

// The out-of-line half: the block gives up its entry, hands the profile to carry_trip (or its budget to carry_promote) and returns to the
// dispatcher at its own pc. Nothing has run, so no guest state is held in the host registers a copy does not mirror.
void FrostJIT::emit_carry_trip_stub(uint64_t start_pc) {
    if (carry_trip_jcc_ == SIZE_MAX) return;
    patch_jcc_rel32(carry_trip_jcc_, static_cast<int32_t>(code_buf_used_ - (carry_trip_jcc_ + 6)));
    if (near_budget_at_ != SIZE_MAX && emit_near_trip(start_pc)) return;
    const int32_t* const budget = near_budget_at_ != SIZE_MAX ? core_->quick_budgets_ + near_budget_at_ / kQuickGranule : lean_budget_;
    const bool calls_out = block_calls_out_;  // the helpers read no cpu.pc: no entry of this block needs to store it
    emit_mov_imm64(RDI, reinterpret_cast<uint64_t>(core_));
    if (carry_profile_) {
        emit_mov_imm64(RSI, reinterpret_cast<uint64_t>(carry_profile_));
        emit_call_aligned(reinterpret_cast<void*>(&jit_carry_trip), 0, false);
    } else {
        emit_mov_imm64(RSI, reinterpret_cast<uint64_t>(budget));
        emit_mov_imm64(RDX, start_pc);
        emit_call_aligned(reinterpret_cast<void*>(&jit_carry_promote), 0, false);
    }
    block_calls_out_ = calls_out;
    emit_mov_imm_to_rax(start_pc);
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(false);
}

// Before the lookup of the indirect branch that ends a profiled block: RAX = the target, RCX is free. A majority vote (Boyer and Moore):
// the candidate gains on a match, loses otherwise, and is replaced when it has no lead. Other threads may race it; it is a hint.
void FrostJIT::emit_carry_target_sample() {
    if (!carry_profile_ || !carry_profile_->tail_pc) return;
    constexpr int kTarget = offsetof(CarryProfile, tail_target), kLead = offsetof(CarryProfile, tail_lead),
                  kReached = offsetof(CarryProfile, tail_reached);
    emit_mov_imm64(RCX, reinterpret_cast<uint64_t>(carry_profile_));
    emit_byte(0x83); emit_modrm_disp(0, RCX, kReached); emit_byte(1);      // add dword [rcx+reached],1
    emit_byte(0x48); emit_byte(0x3B); emit_modrm_disp(RAX, RCX, kTarget);  // cmp rax,[rcx+target]
    const size_t other = emit_jcc_rel8_placeholder(5);
    emit_byte(0x83); emit_modrm_disp(0, RCX, kLead); emit_byte(1);         // add dword [rcx+lead],1
    emit_byte(0xEB); emit_byte(0);
    const size_t same = code_buf_used_;
    patch_jcc_rel8(other, static_cast<int8_t>(code_buf_used_ - (other + 2)));
    emit_byte(0x83); emit_modrm_disp(5, RCX, kLead); emit_byte(1);         // sub dword [rcx+lead],1
    const size_t keep = emit_jcc_rel8_placeholder(9);                      // jns
    emit_store(RCX, kTarget, RAX);
    emit_byte(0xC7); emit_modrm_disp(0, RCX, kLead); emit_u32(1);          // mov dword [rcx+lead],1
    patch_jcc_rel8(keep, static_cast<int8_t>(code_buf_used_ - (keep + 2)));
    if (!code_buf_overflow_) code_buf_[same - 1] = static_cast<uint8_t>(code_buf_used_ - same);
}

void FrostJIT::carry_trip(CarryProfile* p) {
    if (p->tripped.exchange(true)) return;  // another thread's entry got here first; this one just leaves
    if (p->flipped & kLoopLengthProfile) return decide_loop_copy(*p);
    carry_trips.fetch_add(1, std::memory_order_relaxed);
    const uint64_t passes = static_cast<uint64_t>(kCarryProfileBudget) + (p->budget < 0 ? static_cast<uint64_t>(-static_cast<int64_t>(p->budget)) : 0);
    // Exit i is evaluated only when the exits before it were not taken.
    uint64_t left = passes;
    int pick = -1;
    for (int i = 0; i < p->exits; ++i) {
        const uint64_t taken = p->taken[i];
        if (pick < 0 && taken * 2 > left) pick = i;
        left = left > taken ? left - taken : 0;
    }
    lock_table();
    std::unique_lock<std::shared_mutex> table(blocks_mutex_, std::adopt_lock);
    const uint64_t block_pc = p->block_pc;
    carry_tripped_.add(block_pc);
    // A region that goes on past these branches later asks how often each was taken (BlockFormation.cpp).
    uint64_t arrived = dbg().regions ? passes : 0;
    for (int i = 0; i < p->exits && arrived >= 32; ++i) {
        const uint64_t branch = block_pc + static_cast<int64_t>(p->branch_off[i]), left_here = std::min<uint64_t>(p->taken[i], arrived);
        const uint64_t went = p->flipped & (1u << i) ? arrived - left_here : left_here;
        carry_tripped_.add(branch);
        carry_bias_[branch] = static_cast<uint8_t>(went * 255 / arrived);
        arrived -= left_here;
    }
    // The passes that got to the indirect branch at the end vote. A target with three quarters of them leads by half.
    const uint64_t reached = p->tail_reached;
    const auto learn_tail = [&] {
        if (!p->tail_pc || reached < 32) return;
        const bool usual = static_cast<uint64_t>(std::max(p->tail_lead, 0)) * 2 >= reached && p->tail_target != kNoUsualTarget && !(p->tail_target & 3);
        carry_tripped_.add(p->tail_pc);
        carry_targets_.try_emplace(p->tail_pc, usual ? p->tail_target : kNoUsualTarget);
    };
    if (p->to_region) {
        learn_tail();
        // It ends at an indirect branch that goes everywhere, or that too few passes reach: a region would end there too, or before it.
        const auto tail = p->tail_pc ? carry_targets_.find(p->tail_pc) : carry_targets_.end();
        const bool rare = p->tail_pc && static_cast<float>(reached) < kRegionMinReach * static_cast<float>(dbg().region_after);
        if (rare || (tail != carry_targets_.end() && tail->second == kNoUsualTarget)) {
            carry_rounds_[block_pc] = kCarryNoRegion;  // translated as it is, without the counting
            carry_done_.insert(block_pc);
        } else {
            carry_regions_.insert(block_pc);
            carry_rounds_.erase(block_pc);  // what they say is about the shorter path; a region has no profile of its own
            carry_done_.erase(block_pc);
        }
        log_invalidation_for_compiles(block_pc, block_pc + 4);
        retire_for_retranslation_locked(block_pc);
        return;
    }
    uint8_t& rounds = carry_rounds_[block_pc];
    if (p->flipped & kCarryRepeatProfile) {
        // All exits leave this loop: passes minus exits estimates repeats.
        // The counters are only a profitability hint, never a safety proof.
        rounds = frequent_carry_repeat(passes, passes - left) ? kCarryRepeatSelected : 1;
        carry_done_.insert(block_pc);
        log_invalidation_for_compiles(block_pc, block_pc + 4);
        retire_for_retranslation_locked(block_pc);
        return;
    }
    ++rounds;
    bool changed = false;
    if (pick >= 0) {
        const uint64_t branch = block_pc + static_cast<int64_t>(p->branch_off[pick]);
        // The exit is the side this translation does not go on along, so the branch should be followed the other way round from
        // how it was compiled here. The decision is shared by every block that holds the branch, and another one may have made
        // it since this one compiled: set it, never toggle it, or that block's choice is undone.
        const bool follow = !(p->flipped & (1u << pick));
        if (follow != (carry_follow_taken_.count(branch) != 0)) {
            uint8_t& toggles = carry_toggles_[branch];
            if (toggles < 2) {
                ++toggles;
                carry_tripped_.add(branch);
                if (follow) carry_follow_taken_.insert(branch);
                else carry_follow_taken_.erase(branch);
                carry_flips.fetch_add(1, std::memory_order_relaxed);
                changed = true;
            }
        } else {
            changed = true;  // already decided that way: this translation is out of date, the next one follows the shared choice
        }
    }
    // Most indirect branches without a usual target show it here already, so their blocks never count towards a region. A close vote is left
    // to that longer count.
    if (p->tail_pc && reached >= kCarryProfileBudget / 4 && static_cast<uint64_t>(std::max(p->tail_lead, 0)) * 4 < reached) {
        carry_tripped_.add(p->tail_pc);
        carry_targets_.try_emplace(p->tail_pc, kNoUsualTarget);
    }
    // A block whose last round changed nothing, or that had its rounds, is translated without profile code from now on.
    if (!changed || rounds >= 3) {
        carry_done_.insert(block_pc);
        // If the last round turned a branch round, no more passes than took it can reach the new end.
        const uint64_t arrive = changed ? p->taken[pick] : left;
        if (dbg().regions && static_cast<float>(arrive) < kRegionMinArrival * static_cast<float>(passes)) rounds = kCarryNoRegion;
    }
    log_invalidation_for_compiles(block_pc, block_pc + 4);
    retire_for_retranslation_locked(block_pc);
}

extern "C" void jit_count_loop(FrostJIT* jit, int32_t* ticks, uint64_t pc) { jit->count_loop(ticks, pc); }

// Whether this thread is the first to find a count spent; the count is then out of the way for good. Guest threads count down without a
// lock, so a thread that read the count just before it ran out can still write a small number over the 0. Only a count near INT32_MAX
// was taken: reading the small number as that would leave the block in its first translation, with every thread writing to its count.
static bool take_spent_count(int32_t* count) { return __atomic_exchange_n(count, INT32_MAX, __ATOMIC_RELAXED) < INT32_MAX / 2; }

void FrostJIT::count_loop(int32_t* ticks, uint64_t pc) {
    if (!take_spent_count(ticks)) return;  // another thread was first
    lock_table();
    std::unique_lock<std::shared_mutex> table(blocks_mutex_, std::adopt_lock);
    carry_tripped_.add(pc);
    loop_lengths_[pc] |= kLoopCountNow;
    log_invalidation_for_compiles(pc, pc + 4);
    retire_for_retranslation_locked(pc);
}

// A short loop ran the passes its profile counts: the next translation holds the body once or twice, and counts no more. Threads count
// without locks, so this is a hint about speed, like every profile.
void FrostJIT::decide_loop_copy(const CarryProfile& p) {
    lock_table();
    std::unique_lock<std::shared_mutex> table(blocks_mutex_, std::adopt_lock);
    carry_tripped_.add(p.block_pc);
    uint8_t& known = loop_lengths_[p.block_pc];
    const uint8_t times_short = known & (kLoopCountNow - 1);
    known = loop_runs_long(kLoopLengthPasses, p.taken[0]) ? kLoopLong : std::min<uint8_t>(times_short + 1, kLoopCountNow - 1);
    log_invalidation_for_compiles(p.block_pc, p.block_pc + 4);
    retire_for_retranslation_locked(p.block_pc);
}

// The branches ahead of a block that is given Carry, along the side taken more often, as far as quick start's blocks go. The counts are
// from every pass through such a block, not only those that came along this path, and other threads race for them: they are hints.
// With regions on it goes further, through calls, their returns and the usual targets of indirect branches, as a region would.
void FrostJIT::learn_quick_branches_locked(uint64_t pc) {
    if (!quick_taken_ || dbg().no_carry_follow) return;
    constexpr int kCarryBlocks = 10, kRegionBlocks = 32;
    const int64_t full = static_cast<int64_t>(dbg().carry_after);
    const uint64_t start = pc;
    uint64_t returns[kRegionMaxDepth];  // of the calls the path is inside of
    size_t depth = 0;
    float reach = 1;
    for (int i = 0; i < (quick_votes_ ? kRegionBlocks : kCarryBlocks) && (i == 0 || pc != start); ++i) {
        const auto found = blocks_.find(pc);
        if (found == blocks_.end() || !found->second.quick || !found->second.fn) return;
        const BlockEntry& block = found->second;
        const uint64_t branch = pc + static_cast<uint64_t>(block.instr_count - 1) * 4;
        DecodedInst d;
        if (quick_votes_ && !block.has_taken_chain_slot) {
            try { if (!decode(d, fetch_code(branch))) return; } catch (...) { return; }
        }
        if (!block.has_taken_chain_slot && block.chain_target_pc) {  // a jump, a call, or the length limit
            if (quick_votes_ && d.cls == InstClass::BL) {
                if (depth == kRegionMaxDepth) return;
                returns[depth++] = branch + 4;
            }
            pc = block.chain_target_pc;
            continue;
        }
        if (!block.has_taken_chain_slot) {
            const bool ret = quick_votes_ && d.cls == InstClass::RET, call = quick_votes_ && d.cls == InstClass::BLR;
            if (!ret && !call && !(quick_votes_ && d.cls == InstClass::BR)) return;
            if (ret && depth) { pc = returns[--depth]; continue; }
        }
        const size_t word = static_cast<size_t>(reinterpret_cast<const uint8_t*>(block.fn) - code_buf_) / kQuickGranule;
        // carry_promote took the first block's budget. One that ran less than an eighth of its own says too little.
        const int64_t left = pc == start ? 0 : __atomic_load_n(&quick_budgets_[word], __ATOMIC_RELAXED);
        const int64_t passes = full - std::max<int64_t>(left, 0);
        if (passes <= 0 || passes * 8 < full) return;
        if (!block.has_taken_chain_slot) {
            const uint64_t target = __atomic_load_n(&quick_votes_[word].target, __ATOMIC_RELAXED);
            const int64_t lead = __atomic_load_n(&quick_votes_[word].lead, __ATOMIC_RELAXED);
            const bool usual = lead * 2 >= passes && target != kNoUsualTarget && !(target & 3);  // as in carry_trip
            carry_tripped_.add(branch);
            carry_targets_.try_emplace(branch, usual ? target : kNoUsualTarget);
            if (!usual) return;
            if (d.cls == InstClass::BLR) {
                if (depth == kRegionMaxDepth) return;
                returns[depth++] = branch + 4;
            }
            pc = target;
            continue;
        }
        const uint64_t target = block.taken_chain_target_pc;
        const bool closes_loop = target <= branch;  // where Carry blocks and regions end
        if (closes_loop && !quick_votes_) return;
        const int64_t taken = std::clamp<int64_t>(__atomic_load_n(&quick_taken_[word], __ATOMIC_RELAXED), 0, passes);
        carry_tripped_.add(branch);
        carry_bias_[branch] = static_cast<uint8_t>(taken * 255 / passes);
        if (closes_loop) return;
        const bool follow = taken * 2 > passes;
        if (follow && !carry_toggles_.count(branch)) carry_follow_taken_.insert(branch);  // a profile's decision stays
        reach *= static_cast<float>(follow ? taken : passes - taken) / static_cast<float>(passes);
        if (i >= kCarryBlocks && reach < kRegionMinReach) return;
        pc = follow ? target : branch + 4;
    }
}

// Whether every exit's branch has counts, and the share of the passes that stay on the path past all of them.
bool FrostJIT::exits_known(float& arrive) const {
    return with_table([&](const FrostJIT& t) {
        arrive = 1;
        for (const CarryExit& e : carry_exits_) {
            if (!e.eligible) continue;
            const auto seen = t.carry_bias_.find(e.pc);
            if (seen == t.carry_bias_.end()) return false;
            const float taken = static_cast<float>(seen->second) / 255;
            arrive *= e.flipped ? taken : 1 - taken;
        }
        return true;
    });
}

// Whether the block's exits need no profile, because quick start counted all of their branches.
bool FrostJIT::exits_foreseen(BlockBuild& b) {
    float arrive = 1;
    if (!core_->quick_taken_ || !exits_known(arrive)) return false;
    if (arrive < kRegionMinArrival) b.wants_region = false;  // as carry_trip decides
    core_->carry_foreseen.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Whether a block that would count towards a region can be one right away: quick start knows its exits and the branch at its end.
bool FrostJIT::region_foreseen(const BlockBuild& b) const {
    float arrive = 1;
    return core_->quick_votes_ && b.wants_region && !b.region && !b.tail_pc && exits_known(arrive) && arrive >= kRegionMinArrival;
}

void FrostJIT::carry_promote(int32_t* budget, uint64_t pc) {
    // The first entry to find the budget spent takes it; the others (other threads, or entries before the block is retired) just leave.
    if (!take_spent_count(budget)) return;
    lock_table();
    std::unique_lock<std::shared_mutex> table(blocks_mutex_, std::adopt_lock);
    carry_hot_starts_.add(pc);
    if (!carry_hot_.insert(pc).second) return;
    learn_quick_branches_locked(pc);
    carry_promotions.fetch_add(1, std::memory_order_relaxed);
    log_invalidation_for_compiles(pc, pc + 4);
    retire_for_retranslation_locked(pc);
}

void FrostJIT::retire_for_retranslation_locked(uint64_t pc) {
    if (!blocks_.count(pc)) return;
    // Retiring unchains the predecessors and forgets them; they are chained again only if the new translation finds them in back_refs_.
    std::vector<uint64_t> predecessors;
    if (const auto refs = back_refs_.find(pc); refs != back_refs_.end()) predecessors = refs->second;
    retire_blocks_locked({pc});
    restore_back_refs(pc, std::move(predecessors));  // without pc itself, if it looped to itself
}

}  // namespace arm64emu
