// SideExit.cpp — a conditional exit out of the middle of a block.
//
// A loop whose only branches besides its back edge are CBZ/CBNZ exits (a null-terminated list walk, a search that stops on a
// match) used to be split at every exit, so each iteration stored and reloaded its guest registers at the block edges. Such a
// loop is now one block: formation (BlockFormation.cpp) keeps going past each exit (the IR op carries aux = 1), the test and its jcc stay in the
// hot path, and the exit itself is emitted after the block from the allocator layout captured at the branch. It commits every
// mapped guest register (a loop pin may be ahead of cpu.regs[]) and the pinned vectors, then takes a chain slot to the target.
//
// Each exit's slot is published as a stub entry in blocks_ under a synthetic key (side_exit_key) whose only successor is the exit
// target, so patching, back references, MT edges, unpatching and invalidation need no second kind of slot.
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Carry/HotLoop.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include <cstdint>
#include <vector>
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace arm64emu {

// The extent of a loop returning to start_pc. Its inner branches are conditional exits
// (CBZ, CBNZ, TBZ, TBNZ, B.cond), or B.cond continues back to the head. Both are
// listed in `exits`. 0 for anything else, including a loop with no
// exit (selfloop_extent covers that one). Like selfloop_extent it reads plainly mapped executable pages directly and is only a
// hint: the words are translated (and recorded) by formation itself.
int FrostJIT::side_exit_loop_extent(uint64_t start_pc, int limit, std::vector<uint64_t>& exits) {
    exits.clear();
    scan_words_.clear();
    if (!window_base_ || !guest_memory_ || start_pc >= (1ull << 48)) return 0;
    const uint64_t window = guest_memory_->window_size();
    const auto* flags = guest_memory_->direct_page_flags();
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    std::vector<std::pair<uint64_t, uint64_t>> candidates;  // exit pc, target
    uint64_t pc = start_pc;
    for (int n = 0; n < limit; ++n, pc += 4) {
        const uint64_t at = fetch_address(pc);
        if ((at & 3) || at > window - 4) return 0;
        const uint8_t f = flags[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
        if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return 0;
        uint32_t word;
        if (!read_code(at, &word, sizeof word)) return 0;
        DecodedInst d;
        if (!decode(d, word)) return 0;
        scan_words_.push_back(word);
        const uint64_t target = pc + static_cast<uint64_t>(d.imm);
        switch (d.cls) {
            case InstClass::B: case InstClass::Bcond: case InstClass::CBZ: case InstClass::CBNZ:
            case InstClass::TBZ: case InstClass::TBNZ:
                if (target == start_pc) {
                    // The back edge ends the loop. Every exit must leave it: a target inside would need a label in the block.
                    const uint64_t last = pc;
                    for (const auto& [exit_pc, exit_target] : candidates)
                        if (exit_target >= start_pc && exit_target <= last) return 0;
                    if (candidates.empty() || !jit_analysis::runs_natively(scan_words_)) return 0;
                    for (const auto& c : candidates) exits.push_back(c.first);
                    // A short filter can have several conditional continues to
                    // the same loop head. Keep looking, but only on this
                    // executable page and only through scalar scan steps.
                    int extent = n + 1;
                    if (d.cls != InstClass::Bcond || d.cond >= 14 || !mt_active() || !data_tbi() ||
                        dbg().no_pin || block_stats_ || candidates.size() > 4) return extent;
                    const int cap = std::min(limit, extent + 12);
                    for (int i = extent; i < cap; ++i) {
                        const uint64_t next = start_pc + 4ull * i;
                        const uint64_t off = fetch_address(next);
                        if (off / Memory::PAGE_SIZE != at / Memory::PAGE_SIZE || off > window - 4) break;
                        if (!read_code(off, &word, sizeof word)) break;
                        if (!decode(d, word) || jit_analysis::instr_will_call_interp(d)) break;
                        if (d.cls == InstClass::Bcond) {
                            if (i == extent || next + static_cast<uint64_t>(d.imm) != start_pc || d.cond >= 14) break;
                            for (const auto& c : candidates)
                                if (c.second >= start_pc && c.second <= next) return extent;
                            exits.push_back(start_pc + (extent - 1) * 4ull);
                            extent = i + 1;
                            if (exits.size() == candidates.size() + 2) break;
                            continue;
                        }
                        if (d.cls != InstClass::LDR_UNS && d.cls != InstClass::LDR_IMM &&
                            d.cls != InstClass::ADD_REG && d.cls != InstClass::SUB_REG &&
                            d.cls != InstClass::SUBS_REG && d.cls != InstClass::ADDS_REG &&
                            d.cls != InstClass::SUBS_IMM && d.cls != InstClass::ADDS_IMM) break;
                    }
                    return extent;
                }
                if (d.cls == InstClass::B) return 0;  // an unconditional jump to somewhere else: not a loop with exits
                candidates.push_back({pc, target});
                break;
            case InstClass::BL: case InstClass::BLR: case InstClass::BR: case InstClass::RET:
            case InstClass::SVC: case InstClass::BRK: case InstClass::UNKNOWN:
                return 0;
            default:
                break;
        }
    }
    return 0;
}

// Test the register and branch out when it hits: the same compare as BRCOND_ZERO, but the block goes on. NZCV is committed first
// so the exit (and every later one) sees it in pstate.
int FrostJIT::compile_cbz_side_exit(const IRInst& inst) {
    const BrCondZeroParams bp = inst.brcond_zero_params();
    // The test leaves the NZCV store to this commit: it is dead when both the exit and the code after the branch overwrite the flags first.
    clobber_flags(flags_in_host_ && exit_flags_dead(carry_continuation(inst.arm_pc)) &&
                  exit_flags_dead(bp.target), /*preserve_gprs=*/true);
    const int s1 = ensure_vreg(inst.src1);
    if (const uint8_t prefix = rex(bp.sf, s1 >= 8, false, s1 >= 8); prefix != 0x40) emit_byte(prefix);
    emit_byte(0x85); emit_byte(modrm(3, s1 & 7, s1 & 7));  // test s1, s1
    const size_t jcc = emit_jcc_rel32_placeholder(bp.cond == 0 ? 4 /*JE*/ : 5 /*JNE*/);
    deferred_side_exits_.push_back({jcc, bp.target, capture_guard_state()});
    deferred_side_exits_.back().exit_index = take_carry_exit(inst.arm_pc);
    block_has_side_exit_ = true;
    return 0;
}

// TBZ/TBNZ: the same bit test as BRCOND_BIT, the block goes on.
int FrostJIT::compile_bit_side_exit(const IRInst& inst) {
    const BrCondBitParams bp = inst.brcond_bit_params();
    clobber_flags(flags_in_host_ && exit_flags_dead(carry_continuation(inst.arm_pc)) &&
                  exit_flags_dead(bp.target), /*preserve_gprs=*/true);
    const int s1 = ensure_vreg(inst.src1);
    emit_byte(rex(true, false, false, s1 >= 8));
    emit_byte(0x0F); emit_byte(0xBA); emit_byte(modrm(3, 4, s1 & 7)); emit_byte(bp.bit);  // bt s1, bit
    const size_t jcc = emit_jcc_rel32_placeholder(bp.cond == 0 ? 3 /*JNC: bit clear*/ : 2 /*JC: bit set*/);
    deferred_side_exits_.push_back({jcc, bp.target, capture_guard_state()});
    deferred_side_exits_.back().exit_index = take_carry_exit(inst.arm_pc);
    block_has_side_exit_ = true;
    return 0;
}

// B.cond: the condition code BRCOND would use, but the block goes on. The test may need CF inverted (HI/LS after an ADD or a TST); the
// hot path undoes that right after the jcc, and the tail does too before it commits NZCV. A branch that follows an FP_CMP arrives
// with SUB-convention host flags like any other: the compare does not fuse raw ucomis flags with a mid-block exit.
int FrostJIT::compile_cond_side_exit(const IRInst& inst) {
    const BrCondParams bp = inst.brcond_params();
    bool direct_taken_if_set = false;
    const uint32_t direct_mask = stored_flag_mask(bp.cond, direct_taken_if_set);
    if (!flags_in_host_ && !direct_mask) {
        flush_dirty_host_regs(1u << RAX);
        flush_scratch_host_regs(1u << RAX);
        emit_load_flags_from_pstate();
        invalidate_host_regs(1u << RAX);
        flags_from_sub_ = true;
        flags_in_host_ = true;
        flags_match_pstate_ = true;
    }
    bool need_cmc = false;
    const uint8_t cc = direct_mask ? (direct_taken_if_set ? 5 /*JNE: bit set*/ : 4 /*JE: bit clear*/)
                                   : resolve_arm_cond_with_carry(bp.cond, need_cmc);
    if (direct_mask) {
        emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, NZCV_OFF);  // test dword [nzcv], mask
        emit_u32(direct_mask);
    } else if (need_cmc) {
        emit_byte(0xF5);  // cmc
    }
    // A new inner back edge also makes the final back edge a repeat
    // of this whole region. A fault before the first flag overwrite is
    // an observation even when the IR has no explicit flag reader.
    if (bp.target == current_start_pc_ && !flags_loop_carried_)
        flags_loop_carried_ = !jit_analysis::nzcv_dead_in(block_words_);
    // Fast MT conditional continue. The usual not-taken continuation
    // jumps over the poll with its original host flags and GPR layout.
    // The taken path never rejoins this linear translation. The entry
    // sentinel poisons the lease when it names the header. Commit all
    // non-pins before clobbering RAX, and all pins on expiration.
    bool repeat = bp.target == current_start_pc_ && selfloop_stop_hoisted_ &&
        keep_store_dest_ && !carry_profile_ && !lean_counts_ && !block_stats_ &&
        !vec_allocator_active_ && !vec_cache_active_ && !fp_cache_active_ &&
        !rp_mirrors_ && !carry_holds_sources_ && data_tbi();
    if (repeat) {
        for (int v = 0; v < 31; ++v)
            if (arch_pin_[v] >= 0 && vreg_home_[v] != arch_pin_[v]) repeat = false;
    }
    if (repeat) {
        const size_t skip = emit_jcc_rel32_placeholder(cc ^ 1);
        store_dirty_unpinned_arch_regs();
        // The dispatcher can deliver a signal before the first operation
        // at the header. Recreate dead-on-repeat flags on expiration only,
        // from operands that still exist after committing the registers.
        // Without a recipe (or with a live-in consumer) pack before the poll.
        const bool dirty_flags = flags_in_host_ && !host_flags_match_pstate();
        NzcvRecompute recipe{};
        const bool reconstruct = dirty_flags && !flags_loop_carried_ && nzcv_scan_ok_ &&
            cur_insts_ && !nzcv_lazy_.active && nzcv_recipe(*cur_insts_, cur_op_index_, recipe);
        if (dirty_flags && !reconstruct) {
            if (need_cmc) emit_byte(0xf5);
            emit_materialize_flags(flags_from_sub_, false);
        }
        emit_preempt_compare(CPU_REG, RAX);
        const size_t distance = code_buf_used_ + 2 - block_body_start_off_;
        if (distance <= 128) {
            const size_t again = emit_jcc_rel8_placeholder(4);
            patch_jcc_rel8(again, static_cast<int8_t>(-static_cast<int>(distance)));
        } else {
            const size_t again = emit_jcc_rel32_placeholder(4);
            patch_jcc_rel32(again, -static_cast<int32_t>(again + 6 - block_body_start_off_));
        }
        for (int v = 0; v < 31; ++v)
            if (arch_pin_[v] >= 0) emit_store_arm(v, arch_pin_[v]);
        if (reconstruct) {
            const auto saved = nzcv_lazy_;
            nzcv_lazy_ = recipe;
            emit_nzcv_recompute(true);
            nzcv_lazy_ = saved;
        }
        emit_mov_imm_to_rax(bp.target);
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(true);
        patch_jcc_rel32(skip, static_cast<int32_t>(code_buf_used_ - (skip + 6)));
        if (need_cmc) emit_byte(0xF5);
        return 0;
    }
    const size_t jcc = emit_jcc_rel32_placeholder(cc);
    DeferredSideExit exit{jcc, bp.target, capture_guard_state()};
    exit.exit_index = take_carry_exit(inst.arm_pc);
    exit.flags_in_host = flags_in_host_ && !direct_mask;  // a direct test left nothing in RFLAGS
    exit.flags_from_sub = flags_from_sub_;
    exit.flags_match_pstate = flags_match_pstate_;
    exit.need_cmc = need_cmc;
    if (exit.flags_in_host && bp.cond < 2 && cur_insts_) exit.known_nzcv = known_nzcv(*cur_insts_, cur_op_index_, bp.cond == 0);
    if (need_cmc) emit_byte(0xF5);  // the continuing path sees the flags as they were
    deferred_side_exits_.push_back(std::move(exit));
    block_has_side_exit_ = true;
    return 0;
}

// A followed BR, BLR or RET: one compare with the pc the block goes on at. Any other target leaves through the indirect lookup, from the
// state captured here.
int FrostJIT::compile_expected_branch(const IRInst& inst) {
    const BrExpectParams p = inst.br_expect_params();
    clobber_flags(false, /*preserve_gprs=*/true);
    clobber_host_reg(RAX);
    GprScope scratch(*this);
    scratch.hold(RAX);
    const int target = ensure_vreg(inst.src1);
    if (p.target <= INT32_MAX) {
        emit_alu_imm(target, 7, static_cast<int32_t>(p.target));  // cmp
    } else {
        emit_mov_imm64(RAX, p.target);
        emit_cmp_reg(target, RAX);
    }
    DeferredSideExit other{emit_jcc_rel32_placeholder(5), 0, capture_guard_state()};
    other.exit_index = take_carry_exit(inst.arm_pc);
    other.dynamic_target = inst.src1;
    other.dynamic_edge = p.edge;
    other.return_pc = p.edge == FollowedEdge::Call ? inst.arm_pc + 4 : 0;
    deferred_side_exits_.push_back(std::move(other));
    // The return ring follows the path: a return to the caller of this block takes its pair off, a call that stays open puts one on.
    if (p.edge == FollowedEdge::ReturnOut && uses_return_ring()) emit_ring_drop(target);
    if (p.edge == FollowedEdge::Call && take_open_call()) emit_followed_call(inst.arm_pc + 4);
    block_has_side_exit_ = true;
    return 0;
}

// The exits, after the block. Each one runs on the layout captured at its branch: every dirty or pinned guest register is stored (a pin is
// ahead of memory and statically clean, unlike emit_memory_fault_exit, which stores everything mapped), the pinned vectors are written back, and the chain slot of
// emit_taken_path_epilogue takes the target. The compile-time state is swapped back afterwards.
void FrostJIT::flush_deferred_side_exits() {
    const bool had_slot = has_taken_chain_slot_;
    const size_t saved_off = taken_chain_patch_off_;
    const uint64_t saved_target = taken_chain_target_pc_;
    const uint64_t saved_layout = rp_taken_layout_;
    for (const DeferredSideExit& exit : deferred_side_exits_) {
        patch_jcc_rel32(exit.branch, static_cast<int32_t>(code_buf_used_ - (exit.branch + 6)));
        GuardState state = exit.state;
        swap_guard_state(state);
        emit_carry_writes(exit.state.op_index);
        if (exit.need_cmc) emit_byte(0xF5);  // CF back to ARM's meaning, as the host flags still hold the inverted one
        // A mapped register that is clean already matches cpu.regs[]; only a loop pin is clean in the allocator's books and ahead of memory.
        for (int v = 0; v < 32; ++v) {
            const int host = vreg_home_[v];
            if (host < 0 || (!vreg_dirty_[v] && arch_pin_[v] < 0)) continue;
            emit_store_arm(v, host);
            if (carry_loop_side_reg_pass_) {
                // This branch's snapshot now agrees with cpu.regs[]. Don't
                // publish it twice in the flag pack or taken epilogue.
                vreg_dirty_[v] = false;
                dirty_host_regs_ &= ~(1u << host);
            }
        }
        // Only this exit's snapshot is live. Mark the vectors we publish clean so
        // emit_taken_path_epilogue won't store them again. swap_guard_state
        // restores the main path's dirty bits; loop-carried pins still flush here.
        vec_cache_writeback_all_pinned(true);
        const auto count_taken = [&] {
            if (!carry_profile_ || carry_profile_->to_region) return;
            // The profile leaves out the exits that are not profiled, in the same order.
            int slot = -1;
            for (int i = 0; i <= exit.exit_index; ++i)
                if ((carry_profile_->flipped & kCarryRepeatProfile) || carry_exits_[i].eligible) ++slot;
            if (exit.exit_index < 0 || (!(carry_profile_->flipped & kCarryRepeatProfile) && !carry_exits_[exit.exit_index].eligible)) return;
            emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(&carry_profile_->taken[slot]));
            emit_byte(0x83); emit_byte(0x00); emit_byte(0x01);  // add dword [rax], 1
        };
        if (exit.dynamic_target >= 0) {
            // NZCV went to memory before the compare. The target's register is still the captured one: the stores only read.
            const int host = vreg_home_[exit.dynamic_target];
            if (host < 0) throw std::logic_error("a followed branch lost its target");
            count_taken();
            emit_mov_reg(RAX, host);
            if (!dbg().no_chain) {
                const bool ring = uses_return_ring();
                if (ring && (exit.dynamic_edge == FollowedEdge::Return || exit.dynamic_edge == FollowedEdge::ReturnOut)) emit_ring_return();
                emit_indirect_branch_probe(ring ? exit.return_pc : 0);
            }
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_frame_return(true);
            swap_guard_state(state);
            continue;
        }
        // NZCV: the stores above leave RFLAGS alone. When the host flags are the only copy, pack them (this clobbers RAX).
        const bool saved_in_host = flags_in_host_, saved_from_sub = flags_from_sub_, saved_match = flags_match_pstate_;
        flags_in_host_ = exit.flags_in_host;
        flags_from_sub_ = exit.flags_from_sub;
        flags_match_pstate_ = exit.flags_match_pstate;
        // A deferred inner repeat can also expire before the header executes.
        if (exit.flags_in_host && !host_flags_match_pstate())
            materialize_flags_to_pstate(false, exit.target != current_start_pc_ && exit_flags_dead(exit.target), exit.known_nzcv);
        flags_in_host_ = saved_in_host;
        flags_from_sub_ = saved_from_sub;
        flags_match_pstate_ = saved_match;
        // RAX is about to carry the target PC: its occupant is already stored above, and must not be stored again as a PC.
        invalidate_host_regs(1u << RAX);
        count_taken();
        taken_chain_target_pc_ = exit.target;
        const uint64_t layout = carry_loop_side_reg_pass_ ? rp_carry_side_layout(exit.target) : 0;
        emit_taken_path_epilogue(layout);
        compiled_side_exits_.push_back({exit.target, taken_chain_patch_off_, rp_taken_layout_});
        swap_guard_state(state);
    }
    deferred_side_exits_.clear();
    has_taken_chain_slot_ = had_slot;
    taken_chain_patch_off_ = saved_off;
    taken_chain_target_pc_ = saved_target;
    rp_taken_layout_ = saved_layout;  // the block's own taken slot keeps the layout it was emitted with
}

// Called by publish_translation, single-thread code only: one stub entry per exit, so the existing chaining finds each slot through back_refs_.
void FrostJIT::register_side_exit_stubs(uint64_t start_pc) {
    auto it = side_exit_table_.find(start_pc);
    if (it == side_exit_table_.end()) return;
    std::vector<uint64_t> keys;
    for (size_t k = 0; k < it->second.size(); ++k) {
        const uint64_t key = side_exit_key(start_pc, k);
        BlockEntry stub;
        stub.side_bank = side_bank_;
        stub.chain_target_pc = it->second[k].target;
        stub.chain_patch_off = static_cast<uint32_t>(it->second[k].slot);
        if (it->second[k].layout) stub.reg_pass = add_reg_pass({0, it->second[k].layout, 0, 0});
        stub.verified_once = true;
        BlockEntry& slot = blocks_[key];
        drop_out_back_refs(key, slot);  // a stub left by an earlier translation of start_pc
        slot = stub;
        add_back_ref(stub.chain_target_pc, key);
        keys.push_back(key);
    }
    side_exit_table_.erase(it);
    if (!dbg().no_chain)
        for (uint64_t key : keys) try_chain_block(blocks_[key]);
    side_stubs_[start_pc] = std::move(keys);
}

}  // namespace arm64emu
