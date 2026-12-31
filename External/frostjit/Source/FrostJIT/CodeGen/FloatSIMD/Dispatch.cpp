// Dispatch.cpp — FrostJIT FP/SIMD IR-op codegen dispatcher.
//
// split out of FrostJIT.cpp. This file held the
// FP_* and SIMD_* case bodies of the IR-op switch, extracted into a
// separate method (compile_ir_inst_fp_) for readability. The main switch
// in FrostJIT.cpp dispatches to this method for FP/SIMD ops.
//
// split further into two sub-files:
//   - FloatArithmetic.cpp (compile_ir_fparith): FMOV_*, FP_BINOP,
//     FP_UNOP, FP_CMP, FP_MOVI, FP_F2I, FP_I2F, FP_F2I_FIXED,
//     FP_I2F_FIXED, FCVT_S2D, FCVT_D2S
//   - SIMD.cpp    (compile_ir_simd):    SIMD_LOGICAL,
//     SIMD_ARITH, SIMD_CMP, SIMD_DUP, SIMD_LDST, SIMD_SHL/USHR/SSHR
//
// This file now holds only the residual cases (FRINT, FMADD family) plus
// the dispatcher logic that calls the two sub-dispatchers before the
// residual switch.
//
// No behavior change — pure file split. The method is a member of
// FrostJIT (declared in Source/FrostJIT/Compiler/FrostJIT.hpp) so it has full access
// to the JIT's emit_*, alloc_*, flush_*, etc. helpers.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
namespace arm64emu {
// Unsigned 64-bit integer to XMM0. Both arms use the same reserved registers.
// Unsigned x >= 2^63 halves with a sticky low bit, converts, and doubles:
// y = (x >> 1) | (x & 1) keeps every rounding mode exact in one rounding
// (the GCC/LLVM lowering). cvt(x - 2^63) + 2^63 rounds twice (1-ULP errors).
void FrostJIT::emit_u64_to_fp_xmm0(bool is_double, int value, int low) {
    const uint8_t prefix = is_double ? 0xF2 : 0xF3;
    auto cvt64 = [&] {
        emit_byte(prefix); emit_byte(rex(true, false, false, value >= 8));
        emit_byte(0x0F); emit_byte(0x2A); emit_byte(modrm(3, 0, value & 7));
    };
    emit_test_reg(value, value);
    const size_t jns_small = emit_jcc_rel32_placeholder(0x9);  // JNS: x < 2^63
    emit_mov_reg(low, value);
    emit_alu_imm(low, 4, 1);       // AND
    emit_shift_imm8(value, 5, 1);  // SHR
    emit_or_reg(value, low);
    cvt64();
    emit_byte(prefix); emit_byte(0x0F); emit_byte(0x58); emit_byte(0xC0);  // adds* xmm0, xmm0
    const size_t jmp_done = emit_jmp_rel32_placeholder();
    patch_jcc_rel32(jns_small, static_cast<int32_t>(code_buf_used_ - (jns_small + 6)));
    cvt64();
    patch_jmp_rel32(jmp_done, static_cast<int32_t>(code_buf_used_ - (jmp_done + 5)));
}
// FP_F2I when the conversion's own answer may be wrong: the integral XMM0 is a NaN, out of range, or the smallest integer itself.
// RAX gets what Arm gives: 0 for a NaN, else the nearest integer of the type. Clobbers RCX and XMM1, as the op does.
void FrostJIT::emit_f2i_saturated(const FpF2IParams& fp) {
    const bool is_double = fp.ftype == 1;
    auto compare_with = [&](int xmm) {  // ucomis{s,d} xmm0, xmm
        if (is_double) emit_byte(0x66);
        emit_byte(0x0F); emit_byte(0x2E); emit_byte(modrm(3, 0, xmm));
    };
    auto constant = [&](uint64_t for_double, uint64_t for_single) {  // into XMM1
        emit_mov_imm64(RCX, is_double ? for_double : for_single);
        emit_vmovq_gpr_to_xmm(1, RCX);
    };
    std::vector<size_t> done;
    size_t zero;
    if (!fp.is_unsigned) {
        compare_with(0);
        zero = emit_jcc_rel32_placeholder(0xA);  // JP: NaN
        // The largest integer, or one more for a negative value, which wraps to the smallest.
        emit_byte(0x66); if (is_double) emit_byte(0x48);
        emit_byte(0x0F); emit_byte(0x7E); emit_byte(0xC0);  // mov{d,q} eax/rax, xmm0
        emit_shift_imm8(RAX, 5, is_double ? 63 : 31);
        if (fp.sf) {
            emit_mov_imm64(RCX, INT64_MAX);
            emit_add_reg(RAX, RCX);
        } else {
            emit_byte(0x05); emit_u32(INT32_MAX);  // add eax, INT32_MAX
        }
    } else {
        emit_byte(0x66); emit_byte(0x0F); emit_byte(0xEF); emit_byte(0xC9);  // pxor xmm1, xmm1
        compare_with(1);
        zero = emit_jcc_rel32_placeholder(0x6);  // JBE: negative, or NaN
        if (fp.sf) {  // from 2^63 up
            constant(0x43F0000000000000ULL, 0x5F800000ULL);  // 2^64
            compare_with(1);
            const size_t too_big = emit_jcc_rel32_placeholder(0x3);  // JAE
            constant(0x43E0000000000000ULL, 0x5F000000ULL);  // 2^63
            emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x0F); emit_byte(0x5C); emit_byte(0xC1);                   // subs{s,d} xmm0, xmm1
            emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C); emit_byte(0xC0);  // cvtts{s,d}2si rax, xmm0
            emit_mov_imm64(RCX, 0x8000000000000000ULL);
            emit_add_reg(RAX, RCX);
            done.push_back(emit_jmp_rel32_placeholder());
            patch_jcc_rel32(too_big, static_cast<int32_t>(code_buf_used_ - (too_big + 6)));
        }
        emit_mov_imm64(RAX, fp.sf ? UINT64_MAX : UINT32_MAX);
    }
    done.push_back(emit_jmp_rel32_placeholder());
    patch_jcc_rel32(zero, static_cast<int32_t>(code_buf_used_ - (zero + 6)));
    emit_byte(0x31); emit_byte(0xC0);  // xor eax, eax
    for (size_t jump : done) patch_jmp_rel32(jump, static_cast<int32_t>(code_buf_used_ - (jump + 5)));
}
// The block goes on with RAX as after the conversion. RCX, XMM1 and XMM2 hold nothing there either: the op had cleared them.
void FrostJIT::flush_deferred_f2i() {
    for (const DeferredF2I& one : deferred_f2i_) {
        patch_jcc_rel32(one.branch, static_cast<int32_t>(code_buf_used_ - (one.branch + 6)));
        emit_f2i_saturated(one.params);
        const size_t back = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(back, static_cast<int32_t>(static_cast<int64_t>(one.resume) - static_cast<int64_t>(back + 5)));
    }
    deferred_f2i_.clear();
}
// Round by truncating first, then adjust only when the fractional magnitude
// is >= 0.5. Adding 0.5 to the input would mis-round values just below a tie
// and large already-integral values. Scratch XMM0-2 stay below pinned XMM3-15.
void FrostJIT::emit_fp_round_away(bool is_double) {
    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
    emit_byte(is_double ? 0x0B : 0x0A); emit_byte(0xC8); emit_byte(3); // trunc X1,X0
    emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x7E); emit_byte(0xC0); // RAX=original bits
    emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x0F); emit_byte(0x5C); emit_byte(0xC1);
    emit_mov_imm64(RCX, is_double ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL);
    emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xD1);
    emit_byte(0x0F); emit_byte(0x54); emit_byte(0xC2); // abs fractional part
    emit_mov_imm64(RCX, is_double ? 0x3FE0000000000000ULL : 0x3F000000ULL);
    emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xD1);
    if (is_double) emit_byte(0x66);
    emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC2);
    size_t keep = emit_jcc_rel32_placeholder(0x2); // below or unordered (NaN/inf)
    emit_mov_imm64(RCX, is_double ? 0x8000000000000000ULL : 0x80000000ULL);
    emit_and_reg(RAX, RCX);
    emit_mov_imm64(RCX, is_double ? 0x3FF0000000000000ULL : 0x3F800000ULL);
    emit_or_reg(RAX, RCX); // signed 1.0
    emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC0);
    emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x0F); emit_byte(0x58); emit_byte(0xC8);
    patch_jcc_rel32(keep, static_cast<int32_t>(code_buf_used_ - (keep + 6)));
    emit_byte(0x0F); emit_byte(0x28); emit_byte(0xC1); // XMM0=rounded XMM1
}
// x86 MIN/MAX return the bits of a subnormal operand even when MXCSR.DAZ compares it as zero; Arm returns the flushed
// operand. Under guest FPCR.FZ, multiply every lane by 1.0, which flushes a subnormal and is exact for the rest.
void FrostJIT::emit_fp_minmax_flush(bool is_double) {
    emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, FPCR_OFF); // test dword [FPCR], imm32
    emit_u32(1u << 24);
    const size_t keep = emit_jcc_rel32_placeholder(4);      // JZ
    sse2_op(0x76, 2, 2);                                    // pcmpeqd xmm2, xmm2
    sse2_imm(is_double ? 0x73 : 0x72, 2, 6, is_double ? 54 : 25);  // psllq / pslld
    sse2_imm(is_double ? 0x73 : 0x72, 2, 2, 2);             // psrlq / psrld: 1.0 in every lane
    if (is_double) sse2_op(0x59, 0, 2);                     // mulpd xmm0, xmm2
    else sse_fp(0x59, 0, 2);                                // mulps xmm0, xmm2
    patch_jcc_rel32(keep, static_cast<int32_t>(code_buf_used_ - (keep + 6)));
}
// ── FrostJIT::compile_ir_inst_fp_ ──────────────────────────────────────
// Handles all FP_* and SIMD_* IR ops. Returns true if the op was
// handled (caller returns the bool as the "ends_block" flag), false if
// not (caller falls through to the default: case, which calls
// emit_call_interp).
//
// Dispatch flow:
//   1. compile_ir_fparith() handles scalar FP arithmetic/conversion/move.
//   2. compile_ir_simd() handles SIMD/NEON ops.
//   3. The residual switch below handles FRINT and the FMADD family
//      (FMADD/FMSUB/FNMADD/FNMSUB).
//   4. default: clears fp_handled_ so the caller (compile_ir_inst) falls
//      through to the integer switch.
bool FrostJIT::compile_ir_inst_fp_(const IRInst& inst) {
    // Set fp_handled_ = true optimistically; the default: case clears
    // it. The caller (compile_ir_inst) checks fp_handled_ after the
    // call to decide whether to fall through to the integer switch.
    fp_handled_ = true;
    // FP arithmetic/conversion/move ops and
    // SIMD/NEON ops are dispatched to compile_ir_fparith() and
    // compile_ir_simd() (defined in FloatArithmetic.cpp and
    // SIMD.cpp) before the residual switch below. Both
    // helpers return true if the op was handled (in which case it does
    // NOT end the block — FP ops never do — so we return false here).
    // The residual switch handles FRINT and the FMADD family.
    if (emit_fp_run_op(inst))     return false;
    if (compile_ir_fparith(inst)) return false;
    if (compile_ir_simd(inst))    return false;
    switch (inst.op) {
        // FRINT takes architectural FP register indices, not allocator vregs.
        case IROp::FRINT: {
            // roundsd/roundss are SSE4.1 instructions. Fall back to
            // CALL_INTERP on hosts without SSE4.1 to avoid SIGILL.
            if (!has_sse41()) {
                emit_call_interp(inst.arm_pc, false);
                return false;
            }
            check_fp_reg_index(inst.dest, "FRINT dest");
            check_fp_reg_index(inst.src1, "FRINT src1");
            clobber_flags(false, /*preserve_gprs=*/true);
            if (const auto scratch = scalar_fp_scratch(inst)) flush_invalidate_host_regs(scratch);
            const FpFrintParams fp = inst.fp_frint_params();
            const bool is_double = fp.bits == 64;
            const bool current_round = fp.mode == 4 || fp.mode == 5;
            const bool report_inexact = fp.mode == 5;
            size_t special_env = 0;
            if (current_round) {
                // The default guest environment can use the nearest-even
                // instruction directly. Rejoin after the result store for
                // other modes and flush-to-zero.
                emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, FPCR_OFF); // test dword [FPCR], imm32
                emit_u32((3u << 22) | (1u << 24));
                special_env = emit_jcc_rel32_placeholder(5); // JNZ
            }
            // The source: its cached register, or loaded into XMM0 (always, for the round-away sequence).
            const bool away = (fp.mode & 0x7) == 6;
            int s = 0;
            if (away) fp_load_operand(0, inst.src1, is_double);
            else s = fp_resolve_operand(inst.src1, 0, is_double);
            // When the source is not cached, retain its low lane in XMM1
            // so FRINTX can see whether rounding discarded any fraction.
            if (report_inexact && s == 0) movdqa(1, 0);
            // x86 rounding mode mapping (SSE4.1 roundsd/roundss imm8):
            //   0 = round-to-nearest (even)
            //   1 = round-down (-inf)
            //   2 = round-up (+inf)
            //   3 = round-toward-zero (truncate)
            //
            // ARM FRINT mode → x86 mode:
            //   0 (FRINTN) → 0 (nearest)
            //   1 (FRINTP) → 2 (+inf / ceil)
            //   2 (FRINTM) → 1 (-inf / floor)
            //   3 (FRINTZ) → 3 (truncate)
            //   4/5 (FRINTI/X) → 0 on the guarded nearest-even path.
            //   6 (FRINTA) → truncate + fractional tie adjustment.
            uint8_t x86_mode;
            switch (fp.mode & 0x7) {
                case 0: x86_mode = 0; break;  // N → nearest
                case 1: x86_mode = 2; break;  // P → +inf (ceil)
                case 2: x86_mode = 1; break;  // M → -inf (floor)
                case 3: x86_mode = 3; break;  // Z → truncate
                case 4: case 5: x86_mode = 8; break;  // N; do not update host precision status
                case 6: x86_mode = 0xFF; break; // A → round away (below)
                default: emit_call_interp(inst.arm_pc, false); return false;
            }
            if (x86_mode == 0xFF) {
                emit_fp_round_away(is_double);
            } else {
                // roundsd/roundss xmm0, s, imm8 (66 0F 3A 0B/0A): VEX.LIG for a cached source.
                if (s == 0) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
                    emit_byte(is_double ? 0x0B : 0x0A);
                    emit_byte(0xC0);  // xmm0, xmm0
                } else {
                    emit_vex3(3, false, s, 1, 0, s, true, is_double ? 0x0B : 0x0A);
                }
                emit_byte(x86_mode);
            }
            // The cold step handles NaN payloads, default NaNs, and IOC.
            // FRINTX also uses the comparison to accumulate guest IXC.
            size_t special;
            if (report_inexact) {
                emit_fp_ucomis(is_double, 0, s == 0 ? 1 : s);
                special = emit_jcc_rel32_placeholder(0xA);  // JP, unordered
                const size_t unchanged = emit_jcc_rel32_placeholder(4); // JE
                emit_byte(0x83); emit_modrm_disp(1, CPU_REG, FPSR_OFF); emit_byte(16); // or dword [FPSR], IXC
                patch_jcc_rel32(unchanged, static_cast<int32_t>(code_buf_used_ - (unchanged + 6)));
            } else {
                special = emit_fp_nan_check(is_double);
            }
            // Store result (fp_store_operand: pinned dest → reg-reg + dirty, else
            // memory) and zero v_hi.
            fp_store_operand(0, inst.dest, is_double);
            fp_zero_hi(inst.dest);
            if (current_round) emit_fp_cold_tail(inst, {special_env, special});
            else emit_fp_cold_tail(inst, {special});
            return false;
        }
        // ── FMADD / FMSUB / FNMADD / FNMSUB: FP fused multiply-add family
        //
        // ARM FMA semantics (per ARM ARM):
        //   FMADD:  Vd = Va + Vn*Vm       = c + a*b
        //   FMSUB:  Vd = Va - Vn*Vm       = c - a*b
        //   FNMADD: Vd = -Va - Vn*Vm      = -c - a*b  (= -(a*b + c))
        //   FNMSUB: Vd = -Va + Vn*Vm      = a*b - c
        //
        // ── FMA3 path (when host CPU supports FMA3 + AVX) ───────────
        //
        // The 231 form takes Va in the destination, either XMM0 or
        // the accumulator pin when the upper bits are already clear.
        //
        // VEX 3-byte encoding (FMA3 uses 0F38 escape map):
        //   C4 [R~ X~ B~ mmmmm] [W vvvv~ L pp] [opcode] [modrm]
        //   W selects sd (1) or ss (0); vvvv = Vn's XMM; L=0; pp=01.
        //
        // Opcodes (per Intel SDM Vol 2A, FMA3 231 forms):
        //   vfmadd231ss/sd:  0xB9    vfmsub231ss/sd:  0xBB
        //   vfnmadd231ss/sd: 0xBD    vfnmsub231ss/sd: 0xBF
        //
        // Hosts without FMA3 step the interpreter: separate multiply and
        // add would round twice.
        //
        // The clobber list (RAX, RCX, RDX) matches the existing FP
        // codegen convention — FP ops only touch XMM0/XMM1/XMM2 plus
        // those three GPRs (RAX for the zero store at the end).
        case IROp::FMADD:
        case IROp::FMSUB:
        case IROp::FNMADD:
        case IROp::FNMSUB: {
            // Without FMA3 there is no single-rounding host operation.
            if (!has_fma3()) {
                emit_call_interp(inst.arm_pc, false);
                return false;
            }
            // The arithmetic and NaN test use XMMs. The cold interpreter
            // step saves live GPRs and restores them before rejoining.
            clobber_flags(false, /*preserve_gprs=*/true);
            // Width encoding: 64 = double (D), 32 = single (S); the
            // translator emits `ftype ? 64 : 32` for FMADD/FRINT.
            const FpFusedParams fp = inst.fp_fused_params();
            const bool is_double = (fp.bits == 64);
            uint8_t opcode;
            switch (inst.op) {
                case IROp::FMADD:  opcode = 0xB9; break;  // vfmadd231   (acc + prod)
                case IROp::FMSUB:  opcode = 0xBD; break;  // vfnmadd231  (acc - prod)
                case IROp::FNMADD: opcode = 0xBF; break;  // vfnmsub231  (-acc - prod)
                default:           opcode = 0xBB; break;  // vfmsub231   (prod - acc)
            }
            // Preserve Va in XMM0, either as the tentative result or
            // as the recovery copy for an in-place accumulator.
            const int xs1 = fp_resolve_operand(inst.src1, 1, is_double);
            // FMLA/FMLS by element read Vm's element into scratch XMM2.
            int xs2 = 2;
            if (fp.lane > 0) fp_load_lane(2, inst.src2, fp.lane, is_double);
            else xs2 = fp_resolve_operand(inst.src2, 2, is_double);
            fp_load_operand(0, fp.acc, is_double);
            // No conditional skips in the demand allocator. The write that
            // reaches here (or the loop's entry check) left the upper lanes
            // zero, and 231 leaves them intact. All sources (including
            // aliases) are read before Vd.
            if (const int xd = accumulator_xmm(inst); xd >= 0) {
                emit_vex3(2, is_double, xs1, 1, xd, xs2, true, opcode);
                finish_accumulator(inst, xd, is_double);
                return false;
            }
            // VEX.128.66.0F38.W[is_double]: vfm*231ss/sd xmm0, xmmS1, xmmS2
            // (FMA3 uses pp=01 for BOTH ss and sd — the W bit selects width).
            emit_vex3(2, is_double, xs1, 1, 0, xs2, true, opcode);
            // Arm NaN priority, +qNaN for invalid operations and FPCR.DN.
            const size_t special = emit_fp_nan_check(is_double);
            fp_store_operand(0, inst.dest, is_double);
            fp_zero_hi(inst.dest);
            emit_fp_cold_tail(inst, {special});
            return false;
        }
        default:
            // Not an FP/SIMD op — clear fp_handled_ so the caller falls
            // through to the integer switch.
            fp_handled_ = false;
            return false;
    }
}
} // namespace arm64emu
