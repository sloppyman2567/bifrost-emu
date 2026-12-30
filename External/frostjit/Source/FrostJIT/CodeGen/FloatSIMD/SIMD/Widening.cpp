// SIMD absolute difference, widening/narrowing arithmetic and by-element multiply.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/SIMD/LaneOps.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace arm64emu {
bool FrostJIT::simd_shrn_sat_inline(const SimdShrnSatParams& p) const {
    // Packing 32-bit lanes to unsigned and the minimum of unsigned lanes are SSE4.1.
    const bool uns_src = p.subop == 1 || p.subop == 3, uns_dst = p.subop != 0 && p.subop != 2;
    return (p.esize == 2 || p.esize == 4) && p.shift >= 1 && p.shift <= p.esize * 4 &&
           (has_sse41() || !(uns_src || (p.esize == 4 && uns_dst)));
}
bool FrostJIT::simd_mul_elem_inline(const SimdMulElemParams& p) const {
    return (p.esize == 2 || p.esize == 4) && p.subop <= 8 && has_sse41();
}
bool FrostJIT::compile_simd_widening_(const IRInst& inst) {
    switch (inst.op) {
        // ── SIMD ABD and ABDL (absolute difference) ──────────────────
        // ABD: SABD/UABD, imm = 0/1. ABDL: SABDL/UABDL/SABAL/UABAL, imm = 0-3, each difference widened to twice the lane, the
        // last two added to Vd; Q takes the upper halves of both sources. width = source lane, 1/2/4 bytes.
        // |a - b| = max - min, which cannot wrap.
        case IROp::SIMD_ABD:
        case IROp::SIMD_ABDL: {
            const bool widens = inst.op == IROp::SIMD_ABDL;
            const SimdSubopParams sp = widens ? inst.abdl_params() : inst.abd_params();
            const int esize = static_cast<int>(sp.esize);
            const bool uns = sp.subop & 1;
            const LaneOp max = lane_min_max(true, uns, esize), min = lane_min_max(false, uns, esize);
            if ((max.map == 2 || widens) && !has_sse41()) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const int dest = static_cast<int>(inst.dest), d = vec_target(2, dest);
            const int n = vec_source(0, static_cast<int>(inst.src1)), m = vec_source(1, static_cast<int>(inst.src2));
            vec_op(max, 2, n, m);
            vec_op(min, 0, n, m);
            if (!widens) {
                vec_op(lane_sub(esize), d, 2, 0);
                vec_commit(d, dest, sp.q);
                return true;
            }
            vec_op(lane_sub(esize), 2, 2, 0);
            if (sp.q) sse2_imm(kByteShift, 2, kBytesRight, 8);
            const bool accumulates = sp.subop >= 2;
            sse2_38(0x30 + (esize == 1 ? 0 : esize == 2 ? 3 : 5), accumulates ? 2 : d, 2);  // pmovzxbw/wd/dq
            if (accumulates) vec_op(lane_add(2 * esize), d, 2, vec_source(0, dest));
            vec_commit(d, dest, true);
            return true;
        }
        // ── SIMD ADDW (SADDW/UADDW/SSUBW/USUBW — wide op + narrow src) ─
        // width = SOURCE esize (2/4); imm = subop (bit13=sub, bit29=uns);
        // flags_op = Q (source-half select). Dest/Vn always full 128.
        case IROp::SIMD_ADDW: {
            if (vec_cache_active_ || !has_sse41()) {
                emit_call_interp(inst.arm_pc, false); return true;
            }
            const SimdSubopParams sp = inst.addw_params();
            const int esize = static_cast<int>(sp.esize);   // src esize
            const bool q = sp.q;
            const int subop = static_cast<int>(sp.subop);
            const bool is_sub = (subop & 2) != 0;
            const bool is_uns = (subop & 1) != 0;
            clobber_flags();
            load_vec(0, static_cast<int>(inst.src1));   // wide Vn
            load_vec(1, static_cast<int>(inst.src2));   // narrow Vm
            if (q) sse2_imm(0x73, 1, 3, 8);             // psrldq (/3!): Q=1 takes high half
            // Extend narrow → wide lanes
            if (esize == 2) sse2_38(is_uns ? 0x33 : 0x23, 1, 1); // pmovzx/pmovsxwd
            else            sse2_38(is_uns ? 0x35 : 0x25, 1, 1); // pmovzx/pmovsxdq
            // Wide add/sub (dest width = 2*esize: 4→dword padd/psub, 8→q)
            if (esize == 2)
                sse2_op(is_sub ? 0xFA : 0xFE, 0, 1);    // psubd/paddd
            else
                sse2_op(is_sub ? 0xFB : 0xD4, 0, 1);    // psubq/paddq
            store_vec(0, static_cast<int>(inst.dest), true);
            return true;
        }
        // ── SIMD ADDHN (ADDHN/RADDHN/SUBHN/RSUBHN — narrow high half) ──
        // width = INPUT esize (2/4/8); imm = subop (0=ADDHN, 1=RADDHN,
        // 2=SUBHN, 3=RSUBHN); flags_op = Q (DEST-half select). Sources
        // always full 128-bit.
        case IROp::SIMD_ADDHN: {
            const SimdSubopParams sp = inst.addhn_params();
            const int esize = static_cast<int>(sp.esize), half = esize * 4;
            const bool is_sub = sp.subop & 2, round = sp.subop & 1;
            const int n = vec_source(0, static_cast<int>(inst.src1)), m = vec_source(1, static_cast<int>(inst.src2));
            vec_op(is_sub ? lane_sub(esize) : lane_add(esize), 0, n, m);
            if (round) {  // plus half of the lowest bit that stays
                vec_op({1, 0x76}, 1, 1, 1);
                sse2_imm(lane_shift(esize), 1, kShiftRight, static_cast<uint8_t>(2 * half - 1));  // 1 in every lane
                sse2_imm(lane_shift(esize), 1, kShiftLeft, static_cast<uint8_t>(half - 1));
                vec_op(lane_add(esize), 0, 0, 1);
            }
            if (esize == 8) {
                vec_shuffle(0, 0, 0x0D);                  // the upper words
            } else {
                // With the sign the upper halves always fit the signed pack.
                sse2_imm(lane_shift(esize), 0, kShiftRightSigned, static_cast<uint8_t>(half));
                sse2_op(esize == 2 ? 0x63 : 0x6B, 0, 0);  // packsswb / packssdw
            }
            vec_commit_narrow(0, static_cast<int>(inst.dest), sp.q);
            return true;
        }
        // ── SIMD SHRN_SAT (SQSHRN/UQSHRN/SQRSHRN/UQRSHRN/SQSHRUN/SQRSHRUN) ──
        // width = SOURCE esize (2/4), imm = subop | (shift << 8), flags_op = Q: all
        // lanes of the full 128-bit source are used, Q picks the destination half
        // (0 = v_lo + zeroed v_hi, 1 = v_hi, v_lo kept). subop 0 SQSHRN, 1 UQSHRN, 2 SQRSHRN,
        // 3 UQRSHRN, 4 SQSHRUN, 5 SQRSHRUN.
        // The result is the exact value (x + round) >> shift saturated to the destination,
        // so the rounding must not wrap in the source width: with an arithmetic (signed
        // source) or logical (unsigned source) shift, (x + 2^(s-1)) >> s equals
        // (x >> s) + ((x >> (s-1)) & 1), which cannot overflow. FPSR.QC is set when any lane
        // saturates: its upper half then differs from what the narrow result extends to.
        case IROp::SIMD_SHRN_SAT: {
            const SimdShrnSatParams sp = inst.shrn_sat_params();
            const int esize = static_cast<int>(sp.esize), half = esize * 4;
            const int subop = static_cast<int>(sp.subop), shift = static_cast<int>(sp.shift);
            const bool round = subop == 2 || subop == 3 || subop == 5;
            const bool uns_src = subop == 1 || subop == 3;
            const bool uns_dst = subop != 0 && subop != 2;
            if (!simd_shrn_sat_inline(sp)) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            clobber_flags();                                // the saturation test
            const uint8_t group = lane_shift(esize);
            const int n = vec_source(2, static_cast<int>(inst.src1));
            vec_shift(group, uns_src ? kShiftRight : kShiftRightSigned, 0, n, shift);
            if (round) {                                    // the last bit shifted out, alone at the bottom of its lane
                vec_shift(group, kShiftLeft, 1, n, 2 * half - shift);
                vec_shift(group, kShiftRight, 1, 1, 2 * half - 1);
                vec_op(lane_add(esize), 0, 0, 1);
            }
            if (uns_dst) {
                vec_shift(group, kShiftRight, 1, 0, half);  // fits only with an upper half of zero
            } else {
                vec_shift(group, kShiftLeft, 1, 0, half);
                vec_shift(group, kShiftRightSigned, 1, 1, half);
                vec_op({1, 0xEF}, 1, 1, 0);                 // the low half sign-extended, against the whole
            }
            if (has_sse41()) {
                emit_simd_qc_if_nonzero(1);
            } else {
                vec_op({1, 0xEF}, 2, 2, 2);
                emit_simd_qc_unless_equal(1, 2, true);
            }
            if (uns_src) {                                  // the pack below takes its lanes as signed
                vec_op({1, 0x76}, 1, 1, 1);
                vec_shift(group, kShiftRight, 1, 1, half);
                vec_op(lane_min_max(false, true, esize), 0, 0, 1);
            }
            if (esize == 4 && uns_dst) sse2_38(0x2B, 0, 0);                       // packusdw
            else sse2_op(esize == 4 ? 0x6B : uns_dst ? 0x67 : 0x63, 0, 0);        // packssdw / packuswb / packsswb
            vec_commit_narrow(0, static_cast<int>(inst.dest), sp.q);
            return true;
        }
        // ── SIMD MUL_ELEM (integer vector x indexed element) ──────────
        // width = SOURCE esize; imm = subop | (idx << 8); flags_op = Q.
        // subop: 0=MUL 1=MLA 2=MLS 3=SMULL 4=UMULL 5=SMLAL 6=UMLAL
        //        7=SMLSL 8=UMLSL 9=SQDMULH 10=SQRDMULH 11=SQDMULL
        // The saturating forms (9-11) have a kind of their own in native_simd.txt.
        case IROp::SIMD_MUL_ELEM: {
            const SimdMulElemParams mp = inst.mul_elem_params();
            const int esize = static_cast<int>(mp.esize);
            const int subop = static_cast<int>(mp.subop);
            const int idx = static_cast<int>(mp.lane);
            if (!simd_mul_elem_inline(mp)) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const bool widen = subop >= 3;
            const bool uns = widen && !(subop & 1);
            const bool accumulates = subop == 1 || subop == 2 || subop >= 5;
            const bool subtracts = subop == 2 || subop >= 7;
            const int dest = static_cast<int>(inst.dest), d = vec_target(0, dest);
            int n = vec_source(0, static_cast<int>(inst.src1));
            const int m = vec_source(1, static_cast<int>(inst.src2));
            if (esize == 4) {
                vec_shuffle(1, m, static_cast<uint8_t>(idx * 0x55));
            } else if (idx == 0 && has_avx2()) {
                emit_vex3(2, false, 0, 1, 1, m, true, 0x79);             // vpbroadcastw
            } else {
                const uint8_t order = static_cast<uint8_t>((idx & 3) * 0x55);
                if (idx < 4) sse_f2(0x70, 1, m);                         // pshuflw
                else sse2_f3(0x70, 1, m);                                // pshufhw
                emit_byte(order);
                vec_shuffle(1, 1, idx < 4 ? 0x00 : 0xEE);
            }
            if (widen) {                                                 // Q takes the upper half of Vn
                if (mp.q) {
                    vec_shift(kByteShift, kBytesRight, 0, n, 8);
                    n = 0;
                }
                // Signed halfwords paired with zeros are what pmaddwd multiplies and adds. The 32-bit multiplies read every other
                // word, so the broadcast needs widening only for unsigned halfwords.
                sse2_38(esize == 2 ? 0x33 : 0x35, 0, n);                 // pmovzxwd / pmovzxdq
                if (esize == 2 && uns) sse2_38(0x33, 1, 1);
                n = 0;
            }
            LaneOp multiply{2, 0x40};                                    // pmulld
            if (esize == 2 && !uns) multiply = {1, static_cast<uint8_t>(widen ? 0xF5 : 0xD5)};  // pmaddwd / pmullw
            else if (widen && esize == 4) multiply = uns ? LaneOp{1, 0xF4} : LaneOp{2, 0x28};   // pmuludq / pmuldq
            vec_op(multiply, accumulates ? 0 : d, n, 1);
            if (accumulates) {
                const int lane = widen ? esize * 2 : esize;
                const int old = vec_source(1, dest);
                if (subtracts) {
                    vec_op(lane_sub(lane), d == 0 ? 1 : d, old, 0);
                    if (d == 0) movdqa(0, 1);
                } else {
                    vec_op(lane_add(lane), d, 0, old);
                }
            }
            vec_commit(d, dest, widen || mp.q);
            return true;
        }
        default:
            return false;
    }
}
}  // namespace arm64emu
