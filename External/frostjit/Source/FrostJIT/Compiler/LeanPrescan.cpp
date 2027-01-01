// LeanPrescan.cpp — Lean's pre-scans: the per-op plan in LeanPrescan.hpp, filled from a block's IR before it compiles.
//
// plan_block_ops runs these after optimize_ir, once the block's pins are chosen, and compile_block_ops (BlockCompiler.cpp) reads the
// tables; the emitters that honour a request record what they did in its `_done_` marker.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <algorithm>
#include <cstdint>
#include <utility>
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
            case IROp::ADD: case IROp::UBFM:
            case IROp::LOAD_REG: case IROp::STORE_REG: break;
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
        for (int v : {op.dest, op.src1, op.src2})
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
            case IROp::SIMD_NATIVE_EXTRA:
            case IROp::SIMD_MOVI: case IROp::SIMD_ORRIMM: case IROp::SIMD_STRUCT_MEM: {
                InstructionEffects effects;
                if (instruction_effects(op, effects) && effects.gpr_clobbers)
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
        if (j >= i || insts[j].op != IROp::LOAD_REG || insts[j].src1 > 30) continue;
        const int a = insts[j].src1;
        if (arch_pin_[a] < 0) continue;
        bool rewritten = false;
        for (size_t k = j + 1; k < i; k++)
            if (insts[k].op == IROp::STORE_REG && insts[k].dest == a) rewritten = true;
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
        if (st.op != IROp::STORE_REG || st.dest != a || st.src1 != result) continue;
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
        if (st.op != IROp::STORE_REG || st.dest > 30 || st.src1 != result) continue;
        if (!(result > 32 && result < 4096) || arch_pin_[st.dest] < 0) continue;
        pin_dest_[i] = static_cast<uint8_t>(st.dest + 1);
        if (vreg_last_use_op_[result] > static_cast<int>(k)) pin_result_[i] = result;
        for (size_t m = i + 1; m <= k; m++) pin_skip_[m] = 1;
        i = k;
    }
}
// Put the result of a pin_dest_ or pin_inplace_ op in its pin, wherever the emitter left it.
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
    if (inst.dest == v) return false;
    switch (inst.op) {
        case IROp::ADD: case IROp::SUB: case IROp::AND: case IROp::OR: case IROp::XOR: case IROp::MUL:
        case IROp::ADDS: case IROp::SUBS: case IROp::TST:
        case IROp::CSEL: case IROp::CCMP:
        case IROp::STORE_MEM:
            return true;
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
        case IROp::NOT: case IROp::NEG: case IROp::SEXT: case IROp::ZEXT:
        case IROp::UBFM: case IROp::SBFM:
        case IROp::LOAD_MEM: case IROp::STORE_REG: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
            return inst.src2 != v;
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
                insts[u].dest != v;
            // BMI2 shifts name their count in the instruction and exclude it from
            // result allocation. The CL-based shift and rotate paths still need a copy.
            const IRInst& op = insts[u];
            const bool shift_count = bmi2_shift && op.src2 == v && op.src1 != v &&
                op.dest != v && op.dest != a && pin_inplace_[u] != a + 1 &&
                pin_dest_[u] != a + 1 &&
                (op.op == IROp::SHL || op.op == IROp::SHR || op.op == IROp::SAR);
            if (!updates && !high_product && !shift_count && !pin_readable(op, v)) return false;
            last = std::max<size_t>(last, u);
        }
        for (size_t k = from + 1; k < last + include_last; k++)
            if (pin_inplace_[k] == a + 1 || pin_dest_[k] == a + 1 ||
                (insts[k].op == IROp::STORE_REG && insts[k].dest == a)) return false;
        return true;
    };
    for (size_t i = 0; i < n; i++) {
        const IRInst& inst = insts[i];
        if (inst.op == IROp::LOAD_REG && inst.src1 <= 30 && arch_pin_[inst.src1] >= 0 && !pin_skip_[i]) {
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
            if (st.op != IROp::STORE_REG || st.src1 != v || st.dest > 30 ||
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
            if (prev.op == IROp::BR_EXPECT || (prev.op == IROp::BRCOND_FALLTHRU && prev.aux)) continue;
            if (!has_trait(prev.op, kInline)) break;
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
// Borrow a pinned, unchanged tagged guest base across a Q load / FP /
// Q store. Keep both normalization operations and both memory guards;
// only avoid copying the same base into a scratch vreg that can spill.
void FrostJIT::share_tagged_base(std::vector<IRInst>& ops) {
    for (size_t i = 0; i + 2 < ops.size(); ++i) {
        auto& seed = ops[i];
        auto& load = ops[i + 1];
        const uint16_t addr = seed.dest, arch = seed.src1;
        if (seed.op != IROp::LOAD_REG || addr <= 32 ||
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
                    return op.dest > 32;
                case IROp::STORE_REG:
                    return op.dest != arch;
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
                write.op == IROp::STORE_REG &&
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
// Finds the last op that uses each vreg.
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
//     dest), so we don't kill it (compile_block_ops).
void FrostJIT::scan_liveness(const std::vector<IRInst>& insts, bool has_brcond_skip) {
    size_t n = insts.size();
    std::fill_n(vreg_last_use_op_.begin(), vreg_last_use_high_ + 1, -1);
    reset_vreg_uses();
    // Only pins and register mirrors need the full use lists before
    // emission. The last-use table itself is needed for every block.
    const bool eager_uses = rp_mirrors_ || pinned_host_regs_ != 0;
    int highest_used = 31;
    visit_scratch_reads(insts, [&](uint16_t v, size_t i) {
        vreg_last_use_op_[v] = static_cast<int>(i);
        if (eager_uses) note_vreg_use(v, static_cast<uint16_t>(i));
        if (v > highest_used) highest_used = v;
    });
    // A straight-line block can also overwrite a register across a
    // faultable access. Its fault tail is the only observer in that case.
    if (rp_mirrors_ && !has_brcond_skip && !dbg().no_opt && fault_sites_)
        plan_carry_writes(insts);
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
}
// A clean copy of a guest register is read at the LOAD_REGs of it: the allocator must see those uses, or it evicts the copy first.
// A register loaded only to be handed on is wanted until the exit, which keeps a result's hint from taking its host register.
void FrostJIT::note_mirror_uses(const std::vector<IRInst>& insts) {
    for (int e = 0; e < rp_entry_n_; e++)
        if (rp_entry_pass_[e] && !insts.empty())
            note_vreg_use(static_cast<uint16_t>(rp_entry_guest_[e]), static_cast<uint16_t>(insts.size() - 1));
    for (size_t i = 0; i < insts.size(); i++) {
        const IRInst& inst = insts[i];
        if (inst.op == IROp::LOAD_REG && inst.src1 <= 30)
            note_vreg_use(inst.src1, static_cast<uint16_t>(i));
    }
}
// Loads into cached XMMs and compares against a register's memory home
// (see fp_load_ and lazy_load_). They read the last-use table as it
// stands and change nothing; both need compile_block_ops to materialize what no reader folds.
void FrostJIT::scan_deferred_loads(const std::vector<IRInst>& insts) {
    const size_t n = insts.size();
    fp_load_.assign(n, 0);
    fp_load_done_ = fp_load_scratch_ = SIZE_MAX;
    fp_store_src_ = -1;
    lazy_load_.assign(n, 0);
    scaled_add_.assign(n, 0);
    lazy_load_vreg_ = -1;
    scaled_vreg_ = -1;
    scaled_index_reg_ = -1;
    for (size_t i = 0; i + 1 < n; i++) {
        const IRInst& op = insts[i];
        const IRInst& nx = insts[i + 1];
        if (!(op.dest > 32 && op.dest < 4096)) continue;
        if (op.op == IROp::LOAD_MEM && nx.op == IROp::LOAD_MEM && nx.arm_pc == op.arm_pc && i + 3 < n && nx.dest != op.dest) {
            auto moves = [&](size_t k, uint16_t v) {
                return insts[k].op == IROp::FMOV_G2F && insts[k].src1 == v && vreg_last_use_op_[v] == static_cast<int>(k);
            };
            const int width = op.load_mem_params().width;
            if ((width == 4 || width == 8) && nx.load_mem_params().width == width && nx.dest > 32 && nx.dest < 4096 &&
                nx.src1 != op.dest && moves(i + 2, op.dest) && moves(i + 3, nx.dest) && insts[i + 2].dest != insts[i + 3].dest)
                fp_load_[i] = fp_load_[i + 1] = 2;
        }
        if (op.op == IROp::SHL && op.dest != op.src1) {
            // The translator loads the base register between the shift
            // and the add of `[xN, xM, lsl #s]`: one LOAD_REG may sit there.
            size_t j = i + 1;
            if (insts[j].op == IROp::LOAD_REG && insts[j].dest != op.dest &&
                j + 1 < n) ++j;
            const IRInst& add = insts[j];
            if (add.op == IROp::ADD && add.src2 == op.dest && add.src1 != op.dest &&
                vreg_last_use_op_[op.dest] == static_cast<int>(j))
                scaled_add_[i] = 1;  // the emitter checks the count and width
            continue;
        }
        if (vreg_last_use_op_[op.dest] != static_cast<int>(i + 1)) continue;
        if (op.op == IROp::LOAD_MEM && nx.op == IROp::FMOV_G2F && nx.src1 == op.dest &&
                   (op.load_mem_params().width == 4 || op.load_mem_params().width == 8)) {
            fp_load_[i] = 1;  // the emitter checks the cache
        } else if (op.op == IROp::LOAD_REG && op.src1 <= 30 &&
                   nx.op == IROp::SUBS && nx.src2 == op.dest && nx.src1 != op.dest &&
                   (nx.dest == 0 || (nx.dest > 32 && nx.dest < 4096 && nx.dest != op.dest &&
                                     vreg_last_use_op_[nx.dest] <= static_cast<int>(i + 1)))) {
            lazy_load_[i] = 1;
        }
    }
}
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
bool FrostJIT::scan_loop_carried_flags(const std::vector<IRInst>& insts) {
    bool flag_setter_seen = false;
    for (const IRInst& inst : insts) {
        // A synchronous fault exposes the incoming NZCV to the
        // signal handler even when the successful path overwrites
        // it before any explicit reader. Match emit_memory_guard.
        // An interpreter step or a memory helper can also read NZCV.
        bool consumer = has_trait(inst.op, kFaults) || inst.reads_nzcv();
        // A mid-block exit leaves with NZCV visible to its target; the branch that ends the block is the loop's own edge.
        if (inst.op == IROp::BR_EXPECT) consumer = true;  // another target sees them
        if (inst.op == IROp::BRCOND_ZERO || inst.op == IROp::BRCOND_BIT)
            consumer = inst.aux == 1 && !flag_setter_seen && !exit_flags_dead(inst.branch_target());
        if (consumer && !flag_setter_seen) {
            return true;
        }
        flag_setter_seen |= inst.writes_nzcv();
    }
    return false;
}
// ── A loop's flags for the next pass ────────────────────────────────────
// A loop that starts with a load or store reads no flags there, but a fault does: from the second pass on it has to show the flags the
// pass before left, so the back edge stored them every time. They stay out of memory when the loop's last setter can be recomputed at
// those accesses. Their fault exits then have to know whether a pass came before, because on the first one memory holds the right flags:
// a pinned register that every pass moves by a constant is written to cpu.regs[] only when the loop is left, so it still equals its copy
// there on the first pass and never again. The exits that resume at the head store the flags too (emit_selfloop_exit).
//
// Vector code behind the setter overwrites RFLAGS before the loop's branch. The branch then compares again (late_nzcv_, emit_late_flags).
// An interpreter step for a NaN writes the pins to cpu.regs[] too, so from then on the moving register can equal its copy at the head.
// Memory has the right flags in that case, as the step stored them, but only if no other setter follows it: such a loop has one setter.

// A pin whose value at the end of a pass is its value at the start plus a constant, and which nothing writes before the head's last
// access; -1 if there is none. Only the callee-saved hosts: inline code can flush the others.
int FrostJIT::loop_moving_pin(const std::vector<IRInst>& insts, size_t last_head_access) const {
    using Values = std::vector<std::pair<uint16_t, int64_t>>;
    const auto find = [](const Values& values, uint16_t v) -> const int64_t* {
        for (const auto& entry : values) if (entry.first == v) return &entry.second;
        return nullptr;
    };
    for (int reg = 0; reg <= 30; ++reg) {
        if (arch_pin_[reg] < R12) continue;
        Values moved, constants;  // values that are the register's at the start plus a constant, and constants
        int64_t distance = 0;
        bool known = true;
        for (size_t i = 0; known && i < insts.size(); ++i) {
            const IRInst& op = insts[i];
            if (op.op == IROp::STORE_REG) {
                if (op.dest != reg) continue;
                const int64_t* value = find(moved, op.src1);
                known = value && i > last_head_access;
                if (known) distance = *value;
                continue;
            }
            if (!op.writes_value()) continue;
            if (op.dest == reg) { known = false; break; }
            const int64_t* from = nullptr;
            int64_t add = 0;
            if (op.op == IROp::LOAD_REG) {
                if (op.src1 == reg) from = &distance;
            } else if (op.op == IROp::ADD || op.op == IROp::SUB ||  // 64 bits: a Wn sum has a ZEXT after it
                       ((op.op == IROp::ADDS || op.op == IROp::SUBS) && op.addsub_params().bits == 64)) {
                const int64_t* constant = find(constants, op.src2);
                if (constant && *constant >= 0 && *constant < 4096) {
                    from = find(moved, op.src1);
                    add = op.op == IROp::ADD || op.op == IROp::ADDS ? *constant : -*constant;
                }
            }
            const int64_t result = from ? *from + add : 0;
            const bool moves = from != nullptr;
            const auto forget = [&](Values& values) {
                std::erase_if(values, [&](const auto& entry) { return entry.first == op.dest; });
            };
            forget(moved);
            forget(constants);
            if (moves) moved.push_back({op.dest, result});
            if (op.op == IROp::IMM) constants.push_back({op.dest, static_cast<int64_t>(op.imm_value())});
        }
        if (known && distance) return reg;
    }
    return -1;
}

void FrostJIT::plan_loop_nzcv(const BlockBuild& b) {
    const std::vector<IRInst>& insts = b.ir_block.insts;
    if (!b.loop_block || !keep_store_dest_ || b.has_brcond_skip || countdown_pin_ >= 0 || rp_entry_ ||
        rp_mirrors_ || recording_ || !inlined_ranges_.empty() || dbg().no_selfloop || dbg().no_chain || dbg().jit_verify ||
        dbg().jit_slow_stores || dbg().need_store_pc()) return;
    const IRInst& last = insts.back();
    if (last.op != IROp::BRCOND || last.aux || last.branch_target() != current_start_pc_) return;
    size_t head = SIZE_MAX, access = SIZE_MAX;  // the first setter, and the last op before it that can show the flags
    size_t setter = 0, setters = 0;             // the last one, and how many
    bool steps = false, straight = true;        // vector code, and nothing but that, integer code and accesses behind the last setter
    for (size_t i = 0; i + 1 < insts.size(); ++i) {
        const IRInst& op = insts[i];
        const bool set = head != SIZE_MAX;
        if (op.op == IROp::ADDS || op.op == IROp::SUBS || op.op == IROp::TST) {
            if (!set) head = i;
            setter = i;
            ++setters;
            straight = true;
        } else if (nzcv_lazy_safe_op(op)) {
            if (set || !has_trait(op.op, kFaults)) continue;
            if ((op.op != IROp::LOAD_MEM && op.op != IROp::STORE_MEM) || !guards_scalar_access(op)) return;
            access = i;
        } else if (nzcv_window_vector(op)) {
            steps |= op_info(op.op).kind == OpKind::Vector;
            if (!set) access = i;
        } else if (op.op == IROp::CSEL) {
            if (!set) return;
            straight = false;
        } else if (op.op == IROp::BRCOND || op.op == IROp::BRCOND_ZERO || op.op == IROp::BRCOND_BIT) {
            // Exits that go on in the block. Before the first setter one may leave only where the flags are dead.
            if (op.aux != 1 || op.branch_target() == current_start_pc_ ||
                (!set && (op.op == IROp::BRCOND || !exit_flags_dead(op.branch_target())))) return;
            straight = false;
        } else {
            return;  // it may leave, call out or write the pins back
        }
    }
    if (head == SIZE_MAX || (steps && setters > 1)) return;
    NzcvRecompute recipe;
    if (!nzcv_recipe(insts, insts.size() - 1, recipe)) return;
    recipe.active = true;
    if (straight && recipe.kind != 3) late_from_ = setter;
    else if (!flags_loop_carried_) return;
    if (access == SIZE_MAX) {  // nothing at the head shows the flags
        late_nzcv_ = recipe;
        return;
    }
    for (size_t i = 0; i < access; ++i)
        for (const int input : {int(recipe.a), int(recipe.b)})
            if (input >= 0 && insts[i].dest == input && (insts[i].op == IROp::STORE_REG || insts[i].writes_gpr_directly())) return;
    const int moving = loop_moving_pin(insts, access);
    if (moving < 0) return;
    if (straight && recipe.kind != 3) late_nzcv_ = recipe;
    recipe.moving = static_cast<int8_t>(moving);
    loop_nzcv_ = recipe;
    loop_nzcv_head_ = head;
}
// The pre-scans of one block, in the order they depend on each other.
void FrostJIT::plan_block_ops(BlockBuild& b) {
    auto& insts = b.ir_block.insts;
    if (b.loop_block && keep_store_dest_ && data_tbi() && !mt_active() &&
        !rp_entry_ && !rp_mirrors_ && !recording_ &&
        !dbg().jit_verify && !dbg().jit_slow_stores && !b.has_brcond_skip &&
        inlined_ranges_.empty() && carry_exits_.empty())
        share_tagged_base(insts);
    scan_liveness(insts, b.has_brcond_skip);
    scan_result_constraints(insts);
    // A forward skip can bypass a predicted conflict.
    if (b.has_brcond_skip) gpr_clobbers_.clear();
    scan_covered_guards(insts);
    scan_pin_inplace(insts);
    scan_pin_dests(insts);
    scan_pin_reads(insts, b.loop_block && b.copy_pin < 0 && !b.has_brcond_skip);
    // Every write to a copy pin is an adjacent LOAD_MEM + STORE_REG
    // folded by scan_pin_dests. Keep all unpinned writes eager.
    if (b.copy_pin >= 0) keep_store_dest_ = false;
    if (rp_mirrors_) note_mirror_uses(insts);
    scan_deferred_loads(insts);
    flags_loop_carried_ = scan_loop_carried_flags(insts);
    plan_loop_nzcv(b);
}
} // namespace arm64emu
