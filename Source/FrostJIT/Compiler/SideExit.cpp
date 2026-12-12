// SideExit.cpp — a conditional exit out of the middle of a block.
//
// A loop whose only branches besides its back edge are CBZ/CBNZ exits (a null-terminated list walk, a search that stops on a
// match) used to be split at every exit, so each iteration stored and reloaded its guest registers at the block edges. Such a
// loop is now one block: translate_block keeps going past each exit (the IR op carries aux = 1), the test and its jcc stay in the
// hot path, and the exit itself is emitted after the block from the allocator layout captured at the branch. It commits every
// mapped guest register (a loop pin may be ahead of cpu.regs[]) and the pinned vectors, then takes a chain slot to the target.
//
// Each exit's slot is published as a stub entry in blocks_ under a synthetic key (side_exit_key) whose only successor is the exit
// target, so patching, back references, MT cells, unpatching and invalidation need no second kind of slot.
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/Emulator.hpp"
#include <cstdint>
#include <vector>
#include <algorithm>
#include <cstring>

namespace arm64emu {

// The extent in instructions of a loop that starts at start_pc and ends in a branch back to it, when every other branch inside is
// a conditional one (CBZ, CBNZ, TBZ, TBNZ, B.cond) whose target lies outside the loop; the exits are listed in `exits`. 0 for anything else, including a loop with no
// exit (selfloop_extent covers that one). Like selfloop_extent it reads plainly mapped executable pages directly and is only a
// hint: the words are translated (and recorded) by translate_block itself.
int FrostJIT::side_exit_loop_extent(uint64_t start_pc, int limit, std::vector<uint64_t>& exits) {
    exits.clear();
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
        std::memcpy(&word, window_base_ + at, sizeof word);
        DecodedInst d;
        if (!decode(d, word) || jit_analysis::instr_will_call_interp(d)) return 0;
        const uint64_t target = pc + static_cast<uint64_t>(d.imm);
        switch (d.cls) {
            case InstClass::B: case InstClass::Bcond: case InstClass::CBZ: case InstClass::CBNZ:
            case InstClass::TBZ: case InstClass::TBNZ:
                if (target == start_pc) {
                    // The back edge ends the loop. Every exit must leave it: a target inside would need a label in the block.
                    const uint64_t last = pc;
                    for (const auto& [exit_pc, exit_target] : candidates)
                        if (exit_target >= start_pc && exit_target <= last) return 0;
                    for (const auto& c : candidates) exits.push_back(c.first);
                    return exits.empty() ? 0 : n + 1;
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
    clobber_flags(flags_in_host_ && exit_flags_dead(carry_continuation(inst.arm_pc)) && exit_flags_dead(bp.target));
    const int s1 = ensure_vreg(inst.src1);
    if (const uint8_t prefix = rex(bp.sf, s1 >= 8, false, s1 >= 8); prefix != 0x40) emit_byte(prefix);
    emit_byte(0x85); emit_byte(modrm(3, s1 & 7, s1 & 7));  // test s1, s1
    const size_t jcc = emit_jcc_rel32_placeholder(bp.cond == 0 ? 4 /*JE*/ : 5 /*JNE*/);
    deferred_side_exits_.push_back({jcc, bp.target, capture_guard_state()});
    deferred_side_exits_.back().branch_pc = inst.arm_pc;
    block_has_side_exit_ = true;
    return 0;
}

// TBZ/TBNZ: the same bit test as BRCOND_BIT, the block goes on.
int FrostJIT::compile_bit_side_exit(const IRInst& inst) {
    const BrCondBitParams bp = inst.brcond_bit_params();
    clobber_flags(flags_in_host_ && exit_flags_dead(carry_continuation(inst.arm_pc)) && exit_flags_dead(bp.target));
    const int s1 = ensure_vreg(inst.src1);
    emit_byte(rex(true, false, false, s1 >= 8));
    emit_byte(0x0F); emit_byte(0xBA); emit_byte(modrm(3, 4, s1 & 7)); emit_byte(bp.bit);  // bt s1, bit
    const size_t jcc = emit_jcc_rel32_placeholder(bp.cond == 0 ? 3 /*JNC: bit clear*/ : 2 /*JC: bit set*/);
    deferred_side_exits_.push_back({jcc, bp.target, capture_guard_state()});
    deferred_side_exits_.back().branch_pc = inst.arm_pc;
    block_has_side_exit_ = true;
    return 0;
}

// B.cond: the condition code BRCOND would use, but the block goes on. The test may need CF inverted (HI/LS after an ADD or a TST); the
// hot path undoes that right after the jcc, and the tail does too before it commits NZCV. A branch that follows an FP_CMP arrives
// with SUB-convention host flags like any other: the compare does not fuse raw ucomis flags with a mid-block exit.
int FrostJIT::compile_cond_side_exit(const IRInst& inst) {
    const BrCondParams bp = inst.brcond_params();
    uint32_t direct_mask = 0;
    bool direct_taken_if_set = false;
    if (!flags_in_host_) {
        switch (bp.cond & 0xF) {
            case 0: direct_mask = kHostZ; direct_taken_if_set = true;  break;
            case 1: direct_mask = kHostZ; direct_taken_if_set = false; break;
            case 2: direct_mask = kHostC; direct_taken_if_set = false; break;
            case 3: direct_mask = kHostC; direct_taken_if_set = true;  break;
            case 4: direct_mask = kHostN; direct_taken_if_set = true;  break;
            case 5: direct_mask = kHostN; direct_taken_if_set = false; break;
            case 6: direct_mask = kHostV; direct_taken_if_set = true;  break;
            case 7: direct_mask = kHostV; direct_taken_if_set = false; break;
            default: break;
        }
    }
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
    const size_t jcc = emit_jcc_rel32_placeholder(cc);
    DeferredSideExit exit{jcc, bp.target, capture_guard_state()};
    exit.branch_pc = inst.arm_pc;
    exit.flags_in_host = flags_in_host_ && !direct_mask;  // a direct test left nothing in RFLAGS
    exit.flags_from_sub = flags_from_sub_;
    exit.flags_match_pstate = flags_match_pstate_;
    exit.need_cmc = need_cmc;
    if (need_cmc) emit_byte(0xF5);  // the continuing path sees the flags as they were
    deferred_side_exits_.push_back(std::move(exit));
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
        if (exit.depth_branch != SIZE_MAX)
            patch_jcc_rel32(exit.depth_branch, static_cast<int32_t>(code_buf_used_ - (exit.depth_branch + 6)));
        GuardState state = exit.state;
        swap_guard_state(state);
        emit_carry_writes(exit.state.op_index);
        if (exit.need_cmc) emit_byte(0xF5);  // CF back to ARM's meaning, as the host flags still hold the inverted one
        // A mapped register that is clean already matches cpu.regs[]; only a loop pin is clean in the allocator's books and ahead of memory.
        for (int v = 0; v < 32; ++v)
            if (vreg_home_[v] >= 0 && (vreg_dirty_[v] || arch_pin_[v] >= 0)) emit_store_arm(v, vreg_home_[v]);
        vec_cache_writeback_all_pinned(false);
        if (exit.dispatch_only) {
            // The stop comparison already committed NZCV. Never chain
            // past the host boundary, even if the target is translated.
            emit_mov_imm_to_rax(exit.target);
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
        if (exit.flags_in_host && !host_flags_match_pstate()) materialize_flags_to_pstate(false, exit_flags_dead(exit.target));
        flags_in_host_ = saved_in_host;
        flags_from_sub_ = saved_from_sub;
        flags_match_pstate_ = saved_match;
        // RAX is about to carry the target PC: its occupant is already stored above, and must not be stored again as a PC.
        invalidate_host_regs(1u << RAX);
        if (carry_profile_) {  // count the taken exit
            for (int i = 0; i < carry_profile_->exits; ++i) {
                if (carry_profile_->block_pc + static_cast<int64_t>(carry_profile_->branch_off[i]) != exit.branch_pc) continue;
                emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(&carry_profile_->taken[i]));
                emit_byte(0x83); emit_byte(0x00); emit_byte(0x01);  // add dword [rax], 1
                break;
            }
        }
        taken_chain_target_pc_ = exit.target;
        emit_taken_path_epilogue();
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
