// CompareSelect.cpp — a scalar FCMP and the selects that follow it (`x > best ? x : best`, and the index that goes with it).
//
// The compare used to build NZCV in memory and each select read it back. Within a window that starts at the FCMP and ends at its last
// select, ucomis's own flags stay in the host instead: CSEL is one cmov on them, and FCSEL blends with a mask that cmpss makes from the
// compare's operands. NZCV is stored behind the window, and only if something after it can see it.
//
// plan_fp_select picks the window at the FCMP. While it is open (fp_select_open) the host flags are in no convention: only CSEL and
// FCSEL read them, through fp_raw_flags_cc, and everything between keeps them. clobber_flags closes the window early if an emitter
// needs the flags register after all.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/IR/OpInfo.hpp"
#include <cstdint>
#include <vector>
namespace arm64emu {
namespace {
// cmpss/cmpsd predicates that hold for (a, b) when the ARM condition holds after `fcmp a, b`. All are the quiet forms.
constexpr uint8_t kPredicate[14] = {
    0x00, 0x04,  // EQ equal;                    NE not equal or unordered
    0x15, 0x11,  // CS not less, or unordered;   CC less
    0x11, 0x15,  // MI less;                     PL not less, or unordered
    0x03, 0x07,  // VS unordered;                VC ordered
    0x16, 0x12,  // HI greater or unordered;     LS less or equal
    0x1D, 0x19,  // GE greater or equal;         LT less or unordered
    0x1E, 0x1A,  // GT greater;                  LE less, equal or unordered
};
} // namespace

// Is NZCV written again before anything after op `at` can see it?
bool FrostJIT::nzcv_dead_after(const std::vector<IRInst>& insts, size_t at) {
    for (size_t i = at + 1; i < insts.size(); ++i) {
        const IRInst& x = insts[i];
        if (x.op == IROp::BRCOND_FALLTHRU) return exit_flags_dead(x.fallthru_params().target);
        if (x.reads_nzcv()) return false;
        if (x.writes_nzcv()) return true;
        const bool passes = has_trait(x.op, kPure) || x.op == IROp::LOAD_REG || x.op == IROp::STORE_REG || x.op == IROp::FMOV_G2F ||
                            x.op == IROp::FMOV_F2G || x.op == IROp::FP_MOVI || fp_run_eligible(x);
        if (!passes) return false;
    }
    return false;
}

bool FrostJIT::plan_fp_select(const IRInst& compare) {
    fp_select_end_ = 0;
    const FpCmpParams cp = compare.fp_cmp_params();
    if (cp.conditional || !vec_allocator_active_ || !vec_cache_active_ || !defer_guards_ || !cur_insts_) return false;
    const std::vector<IRInst>& insts = *cur_insts_;
    const uint32_t operands = uint32_t(1) << (compare.src1 & 31) | (cp.with_zero ? 0 : uint32_t(1) << (compare.src2 & 31));
    constexpr size_t kReach = 24;
    bool ordered = false, needs_flags = false;  // ordered: a CSEL has decided which operand ucomis has first
    uint32_t written = 0;
    size_t end = 0;
    for (size_t i = cur_op_index_ + 1; i < insts.size() && i <= cur_op_index_ + kReach; ++i) {
        const IRInst& x = insts[i];
        if (x.op == IROp::FP_CSEL) {
            const FpCselParams p = x.fp_csel_params();
            // The mask has the compare's width and needs its operands.
            if (p.cond >= 14 || p.ftype != cp.ftype || (written & operands)) break;
            written |= uint32_t(1) << (x.dest & 31);
        } else if (x.op == IROp::CSEL) {
            const uint8_t cond = x.csel_params().cond;
            bool swapped = false;
            uint8_t cc = 0;
            if (cond < 2 || !fp_raw_flags_cc(cond, swapped, cc)) break;  // EQ and NE need the parity flag as well
            if (ordered && swapped != fp_raw_swapped_) break;
            ordered = needs_flags = true;
            fp_raw_swapped_ = swapped;
        } else if (x.op == IROp::IMM || x.op == IROp::MOV || x.op == IROp::LOAD_REG || x.op == IROp::STORE_REG ||
                   (x.op == IROp::ZEXT && x.zext_bits() == 32)) {
            continue;
        } else {
            break;
        }
        end = i;
    }
    if (!end) return false;
    if (!ordered) fp_raw_swapped_ = false;
    fp_select_live_ = !nzcv_dead_after(insts, end);
    fp_select_flags_ = needs_flags || fp_select_live_;
    fp_select_compare_ = cur_op_index_;
    fp_select_end_ = end;
    return true;
}

// The compare that opens the window plan_fp_select has just found.
void FrostJIT::open_fp_select(const IRInst& compare) {
    clobber_flags(false, /*preserve_gprs=*/true);
    if (!fp_select_flags_) return;
    const FpCmpParams cp = compare.fp_cmp_params();
    const bool dbl = cp.ftype == 1;
    const int a = fp_resolve_operand(compare.src1, 0, dbl);
    int b = 1;
    if (cp.with_zero) { emit_byte(0x0F); emit_byte(0x57); emit_byte(0xC9); }  // xorps xmm1, xmm1
    else b = fp_resolve_operand(compare.src2, 1, dbl);
    emit_fp_ucomis(dbl, fp_raw_swapped_ ? b : a, fp_raw_swapped_ ? a : b);
    flags_in_host_ = true;
    flags_match_pstate_ = false;
}

bool FrostJIT::emit_fp_select(const IRInst& select) {
    if (!fp_select_open()) return false;
    const IRInst& compare = (*cur_insts_)[fp_select_compare_];
    const FpCmpParams cp = compare.fp_cmp_params();
    const bool dbl = cp.ftype == 1;
    const int a = fp_resolve_operand(compare.src1, 1, dbl);
    int b = 0;
    if (cp.with_zero) emit_vex3(1, false, 0, 0, 0, 0, true, 0x57);           // vxorps xmm0,xmm0,xmm0
    else b = fp_resolve_operand(compare.src2, 2, dbl);
    emit_vex3(1, false, a, dbl ? 3 : 2, 0, b, true, 0xC2);                   // vcmpss/sd xmm0, a, b
    emit_byte(kPredicate[select.fp_csel_params().cond]);
    const int yes = fp_resolve_operand(select.src1, 1, dbl), no = fp_resolve_operand(select.src2, 2, dbl);
    // The mask has a's bits above the value, and a clear mask bit keeps `no`'s.
    const uint32_t zero = fp_runs_[cur_op_index_].zero_above;
    auto zero_above = [&](unsigned v) { return (zero >> (v & 31) & 1) != 0; };
    const bool in_place = zero_above(select.src2) && (zero_above(select.src1) || zero_above(compare.src1));
    emit_vex3(3, false, no, 1, in_place ? vec_xmm(select.dest) : 1, yes, true, dbl ? 0x4B : 0x4A);  // vblendvps/pd
    emit_byte(0x00);                                                         // the mask is XMM0
    if (in_place) {
        vec_cache_mark_dirty(select.dest);
    } else {
        fp_store_operand(1, select.dest, dbl);
        fp_zero_hi(select.dest);
    }
    return true;
}

// NZCV into memory from raw ucomis flags, which it keeps. A jump for each outcome but `greater`: they are usually predictable, and the
// store then waits for nothing. Uses RDX.
void FrostJIT::emit_fp_raw_flags_store(bool swapped) {
    // Swapped, ucomis b, a: CF is `greater` and no flag at all is `less`.
    const uint32_t none = swapped ? 0x80000000 : 0x20000000, carry = swapped ? 0x20000000 : 0x80000000;
    emit_mov_imm32_zext(RDX, host_from_arm_nzcv(none));
    const size_t to_unordered = emit_jcc_rel32_placeholder(0xA);  // JP
    const size_t to_carry = emit_jcc_rel32_placeholder(0x2);      // JB
    const size_t none_done = emit_jcc_rel32_placeholder(0x5);     // JNE
    emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x60000000));     // equal: Z, C
    const size_t equal_done = emit_jmp_rel32_placeholder();
    patch_jcc_rel32(to_unordered, static_cast<int32_t>(code_buf_used_ - (to_unordered + 6)));
    emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x30000000));     // unordered: C, V
    const size_t unordered_done = emit_jmp_rel32_placeholder();
    patch_jcc_rel32(to_carry, static_cast<int32_t>(code_buf_used_ - (to_carry + 6)));
    emit_mov_imm32_zext(RDX, host_from_arm_nzcv(carry));
    patch_jcc_rel32(none_done, static_cast<int32_t>(code_buf_used_ - (none_done + 6)));
    patch_jmp_rel32(equal_done, static_cast<int32_t>(code_buf_used_ - (equal_done + 5)));
    patch_jmp_rel32(unordered_done, static_cast<int32_t>(code_buf_used_ - (unordered_done + 5)));
    emit_store32(CPU_REG, NZCV_OFF, RDX);
}

// Behind the last select, or earlier for an emitter that is about to change the flags register.
void FrostJIT::close_fp_select() {
    const bool early = cur_op_index_ <= fp_select_end_;
    if (early && !flags_in_host_) return;  // its selects work from the compare's operands alone, and NZCV is dead
    fp_select_end_ = 0;
    if (!flags_in_host_) return;
    if (early || fp_select_live_) {
        emit_push(RDX);
        emit_fp_raw_flags_store(fp_raw_swapped_);
        emit_pop(RDX);
    }
    flags_in_host_ = flags_from_sub_ = false;
}
} // namespace arm64emu
