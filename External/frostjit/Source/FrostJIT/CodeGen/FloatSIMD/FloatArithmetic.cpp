// FloatArithmetic.cpp — FrostJIT FP arithmetic / conversion IR-op
// codegen.
//
// split out of Dispatch.cpp. This file holds
// the FP arithmetic / conversion / move case bodies of the FP/SIMD IR-op
// switch, extracted into a separate method (compile_ir_fparith) for
// readability. The compile_ir_inst_fp_() dispatcher in Dispatch.cpp
// calls this method before its residual cases.
//
// No behavior change — pure file split. The method is a member of FrostJIT
// (declared in Source/FrostJIT/Compiler/FrostJIT.hpp) so it has full access to the JIT's
// emit_*, alloc_*, flush_*, etc. helpers.
//
// Return value (bool — see FrostJIT.hpp):
//   true  = op handled here (caller returns false; FP ops never end a block)
//   false = op not handled here (caller falls through to the next
//           dispatcher or the residual switch in compile_ir_inst_fp_())
//
// Cases handled:
//   FMOV_G2F / FMOV_F2G / FMOV_G2FHI / FMOV_FHI2G — GPR↔FP moves
//   FP_CSEL      — scalar FP conditional select (VBLENDVPS/VPD)
//   FP_BINOP     — scalar FP add/sub/mul/div/max/min/fnmul (SSE2)
//   FP_UNOP      — scalar FP mov/abs/neg/sqrt (SSE2)
//   FP_F2I       — FP→int conversion (FCVTZS/FCVTZU)
//   FP_I2F       — int→FP conversion (SCVTF/UCVTF)
//   FP_F2I_FIXED — fixed-point FP→int (FCVTZS/FCVTZU with scale)
//   FP_I2F_FIXED — fixed-point int→FP (SCVTF/UCVTF with scale)
//   FP_CMP       — FCMP/FCMPE (UCOMISD/UCOMISS)
//   FP_MOVI      — load decoded FP immediate
//   FCVT_S2D / FCVT_D2S — single↔double conversion
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
namespace arm64emu {
// The vector planner and emitter agree on the source register and fixed
// scratch. The allocator chooses any additional GPR after operand setup.
InstructionEffects FrostJIT::conversion_effects(const IRInst& inst, FpFixedParams& fp) {
    if (inst.op == IROp::FP_I2F) {
        const auto p = inst.fp_i2f_params();
        fp = {p.ftype, p.is_unsigned, p.sf, 0, false};
    } else {
        fp = inst.fp_i2f_fixed_params();  // also unscaled scalar SIMD forms
    }
    InstructionEffects effects;
    if (fp.fp_reg) effects.reads = 1u << (inst.src1 & 31);
    effects.writes = effects.recovery_reads = 1u << (inst.dest & 31);
    effects.xmm_clobbers = fp.fbits ? 3 : 1;  // XMM0 result, XMM1 scale
    effects.clobbers_flags = fp.is_unsigned && fp.sf;
    return effects;
}

// ── FrostJIT::compile_ir_fparith ──────────────────────────────────────
// Handles all scalar FP arithmetic / conversion / move IR ops. Returns
// true if the op was handled, false if not (caller falls through to the
// next dispatcher or residual switch). The case bodies below are verbatim
// from Dispatch.cpp () — no logic changes, just moved
// to a separate file/method. The original `return false;` (meaning
// "block does not end") becomes `return true;` here (meaning "handled,
// doesn't end a block").
bool FrostJIT::compile_ir_fparith(const IRInst& inst) {
    switch (inst.op) {
        // ── FMOV (general ↔ FP) — native codegen via emit_fmov_helper ───
        // These ops move data between cpu.regs[] and cpu.v[].lo/v[].hi
        // using direct memory access through CPU_REG (RBX).
        // No CALL_INTERP needed — pure memory moves through RAX.
        case IROp::FMOV_G2F:
            // The guarded load before it already loaded the XMM (fp_load_).
            if (fp_load_done_ != SIZE_MAX && fp_load_done_ + 1 == cur_op_index_) {
                fp_load_done_ = SIZE_MAX;
                return true;
            }
            emit_fmov_helper(/*dir=*/0, /*field=*/0, inst.dest, inst.src1, inst.dest);
            return true;
        case IROp::FMOV_F2G: {
            if (cur_op_index_ < zext32_fused_.size() && zext32_fused_[cur_op_index_]) {
                // MOVD and a 32-bit load both clear the upper GPR bits.
                // An adjacent write to a pin can take those bits directly.
                const int pin = pin_for_dest(inst.dest);
                const int result = pin >= 0 ? pin : alloc_reg();
                const int xmm = vec_xmm(inst.src1);
                if (xmm >= 0) {
                    emit_byte(0x66);
                    if (xmm >= 8 || result >= 8) emit_byte(rex(false, xmm >= 8, false, result >= 8));
                    emit_byte(0x0F); emit_byte(0x7E);
                    emit_byte(modrm(3, xmm & 7, result & 7));
                } else {
                    emit_load32(result, CPU_REG, vlo_off(inst.src1));
                }
                set_vreg_reg(inst.dest, result);
                return true;
            }
            // A scalar store just needs the bits already in this XMM. The
            // following STORE_MEM will materialize the original bridge if
            // it cannot use the guarded native path.
            if (defer_guards_ && vec_cache_active_ && cur_insts_ && cur_op_index_ + 1 < cur_insts_->size() &&
                inst.src1 < 32 && (!vec_allocator_active_ || vec_valid_[inst.src1]) &&
                inst.dest > 32 && inst.dest < 4096 && vreg_last_use_op_[inst.dest] == static_cast<int>(cur_op_index_ + 1)) {
                const IRInst& store = (*cur_insts_)[cur_op_index_ + 1];
                if (store.op == IROp::STORE_MEM && store.arm_pc == inst.arm_pc &&
                    store.src2 == inst.dest && store.src1 != inst.dest && vec_xmm(inst.src1) >= 0) {
                    const int width = store.store_mem_params().width;
                    if (width == 4 || width == 8) {
                        fp_store_src_ = inst.src1;
                        fp_store_temp_ = inst.dest;
                        return true;
                    }
                }
            }
            emit_fmov_helper(/*dir=*/1, /*field=*/0, inst.src1, inst.src1, inst.dest);
            return true;
        }
        case IROp::FMOV_G2FHI:  emit_fmov_helper(/*dir=*/0, /*field=*/1, inst.dest, inst.src1, inst.dest); return true;
        case IROp::FMOV_FHI2G:  emit_fmov_helper(/*dir=*/1, /*field=*/1, inst.src1, inst.src1, inst.dest); return true;
        // ── FP conditional select (FCSEL Sd/Dd, Sn, Sm, cond) ──────────
        // v[dest].lo = cond ? v[src1].lo : v[src2].lo; v[dest].hi = 0
        // → VBLENDVPS/VPD with a flags-derived sign mask in XMM0.
        // The mask build (mov/cmov/vmovq) is RFLAGS-neutral, so the guest
        // flags stay valid in host RFLAGS after this op.
        case IROp::FP_CSEL: {
            const FpCselParams fp = inst.fp_csel_params();
            bool is_double = (fp.ftype == 1);
            if (!has_fma3()) {  // VEX-encoded blendv requires AVX (FMA3 implies AVX)
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            // As for integer CSEL, consume live flags directly or test
            // stored NZCV without evicting RAX when a mask suffices.
            bool true_if_set = false;
            const uint32_t direct_mask = stored_flag_mask(fp.cond, true_if_set);
            const bool loaded_from_pstate = !flags_in_host_ && !direct_mask;
            GprScope regs(*this);
            if (loaded_from_pstate) {
                flush_invalidate_host_regs(1u << RAX);
                emit_load_flags_from_pstate();
                flags_from_sub_ = true;
                flags_in_host_ = true; flags_match_pstate_ = false;
            }
            // Mask construction is flag-neutral. The two registers must
            // stay distinct even when neither has an allocator mapping.
            const int mask = regs.scratch();
            const int sign = regs.scratch();
#ifdef FROST_CHECK_EFFECTS
            const size_t begin = code_buf_used_;
#endif
            // Condition code (SUB convention; HI/LS after ADD/TST need cmc).
            bool need_cmc = false;
            const uint8_t cc = direct_mask ? (true_if_set ? 5 : 4)
                                           : resolve_arm_cond_with_carry(fp.cond, need_cmc);
            if (direct_mask) {
                emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, NZCV_OFF);
                emit_u32(direct_mask);
            } else if (need_cmc) emit_byte(0xF5);  // cmc — invert CF for HI/LS
            emit_mov_imm32_zext(mask, 0);
            emit_mov_const(sign, is_double ? 0x8000000000000000ULL : 0x80000000ULL);
            if (fp.cond >= 14) {  // AL and NV select the first operand
                emit_mov_reg(mask, sign);
            } else {
                emit_byte(rex(true, mask >= 8, false, sign >= 8));
                emit_byte(0x0F); emit_byte(static_cast<uint8_t>(0x40 + cc));
                emit_byte(modrm(3, mask & 7, sign & 7));
            }
            emit_vmovq_gpr_to_xmm(0, mask);
            if (need_cmc) emit_byte(0xF5);   // cmc — restore CF
            // Operands. VBLENDVPS/VPD semantics (Intel): DEST = (mask lane
            // sign bit SET) ? SRC2(ModRM.rm) : SRC1(VEX.vvvv). So the
            // cond-TRUE value (ARM n = src1) goes in ModRM.rm and the
            // cond-FALSE value (ARM m = src2) in VEX.vvvv.
            int xn = fp_resolve_operand(inst.src1, 1, is_double);  // ModRM.rm = SRC2 (cond true)
            int xm = fp_resolve_operand(inst.src2, 2, is_double);  // VEX.vvvv = SRC1 (cond false)
            // Blend into XMM1 (scratch; safe to alias a source). Then
            // fp_store_operand handles pinned (reg-reg mov + mark dirty) or
            // memory dest. VBLENDVPS/VPD are both 66.0F3A.W0 encodings —
            // VEX.W must stay 0 even for the double form (width is carried
            // solely by the opcode 4A=PS / 4B=PD); W=1 → #UD.
            emit_vex3(3, false, xm, 1, 1, xn, true, is_double ? 0x4B : 0x4A);
            emit_byte(0x00);          // /is4: mask register = XMM0
            fp_store_operand(1, inst.dest, is_double);
            fp_zero_hi(inst.dest);
#ifdef FROST_CHECK_EFFECTS
            InstructionEffects effects;
            instruction_effects(inst, effects);  // the operands the vector cache loaded
            effects.gpr_clobbers = (1u << mask) | (1u << sign);
            effects.xmm_clobbers = 7;
            effects.clobbers_flags = direct_mask || need_cmc;
            check_body(inst.arm_pc, begin, effects);
#endif
            // If we loaded flags from pstate, clear flags_in_host_ so the
            // epilogue doesn't re-materialize with the CF-normalized x86
            // flags (mirror Arithmetic.cpp:482-498).
            if (loaded_from_pstate) flags_in_host_ = false;
            return true;
        }
        // ── FP scalar arithmetic — native SSE2 codegen ──────────────
        // XMM0/XMM1 hold scalar scratch, with cache-aware operand loads
        // and stores. Only mask-building operations need a GPR scratch;
        // ordinary arithmetic retains the allocator's live GPR values.
        case IROp::FP_BINOP: {
            // v[dest].lo = op(v[src1].lo, v[src2].lo); v[dest].hi = 0
            const FpBinopParams bp = inst.fp_binop_params();
            bool is_double = (bp.ftype == 1);
            const uint8_t opc = bp.opcode;
            clobber_flags(false, /*preserve_gprs=*/true);
            // Allocate before the NaN branch. Its snapshot must include
            // any eviction needed for the sign mask on the normal path.
            GprScope regs(*this);
            const int bits = opc == 8 || opc == 0xD ? regs.scratch() : -1;
            // A cached operand is read where it is; another is loaded into XMM0 (src1) or XMM1 (src2, or its element
            // for FMUL/FMULX by element). The result is built in XMM0, but an accumulator's in its own register.
            const int a = fp_resolve_operand(inst.src1, 0, is_double);
            int b = 1;
            if (bp.lane > 0) fp_load_lane(1, inst.src2, bp.lane, is_double);
            else b = fp_resolve_operand(inst.src2, 1, is_double);
            // The scalar SSE opcode
            uint8_t sse_op;
            switch (opc) {
                case 0: sse_op = 0x59; break;  // mul (mulsd)
                case 1: sse_op = 0x5E; break;  // div (divsd)
                case 2: sse_op = 0x58; break;  // add (addsd)
                case 3: sse_op = 0x5C; break;  // sub (subsd)
                // FMAX/FMIN/FMAXNM/FMINNM: maxsd/minsd agree with Arm
                // for non-NaN operands that differ. Equal operands (the
                // signed zeros) are fixed inline below; a NaN input takes
                // the cold ARM-semantic step.
                case 4: case 6: sse_op = 0x5F; break;  // maxsd
                case 5: case 7: sse_op = 0x5D; break;  // minsd
                case 8: sse_op = 0x59; break;  // mul (mulsd) — FNMUL (negate after)
                case 0xD: sse_op = 0x5C; break; // sub (subsd) — FABD (abs after)
                default:
                    emit_call_interp(inst.arm_pc, false);
                    return true;
            }
            // An accumulator is updated where it is, as FMADD's is (Dispatch.cpp): VEX takes the bits above the result
            // from the first operand, which has zeros there. Only an addition or a multiplication has it second.
            if (const int xd = accumulator_xmm(inst); xd >= 0) {
                fp_load_operand(0, inst.dest, is_double);
                emit_fp_scalar(sse_op, is_double, xd, xd, inst.src1 == inst.dest ? b : a);
                finish_accumulator(inst, xd, is_double);
                return true;
            }
            const bool minmax = opc >= 4 && opc <= 7;
            size_t unordered = 0;
            if (minmax) {
                emit_fp_ucomis(is_double, a, b);
                unordered = emit_jcc_rel32_placeholder(0xA);         // JP: a NaN input
            }
            size_t special = 0;
            if (minmax) {
                // x86 MAX/MIN return the second operand when the inputs are equal, so a pair of zeros of
                // either sign gives b's. Arm orders +0 above -0: FMAX of +0 and -0 is +0 (a AND b) and
                // FMIN is -0 (a OR b). Run the operation in both orders and combine: for inputs that differ
                // both give the same bits, equal non-zero inputs are bit-identical, and the zeros come out
                // right. A clamp to zero (a zero result on every negative input) therefore stays native.
                emit_fp_scalar(sse_op, is_double, 2, b, a);          // xmm2 = op(b, a)
                emit_fp_scalar(sse_op, is_double, 0, a, b);          // xmm0 = op(a, b)
                emit_byte(0x0F); emit_byte(opc == 4 || opc == 6 ? 0x54 : 0x56);
                emit_byte(modrm(3, 0, 2));                          // andps / orps xmm0, xmm2
                emit_fp_minmax_flush(is_double);
            } else {
                emit_fp_scalar(sse_op, is_double, 0, a, b);          // xmm0 = op(a, b)
                // Arm NaN priority, +qNaN invalid results and FPCR.DN differ
                // from x86; a NaN result takes the interpreter step.
                special = emit_fp_nan_check(is_double);
            }
            if (opc == 8) {  // FNMUL: negate the product
                // Width-aware sign mask (same as FABD/FABS): single-
                // precision flips bit 31, double flips bit 63. A hardcoded
                // 0x8000000000000000 only negates doubles — movss-loaded
                // floats live in bits 0-31, so the double sign bit XOR is
                // a no-op and FNMUL s returned +a*b (e.g. cglm's
                // glm_ortho translation row became +1 instead of -1,
                // pushing every HUD quad off-screen under JIT).
                uint64_t smask = is_double ? 0x8000000000000000ULL
                                           : 0x80000000ULL;
                emit_mov_const(bits, smask);
                emit_vmovq_gpr_to_xmm(1, bits);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x57); emit_byte(0xC1);
            }
            if (opc == 0xD) {  // FABD: take absolute value of the difference
                // Width-aware sign mask (same as FABS): double clears
                // bit 63, single clears bit 31.
                uint64_t mask = is_double ? 0x7FFFFFFFFFFFFFFFULL
                                          : 0x000000007FFFFFFFULL;
                emit_mov_const(bits, mask);
                emit_vmovq_gpr_to_xmm(1, bits);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x54); emit_byte(0xC1);
            }
            // Store result: movsd/movss [rbx+off], xmm0
            // (fp_store_operand writes the pinned XMM directly when dest is
            // cached, marking it dirty; unpinned dests store to memory).
            fp_store_operand(0, inst.dest, is_double);
            // Zero v[dest].hi
            fp_zero_hi(inst.dest);
            if (minmax) emit_fp_cold_tail(inst, {unordered});
            else emit_fp_cold_tail(inst, {special});
            return true;
        }
        case IROp::FP_UNOP: {
            const FpUnopParams up = inst.fp_unop_params();
            bool is_double = (up.ftype == 1);
            const uint8_t opc = up.opcode;
            if (opc == 3) clobber_flags(false, /*preserve_gprs=*/true);  // FSQRT NaN test
            GprScope regs(*this);
            const int bits = opc == 1 || opc == 2 ? regs.scratch() : -1;
#ifdef FROST_CHECK_EFFECTS
            const size_t begin = code_buf_used_;
#endif
            // FABS, FNEG and FSQRT read a cached source where it is (VEX, result in XMM0); FMOV copies it there.
            int s = 0;
            if (opc >= 1 && opc <= 3) s = fp_resolve_operand(inst.src1, 0, is_double);
            else fp_load_operand(0, inst.src1, is_double);
            // XMM0 = s AND/XOR the mask in XMM1 (andpd / xorpd).
            auto emit_masked = [&](uint8_t op) {
                if (s == 0) { emit_byte(0x66); emit_byte(0x0F); emit_byte(op); emit_byte(0xC1); }
                else emit_vex3(1, false, s, 1, 0, 1, true, op);
            };
            if (opc == 0) {
                // FMOV — no-op
            } else if (opc == 1) {
                // FABS — clear the sign bit. The sign bit lives at
                // bit 63 for double, bit 31 for single. Use a width-
                // aware mask so single-precision FABS actually clears
                // the float sign bit (the old 0x7FFF...F mask only
                // cleared bit 63, leaving a negative float negative).
                uint64_t mask = is_double ? 0x7FFFFFFFFFFFFFFFULL
                                          : 0x000000007FFFFFFFULL;
                emit_mov_const(bits, mask);
                emit_vmovq_gpr_to_xmm(1, bits);
                emit_masked(0x54);
            } else if (opc == 2) {
                // FNEG — flip the sign bit (XOR sign mask). Width-aware
                // for the same reason as FABS.
                uint64_t smask = is_double ? 0x8000000000000000ULL
                                           : 0x0000000080000000ULL;
                emit_mov_const(bits, smask);
                emit_vmovq_gpr_to_xmm(1, bits);
                emit_masked(0x57);
            }
            size_t special = 0;
            if (opc == 3) {
                // FSQRT; NaN results (Arm NaN processing, +qNaN for a
                // negative operand, FPCR.DN) take the interpreter step.
                emit_fp_scalar(0x51, is_double, 0, s, s);
                special = emit_fp_nan_check(is_double);
            }
            // Store result (fp_store_operand: pinned dest → reg-reg + dirty,
            // unpinned → memory) then zero v_hi.
            fp_store_operand(0, inst.dest, is_double);
            fp_zero_hi(inst.dest);
#ifdef FROST_CHECK_EFFECTS
            if (opc != 3) {
                InstructionEffects effects;
                instruction_effects(inst, effects);  // the operands the vector cache loaded
                if (bits >= 0) effects.gpr_clobbers = 1u << bits;
                effects.xmm_clobbers = bits >= 0 ? 3 : 1;
                check_body(inst.arm_pc, begin, effects);
            }
#endif
            if (opc == 3) emit_fp_cold_tail(inst, {special});
            return true;
        }
        // ── FP↔FP register move (FMOV Dd,Dn / Sd,Sn) ────────────────
        case IROp::FP_MOV: {
            // v[dest].lo = v[src1].lo (low 32/64 bits); v[dest].hi = 0. ARM
            // scalar FMOV Sd,Sn / Dd,Dn zero every bit above the element —
            // a Dd copy must NOT carry v[src1].hi along. Pure XMM0 move —
            // no arithmetic. Replaces the old 4-op GPR round-trip.
            const FpMovParams mp = inst.fp_mov_params();
            bool is_double = (mp.ftype == 1);
            // Load lo[src1] into XMM0 (reg-reg move when pinned), store lo
            // into dest (pinned → reg-reg + dirty, else memory).
            fp_load_operand(0, inst.src1, is_double);
            fp_store_operand(0, inst.dest, is_double);
            fp_zero_hi(inst.dest);
            return true;
        }
        // ── FP→int conversion (FCVTZS/FCVTZU) ──────────────────────
        case IROp::FP_F2I: {
            // regs[dest] = (int/uint)(v[src1].lo)
            // proper unsigned conversion via the
            // "subtract 2^63, convert signed, add 2^63" trick.
            //
            // sf (flags_op) selects the 32/64-bit saturation limits for the
            // range pre-check; conversion itself is always 64-bit CVTT, and
            // 32-bit dest truncation (sf=0) is handled by an explicit
            // IROp::ZEXT emitted by Integer.cpp after FP_F2I, which
            // zero-extends the low 32 bits per AArch64
            // 32-bit register write semantics.
            //
            // For the unsigned path, the 2^63 constant must match the FP
            // precision: 0x43E0000000000000 (double) for width=1, or
            // 0x5F000000 (float) for width=0. Using the double constant
            // with single-precision ucomiss/subss reads only the low 32
            // bits (0x00000000 = 0.0f), breaking the >= 2^63 detection.
            const FpF2IParams fp = inst.fp_f2i_params();
            bool is_double = (fp.ftype == 1);
            bool is_unsigned = fp.is_unsigned;
            // ARM FCVT rounding mode, encoded in `cond` (see
            // FloatSIMD.cpp): bits[1:0] = rmode (0=N nearest-even,
            // 1=P +inf, 2=M -inf, 3=Z toward-zero), bit 2 = A (ties-away).
            // Ties-away uses the shared fractional adjustment helper.
            uint8_t rmode = fp.rounding & 3;
            const bool is_away = (fp.rounding & 4) != 0;
            // N/P/M/A rounding uses roundsd/roundss (SSE4.1): N rounds
            // explicitly (nearest-even, MXCSR-independent) so the
            // saturation pre-check below sees the rounded value.
            // Without it the interpreter writes Xd, and dest (a scratch
            // the translator stores to Xd next) has to take that value.
            if (rmode != 3 && !has_sse41()) {
                emit_call_interp(inst.arm_pc, false);
                kill_vreg(inst.dest);
                int d = alloc_reg();
                emit_load_arm(d, fp.rd);
                set_vreg_reg(inst.dest, d);
                return true;
            }
            // Validate FP register index (src1 is an FP reg index 0-31).
            check_fp_reg_index(inst.src1, "FP_F2I src1");
            clobber_flags(false, /*preserve_gprs=*/true);
            flush_invalidate_host_regs(scalar_fp_scratch(inst));
            // Load FP value into XMM0 (reg-reg move when the fp cache pins
            // src1, else memory load). `prefix` is reused below for the
            // CVTTSD2SI/CVTSI2SD family.
            uint8_t prefix = is_double ? 0xF2 : 0xF3;
            fp_load_operand(0, inst.src1, is_double);
            if (is_unsigned) {
                // Unsigned conversion: x86 lacks CVTTSD2USI, so we use:
                //   if (xmm0 >= 2^63) { xmm0 -= 2^63; CVTTSD2SI rax; rax += 2^63 }
                //   else                CVTTSD2SI rax
                // Use RCX for the comparison constant.
                //
                // The other rounding modes round XMM0 to an integral value
                // first; the saturation tests and the truncation then see it
                // (a value that rounds up to -0.0 still converts to 0).
                if (is_away) {
                    emit_fp_round_away(is_double);
                } else if (rmode != 3) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
                    emit_byte(is_double ? 0x0B : 0x0A); emit_byte(0xC0);  // rounds{s,d} xmm0, xmm0
                    emit_byte(rmode == 0 ? 0 : rmode == 1 ? 2 : 1);      // N nearest-even, P ceil, M floor
                }
                //
                // Upper saturation first: src >= 2^64 (X dest) or >= 2^32
                // (W dest) must give all-ones. Without this, 2^64+ took the
                // 2^63 path below (cvtt sentinel 0x8000... + 2^63 wraps to 0)
                // and a W dest relied on the trailing ZEXT, which truncates
                // instead of saturating. NaN is unordered (CF=1): it skips
                // this JAE and reaches the zero path.
                const uint64_t sat_limit = fp.sf
                    ? (is_double ? 0x43F0000000000000ULL : 0x5F800000ULL)   // 2^64
                    : (is_double ? 0x41F0000000000000ULL : 0x4F800000ULL);  // 2^32
                emit_mov_imm64(RCX, sat_limit);
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9);  // movq xmm1, rcx
                if (is_double) emit_byte(0x66);
                emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1);  // ucomi(s/d) xmm0, xmm1
                const size_t jae_sat = emit_jcc_rel32_placeholder(0x3);  // JAE: src >= limit
                // 2^63 in the matching FP precision.
                uint64_t pow63 = is_double ? 0x43E0000000000000ULL
                                           : 0x5F000000ULL;
                // mov rcx, pow63
                emit_mov_imm64(RCX, pow63);
                // movq xmm1, rcx
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9);
                // ucomisd/iss xmm0, xmm1 (compare src against 2^63)
                // NOTE: ucomisd takes the 0x66 prefix, ucomiss takes NO
                // mandatory prefix. Using 0xF2/0xF3 here (as we do for
                // cvtsi2sd/ss) would generate invalid instruction encodings
                // on some CPUs and crash with SIGILL. The SSE/SSE2 prefix
                // conventions are NOT uniform across instructions.
                if (is_double) emit_byte(0x66);
                emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1);
                // jae .large (CF=0 means src >= 2^63)
                size_t jae_patch = emit_jcc_rel32_placeholder(0x3);  // JAE rel32
                // Small path (src in (-inf, 2^63)). ARM FCVTZU semantics:
                // negative (or NaN) input → 0. x86 CVTTSD2SI would turn a
                // negative value into a huge unsigned, so clamp to 0 first
                 // via ucomisd/iss against 0.0 (CF=1 iff src < 0 or NaN).
                 // NOTE: must emit SSE pxor (0x66 0F EF) — the MMX form
                 // (0F EF, no 0x66) does NOT zero xmm1 on all hosts, which
                 // left 2^63 in xmm1 and sent positives down the zero path.
                 emit_byte(0x66); emit_byte(0x0F); emit_byte(0xEF); emit_byte(0xC9);  // pxor xmm1, xmm1
                 if (is_double) emit_byte(0x66);
                 emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1);   // ucomi(s/d) xmm0, xmm1
                size_t jb_zero = emit_jcc_rel32_placeholder(0x2);   // JB rel32 (src < 0)
                // CVTTSD2SI rax, xmm0 (non-negative small path)
                emit_byte(prefix); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C);
                emit_byte(0xC0);  // rax, xmm0
                size_t jmp_small_done = emit_jmp_rel32_placeholder();
                size_t zero_path = code_buf_used_;
                patch_jcc_rel32(jb_zero, static_cast<int32_t>(zero_path - (jb_zero + 6)));
                emit_byte(0x31); emit_byte(0xC0);  // xor eax, eax → result 0
                size_t small_done = code_buf_used_;
                patch_jmp_rel32(jmp_small_done, static_cast<int32_t>(small_done - (jmp_small_done + 5)));
                // jmp .done
                size_t jmp_done = emit_jmp_rel32_placeholder();
                size_t large_path = code_buf_used_;
                patch_jcc_rel32(jae_patch, static_cast<int32_t>(large_path - (jae_patch + 6)));
                // subsd/ss xmm0, xmm1
                emit_byte(prefix); emit_byte(0x0F); emit_byte(0x5C); emit_byte(0xC1);
                // CVTTSD2SI rax, xmm0
                emit_byte(prefix); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C);
                emit_byte(0xC0);  // rax, xmm0
                // add rax, 0x8000000000000000 (using mov + add to avoid imm64 in add)
                emit_mov_imm64(RCX, 0x8000000000000000ULL);
                emit_byte(0x48); emit_byte(0x01); emit_byte(0xC8);  // add rax, rcx
                const size_t jmp_after_large = emit_jmp_rel32_placeholder();
                // Saturated path: all-ones for the destination width.
                const size_t sat_path = code_buf_used_;
                patch_jcc_rel32(jae_sat, static_cast<int32_t>(sat_path - (jae_sat + 6)));
                emit_mov_imm64(RAX, fp.sf ? ~0ULL : 0xFFFFFFFFULL);
                size_t done_path = code_buf_used_;
                patch_jmp_rel32(jmp_done, static_cast<int32_t>(done_path - (jmp_done + 5)));
                patch_jmp_rel32(jmp_after_large,
                                static_cast<int32_t>(done_path - (jmp_after_large + 5)));
            } else {
                // signed fp->int with arm saturation (mirrors interp
                // fp_to_signed_sat): nan -> 0, >=hi -> max, <lo -> min.
                // raw cvtt returns the indefinite 0x8000... sentinel for
                // any out-of-range input, so post-clamp can't tell +ovf
                // from -ovf. range-check the rounded value first.
                bool is_64bit_dest = fp.sf;
                // round N/P/M to an fp integer in xmm1 (explicit roundss/sd
                // mode so host mxcsr can't leak in); Z converts xmm0 direct.
                int rsrc = 0;
                if (is_away) {
                    emit_fp_round_away(is_double);
                } else if (rmode == 0) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
                    emit_byte(is_double ? 0x0B : 0x0A);
                    emit_byte(0xC8); emit_byte(0);  // round nearest-even xmm1,xmm0
                    rsrc = 1;
                } else if (rmode == 1 || rmode == 2) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
                    emit_byte(is_double ? 0x0B : 0x0A);
                    emit_byte(0xC8);
                    emit_byte(rmode == 2 ? 1 : 2);  // M->floor, P->ceil
                    rsrc = 1;
                } else {
                    rsrc = 0;
                }
                // fp limits for this dest width + src precision.
                uint64_t hi_bits, lo_bits;
                if (is_64bit_dest) {
                    if (is_double) { hi_bits = 0x43E0000000000000ULL; lo_bits = 0xC3E0000000000000ULL; }
                    else { hi_bits = 0x5F000000ULL; lo_bits = 0xDF000000ULL; }
                } else {
                    if (is_double) { hi_bits = 0x41E0000000000000ULL; lo_bits = 0xC1E0000000000000ULL; }
                    else { hi_bits = 0x4F000000ULL; lo_bits = 0xCF000000ULL; }
                }
                auto emit_const_to_xmm2 = [&](uint64_t bits) {
                    if (is_double) {
                        emit_mov_imm64(RCX, bits);
                        emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E);
                        emit_byte(0xD1);  // movq xmm2, rcx
                    } else {
                        emit_mov_imm32_zext(RCX, static_cast<uint32_t>(bits));
                        emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E);
                        emit_byte(0xD1);  // movq xmm2, rcx (low32 = float bits)
                    }
                };
                auto emit_ucomi = [&](int a, int b) {
                    if (is_double) emit_byte(0x66);
                    emit_byte(0x0F); emit_byte(0x2E);
                    emit_byte(modrm(3, a & 7, b & 7));
                };
                // nan -> 0 (ucomi self sets PF=1 only when unordered).
                emit_ucomi(rsrc, rsrc);
                size_t jp_nan = emit_jcc_rel32_placeholder(0xA);  // JP
                // >= hi -> max.
                emit_const_to_xmm2(hi_bits);
                emit_ucomi(rsrc, 2);
                size_t jae_max = emit_jcc_rel32_placeholder(0x3);  // JAE
                // < lo -> min.
                emit_const_to_xmm2(lo_bits);
                emit_ucomi(rsrc, 2);
                size_t jb_min = emit_jcc_rel32_placeholder(0x2);  // JB
                // in range: truncate.
                emit_byte(prefix); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C);
                emit_byte(static_cast<uint8_t>(0xC0 | (rsrc & 7)));  // cvtt rax, xmmR
                size_t jmp_done = emit_jmp_rel32_placeholder();
                size_t zero_path = code_buf_used_;
                patch_jcc_rel32(jp_nan, static_cast<int32_t>(zero_path - (jp_nan + 6)));
                emit_byte(0x31); emit_byte(0xC0);  // xor eax, eax -> 0
                size_t jmp_z = emit_jmp_rel32_placeholder();
                size_t max_path = code_buf_used_;
                patch_jcc_rel32(jae_max, static_cast<int32_t>(max_path - (jae_max + 6)));
                if (is_64bit_dest) emit_mov_imm64(RAX, 0x7FFFFFFFFFFFFFFFULL);
                else emit_mov_imm32_zext(RAX, 0x7FFFFFFFu);
                size_t jmp_mx = emit_jmp_rel32_placeholder();
                size_t min_path = code_buf_used_;
                patch_jcc_rel32(jb_min, static_cast<int32_t>(min_path - (jb_min + 6)));
                if (is_64bit_dest) emit_mov_imm64(RAX, 0x8000000000000000ULL);
                else emit_mov_imm32_zext(RAX, 0x80000000u);
                size_t done_path = code_buf_used_;
                patch_jmp_rel32(jmp_done, static_cast<int32_t>(done_path - (jmp_done + 5)));
                patch_jmp_rel32(jmp_z, static_cast<int32_t>(done_path - (jmp_z + 5)));
                patch_jmp_rel32(jmp_mx, static_cast<int32_t>(done_path - (jmp_mx + 5)));
            }
            // Store result to cpu.regs[dest]
            store_reg_to_vreg(inst.dest, RAX);
            return true;
        }
        // ── int→FP conversion (SCVTF/UCVTF) ────────────────────────
        // ── fixed-point FP→int (FCVTZS/FCVTZU with scale) ───────────
        case IROp::FP_F2I_FIXED: {
            // Semantics: scale FP value by 2^fbits, truncate toward zero,
            // saturate to dest range, NaN → 0.
            //
            // Codegen: load FP into XMM0, multiply by 2^fbits (as double;
            // single-precision sources are promoted to double for precision),
            // then reuse the integer-variant FP_F2I saturating truncation.
            // For NaN inputs, ucomisd xmm0, xmm0 clears ZF/Parity iff NaN;
            // we detect and force result to 0.
            //
            // fbits range is 1..64. For fbits=64, 2^64 as double overflows
            // to +inf, and `scaled = a * inf` is ±inf or NaN — the saturate
            // path clamps to INT_MAX/UINT_MAX, matching the interpreter.
            const FpFixedParams fp = inst.fp_f2i_fixed_params();
            bool is_double = (fp.w == 1);
            bool is_unsigned = fp.is_unsigned;
            bool is_64bit_dest = fp.sf;
            bool fp_dest = fp.fp_reg;  // subop 3: int result into an FP reg
            int fbits = static_cast<int>(fp.fbits);  // 0 = plain integer form (no scale)
            check_fp_reg_index(inst.src1, "FP_F2I_FIXED src1");
            clobber_flags(false, /*preserve_gprs=*/true);
            flush_invalidate_host_regs(scalar_fp_scratch(inst));
            // Load FP value into XMM0 (as double; promote single via cvtss2sd).
            // fp_load_operand: reg-reg move when the fp cache pins src1.
            if (is_double) {
                fp_load_operand(0, inst.src1, true);
            } else {
                fp_load_operand(0, inst.src1, false);
                // cvtss2sd xmm0, xmm0 (promote to double)
                emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x5A); emit_byte(0xC0);
            }
            if (fbits != 0) {
                // Compute 2^fbits as a double constant in RCX → movq xmm1.
                // std::ldexp(1.0, fbits) gives the exact double; for fbits=64
                // that is +inf, so any finite non-zero `a` becomes ±inf and
                // the saturate path clamps — matching the interpreter.
                double scale = std::ldexp(1.0, fbits);
                uint64_t scale_bits;
                memcpy(&scale_bits, &scale, 8);
                emit_mov_imm64(RCX, scale_bits);
                // movq xmm1, rcx
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9);
                // mulsd xmm0, xmm1 (scale by 2^fbits)
                emit_byte(0xF2); emit_byte(0x0F); emit_byte(0x59); emit_byte(0xC1);
            }
            // NaN check: ucomisd xmm0, xmm0 sets PF=1 iff NaN/unordered.
            // JNP (cc=0xB) jumps when PF=0 (not NaN). Note: cc=0x5 is JNE,
            // NOT JNP — see the cc table in X86Emitter.cpp.
            emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC0);
            size_t jnp_patch = emit_jcc_rel32_placeholder(0xB);  // JNP (not parity): not NaN
            // NaN path: set rax = 0, jump to store.
            emit_mov_imm32_zext(RAX, 0);
            size_t jmp_done = emit_jmp_rel32_placeholder();
            // Not-NaN path: truncate + saturate (reuse FP_F2I codegen pattern).
            size_t notnan_path = code_buf_used_;
            patch_jcc_rel32(jnp_patch, static_cast<int32_t>(notnan_path - (jnp_patch + 6)));
            // The saturating conversion. x86's cvttsd2si returns INT64_MIN
            // as a sentinel for ALL out-of-range inputs, so a post-convert
            // clamp cannot distinguish +overflow from -overflow (or from a
            // legitimate -2^63). We range-check the double FIRST against
            // ±2^63 / 2^64 and saturate explicitly, then cvttsd2si is exact
            // and the per-width clamp below only narrows in-range values.
            if (is_unsigned) {
                // if (v >= 2^64) → UINT_MAX. 2^64 = 0x43F0000000000000.
                emit_mov_imm64(RCX, 0x43F0000000000000ULL);
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xD1); // movq xmm2, rcx
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC2); // ucomisd xmm0, xmm2
                size_t jae_hi = emit_jcc_rel32_placeholder(0x3);  // JAE
                // if (v < 0.0) → 0.
                emit_byte(0x0F); emit_byte(0x57); emit_byte(0xD2); // xorps xmm2, xmm2
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC2); // ucomisd xmm0, xmm2
                size_t jb_neg = emit_jcc_rel32_placeholder(0x2);  // JB (v < 0)
                // v in [0, 2^64): subtract-2^63 trick. 2^63 = 0x43E0000000000000.
                emit_mov_imm64(RCX, 0x43E0000000000000ULL);
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9); // movq xmm1, rcx
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1); // ucomisd xmm0, xmm1
                size_t jae_large = emit_jcc_rel32_placeholder(0x3);  // JAE
                // small path: v in [0, 2^63)
                emit_byte(0xF2); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C); emit_byte(0xC0); // cvttsd2si rax
                size_t jmp_small = emit_jmp_rel32_placeholder();
                // large path: subsd 2^63, cvttsd2si, add 2^63
                size_t large_path = code_buf_used_;
                patch_jcc_rel32(jae_large, static_cast<int32_t>(large_path - (jae_large + 6)));
                emit_byte(0xF2); emit_byte(0x0F); emit_byte(0x5C); emit_byte(0xC1); // subsd xmm0, xmm1
                emit_byte(0xF2); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C); emit_byte(0xC0); // cvttsd2si rax
                emit_mov_imm64(RCX, 0x8000000000000000ULL);
                emit_byte(0x48); emit_byte(0x01); emit_byte(0xC8);  // add rax, rcx
                size_t jmp_large = emit_jmp_rel32_placeholder();
                // v >= 2^64 → UINT_MAX of the destination width.
                size_t hi_path = code_buf_used_;
                patch_jcc_rel32(jae_hi, static_cast<int32_t>(hi_path - (jae_hi + 6)));
                if (is_64bit_dest)
                    emit_mov_imm64(RAX, 0xFFFFFFFFFFFFFFFFULL);
                else
                    emit_mov_imm32_zext(RAX, 0xFFFFFFFFu);
                size_t jmp_hi = emit_jmp_rel32_placeholder();
                // v < 0 → 0.
                size_t neg_path = code_buf_used_;
                patch_jcc_rel32(jb_neg, static_cast<int32_t>(neg_path - (jb_neg + 6)));
                emit_mov_imm32_zext(RAX, 0);
                size_t jmp_neg = emit_jmp_rel32_placeholder();
                size_t done_conv = code_buf_used_;
                patch_jmp_rel32(jmp_small, static_cast<int32_t>(done_conv - (jmp_small + 5)));
                patch_jmp_rel32(jmp_large, static_cast<int32_t>(done_conv - (jmp_large + 5)));
                patch_jmp_rel32(jmp_hi, static_cast<int32_t>(done_conv - (jmp_hi + 5)));
                patch_jmp_rel32(jmp_neg, static_cast<int32_t>(done_conv - (jmp_neg + 5)));
            } else {
                // Signed. +overflow: v >= 2^63 → INT_MAX (width-narrowed below).
                // -overflow: v < -2^63 → INT_MIN.
                emit_mov_imm64(RCX, 0x43E0000000000000ULL);  // 2^63
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9); // movq xmm1, rcx
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1); // ucomisd xmm0, xmm1
                size_t jae_pos = emit_jcc_rel32_placeholder(0x3);  // JAE (v >= 2^63)
                emit_mov_imm64(RCX, 0xC3E0000000000000ULL);  // -2^63
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC9); // movq xmm1, rcx
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC1); // ucomisd xmm0, xmm1
                size_t jb_neg = emit_jcc_rel32_placeholder(0x2);  // JB (v < -2^63)
                // in range: cvttsd2si rax, xmm0
                emit_byte(0xF2); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x2C); emit_byte(0xC0);
                size_t jmp_ok = emit_jmp_rel32_placeholder();
                size_t pos_path = code_buf_used_;
                patch_jcc_rel32(jae_pos, static_cast<int32_t>(pos_path - (jae_pos + 6)));
                emit_mov_imm64(RAX, 0x7FFFFFFFFFFFFFFFULL);  // INT64_MAX
                size_t jmp_pos = emit_jmp_rel32_placeholder();
                size_t neg2_path = code_buf_used_;
                patch_jcc_rel32(jb_neg, static_cast<int32_t>(neg2_path - (jb_neg + 6)));
                emit_mov_imm64(RAX, 0x8000000000000000ULL);  // INT64_MIN (sign-extends to 32-bit too)
                size_t jmp_neg2 = emit_jmp_rel32_placeholder();
                size_t done_conv = code_buf_used_;
                patch_jmp_rel32(jmp_ok, static_cast<int32_t>(done_conv - (jmp_ok + 5)));
                patch_jmp_rel32(jmp_pos, static_cast<int32_t>(done_conv - (jmp_pos + 5)));
                patch_jmp_rel32(jmp_neg2, static_cast<int32_t>(done_conv - (jmp_neg2 + 5)));
            }
            // Saturate to dest range.
            if (!is_64bit_dest) {
                // 32-bit dest: clamp to [INT32_MIN, INT32_MAX] for signed,
                // [0, UINT32_MAX] for unsigned. x86's cvttsd2si already
                // returns INT32_MIN (0x80000000) on out-of-range for 32-bit
                // form, but we used 64-bit form. Manual clamp needed.
                if (is_unsigned) {
                    // Clamp to UINT32_MAX. Negatives and NaN are already 0 here
                    // (the unsigned conversion above gives 0 for them), so a
                    // value with bit 63 set is a large positive one (scaled
                    // input in [2^63, 2^64)) and must saturate: compare as
                    // unsigned, never test the sign.
                    emit_mov_imm32_zext(RCX, 0xFFFFFFFFu);
                    emit_byte(0x48); emit_byte(0x39); emit_byte(0xC8);  // cmp rax, rcx
                    size_t jbe_patch = emit_jcc_rel32_placeholder(0x6);  // JBE
                    emit_mov_imm32_zext(RAX, 0xFFFFFFFFu);
                    patch_jcc_rel32(jbe_patch, static_cast<int32_t>(code_buf_used_ - (jbe_patch + 6)));
                } else {
                    // Signed 32-bit: clamp to [INT32_MIN, INT32_MAX].
                    // NOTE: INT32_MIN must be sign-extended to 64-bit for the
                    // comparison. `emit_mov_imm32_zext` zero-extends, which
                    // would make 0x80000000 → 0x0000000080000000 (positive
                    // 2147483648) instead of 0xFFFFFFFF80000000 (negative
                    // -2147483648). The 64-bit `cmp rax, rcx` would then
                    // compare against the wrong value, clamping valid
                    // positive results to INT32_MIN. Use emit_mov_imm64 with
                    // the sign-extended value.
                    emit_mov_imm32_zext(RCX, static_cast<uint32_t>(INT32_MAX));
                    emit_byte(0x48); emit_byte(0x39); emit_byte(0xC8);  // cmp rax, rcx
                    size_t jle_patch = emit_jcc_rel32_placeholder(0xE);  // JLE
                    emit_mov_imm32_zext(RAX, static_cast<uint32_t>(INT32_MAX));
                    size_t after_hi = code_buf_used_;
                    patch_jcc_rel32(jle_patch, static_cast<int32_t>(after_hi - (jle_patch + 6)));
                    emit_mov_imm64(RCX, static_cast<uint64_t>(static_cast<int64_t>(INT32_MIN)));
                    emit_byte(0x48); emit_byte(0x39); emit_byte(0xC8);  // cmp rax, rcx
                    size_t jge_patch = emit_jcc_rel32_placeholder(0xD);  // JGE
                    emit_mov_imm32_zext(RAX, static_cast<uint32_t>(INT32_MIN));
                    size_t after_lo = code_buf_used_;
                    patch_jcc_rel32(jge_patch, static_cast<int32_t>(after_lo - (jge_patch + 6)));
                }
            } else {
                // 64-bit dest: cvttsd2si already saturates (INT64_MAX/MIN
                // for out-of-range) for signed. For unsigned, the
                // subtract-2^63 trick already handles the upper half.
                // No explicit clamp needed — matches interpreter semantics.
            }
            size_t done_path = code_buf_used_;
            patch_jmp_rel32(jmp_done, static_cast<int32_t>(done_path - (jmp_done + 5)));
            // Store result. For the AdvSIMD-scalar form (subop 3, fp_dest) the
            // integer goes into v[dest].lo (an FP register) with v_hi cleared;
            // a 32-bit result is zero-extended (ARM: write to Sd zeroes the
            // upper 32 bits), matching the interpreter.
            if (fp_dest) {
                check_fp_reg_index(inst.dest, "FP_F2I_FIXED FP dest");
                if (!is_64bit_dest) {
                    emit_mov_imm32_zext(RCX, 0xFFFFFFFFu);
                    emit_byte(0x48); emit_byte(0x21); emit_byte(0xC8);  // and rax, rcx
                }
                // fp_store_operand writes v[dest].lo from XMM0 — but the
                // result is in RAX, so move it into XMM0 first (reg-reg into
                // the pinned XMM when cached, else a memory store below).
                int xd = vec_xmm(inst.dest);
                if (xd >= 0) {
                    emit_vmovq_gpr_to_xmm(xd, RAX);
                    vec_cache_mark_dirty(inst.dest);
                } else {
                    emit_store(CPU_REG, vlo_off(static_cast<int>(inst.dest)), RAX);
                }
                fp_zero_hi(inst.dest);
            } else {
                store_reg_to_vreg(inst.dest, RAX);
            }
            return true;
        }
        case IROp::FP_I2F:
        case IROp::FP_I2F_FIXED: {
            FpFixedParams fp;
            InstructionEffects effects = conversion_effects(inst, fp);
            const bool is_double = fp.w == 1;
            const bool fp_src = fp.fp_reg, is_unsigned = fp.is_unsigned;
            const int fbits = fp.fbits;
            check_fp_reg_index(inst.dest, "SCVTF/UCVTF destination");
            if (fp_src) check_fp_reg_index(inst.src1, "SCVTF/UCVTF source");

            // Save NZCV before reserving scratch. Allocate both U64 temporaries
            // before the branch so even a spill happens on both paths.
            const bool sticky = is_unsigned && fp.sf;
            if (effects.clobbers_flags) clobber_flags(false, /*preserve_gprs=*/true);
            GprScope scope(*this);
            const int input = !sticky && !fp_src ? ensure_vreg(inst.src1) : -1;
            if (input >= 0) scope.hold(input);
            // MOVD or a W copy zero-extends U32. The scale can reuse staging
            // after conversion, but must never overwrite a live signed input.
            const int scratch = fp_src || is_unsigned || fbits ? scope.scratch() : -1;
            const int low = sticky ? scope.scratch() : -1;
            const int src = fp_src || is_unsigned ? scratch : input;
#ifdef FROST_CHECK_EFFECTS
            if (scratch >= 0) effects.gpr_clobbers |= 1u << scratch;
            if (low >= 0) effects.gpr_clobbers |= 1u << low;
            const size_t begin = code_buf_used_;
#endif
            if (fp_src) {
                const int xs = vec_xmm(inst.src1);
                if (xs >= 0) {
                    emit_byte(0x66);
                    if (fp.sf || xs >= 8 || src >= 8) emit_byte(rex(fp.sf, xs >= 8, false, src >= 8));
                    emit_byte(0x0F); emit_byte(0x7E); emit_byte(modrm(3, xs & 7, src & 7));
                } else if (fp.sf) emit_load(src, CPU_REG, vlo_off(inst.src1));
                else emit_load32(src, CPU_REG, vlo_off(inst.src1));
            } else if (sticky) {
                load_vreg_to_reg(src, inst.src1);
            } else if (is_unsigned) {
                emit_rex_if_needed(input >= 8, false, src >= 8);
                emit_byte(0x89); emit_byte(modrm(3, input & 7, src & 7));
            }
            if (sticky) {
                emit_u64_to_fp_xmm0(is_double, src, low);
            } else {
                const bool wide = fp.sf || is_unsigned;
                emit_byte(is_double ? 0xF2 : 0xF3);
                if (wide || src >= 8) emit_byte(rex(wide, false, false, src >= 8));
                emit_byte(0x0F); emit_byte(0x2A); emit_byte(modrm(3, 0, src & 7));
            }
            // Scale after rounding in the target precision. 2^-fbits is
            // exact, and fbits <= 64 keeps nonzero results above FLT_MIN.
            const int xd = fbits && !fp_cache_active_ && !fp_src && !is_unsigned ? vec_xmm(inst.dest) : -1;
            if (fbits != 0) {
                const uint64_t inv_bits = is_double
                    ? (static_cast<uint64_t>(1023 - fbits) << 52)   // 2^-fbits double
                    : (static_cast<uint64_t>(127 - fbits) << 23);   // 2^-fbits float
                if (is_double) emit_mov_imm64(scratch, inv_bits);
                else emit_mov_imm32_zext(scratch, static_cast<uint32_t>(inv_bits));
                emit_byte(0x66);
                if (is_double || scratch >= 8) emit_byte(rex(is_double, false, false, scratch >= 8));
                emit_byte(0x0F); emit_byte(0x6E); emit_byte(modrm(3, 1, scratch & 7));
                if (xd >= 0) {
                    // The scale's MOVD/MOVQ cleared its high lanes. VEX
                    // scalar multiply takes those lanes from its first
                    // input, so the pinned result needs no separate clear.
                    emit_vex3(1, false, 1, is_double ? 3 : 2, xd, 0, true, 0x59);
                    vec_cache_mark_dirty(inst.dest);
                } else {
                    emit_byte(is_double ? 0xF2 : 0xF3);
                    emit_byte(0x0F); emit_byte(0x59); emit_byte(0xC1);  // muls* xmm0, xmm1
                }
            }
            if (xd < 0) {
                fp_store_operand(0, inst.dest, is_double);
                fp_zero_hi(inst.dest);
            }
#ifdef FROST_CHECK_EFFECTS
            check_body(inst.arm_pc, begin, effects, -1, sticky ? BodyFlow::U64Conversion : BodyFlow::Straight);
#endif
            return true;
        }
        // ── FP compare (FCMP/FCMPE) ────────────────────────────────
        case IROp::FP_CMP: {
            // Native FCMP/FCMPE using UCOMISD/UCOMISS.
            //
            // ARM FCMP sets NZCV:
            //   unordered (NaN): N=0 Z=0 C=1 V=1
            //   less than:       N=1 Z=0 C=0 V=0
            //   equal:           N=0 Z=1 C=1 V=0
            //   greater than:    N=0 Z=0 C=1 V=0
            //
            // x86 UCOMISD sets:
            //   unordered: PF=1, CF=1, ZF=1
            //   less than: PF=0, CF=1, ZF=0
            //   equal:     PF=0, CF=0, ZF=1
            //   greater:   PF=0, CF=0, ZF=0
            //
            // Translation:
            //   PF=1 (unordered) → NZCV 0x30000000 (C=1, V=1)
            //   else CF=1 (less) → NZCV 0x80000000 (N=1)
            //   else ZF=1 (equal) → NZCV 0x60000000 (Z=1, C=1)
            //   else (greater) → NZCV 0x20000000 (C=1)
            //
            // RDX gets the chosen value as a cpu.nzcv_host image
            // (host_from_arm_nzcv), which is stored whole.
            const FpCmpParams cp = inst.fp_cmp_params();
            bool is_double = (cp.ftype == 1);
            clobber_flags();
            // FP_CMP clobbers RAX, RCX, RDX (flag manipulation).
            flush_invalidate_host_regs((1u << RAX) | (1u << RCX) | (1u << RDX));
            size_t compare_branch = 0, skip_compare = 0;
            if (cp.conditional) {
                emit_load_flags_from_pstate();
                flags_from_sub_ = true;
                bool need_cmc = false;
                uint8_t cc = resolve_arm_cond_with_carry(cp.condition, need_cmc);
                if (need_cmc) emit_byte(0xF5);
                if (cp.condition < 14) {
                    compare_branch = emit_jcc_rel32_placeholder(cc);
                    emit_mov_imm32_zext(RDX, host_from_arm_nzcv(uint32_t(cp.nzcv) << 28));
                    emit_store32(CPU_REG, NZCV_OFF, RDX);
                    skip_compare = emit_jmp_rel32_placeholder();
                    patch_jcc_rel32(compare_branch,
                        static_cast<int32_t>(code_buf_used_ - (compare_branch + 6)));
                }
            }
            // src1: its cached register, or loaded into XMM0.
            const int a = fp_resolve_operand(inst.src1, 0, is_double);
            // src2: likewise with XMM1, or zero in XMM1 for FCMP #0.0.
            //
            // The IR translator marks the #0.0 form by setting bit 0 of
            // inst.imm (sentinel). Without this sentinel, FCMP Dn, D0
            // (register form with rm==0) would be indistinguishable from
            // FCMP Dn, #0.0 (zero form), because both have IR src2 == 0.
            //
            // Register form: src2 = rm (0..30).
            // Zero form: src2 = 0, imm bit 0 = 1. Use xorps to zero XMM1.
            bool with_zero = cp.with_zero;
            int b = 1;
            if (!with_zero) {
                b = fp_resolve_operand(inst.src2, 1, is_double);
            } else {
                // FCMP Dn, #0.0 — XORPS xmm1, xmm1 to get 0.0
                emit_byte(0x0F); emit_byte(0x57); emit_byte(0xC9); // xorps xmm1, xmm1
            }
            // A compare that the next op, a BRCOND, consumes alone (Lean only, like branch_follows below): leave the
            // raw ucomis flags in the host and let the branch pick one jcc for its condition, swapping the operands where
            // that saves a second jump (fp_raw_flags_cc). The exits that still need NZCV convert the raw flags
            // themselves (materialize_fp_raw_flags_to_pstate), so the common exit whose successor rewrites the flags
            // costs the compare and one jump. A BRCOND that is a mid-block exit (aux 1) is not fused: the block goes on
            // after it, so it takes the host flags below, which compile_cond_side_exit and its tail already handle.
            bool raw_swapped = false;
            bool raw_fused = false;
            if (!cp.conditional && cur_insts_ && cur_op_index_ + 1 < cur_insts_->size()) {
                const IRInst& next = (*cur_insts_)[cur_op_index_ + 1];
                uint8_t raw_cc = 0;
                if (next.op == IROp::BRCOND && next.aux != 1 &&
                    fp_raw_flags_cc(next.brcond_params().cond, raw_swapped, raw_cc))
                    raw_fused = true;
            }
            // UCOMISD/UCOMISS src1, src2 (swapped: src2, src1)
            // Encoding: UCOMISD = 66 0F 2E /r ; UCOMISS = NP 0F 2E /r
            // (NOT F2/F3 — those prefixes are for arithmetic ops like ADDSD,
            // not for compare ops. Using F2/F3 here emits an illegal
            // instruction that raises SIGILL on real hardware.)
            emit_fp_ucomis(is_double, raw_swapped ? b : a, raw_swapped ? a : b);
            if (raw_fused) {
                flags_in_host_ = true; flags_match_pstate_ = false;
                flags_from_sub_ = true;  // never read: fp_raw_flags_live() routes the branch and its exits
                fp_raw_flags_op_ = cur_op_index_ + 1;
                fp_raw_swapped_ = raw_swapped;
                return true;
            }
            // A compare that feeds a conditional branch or an integer select leaves its result in the
            // host flags, as a SUBS would, and the consumer reads them: no store and reload of pstate, and no data-dependent
            // branches to build it (random outcomes, as in culling and collision, mispredicted up to
            // three times per compare). The usual materialisation writes pstate only where the flags
            // are still live. Two small integers, chosen from the ucomis flags and compared with one
            // cmp, give the flags a subtraction would leave for each ARM outcome (SF=N, ZF=Z, CF=!C,
            // OF=V): greater 1-0, equal 0-0, less 0-1, unordered 0x80000000-1 (signed overflow).
            // a = 1 only for greater (seta: CF=0 and ZF=0), 0x80000000 if unordered (PF); b = CF.
            // mov leaves the flags alone, so the one ucomis feeds seta, setb and cmov.
            // Other consumers (fcsel, mrs, a later op) keep the sequence below: its predicted branches
            // take the compare off their data path, which measured faster when the outcome is
            // predictable (a clamp that rarely fires), and the flags reach them through pstate.
            // The consumer is the first op after the compare that is not a constant, a move, a register
            // load or an add (which keep the flags, or materialise them if they must not): a `cinc`
            // is a load, a constant and an add before its select. This only picks the faster of two
            // correct sequences, so a miss costs speed and nothing else.
            bool branch_follows = false;
            if (!cp.conditional && cur_insts_) {
                for (size_t k = cur_op_index_ + 1; k < cur_insts_->size() && k <= cur_op_index_ + 6; k++) {
                    const IROp next = (*cur_insts_)[k].op;
                    if (next == IROp::IMM || next == IROp::MOV || next == IROp::LOAD_REG ||
                        next == IROp::ADD || next == IROp::NOP) continue;
                    branch_follows = next == IROp::BRCOND || next == IROp::BRCOND_FALLTHRU ||
                        next == IROp::CSEL;  // these read host flags directly
                    break;
                }
            }
            if (branch_follows) {
                emit_mov_imm32_zext(RAX, 0);
                emit_byte(0x0F); emit_byte(0x97); emit_byte(0xC0);   // seta al
                emit_mov_imm32_zext(RCX, 0);
                emit_byte(0x0F); emit_byte(0x92); emit_byte(0xC1);   // setb cl
                emit_mov_imm32_zext(RDX, 0x80000000);
                emit_byte(0x0F); emit_byte(0x4A); emit_byte(0xC2);   // cmovp eax, edx
                emit_byte(0x39); emit_byte(0xC8);                    // cmp eax, ecx
                flags_in_host_ = true; flags_match_pstate_ = false;
                flags_from_sub_ = true;  // CF is in SUB convention
                return true;
            }
            // Branch on the compare's own flags (MOV leaves them intact):
            // unordered sets PF, CF and ZF, so PF is tested first, then CF
            // (less), then ZF (equal); none set is greater. The outcome is
            // usually predictable, which made this beat a branchless select;
            // reading the flags through pushfq was 15% of an audio mixer's ops.
            emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x20000000));     // greater: C
            const size_t to_unordered = emit_jcc_rel32_placeholder(0xA);  // JP
            const size_t to_less = emit_jcc_rel32_placeholder(0x2);       // JB
            const size_t greater_done = emit_jcc_rel32_placeholder(0x5);  // JNE
            emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x60000000));     // equal: Z, C
            const size_t equal_done = emit_jmp_rel32_placeholder();
            patch_jcc_rel32(to_unordered, static_cast<int32_t>(code_buf_used_ - (to_unordered + 6)));
            emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x30000000));     // unordered: C, V
            const size_t unordered_done = emit_jmp_rel32_placeholder();
            patch_jcc_rel32(to_less, static_cast<int32_t>(code_buf_used_ - (to_less + 6)));
            emit_mov_imm32_zext(RDX, host_from_arm_nzcv(0x80000000));     // less: N
            patch_jcc_rel32(greater_done, static_cast<int32_t>(code_buf_used_ - (greater_done + 6)));
            patch_jmp_rel32(equal_done, static_cast<int32_t>(code_buf_used_ - (equal_done + 5)));
            patch_jmp_rel32(unordered_done, static_cast<int32_t>(code_buf_used_ - (unordered_done + 5)));
            emit_store32(CPU_REG, NZCV_OFF, RDX);  // RDX holds the whole nzcv_host image
            if (skip_compare) patch_jmp_rel32(skip_compare,
                static_cast<int32_t>(code_buf_used_ - (skip_compare + 5)));
            flags_in_host_ = false;
            // Defensive: clear from_sub so a future flag-setter that forgets
            // to set flags_from_sub_ doesn't read a stale value.
            flags_from_sub_ = false;
            return true;
        }
        // ── FMOV immediate (load decoded FP immediate) ──────────────
        case IROp::FP_MOVI: {
            GprScope regs(*this);
            const int bits = regs.scratch();
#ifdef FROST_CHECK_EFFECTS
            const size_t begin = code_buf_used_;
#endif
            emit_mov_const(bits, inst.fp_movi_params().bits);
            const int xd = vec_xmm(inst.dest);
            if (xd >= 0) {
                emit_vmovq_gpr_to_xmm(xd, bits);
                vec_cache_mark_dirty(inst.dest);
            } else {
                emit_store(CPU_REG, vlo_off(inst.dest), bits);
            }
            fp_zero_hi(inst.dest);
#ifdef FROST_CHECK_EFFECTS
            InstructionEffects effects;
            instruction_effects(inst, effects);  // the operands the vector cache loaded
            effects.gpr_clobbers = 1u << bits;
            effects.xmm_clobbers = 1;
            check_body(inst.arm_pc, begin, effects);
#endif
            return true;
        }
        case IROp::FCVT_S2D:
        case IROp::FCVT_D2S: {
            clobber_flags(false, /*preserve_gprs=*/true);
            // FCVT_S2D reads a single, FCVT_D2S a double. cvtss2sd (F3) / cvtsd2ss (F2) into XMM0, from the cached
            // source where there is one.
            bool src_double = (inst.op == IROp::FCVT_D2S);
            bool dst_double = (inst.op == IROp::FCVT_S2D);
            const int s = fp_resolve_operand(inst.src1, 0, src_double);
            emit_fp_scalar(0x5A, src_double, 0, s, s);
            // x86 quiets NaNs like Arm; FPCR.DN needs the interpreter step.
            const size_t special = emit_fp_nan_check(dst_double);
            // Store result to v[dest].lo (fp_store_operand: pinned dest →
            // reg-reg + dirty, else memory) and zero v_hi.
            fp_store_operand(0, inst.dest, dst_double);
            fp_zero_hi(inst.dest);
            emit_fp_cold_tail(inst, {special});
            return true;
        }
        default:
            return false;  // not handled — caller falls through
    }
}
} // namespace arm64emu
