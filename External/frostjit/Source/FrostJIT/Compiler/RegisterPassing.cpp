// RegisterPassing.cpp — guest registers handed from block to block in host registers (BIFROST_CARRY).
//
// A chain edge used to hand over nothing: the predecessor stored its guest registers, and the successor loaded the ones it reads
// first from cpu.regs[]. With register passing the predecessor also leaves clean copies of guest registers in host registers at
// its chain slots (a layout), and a successor with a register entry, which is its normal entry minus the loads of the registers in
// its entry layout, is entered there when the layout covers every one of them. Every copy at a chain slot agrees with
// cpu.regs[]. Inside a merged path, plan_carry_writes can leave an intermediate value only in its temporary until an exit needs it.
//
// Copies are made where they cost nothing: a temporary that dies while it still holds a guest register's value (loaded from it, or
// stored to it) stays in its host register as that register's mapping, instead of being killed (rp_release), and a LOAD_REG of a
// register that is mapped clean takes the host register over instead of copying it. Both sides pick host registers so that layouts
// agree without negotiation: a block's entry layout follows the layouts its already translated predecessors leave, its results go
// where its already translated successors expect them, and a guest register's canonical host register (rp_host_for) is the default.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/Compiler/RegisterPassingPlan.hpp"
#include <algorithm>

namespace arm64emu {

// The ops the entry-set scan may look through: none of them calls out, writes a guest register behind the allocator, or ends the
// block. The scan stops at anything else, so a register read only after a call or a mid-block exit is not preloaded.
static bool rp_straight_line(IROp op) {
    switch (op) {
        case IROp::NOP: case IROp::IMM: case IROp::MOV:
        case IROp::LOAD_REG: case IROp::STORE_REG:
        case IROp::LOAD_MEM: case IROp::STORE_MEM:
        case IROp::ADD: case IROp::SUB: case IROp::MUL:
        case IROp::AND: case IROp::OR: case IROp::XOR:
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
        case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
        case IROp::ADDS: case IROp::SUBS: case IROp::TST:
        case IROp::UBFM: case IROp::SBFM:
            return true;
        default:
            return false;
    }
}

// Prove a return's target from the actual, pre-optimization IR along
// the continuing path. A side exit cannot rejoin. Unknown ops, helpers
// and either form of architectural LR write give up the proof.
bool FrostJIT::carry_preserves_lr(const IRInst& op) {
    if (op.op == IROp::BRCOND || op.op == IROp::BRCOND_ZERO || op.op == IROp::BRCOND_BIT)
        return op.aux == 1;
    if (!rp_straight_line(op.op)) return false;
    return op.dest != 30 || (op.op == IROp::STORE_REG && op.is_fp_store());
}

// Only look through straight-line integer code and branches with a
// captured exit. Actual host calls, direct architectural writes and unmodelled ops
// end the region. A forwarded use of a temporary is fine, but a read
// from the register file needs the eager write.
void FrostJIT::plan_carry_writes(const std::vector<IRInst>& ops) {
    constexpr int max_extra_ops = 4;
    int previous[31] = {};  // one plus the index of a candidate store
    // A call can separate the original write from its replacement by
    // the entire callee prologue. Limit long recovery-only extensions to
    // a quarter of the pool per block, leaving room for ordinary operands.
    int long_budget = NUM_ALLOC_REGS / 4;
    int observer = -1, last_edge = -1;
    for (int i = 0; i < static_cast<int>(ops.size()); ++i) {
        const IRInst& op = ops[i];
        const bool side = (op.op == IROp::BRCOND || op.op == IROp::BRCOND_ZERO ||
                           op.op == IROp::BRCOND_BIT) && op.aux == 1;
        // A followed BL or RET has no host call. Its stop/depth test
        // exits through the same captured layout as a conditional exit.
        const bool edge = op.op == IROp::BRCOND_FALLTHRU &&
                          op.fallthru_params().edge != FollowedEdge::None;
        // LDAR uses the scalar fault snapshot. Exclusive loads still end
        // the region. A fence orders guest memory but reads no guest GPR.
        const bool acquire = op.op == IROp::LDXR_FAST && !op.llsc_exclusive() && op.dest > 32;
        if (op.op == IROp::MEMORY_BARRIER) continue;
        // CSEL reads both operands and NZCV. Only admit temporary results
        // here, independently of the LR and entry-layout proofs above.
        const bool select = op.op == IROp::CSEL && op.dest > 32;
        if ((!side && !edge && !acquire && !select && !rp_straight_line(op.op)) || writes_arch_gpr_directly(op)) {
            std::fill_n(previous, 31, 0);
            continue;
        }
        if (side || edge || acquire || op.op == IROp::LOAD_MEM || op.op == IROp::STORE_MEM)
            observer = i;
        if (edge) {
            last_edge = i;
            continue;
        }
        // Forwarding may turn a load into a use of an architectural
        // vreg. Zero is also the default for an unused operand.
        if (op.src1 < 31 && op.op != IROp::NOP && op.op != IROp::IMM && op.op != IROp::BRCOND)
            previous[op.src1] = 0;
        if (op.src2 < 31) {
            switch (op.op) {
                case IROp::STORE_MEM: case IROp::ADD: case IROp::SUB: case IROp::MUL:
                case IROp::AND: case IROp::OR: case IROp::XOR:
                case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
                case IROp::CSEL: case IROp::ADDS: case IROp::SUBS: case IROp::TST:
                    previous[op.src2] = 0;
                    break;
                default: break;
            }
        }
        if (op.op != IROp::STORE_REG || op.is_fp_store()) continue;
        if (op.dest >= 31) continue;
        const int store = previous[op.dest] - 1;
        previous[op.dest] = op.src1 > 32 && op.src1 < 4096 ? i + 1 : 0;
        if (store < 0 || observer <= store) continue;
        const uint16_t source = ops[store].src1;
        int& last = vreg_last_use_op_[source];
        const bool extend_far = observer - last > max_extra_ops;
        if (extend_far) {
            if (last_edge <= store || !long_budget) continue;
            // Estimate pressure just before the last observer. Include
            // earlier extensions and leave three GPRs for the effective
            // address and page checks. Constants can be rematerialized.
            int room = NUM_ALLOC_REGS - 3;
            for (int j = 0; j < observer && room; ++j) {
                const auto& def = ops[j];
                if (def.op != IROp::IMM && def.dest > 32 && def.dest < 4096 &&
                    vreg_last_use_op_[def.dest] >= observer) --room;
            }
            if (!room) continue;
        }
        // A redefinition would make the exit read a newer value.
        bool replaced = false;
        for (int j = store + 1; j <= observer; ++j)
            if (ops[j].dest == source) { replaced = true; break; }
        if (replaced) continue;
        if (extend_far) --long_budget;
        if (last < observer) {
            last = observer;
            note_vreg_use(source, static_cast<uint16_t>(observer));
        }
        carry_writes_.push_back({store, observer, op.dest, source});
    }
}

// Called with the captured allocator layout installed. A spill already
// has a fixed frame slot. Preserve RAX and RFLAGS for the remaining
// writes, the branch's NZCV commit and any chained register entry.
void FrostJIT::emit_carry_writes(size_t at) {
    for (const CarryWrite& w : carry_writes_) {
        if (static_cast<int>(at) <= w.store || static_cast<int>(at) > w.through) continue;
        const int host = vreg_home_[w.source];
        if (host >= 0) {
            emit_store_arm(w.guest, host);
        } else {
            emit_push(RAX);
            emit_load(RAX, RBP, vreg_slot_[w.source]);
            emit_store_arm(w.guest, RAX);
            emit_pop(RAX);
        }
    }
}

// The layouts the translated predecessor slots of `pc` leave (0 for a slot that leaves none). Single-thread code finds its
// predecessors through back_refs_, multithreaded code through its edge cells. Returns how many slots were found.
// Under Lean first, Carry when hot (BIFROST_CARRY_AFTER) a predecessor that has not been given Carry yet is left out like an untranslated
// one: it leaves nothing now, but once it is hot its translation hands over what this block's entry asks for (rp_fixup_exit). Counting it
// as a slot that holds nothing gave a block promoted before its predecessors no register entry at all. The filter's "no" is exact; a false
// "maybe" counts the slot as before.
int FrostJIT::rp_pred_layouts(uint64_t pc, std::vector<uint64_t>& layouts) {
    layouts.clear();
    const bool lean_first = dbg().carry && dbg().carry_after > 0;
    auto still_lean = [&](uint64_t source_pc) {
        if (source_pc & kSideExitKeyBit) source_pc = (source_pc & ~kSideExitKeyBit) >> 8;  // a mid-block exit's stub: its block
        return lean_first && !core_->carry_hot_starts_.may_contain(source_pc);
    };
    if (mt_active()) {
        core_->mt_targets_.with(pc, [&](const EdgeTarget& target) {
            for (const MtEdge* edge = target.in; edge; edge = edge->next_in)
                if (edge->live.load(std::memory_order_relaxed) && !still_lean(edge->source_pc)) layouts.push_back(edge->layout);
        });
        return static_cast<int>(layouts.size());
    }
    const auto refs = back_refs_.find(pc);
    if (refs == back_refs_.end()) return 0;
    for (uint64_t key : refs->second) {
        if (still_lean(key)) continue;
        const auto source = blocks_.find(key);
        if (source == blocks_.end()) continue;
        const BlockEntry& e = source->second;
        const RegPass* info = reg_pass_of(e);
        if (e.chain_target_pc == pc) layouts.push_back(info ? info->exit_layout : 0);
        if (e.has_taken_chain_slot && e.taken_chain_target_pc == pc) layouts.push_back(info ? info->taken_layout : 0);
    }
    return static_cast<int>(layouts.size());
}

// The host registers the translated predecessors of `pc` leave guest registers in: host_of[g] is the host register of the first one
// that holds g, or -1. Returns how many predecessor slots were found.
int FrostJIT::rp_pred_hosts(uint64_t pc, int8_t host_of[31]) {
    for (int g = 0; g < 31; g++) host_of[g] = -1;
    std::vector<uint64_t> layouts;
    const int found = rp_pred_layouts(pc, layouts);
    for (uint64_t layout : layouts)
        for (int i = 1; i <= static_cast<int>(layout & 0xFF); i++) {
            const uint8_t entry = static_cast<uint8_t>(layout >> (8 * i));
            if (host_of[entry >> 3] < 0) host_of[entry >> 3] = static_cast<int8_t>(RP_HOSTS[entry & 7]);
        }
    return found;
}

// The guest registers this block reads before it writes them, in the order it reads them, at most RP_MAX_ENTRIES: the ones a
// predecessor's copies can replace the loads of. When translated predecessors exist (rp_pred_layouts: under Lean first, the ones given
// Carry), only the registers they leave in host registers qualify (a register no predecessor holds would make every edge from them
// miss the entry, and loads lazily as it always did),
// each in the host register they leave it in; with none, the first ones read, in the host register the successors want. No two
// share a host register.
//
// Then up to RP_MAX_PASS registers the block does not touch at all, loaded only to be handed on: the ones its translated successors
// read first (in the host register they expect), else ones its predecessors hold. They are kept to the exit like any copy, so a
// register read three blocks down needs no load in the two between. Not for a block that calls out (the call drops every copy).
//
// Last, the partial-entry stubs: for each translated predecessor that holds some but not all of the entry registers, the loads of
// the ones it lacks (at most RP_MAX_STUBS different sets).
void FrostJIT::rp_select_entry(const IRBlock& block, uint64_t start_pc) {
    rp_entry_layout_ = 0;
    rp_entry_n_ = 0;
    rp_stub_n_ = 0;
    std::vector<uint64_t>& pred_layouts = rp_pred_scratch_;
    const bool have_preds = rp_pred_layouts(start_pc, pred_layouts) > 0;
    // The host register most predecessor slots hold each register in: a slot that holds it elsewhere loads it in a stub instead,
    // so the host the most slots agree on leaves the fewest loads (and the most edges that cover the entry outright).
    int8_t pred_host[31];
    uint16_t pred_votes[31][8] = {};
    for (int g = 0; g < 31; g++) pred_host[g] = -1;
    for (uint64_t layout : pred_layouts)
        for (int i = 1; i <= static_cast<int>(layout & 0xFF); i++) {
            const uint8_t entry = static_cast<uint8_t>(layout >> (8 * i));
            if ((entry >> 3) < 31) ++pred_votes[entry >> 3][entry & 7];
        }
    for (int g = 0; g < 31; g++) {
        int best = -1, votes = 0;
        for (int h = 0; h < 8; h++)
            if (pred_votes[g][h] > votes) { votes = pred_votes[g][h]; best = h; }
        if (best >= 0) pred_host[g] = static_cast<int8_t>(RP_HOSTS[best]);
    }
    // The registers every translated predecessor slot holds, in one host register: handing one of those on costs no edge a load.
    const bool pass_through = have_preds && dbg().reg_pass_through;
    int8_t all_host[31];
    if (pass_through) for (int g = 0; g < 31; g++) all_host[g] = -1;
    if (pass_through) {
        for (int g = 0; g < 31; g++) {
            int host = -2;
            for (uint64_t layout : pred_layouts) {
                int here = -1;
                for (int i = 1; i <= static_cast<int>(layout & 0xFF); i++) {
                    const uint8_t entry = static_cast<uint8_t>(layout >> (8 * i));
                    if ((entry >> 3) == g) here = RP_HOSTS[entry & 7];
                }
                if (here < 0 || (host != -2 && host != here)) { host = -1; break; }
                host = here;
            }
            all_host[g] = static_cast<int8_t>(host == -2 ? -1 : host);
        }
    }
    bool seen[32] = {};
    unsigned used_hosts = 0;
    int reads = 0;
    for (size_t i = 0; i < block.insts.size() && reads < RP_MAX_ENTRIES; i++) {
        const IRInst& inst = block.insts[i];
        if (!rp_straight_line(inst.op)) break;
        if (inst.op == IROp::LOAD_REG) {
            if (inst.is_fp_load() || inst.src1 > 30 || seen[inst.src1]) continue;
            seen[inst.src1] = true;
            if (have_preds && pred_host[inst.src1] < 0) continue;
            int host = pred_host[inst.src1] >= 0 ? pred_host[inst.src1] : rp_want_host_[inst.src1];
            if (used_hosts & (1u << host)) continue;
            used_hosts |= 1u << host;
            rp_entry_guest_[rp_entry_n_] = inst.src1;
            rp_entry_host_[rp_entry_n_] = host;
            rp_entry_pass_[rp_entry_n_] = false;
            ++rp_entry_n_;
            ++reads;
            rp_entry_layout_ = rp_layout_add(rp_entry_layout_, inst.src1, host);
        } else if (inst.op == IROp::STORE_REG) {
            if (!inst.is_fp_store() && inst.dest < 32) seen[inst.dest] = true;
            if (inst.src1 < 32) seen[inst.src1] = true;
        } else if (writes_arch_gpr_directly(inst)) {
            seen[inst.dest] = true;
        }
    }
    // Registers to hand on.
    uint32_t touched = 0;
    bool calls = !pass_through;
    for (const IRInst& inst : block.insts) {
        if (!pass_through) break;
        switch (inst.op) {
            case IROp::SVC: case IROp::BR: case IROp::BL_CALL: case IROp::BLR_CALL: case IROp::CALL_INTERP: calls = true; break;
            case IROp::LOAD_REG: if (!inst.is_fp_load() && inst.src1 < 32) touched |= 1u << inst.src1; break;
            case IROp::STORE_REG:
                if (!inst.is_fp_store() && inst.dest < 32) touched |= 1u << inst.dest;
                if (inst.src1 < 32) touched |= 1u << inst.src1;
                break;
            default: if (writes_arch_gpr_directly(inst)) touched |= 1u << inst.dest; break;
        }
    }
    int passed = 0;
    if (!calls) {
        for (int pass = 0; pass < 2 && passed < RP_MAX_PASS; pass++) {  // successors' needs first, then what the predecessors hold
            for (int g = 0; g < 31 && passed < RP_MAX_PASS; g++) {
                if ((touched >> g) & 1) continue;
                int host = -1;
                if (all_host[g] < 0) continue;  // some predecessor slot lacks it: that edge would load a register nothing here reads
                if (pass == 0 && ((rp_succ_want_ >> g) & 1)) host = all_host[g];
                else if (pass == 1) host = all_host[g];
                if (host < 0 || (used_hosts & (1u << host))) continue;
                bool in_entry = false;
                for (int e = 0; e < rp_entry_n_; e++) in_entry |= rp_entry_guest_[e] == g;
                if (in_entry) continue;
                used_hosts |= 1u << host;
                rp_entry_guest_[rp_entry_n_] = g;
                rp_entry_host_[rp_entry_n_] = host;
                rp_entry_pass_[rp_entry_n_] = true;
                ++rp_entry_n_;
                ++passed;
                rp_entry_layout_ = rp_layout_add(rp_entry_layout_, g, host);
            }
        }
    }
    // Partial-entry stubs.
    const unsigned all = (1u << rp_entry_n_) - 1;
    for (uint64_t layout : pred_layouts) {
        unsigned covered = 0;
        for (int e = 0; e < rp_entry_n_; e++) {
            const uint8_t want = static_cast<uint8_t>(((rp_entry_guest_[e] << 3) | rp_host_index(rp_entry_host_[e])));
            for (int j = 1; j <= static_cast<int>(layout & 0xFF); j++)
                if (static_cast<uint8_t>(layout >> (8 * j)) == want) covered |= 1u << e;
        }
        const unsigned missing = all & ~covered;
        if (!covered || !missing || rp_stub_n_ >= RP_MAX_STUBS || dbg().no_reg_pass_partial) continue;
        bool known = false;
        for (int k = 0; k < rp_stub_n_; k++) known |= rp_stub_loaded_[k] == missing;
        if (!known) rp_stub_loaded_[rp_stub_n_++] = static_cast<uint8_t>(missing);
    }
}

// The partial-entry stubs of the block just compiled: each loads the entry registers of one set from cpu.regs[] and jumps to the
// register entry at `target_off`. Their count and first index go to the RegPass of the block.
void FrostJIT::rp_emit_stubs(size_t target_off) {
    for (int k = 0; k < rp_stub_n_; k++) {
        const size_t off = code_buf_used_;
        for (int e = 0; e < rp_entry_n_; e++)
            if ((rp_stub_loaded_[k] >> e) & 1) emit_load_arm(rp_entry_host_[e], rp_entry_guest_[e]);
        const size_t jump = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(target_off) - static_cast<int64_t>(jump + 5)));
        reg_stubs_.push_back({static_cast<uint32_t>(off), rp_stub_loaded_[k]});
    }
}

void FrostJIT::rp_clear_hints() {
    for (uint16_t temp : rp_pref_set_) rp_pref_[temp] = 0;
    rp_pref_set_.clear();
    rp_dest_hint_ = -1;
}

// Where this block's results should go: a guest register's value is best left where a translated successor of the block expects it
// (its entry layout), else in its canonical host register. A temporary is defined in the host register of the guest register it is
// finally stored to; the last store wins.
void FrostJIT::rp_prepare_hints(const IRBlock& block, uint64_t start_pc) {
    rp_clear_hints();
    for (int g = 0; g < 31; g++) rp_want_host_[g] = static_cast<int8_t>(rp_host_for(g));
    rp_succ_want_ = 0;
    // The static successors: both ends of a conditional branch, the target of a direct one, else the next block in memory.
    uint64_t targets[2];
    int target_count = 0;
    if (!block.insts.empty()) {
        const IRInst& last = block.insts.back();
        switch (last.op) {
            case IROp::BRCOND_FALLTHRU: targets[target_count++] = last.fallthru_params().target; break;
            case IROp::BRCOND: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                targets[target_count++] = last.arm_pc + 4;
                targets[target_count++] = last.branch_target();
                break;
            default: targets[target_count++] = start_pc + static_cast<uint64_t>(block.count) * 4; break;
        }
    }
    uint64_t entry_layouts[2] = {};
    bool known_target = false;
    for (int t = 0; t < target_count; t++) known_target |= core_->block_starts_.may_contain(targets[t]);
    if (known_target) with_table([&](const FrostJIT& table) {
        for (int t = 0; t < target_count; t++) {
            const auto known = table.blocks_.find(targets[t]);
            if (known == table.blocks_.end()) continue;
            const RegPass* info = table.reg_pass_of(known->second);
            if (info && info->regs_entry_off) entry_layouts[t] = info->entry_layout;
        }
    });
    for (int t = 0; t < target_count; t++) {
        rp_target_pc_[t] = targets[t];
        rp_target_entry_[t] = entry_layouts[t];
    }
    for (int t = 0; t < target_count; t++) {
        const uint64_t entry_layout = entry_layouts[t];
        for (int i = 1; i <= static_cast<int>(entry_layout & 0xFF); i++) {
            const uint8_t entry = static_cast<uint8_t>(entry_layout >> (8 * i));
            rp_want_host_[entry >> 3] = static_cast<int8_t>(RP_HOSTS[entry & 7]);
            rp_succ_want_ |= 1u << (entry >> 3);
        }
    }
    for (const IRInst& inst : block.insts) {
        if (inst.op != IROp::STORE_REG || inst.is_fp_store() || inst.dest > 30 || inst.src1 <= 32 || inst.src1 >= 4096) continue;
        if (!rp_pref_[inst.src1]) rp_pref_set_.push_back(inst.src1);
        rp_pref_[inst.src1] = static_cast<uint8_t>(rp_want_host_[inst.dest] + 1);
    }
}

// The wanted register of the op being compiled's result, if it can have it: free, or holding a clean copy of a guest register that
// nothing reads again.
int FrostJIT::rp_take_hint(int excl1, int excl2) {
    const int host = rp_dest_hint_;
    if (host < 0 || host == excl1 || host == excl2 || (unavailable_gprs() & (1u << host))) return -1;
    const int holder = reg_vreg_[host];
    if (holder >= 0) {
        if (holder > 30 || vreg_dirty_[holder] || next_use_after(holder, cur_op_index_) >= 0) return -1;
        kill_vreg(holder);
    }
    return host;
}

// The loads of the entry set, then the mapping the body starts with: each register clean in its host register.
void FrostJIT::rp_emit_entry_loads() {
    for (int i = 0; i < rp_entry_n_; i++) {
        const int guest = rp_entry_guest_[i], host = rp_entry_host_[i];
        emit_load_arm(host, guest);
        vreg_home_[guest] = host;
        reg_vreg_[host] = guest;
        vreg_dirty_[guest] = false;
        vreg_last_use_[guest] = ++regalloc_lru_counter_;
        if (guest > max_vreg_) max_vreg_ = guest;
    }
}

void FrostJIT::rp_unbind_temp(int temp) {
    if (temp < 0 || temp >= 4096 || !rp_arch_of_[temp]) return;
    const int guest = rp_arch_of_[temp] - 1;
    if (rp_binding_[guest] == temp) rp_binding_[guest] = 0;
    rp_arch_of_[temp] = 0;
}

void FrostJIT::rp_unbind(int guest) {
    if (!rp_mirrors_ || guest < 0 || guest > 30 || rp_binding_[guest] <= 0) return;
    rp_arch_of_[rp_binding_[guest]] = 0;
    rp_binding_[guest] = 0;
}

void FrostJIT::rp_unbind_all() {
    if (rp_bound_temps_.empty()) return;
    for (int guest = 0; guest <= 30; guest++) rp_binding_[guest] = 0;
    for (uint16_t temp : rp_bound_temps_) rp_arch_of_[temp] = 0;
    rp_bound_temps_.clear();
}

// `temp` now holds guest register `guest`'s value, and memory holds it too (it was loaded from the register, or just stored to it).
void FrostJIT::rp_bind(int guest, int temp) {
    if (!rp_mirrors_ || guest < 0 || guest > 30 || temp <= 32 || temp >= 4096) return;
    rp_unbind(guest);
    rp_unbind_temp(temp);
    rp_binding_[guest] = static_cast<int16_t>(temp);
    rp_arch_of_[temp] = static_cast<uint8_t>(guest + 1);
    rp_bound_temps_.push_back(static_cast<uint16_t>(temp));
}

// A temporary's last use has passed. If it still holds a guest register's value in a host register a chain edge can pass, the
// register's own mapping takes the host register over (clean: memory has the value) instead of the temporary dying.
void FrostJIT::rp_release(int v) {
    if (rp_mirrors_ && v > 32 && v < 4096 && rp_arch_of_[v]) {
        const int guest = rp_arch_of_[v] - 1;
        const int host = vreg_home_[v];
        if (rp_binding_[guest] == v && host >= 0 && reg_vreg_[host] == v && rp_host_index(host) >= 0 && vreg_home_[guest] < 0) {
            vreg_home_[v] = -1;
            vreg_dirty_[v] = false;
            vreg_last_use_[v] = 0;
            dirty_host_regs_ &= ~(1u << host);
            reg_vreg_[host] = guest;
            vreg_home_[guest] = host;
            vreg_dirty_[guest] = false;
            vreg_last_use_[guest] = ++regalloc_lru_counter_;
            if (guest > max_vreg_) max_vreg_ = guest;
            rp_unbind_temp(v);
            return;
        }
        rp_unbind_temp(v);
    }
    kill_vreg(v);
}

// The layout a chain slot to `target_pc`, about to be emitted, leaves. When the target is a static successor already translated with a
// register entry (rp_prepare_hints), the slot's code first puts what that entry lacks where it expects it: a guest register held in
// another host register is moved there, one not held is loaded from cpu.regs[] (memory is up to date at an exit, so both are exact).
// A predecessor translated after its successor otherwise leaves only what it happened to touch, in whatever registers, and its edge
// falls to the plain entry, which loads every entry register. The fix-ups are emitted only when some entry register is already in place
// or can be moved, so they never cost more loads than the plain entry would. The allocator's state is not changed: the taken path is
// emitted while the fall-through path is still being compiled, so the layout is derived from the captured one instead.
uint64_t FrostJIT::rp_fixup_exit(uint64_t target_pc) {
    const uint64_t have = rp_capture_layout();
    if (!rp_mirrors_ || !target_pc) return have;
    uint64_t want = 0;
    for (int t = 0; t < 2; t++)
        if (rp_target_pc_[t] == target_pc) want = rp_target_entry_[t];
    const RpFixupPlan plan = rp_plan_fixup(have, want);
    if (!plan.apply) return have;
    for (int k = 0; k < plan.count; k++) {
        const RpFixupPlan::Step& step = plan.steps[k];
        if (step.from >= 0) emit_mov_reg(RP_HOSTS[step.host], RP_HOSTS[step.from]);
        else emit_load_arm(RP_HOSTS[step.host], step.guest);
    }
    return plan.layout;
}

// The clean copies of guest registers in host registers a chain slot emitted now would leave to its target. RAX (the next pc) and
// R11 (the MT cell jump) are not in RP_HOSTS; nothing else runs between the capture and the slot.
uint64_t FrostJIT::rp_capture_layout(bool canonical_side_exit) const {
    if (!rp_mirrors_ && !canonical_side_exit) return 0;
    uint64_t layout = 0;
    for (int guest = 0; guest <= 30; guest++) {
        const int host = vreg_home_[guest];
        if (host < 0 || vreg_dirty_[guest] || reg_vreg_[host] != guest || rp_host_index(host) < 0) continue;
        layout = rp_layout_add(layout, guest, host);
    }
    return layout;
}

// A hot loop's side edge lands here with just this branch's layout
// installed. It has already committed each ahead-of-memory GPR. Preserve the
// actual copies even for a target not seen yet; normal MT publication matches
// the final entry or falls back to the canonical one. If already translated,
// reconcile only with register moves, never with extra register-file loads.
uint64_t FrostJIT::rp_carry_side_layout(uint64_t target_pc) {
    const uint64_t have = rp_capture_layout(true);
    if (!have || !core_->block_starts_.may_contain(target_pc)) return have;
    uint64_t want = 0;
    with_table([&](const FrostJIT& table) {
        const auto found = table.blocks_.find(target_pc);
        if (found == table.blocks_.end()) return;
        const RegPass* info = table.reg_pass_of(found->second);
        if (info && info->regs_entry_off) want = info->entry_layout;
    });
    const RpFixupPlan plan = rp_plan_fixup(have, want);
    if (!plan.apply) return have;
    for (int i = 0; i < plan.count; ++i)
        if (plan.steps[i].from < 0) return have;
    for (int i = 0; i < plan.count; ++i)
        emit_mov_reg(RP_HOSTS[plan.steps[i].host], RP_HOSTS[plan.steps[i].from]);
    return plan.layout;
}

// The entry of `target` a chain slot of `source` at code offset `slot` should jump to: its register entry when the layout the slot
// leaves covers the target's entry layout, its plain chain entry otherwise.
const uint8_t* FrostJIT::chain_target_for(const BlockEntry& source, size_t slot, const BlockEntry& target) const {
    const RegPass* have = reg_pass_of(source);
    uint64_t layout = 0;
    if (have && slot == source.chain_patch_off) layout = have->exit_layout;
    else if (have && source.has_taken_chain_slot && slot == source.taken_chain_patch_off) layout = have->taken_layout;
    return chain_target_for(layout, target);
}
const uint8_t* FrostJIT::chain_target_for(uint64_t layout, const BlockEntry& target) const {
    const uint8_t* plain = (chain_skip_enabled() && target.chain_entry)
        ? reinterpret_cast<const uint8_t*>(target.chain_entry) : reinterpret_cast<const uint8_t*>(target.fn);
    const RegPass* want = reg_pass_of(target);
    if (!want || !want->regs_entry_off || !want->entry_layout || !chain_skip_enabled()) return plain;
    // Which entry registers the slot leaves in the host registers the entry expects.
    const int n = static_cast<int>(want->entry_layout & 0xFF);
    unsigned covered = 0;
    for (int e = 0; e < n; e++) {
        const uint8_t wanted = static_cast<uint8_t>(want->entry_layout >> (8 * (e + 1)));
        for (int j = 1; j <= static_cast<int>(layout & 0xFF); j++)
            if (static_cast<uint8_t>(layout >> (8 * j)) == wanted) covered |= 1u << e;
    }
    const unsigned all = (1u << n) - 1;
    if (covered == all) {
        ++rp_edges_passed_;
        return code_buf_ + want->regs_entry_off;
    }
    if (covered) {  // the stub that loads the fewest registers and covers every one the slot lacks
        const RegStub* best = nullptr;
        const auto* old = previous_of(target);
        const auto& stubs = old ? old->stubs : reg_stubs_;
        for (int k = 0; k < want->stub_count; k++) {
            const RegStub& stub = stubs[want->stub_first + k];
            if ((stub.loaded & (all & ~covered)) != (all & ~covered)) continue;
            if (!best || __builtin_popcount(stub.loaded) < __builtin_popcount(best->loaded)) best = &stub;
        }
        if (best) {
            ++rp_edges_partial_;
            return code_buf_ + best->off;
        }
    }
    ++rp_edges_plain_;
    return plain;
}

}  // namespace arm64emu
