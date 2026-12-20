// LeanPrescan.cpp — Lean's pre-scans: the per-op plan in LeanPrescan.hpp, filled from a block's IR before it compiles.
//
// translate_block (BlockCompiler.cpp) runs these after optimize_ir and the use-scan, and its compile loop reads the
// tables; the emitters that honour a request record what they did in its `_done_` marker. The fold-ahead, FP-load,
// lazy-load and scaled-add scans are still inline in translate_block.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>
namespace arm64emu {
// SUBS Xn, Xn, #1; <independent integer calculations>; B.NE loop.
// Move all four IR ops together, before liveness/fusion scans. Only loads
// before the setter can leave the block early; each has a guard snapshot.
void FrostJIT::schedule_countdown(std::vector<IRInst>& ops) {
    if (ops.size() < 7 || !loop_allows_extra_pins(ops)) return;
    const auto& branch = ops.back();
    if (branch.op != IROp::BRCOND || branch.aux || branch.brcond_params().cond != 1 ||
        branch.branch_target() != current_start_pc_) return;
    const size_t end = ops.size() - 1;
    size_t sub = end;
    bool loads = false, mul = false;
    for (size_t i = 0; i < end; ++i) {
        const IRInst& op = ops[i];
        switch (op.op) {
            case IROp::IMM: case IROp::SEXT: case IROp::ZEXT: case IROp::SHL:
            case IROp::ADD: case IROp::UBFM: break;
            case IROp::LOAD_REG: if (op.is_fp_load()) return; break;
            case IROp::STORE_REG: if (op.is_fp_store()) return; break;
            case IROp::LOAD_MEM:
                if (sub != end) return;
                loads = true;
                break;
            case IROp::SUBS:
                if (sub != end || i < 2 || i + 2 >= end || op.addsub_params().bits != 64) return;
                sub = i;
                break;
            case IROp::MUL: mul |= sub != end; break;
            default: return;
        }
    }
    if (!loads || !mul || sub == end) return;
    const auto& load = ops[sub - 2];
    const auto& one = ops[sub - 1];
    const auto& dec = ops[sub];
    const auto& store = ops[sub + 1];
    const int reg = load.src1;
    if (load.op != IROp::LOAD_REG || reg == 0 || reg > 30 || arch_pin_[reg] < 0 ||
        one.op != IROp::IMM || one.imm_value() != 1 || store.op != IROp::STORE_REG ||
        store.dest != reg || store.src1 != dec.dest || dec.src1 != load.dest || dec.src2 != one.dest ||
        load.dest <= 32 || one.dest <= 32 || dec.dest <= 32 ||
        load.arm_pc != dec.arm_pc || one.arm_pc != dec.arm_pc || store.arm_pc != dec.arm_pc) return;
    for (size_t i = 0; i < end; ++i) {
        if (i >= sub - 2 && i <= sub + 1) continue;
        const auto& op = ops[i];
        if ((op.op == IROp::STORE_REG && op.dest == reg) ||
            (op.op == IROp::LOAD_REG && op.src1 == reg)) return;
        for (int v : {op.dest, op.src1, op.src2, op.aux})
            if (v == load.dest || v == one.dest || v == dec.dest || v == reg) return;
    }
    std::rotate(ops.begin() + sub - 2, ops.begin() + sub + 2, ops.begin() + end);
    // The entry loads precede this snapshot; every internal backedge skips it.
    // As for LDXR, reserve a disjoint slot in the frame's 64-byte allowance.
    countdown_pin_ = arch_pin_[reg];
    countdown_slot_ = -8 * ++num_stack_slots_;
    emit_store(RBP, countdown_slot_, countdown_pin_);
}

// Collect scratch conflicts in the existing result scan. Only positions
// before the final op can split a live range. ORR/BIC may need RCX until
// vector placement resolves the cached form. This mask never forces a spill.
void FrostJIT::scan_result_constraints(const std::vector<IRInst>& insts) {
    gpr_clobbers_.clear();
    next_clobber_ = 0;
    const size_t n = insts.size();
    // W-form fusion: the translator follows each 32-bit ALU result with
    // ZEXT 32. When that ZEXT is the result's only reader, the op can
    // write the 32-bit x86 form instead (low 32 bits are identical for
    // ADD/SUB/AND/OR/XOR/IMUL/NOT, and the 32-bit write clears bits 63:32).
    zext32_fused_.assign(n, 0);
    for (size_t i = 0; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        switch (op.op) {
            case IROp::SIMD_MOVI: case IROp::SIMD_ORRIMM: case IROp::SIMD_STRUCT_MEM: {
                InstructionEffects effects;
                if (fixed_effects(op, effects, /*emitting=*/false) && effects.gpr_clobbers)
                    gpr_clobbers_.push_back({static_cast<uint16_t>(i), effects.gpr_clobbers});
                continue;
            }
            case IROp::FP_I2F: case IROp::FP_I2F_FIXED: {
                FpFixedParams fp;
                const auto effects = conversion_effects(op, fp);
                if (effects.gpr_clobbers)
                    gpr_clobbers_.push_back({static_cast<uint16_t>(i), effects.gpr_clobbers});
                continue;
            }
            case IROp::FP_F2I: case IROp::FP_F2I_FIXED: case IROp::FRINT:
                if (const auto mask = scalar_fp_scratch(op))
                    gpr_clobbers_.push_back({static_cast<uint16_t>(i), mask});
                continue;
            case IROp::ADCS: case IROp::SBCS:
            case IROp::SMULH: case IROp::UMULH: case IROp::UDIV: case IROp::SDIV:
                gpr_clobbers_.push_back({static_cast<uint16_t>(i), integer_scratch(op.op)});
                continue;
            case IROp::ADD: case IROp::SUB: case IROp::AND:
            case IROp::OR:  case IROp::XOR: case IROp::MUL:
            case IROp::NOT: case IROp::FMOV_F2G: break;
            // W-form BMI2 shifts write 32 bits even when the masked count is
            // zero. The immediate path emits the zero extension in that case.
            case IROp::SHL: case IROp::SHR: case IROp::SAR:
                if (op.gpr_shift_params().width != 32 || !has_bmi2() || dbg().no_bmi2_shift) continue;
                break;
            // CMOV r32 clears bits 63:32 even when it does not move; the
            // CSET clears the result before TEST or zero-extends after SETcc.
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
            case IROp::FMOV_F2G:
                if (!zext32_fused_[i]) continue;
                break;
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
// an operand to a fixed register. The baseline excludes variable shift counts; scan_pin_reads admits BMI2 counts separately.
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
// (scan_pin_inplace, scan_pin_dests) take it instead of the copy made after the op (pin_alias_). All readers must qualify;
// one that does not needs the copy anyway. Order is by op index, so a write inside a BRCOND_SKIP region counts as a write.
void FrostJIT::scan_pin_reads(const std::vector<IRInst>& insts, bool allow_handoff) {
    pin_alias_.clear();
    pin_handoff_src_.clear();
    if (pin_inplace_.empty()) return;  // no pins, or BIFROST_NO_PIN_INPLACE
    const size_t n = insts.size();
    pin_alias_.assign(4096, 0);
    const bool bmi2_shift = has_bmi2() && !dbg().no_bmi2_shift;
    // Every read of `v` after op `from` is a plain operand, and register `a` keeps its value until the last of them.
    const auto can_alias = [&](uint16_t v, int a, size_t from, bool include_last = false) {
        size_t last = from;
        for (uint16_t u : vreg_uses_[v]) {
            if (u <= from) continue;
            // An in-place update of `a` reads its old value as the pin; as its other operand `v` is a plain one.
            const bool updates = pin_inplace_[u] && insts[u].src1 == v;
            // MULH copies an operand into RAX but never rehomes it.
            // Only RAX/RDX are clobbered, and neither can be a pin.
            // Avoid copying a live pin into RAX just to spill and reload
            // that copy after the multiply in a promoted direct loop.
            const bool high_product = insts.back().op == IROp::BRCOND_FALLTHRU &&
                (insts[u].op == IROp::UMULH || insts[u].op == IROp::SMULH) &&
                insts[u].aux != v && insts[u].dest != v;
            // BMI2 shifts name their count in the instruction and exclude it from
            // result allocation. The CL-based shift and rotate paths still need a copy.
            const IRInst& op = insts[u];
            const bool shift_count = bmi2_shift && op.src2 == v && op.src1 != v &&
                op.aux != v && op.dest != v && op.dest != a && pin_inplace_[u] != a + 1 &&
                pin_dest_[u] != a + 1 &&
                (op.op == IROp::SHL || op.op == IROp::SHR || op.op == IROp::SAR);
            if (!updates && !high_product && !shift_count && !pin_readable(op, v)) return false;
            last = std::max<size_t>(last, u);
        }
        for (size_t k = from + 1; k < last + include_last; k++)
            if (pin_inplace_[k] == a + 1 || pin_dest_[k] == a + 1 ||
                (insts[k].op == IROp::STORE_REG && !insts[k].is_fp_store() && insts[k].dest == a)) return false;
        return true;
    };
    for (size_t i = 0; i < n; i++) {
        const IRInst& inst = insts[i];
        if (inst.op == IROp::LOAD_REG && !inst.is_fp_load() && inst.src1 <= 30 && arch_pin_[inst.src1] >= 0 && !pin_skip_[i]) {
            const uint16_t v = inst.dest;
            if (!(v > 32 && v < 4096)) continue;
            if (can_alias(v, inst.src1, i)) {
                pin_alias_[v] = static_cast<uint8_t>(inst.src1 + 1);
                pin_skip_[i] = 1;
                continue;
            }
            // The old pin may be overwritten before the last reader. For a plain copy,
            // keep using the value in its new pin from the original STORE_REG onward.
            // Neither the destination update nor any memory access moves across a guest
            // instruction. A later rewrite (even at the last reader) needs the old lowering.
            if (!allow_handoff || i + 1 >= n || pin_skip_[i + 1] ||
                vreg_last_use_op_[v] <= static_cast<int>(i + 1)) continue;
            const IRInst& st = insts[i + 1];
            if (st.op != IROp::STORE_REG || st.is_fp_store() || st.src1 != v || st.dest > 30 ||
                st.dest == inst.src1 || st.arm_pc != inst.arm_pc || arch_pin_[st.dest] < 0 ||
                !can_alias(v, st.dest, i + 1, /*include_last=*/true)) continue;
            if (pin_handoff_src_.empty()) pin_handoff_src_.assign(n, 0);
            pin_handoff_src_[i + 1] = static_cast<uint8_t>(inst.src1 + 1);
            pin_alias_[v] = static_cast<uint8_t>(st.dest + 1);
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
            case IROp::NOP: case IROp::GUEST_PC_IMM: case IROp::IMM: case IROp::MOV: case IROp::LOAD_REG: case IROp::STORE_REG:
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
