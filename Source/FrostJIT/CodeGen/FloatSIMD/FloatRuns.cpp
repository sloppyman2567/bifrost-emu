// FloatRuns.cpp — float arithmetic with one NaN test for several operations: scalars, and whole vectors in runs of their own.
//
// Arm and x86 give the same result except where it is a NaN (its sign and which operand's payload it takes). A NaN goes on into every
// result computed from it, so a run of operations needs a test only of the results that nothing in the run used: `(a*b + c*d) - e` is
// one test, and one ucomis covers two results. When a test finds a NaN the whole run is done again from the values before it, by the
// interpreter or, for vectors, by the operations' own emitters. A register whose old value the run read and then overwrote is kept in
// XMM1 or XMM2 for that.
//
// plan_fp_runs chooses the runs once the vector cache has its layout; emit_fp_run_op compiles one operation of a run in place, in its
// destination's own register. Only blocks with the demand allocator have runs, so every operand is in an XMM.
//
// Guest loads and stores may stand between the operations of a run. The hot path does nothing for them, but a fault shows the
// registers: the access's fault exit first repeats the operations before it (DeferredGuard::run), test or no test.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/StateRecord.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>
namespace arm64emu {
namespace {
bool is_fused(IROp op) {
    return op == IROp::FMADD || op == IROp::FMSUB || op == IROp::FNMADD || op == IROp::FNMSUB;
}
enum BinopCode : uint8_t { kMul = 0, kDiv = 1, kAdd = 2, kSub = 3, kNegMul = 8, kAbsDiff = 0xD };
enum UnopCode : uint8_t { kAbs = 1, kNeg = 2, kSqrt = 3 };

struct RunOp {
    bool member = false, is_double = false;
    bool computes = false;      // can turn numbers into a NaN; a move, FNEG or FABS only passes one on
    uint32_t reads = 0, writes = 0;
    bool packed = false;        // on whole Q registers; a move of one has no width of its own
    uint32_t passes = 0;        // of the reads: a NaN there is certain to be in the result, for a packed operation in the same lane
};
RunOp run_op(const IRInst& inst) {
    RunOp op;
    auto bit = [](unsigned v) { return uint32_t(1) << (v & 31); };
    if (is_fused(inst.op)) {
        const FpFusedParams p = inst.fp_fused_params();
        if (p.lane > 0) return op;
        op = {true, p.bits == 64, true, bit(inst.src1) | bit(inst.src2) | bit(p.acc), bit(inst.dest)};
    } else if (inst.op == IROp::FP_BINOP) {
        const FpBinopParams p = inst.fp_binop_params();
        if (p.lane > 0 || (p.opcode > kSub && p.opcode != kNegMul && p.opcode != kAbsDiff)) return op;
        op = {true, p.ftype == 1, true, bit(inst.src1) | bit(inst.src2), bit(inst.dest)};
    } else if (inst.op == IROp::FP_UNOP) {
        const FpUnopParams p = inst.fp_unop_params();
        if (p.opcode < kAbs || p.opcode > kSqrt) return op;
        op = {true, p.ftype == 1, p.opcode == kSqrt, bit(inst.src1), bit(inst.dest)};
    } else if (inst.op == IROp::FP_MOV) {
        op = {true, inst.fp_mov_params().ftype == 1, false, bit(inst.src1), bit(inst.dest)};
    } else if (inst.op == IROp::SIMD_FP_FMA || inst.op == IROp::SIMD_FP_ARITH) {
        const bool fma = inst.op == IROp::SIMD_FP_FMA;
        const SimdFpArithParams p = fma ? inst.fp_fma_params() : inst.fp_arith_params();
        if (!p.q || (p.esize != 4 && p.esize != 8) || (!fma && p.subop > 3)) return op;
        const uint32_t whole = bit(inst.src1) | (fma ? bit(inst.dest) : 0);
        op = {true, p.esize == 8, true, whole | bit(inst.src2), bit(inst.dest), true};
        op.passes = p.lane < 0 ? op.reads : whole;  // a NaN beside the lane that is broadcast is lost
        return op;
    } else if (inst.op == IROp::SIMD_LOGICAL && inst.src1 == inst.src2) {
        const SimdLogicParams p = inst.logical_params();
        if (p.q && p.subop == 1) op = {true, false, false, bit(inst.src1), bit(inst.dest), true};
    }
    op.passes = op.reads;
    return op;
}
// Is the value `insts[at]` reads as src1 known to be below 2^32?
bool source_fits_32(const std::vector<IRInst>& insts, size_t at) {
    const uint16_t v = insts[at].src1;
    for (size_t k = at; k-- > 0 && at - k <= 8;) {
        const IRInst& x = insts[k];
        if (x.dest_operand() != Operand::Value || x.dest != v) continue;
        if (x.op == IROp::LOAD_MEM) return x.load_mem_params().width <= 4;
        return x.op == IROp::ZEXT && x.zext_bits() <= 32;
    }
    return false;
}
} // namespace

bool FrostJIT::fp_run_eligible(const IRInst& inst) {
    const RunOp op = run_op(inst);
    return op.member && !op.packed;
}

// What a scalar write leaves in the bits above its value: they are zero from 4 (single) or 8 bytes on. 0: not a scalar write.
int FrostJIT::scalar_write_bytes(const std::vector<IRInst>& insts, size_t at) {
    const IRInst& x = insts[at];
    if (!has_trait(x.op, kScalarFp) || x.dest_operand() != Operand::Vec) return 0;
    auto width = [](bool is_double) { return is_double ? 8 : 4; };
    if (is_fused(x.op)) return width(x.fp_fused_params().bits == 64);
    switch (x.op) {
        case IROp::FP_BINOP: return width(x.fp_binop_params().ftype == 1);
        case IROp::FP_UNOP:  return width(x.fp_unop_params().ftype == 1);
        case IROp::FP_MOV:   return width(x.fp_mov_params().ftype == 1);
        case IROp::FP_CSEL:  return width(x.fp_csel_params().ftype == 1);
        case IROp::FP_I2F:   return width(x.fp_i2f_params().ftype == 1);
        case IROp::FRINT:    return width(x.fp_frint_params().bits == 64);
        case IROp::FCVT_D2S: return 4;
        case IROp::FP_MOVI:  return width(x.fp_movi_params().bits >> 32);
        case IROp::FMOV_G2F: return width(!source_fits_32(insts, at));
        default:             return 8;
    }
}

void FrostJIT::plan_fp_runs(const std::vector<IRInst>& insts) {
    fp_runs_.assign(insts.size(), {});
    if (!vec_allocator_active_) return;
    constexpr unsigned kMaxOps = StateRecord::kMaxRun;  // a NaN repeats this many
    constexpr int kSaves = 2;          // XMM1 and XMM2
    // The registers whose bits above a single or double are zero before each operation.
    uint32_t zero_s = loop_acc_s_, zero_d = loop_acc_d_ | loop_acc_s_;
    for (size_t i = 0; i < insts.size(); ++i) {
        const bool dbl = insts[i].op == IROp::FP_CSEL ? insts[i].fp_csel_params().ftype == 1 : run_op(insts[i]).is_double;
        fp_runs_[i].zero_above = dbl ? zero_d : zero_s;
        const InstructionEffects& e = effects_by_op_[i];
        const int bytes = e.reads == UINT32_MAX ? 0 : scalar_write_bytes(insts, i);
        zero_s = bytes == 4 ? zero_s | e.writes : zero_s & ~e.writes;
        zero_d = bytes ? zero_d | e.writes : zero_d & ~e.writes;
    }
    for (size_t first = 0; first < insts.size(); ++first) {
        const RunOp start = run_op(insts[first]);
        if (!start.member || (start.packed && !start.computes)) continue;
        uint32_t old_reads = 0, written = 0;  // read before the run wrote it; written by the run
        uint32_t untested = 0;                // results that can be a NaN and that nothing in the run has used
        int saves = 0;
        size_t members[kMaxOps];
        unsigned ops = 0, kept = 0;
        uint32_t last_untested = 0;
        for (size_t k = first; k < insts.size() && ops < kMaxOps; ++k) {
            const RunOp op = run_op(insts[k]);
            if (!op.member) {
                if (stays_in_fp_run(insts[k], old_reads | written, written)) continue;
                break;
            }
            if (op.packed != start.packed) break;
            if (op.is_double != start.is_double && (op.computes || !op.packed)) break;
            const uint32_t left = untested & ~op.passes;
            if (left & op.writes) break;      // the run would lose a result that was not tested
            old_reads |= op.reads & ~written;
            const bool saved = (old_reads & op.writes & ~written) != 0;
            if (saved && saves == kSaves) break;
            const bool can_be_nan = op.computes || (untested & op.reads);
            untested = left | (can_be_nan ? op.writes : 0);
            if (saved) fp_runs_[k].save = static_cast<uint8_t>(++saves);
            written |= op.writes;
            fp_runs_[k].member = true;
            members[ops++] = k;
            if (__builtin_popcount(untested) <= 2) { kept = ops; last_untested = untested; }
        }
        // More than two results to test at the end: the run stops where there were two.
        for (unsigned m = kept; m < ops; ++m) {
            fp_runs_[members[m]].member = false;
            fp_runs_[members[m]].save = 0;
        }
        // One packed operation alone keeps its own emitter, which corrects a new NaN in place.
        const auto computing = [&](size_t k) { return run_op(insts[k]).computes; };
        if (start.packed && insts[first].op == IROp::SIMD_FP_ARITH && std::count_if(members, members + kept, computing) == 1) {
            for (unsigned m = 0; m < kept; ++m) fp_runs_[members[m]].member = false, fp_runs_[members[m]].save = 0;
            continue;
        }
        const size_t last = members[kept - 1];
        fp_runs_[first].first = true;
        fp_runs_[first].repeats = last_untested != 0;
        fp_runs_[last].last = true;
        fp_runs_[last].untested = last_untested;
        fp_runs_[last].is_double = start.is_double;
        if (!last_untested)                   // nothing to repeat
            for (unsigned m = 0; m < kept; ++m) fp_runs_[members[m]].save = 0;
        first = last;
    }
}

// May `inst` stand between two operations of a run that has `used` and `written` these registers? Not if it leaves the block, calls a
// helper, or sees NZCV or a result of the run. An access must be one that compile_guarded_mem takes, whose fault exit repeats the run.
bool FrostJIT::stays_in_fp_run(const IRInst& inst, uint32_t used, uint32_t written) const {
    const auto among = [](uint32_t set, unsigned v) { return (set >> (v & 31) & 1) != 0; };
    switch (inst.op) {
        case IROp::LOAD_REG: case IROp::STORE_REG: return true;
        case IROp::CRC32: return false;                               // calls out without SSE4.2
        case IROp::LOAD_MEM: case IROp::STORE_MEM: return guards_scalar_access(inst);
        case IROp::SIMD_LD16: return guards_vector_access(inst) && !among(used, inst.dest);
        case IROp::SIMD_ST16: return guards_vector_access(inst) && !among(written, inst.src2);
        case IROp::FMOV_G2F: return !among(used, inst.dest);          // a repeat needs what was there; a new input it finds
        case IROp::FMOV_F2G: return !among(written, inst.src1);
        default: return has_trait(inst.op, kPure);
    }
}

FrostJIT::FpRunPart FrostJIT::open_fp_run() const {
    if (fp_run_last_ == SIZE_MAX) return {};
    return {fp_run_first_, fp_run_last_, {fp_run_saved_[0], fp_run_saved_[1]}};
}

bool FrostJIT::emit_fp_run_op(const IRInst& inst) {
    if (!defer_guards_ || !vec_allocator_active_ || !vec_cache_active_ || cur_op_index_ >= fp_runs_.size() ||
        !fp_runs_[cur_op_index_].member) return false;
    const FpRunOp& plan = fp_runs_[cur_op_index_];
    const bool dbl = run_op(inst).is_double;
    if (plan.first) {
        fp_run_first_ = cur_op_index_;
        fp_run_saved_[0] = fp_run_saved_[1] = -1;
        fp_run_last_ = plan.repeats ? cur_op_index_ : SIZE_MAX;
    } else if (fp_run_last_ != SIZE_MAX) {
        fp_run_last_ = cur_op_index_;
    }
    GprScope regs(*this);
    const int xd = vec_xmm(inst.dest);
    auto copy = [&](int to, int from) {  // vmovaps, which the CPU does by renaming
        if (to != from) emit_vex3(1, false, 0, 0, to, from, true, 0x28);
    };
    auto zero_above = [&](unsigned v) { return (plan.zero_above >> (v & 31) & 1) != 0; };
    auto sign_mask = [&](bool clear) {   // XMM0 = the sign bit, or every bit below it, and zeros above the value
        const int bits = regs.scratch();
        const uint64_t sign = dbl ? 0x8000000000000000ULL : 0x80000000ULL;
        emit_mov_const(bits, clear ? sign - 1 : sign);
        emit_vmovq_gpr_to_xmm(0, bits);
    };
    if (plan.save) {
        if (vec_valid_[inst.dest]) copy(plan.save, xd);
        else load_v16(plan.save, inst.dest);
        fp_run_saved_[plan.save - 1] = static_cast<int8_t>(inst.dest);
    }
    // A result takes the bits above it from an operand, so it can go straight to its register when they are zero there.
    bool in_place = true;
    auto to = [&] { return in_place ? xd : 0; };
    if (inst.op == IROp::SIMD_FP_FMA || inst.op == IROp::SIMD_FP_ARITH) {
        const bool fma = inst.op == IROp::SIMD_FP_FMA;
        const SimdFpArithParams p = fma ? inst.fp_fma_params() : inst.fp_arith_params();
        int x2 = vec_xmm(inst.src2);
        if (p.lane >= 0) {                   // XMM0 = the lane, everywhere
            emit_vex3(1, false, dbl ? x2 : 0, 1, 0, x2, true, dbl ? (p.lane ? 0x15 : 0x14) : 0x70);
            if (!dbl) emit_byte(static_cast<uint8_t>(p.lane * 0x55));
            x2 = 0;
        }
        static constexpr uint8_t kOpcodes[] = {0x58, 0x5C, 0x59, 0x5E};
        if (fma) emit_vex_fma(xd, vec_xmm(inst.src1), x2, dbl, p.subop == 1);
        else emit_vex_fp_binop(xd, vec_xmm(inst.src1), x2, kOpcodes[p.subop], dbl);
    } else if (inst.op == IROp::SIMD_LOGICAL) {
        copy(xd, vec_xmm(inst.src1));
    } else if (is_fused(inst.op)) {
        const unsigned acc = inst.fp_fused_params().acc;
        const int xa = vec_xmm(acc), x1 = vec_xmm(inst.src1), x2 = vec_xmm(inst.src2);
        const uint8_t opcode = inst.op == IROp::FMADD ? 0xB9 : inst.op == IROp::FMSUB ? 0xBD : inst.op == IROp::FNMADD ? 0xBF : 0xBB;
        in_place = zero_above(acc) && (xa == xd || (x1 != xd && x2 != xd));
        copy(to(), xa);
        emit_vex3(2, dbl, x1, 1, to(), x2, true, opcode);
    } else if (inst.op == IROp::FP_BINOP) {
        const uint8_t code = inst.fp_binop_params().opcode;
        unsigned a = inst.src1, b = inst.src2;
        if ((code == kMul || code == kAdd || code == kNegMul) && !zero_above(a) && zero_above(b)) std::swap(a, b);
        const bool changes_sign = code == kNegMul || code == kAbsDiff;
        in_place = zero_above(a);
        const uint8_t opcode = code == kDiv ? 0x5E : code == kAdd ? 0x58 : code == kSub || code == kAbsDiff ? 0x5C : 0x59;
        emit_fp_scalar(opcode, dbl, changes_sign ? xd : to(), vec_xmm(a), vec_xmm(b));
        if (changes_sign) {
            sign_mask(code == kAbsDiff);
            in_place |= code == kAbsDiff;    // the mask has the zeros
            emit_vex3(1, false, xd, 1, to(), 0, true, code == kAbsDiff ? 0x54 : 0x57);
        }
    } else if (inst.op == IROp::FP_UNOP) {
        const uint8_t code = inst.fp_unop_params().opcode;
        const int s = vec_xmm(inst.src1);
        in_place = zero_above(inst.src1) || code == kAbs;
        if (code == kSqrt) {
            emit_fp_scalar(0x51, dbl, to(), s, s);
        } else {
            sign_mask(code == kAbs);
            emit_vex3(1, false, s, 1, to(), 0, true, code == kAbs ? 0x54 : 0x57);
        }
    } else {
        in_place = zero_above(inst.src1);
        copy(to(), vec_xmm(inst.src1));
    }
    if (in_place) vec_cache_mark_dirty(inst.dest);
    else {
        fp_store_operand(0, inst.dest, dbl);
        fp_zero_hi(inst.dest);
    }
    if (plan.last && plan.untested) finish_fp_run(inst, plan.untested, plan.is_double);
    if (plan.last) fp_run_last_ = SIZE_MAX;
    return true;
}

// The test at the end of a run: of two results at once, or of one.
void FrostJIT::finish_fp_run(const IRInst& inst, uint32_t untested, bool is_double) {
    clobber_flags(false, /*preserve_gprs=*/true);
    const int first = __builtin_ctz(untested);
    const uint32_t others = untested & (untested - 1);
    const int second = others ? __builtin_ctz(others) : first;
    auto resident = [&](int v) { return vec_xmm(v) >= 0 && vec_valid_[v]; };
    size_t branch[2] = {0, 0};
    if (run_op(inst).packed) {
        auto test = [&](int a, int b) {
            if (!resident(a)) load_v16(0, a);
            const int xa = resident(a) ? vec_xmm(a) : 0, xb = resident(b) ? vec_xmm(b) : 0;
            emit_vex_fp_binop(0, xa, xb, 0xC2, is_double);  // vcmpunordps/pd xmm0, a, b
            emit_byte(3);
            emit_byte(0x66); emit_byte(0x0F); emit_byte(0x38); emit_byte(0x17); emit_byte(0xC0);  // ptest xmm0, xmm0
            return emit_jcc_rel32_placeholder(5);           // JNE
        };
        const bool together = resident(first) && resident(second);
        branch[0] = test(first, together ? second : first);
        if (!together && second != first) branch[1] = test(second, second);
    } else if (resident(first) && resident(second)) {
        emit_fp_ucomis(is_double, vec_xmm(first), vec_xmm(second));
        branch[0] = emit_jcc_rel32_placeholder(0xA);  // JP
    } else {
        // The allocator has moved one of them to memory since.
        auto test = [&](int v) {
            const int x = resident(v) ? vec_xmm(v) : 0;
            if (!x) {
                emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x0F); emit_byte(0x10);  // movsd/movss xmm0, [v]
                emit_modrm_disp(0, CPU_REG, vlo_off(v));
            }
            emit_fp_ucomis(is_double, x, x);
            return emit_jcc_rel32_placeholder(0xA);
        };
        branch[0] = test(first);
        if (second != first) branch[1] = test(second);
    }
    DeferredFpStep step{inst, branch[0], code_buf_used_, capture_guard_state()};
    step.extra = branch[1];
    step.run = open_fp_run();
    deferred_fp_steps_.push_back(std::move(step));
}

// The cold half of a packed run: its operations again from the values it began with, each with a test and a repair of its own. Game
// vectors often carry a NaN in a lane that nobody uses, which must not cost the interpreter. False: a value is not in its XMM any more.
bool FrostJIT::repeat_packed_run(const FpRunPart& run) {
    const auto& insts = *cur_insts_;
    if (!run_op(insts[run.first]).packed) return false;
    for (size_t k = run.first; k <= run.last; ++k) {
        if (!fp_runs_[k].member) continue;
        const RunOp op = run_op(insts[k]);
        for (uint32_t v = op.reads | op.writes; v; v &= v - 1)
            if (const int at = __builtin_ctz(v); vec_xmm(at) < VEC_XMM_START || !vec_valid_[at]) return false;
    }
    for (int s = 0; s < 2; ++s)
        if (run.saved[s] >= 0) emit_vex3(1, false, 0, 0, vec_xmm(run.saved[s]), 1 + s, true, 0x28);
    for (size_t k = run.first; k <= run.last; ++k) {
        if (!fp_runs_[k].member) continue;
        if (insts[k].op != IROp::SIMD_LOGICAL) compile_simd_floating_point_(insts[k]);
        else if (vec_xmm(insts[k].dest) != vec_xmm(insts[k].src1))
            emit_vex3(1, false, 0, 0, vec_xmm(insts[k].dest), vec_xmm(insts[k].src1), true, 0x28);
    }
    return true;
}

// The cold half otherwise, and at a fault: the interpreter does the run's operations again, from the values the run began with. It gets their instruction words,
// so nothing is fetched and nothing can fault. Returns the jump behind it, for the caller to patch.
size_t FrostJIT::emit_fp_run_replay(const FpRunPart& run) {
    StateRecord record;
    record.flags = StateRecord::Run;
    record.pc = (*cur_insts_)[run.first].arm_pc & StateRecord::kPcMask;
    for (size_t k = run.first; k <= run.last; ++k)
        if (fp_runs_[k].member) record.run[record.run_count++] = fetch_code((*cur_insts_)[k].arm_pc);
    for (int s = 0; s < 2; ++s) record.run_saved[s] = static_cast<uint8_t>(run.saved[s]);
    if (cold_stubs_ready_) {
        emit_stub(0xE8, fp_step_stub_);
        const size_t done = emit_jmp_rel32_placeholder();
        emit_vector_record(record);
        return done;
    }
    vec_cache_writeback_all_pinned(false);
    for (int s = 0; s < 2; ++s)
        if (run.saved[s] >= 0) store_v16(1 + s, run.saved[s]);
    const int saved[] = {RAX, RCX, RDX, RSI, RDI, R8, R9, R10, R11};
    for (int r : saved) emit_push(r);
    for (unsigned k = 0; k < record.run_count; ++k) {
        emit_cpu_address(RDI);
        emit_mov_imm32_zext(RSI, record.run[k]);
        emit_call_aligned(&jit_fp_word_step, 9);
    }
    reload_pinned_vectors();
    for (int i = 8; i >= 0; --i) emit_pop(saved[i]);
    return emit_jmp_rel32_placeholder();
}
} // namespace arm64emu
