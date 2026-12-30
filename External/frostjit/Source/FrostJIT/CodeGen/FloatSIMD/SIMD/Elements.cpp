// SIMD element ops: two-register misc, conversions, pairwise add/min/max, narrowing, TBL/TBX, INS, ZIP/UZP/TRN.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/SIMD/LaneOps.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace arm64emu {
// ── SIMD_PERMUTE pshufb control-mask builder ────────────────────────────
// Builds the two 16-byte pshufb control masks for a ZIP/UZP/TRN permutation.
// Mirrors the interpreter's permute-pairs block in Dispatch.cpp exactly:
// source A occupies bytes 0..len, source B logically bytes len..2len, and
// each output byte `o` selects one source byte. maskA/maskB are the pshufb
// controls for A and B respectively; bytes not sourced from a register get
// 0x80 (pshufb -> 0), so the two masked results POR together exactly.
// opc6 = bits[15:10] of the encoding (0x06 UZP1, 0x0A TRN1, 0x0E ZIP1,
// 0x16 UZP2, 0x1A TRN2, 0x1E ZIP2); esize = element size in bytes; q =
// 128-bit (Q=1) vs 64-bit (Q=0, only the first 8 output bytes used).
static void build_permute_masks(uint8_t opc6, int esize, bool q,
                                uint8_t maskA[16], uint8_t maskB[16]) {
    for (int k = 0; k < 16; k++) { maskA[k] = 0x80; maskB[k] = 0x80; }
    const bool part = (opc6 == 0x16 || opc6 == 0x1A || opc6 == 0x1E);
    const bool is_zip = (opc6 == 0x0E || opc6 == 0x1E);
    const bool is_uzp = (opc6 == 0x06 || opc6 == 0x16);
    int pairs = (q ? 16 : 8) / (esize * 2);
    if (pairs < 1) pairs = 1;
    const int total = pairs * 2;
    const int out_bytes = q ? 16 : 8;
    for (int oi = 0; oi < total; oi++) {
        int src_byte = 0;
        bool from_b = false;
        if (is_zip) {
            // out[2i] = A[base+i], out[2i+1] = B[base+i], base=part*pairs*esize
            src_byte = part * pairs * esize + (oi >> 1) * esize;
            from_b = (oi & 1) != 0;
        } else if (is_uzp) {
            // out[0..half) = A even/odd elements, out[half..) = B's
            const int half = total >> 1;
            const int lane = 2 * ((oi < half) ? oi : (oi - half)) + (part ? 1 : 0);
            src_byte = lane * esize;
            from_b = oi >= half;
        } else {
            // TRN: out[2i] = A[2i+part], out[2i+1] = B[2i+part]
            src_byte = (2 * (oi >> 1) + (part ? 1 : 0)) * esize;
            from_b = (oi & 1) != 0;
        }
        for (int j = 0; j < esize; j++) {
            const int out_byte = oi * esize + j;
            if (out_byte >= out_bytes) break;
            (from_b ? maskB : maskA)[out_byte] =
                static_cast<uint8_t>(src_byte + j);
        }
    }
}
// A ZIP/UZP/TRN between pinned XMMs (vector cache). A form whose result is one
// x86 unpack or shufps gets that. Full-width byte/halfword UZP uses shifts
// and a pack. Other byte/halfword permutations use pshufb masks built in
// XMM1/XMM2 through RAX. XMM0-2 are scratch, so xd may alias either input.
void FrostJIT::emit_permute_cached(uint8_t opc6, int esize, bool q, int xd, int xa, int xb,
                                   const uint8_t maskA[16], const uint8_t maskB[16]) {
    const bool part = opc6 == 0x16 || opc6 == 0x1A || opc6 == 0x1E;  // the *2 forms
    const bool zip = opc6 == 0x0E || opc6 == 0x1E;
    const bool uzp = opc6 == 0x06 || opc6 == 0x16;
    // vpunpck{l,h}{bw,wd,dq,qdq} dst, xa, xb: xa's elements in the even slots.
    auto unpack = [&](bool high, int size) {
        static constexpr uint8_t lo[4] = {0x60, 0x61, 0x62, 0x6C}, hi[4] = {0x68, 0x69, 0x6A, 0x6D};
        const int k = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
        emit_vex3(1, false, xa, 1, xd, xb, true, high ? hi[k] : lo[k]);
    };
    // A 64-bit result taken from an unpack of the low halves: bytes 0-7 (zeroing the rest) or 8-15.
    auto low_or_high_half = [&]() {
        if (!part) { emit_vec_zero_upper(xd); return; }
        emit_vex3(1, false, xd, 1, 3, xd, true, 0x73);  // vpsrldq xd, xd, 8
        emit_byte(8);
    };
    if ((q ? 16 : 8) / esize == 2) {
        // Two elements: ZIP1 = UZP1 = TRN1 = {a0, b0}, the *2 forms {a1, b1}.
        if (q) { unpack(part, 8); return; }
        unpack(false, 4);  // {a0, b0, a1, b1}
        low_or_high_half();
        return;
    }
    if (zip) {
        unpack(q && part, esize);  // Q=0: ZIP1 in bytes 0-7 of the low unpack, ZIP2 in bytes 8-15
        if (!q) low_or_high_half();
        return;
    }
    if (esize == 4) {  // Q=1 here: the 64-bit .2s forms are the two-element case
        // vshufps 0x88 = {a0, a2, b0, b2} (UZP1), 0xDD = {a1, a3, b1, b3} (UZP2);
        // TRN reorders that to {a0, b0, a2, b2} / {a1, b1, a3, b3} with vpshufd 0xD8.
        emit_vex3(1, false, xa, 0, uzp ? xd : 0, xb, true, 0xC6);
        emit_byte(part ? 0xDD : 0x88);
        if (!uzp) {
            emit_vex3(1, false, 0, 1, xd, 0, true, 0x70);  // vpshufd xd, xmm0, 0xD8
            emit_byte(0xD8);
        }
        return;
    }
    if (uzp && q && (esize == 1 || esize == 2)) {
        // Sign-extend the selected field within each word/dword, then concatenate.
        // Every lane is already representable, so the signed pack never saturates.
        auto isolate = [&](int dst, int src) {
            const uint8_t shift = esize == 1 ? 0x71 : 0x72;
            if (!part) {
                emit_vex3(1, false, dst, 1, 6, src, true, shift); // vpsllw/d
                emit_byte(8 * esize);
                src = dst;
            }
            emit_vex3(1, false, dst, 1, 4, src, true, shift);     // vpsraw/d
            emit_byte(8 * esize);
        };
        isolate(0, xa);
        isolate(1, xb);
        emit_vex3(1, false, 0, 1, xd, 1, true, esize == 1 ? 0x63 : 0x6B); // vpacksswb/dw
        return;
    }
    // Remaining byte or halfword permutations. Bytes past a 64-bit result are 0x80 in both masks, so they come out zero.
    emit_mask16(1, maskA);
    emit_mask16(2, maskB);
    emit_vex3(2, false, xa, 1, 1, 1, true, 0x00);  // vpshufb xmm1, xa, xmm1
    emit_vex3(2, false, xb, 1, 2, 2, true, 0x00);  // vpshufb xmm2, xb, xmm2
    emit_vex3(1, false, 1, 1, xd, 2, true, 0xEB);  // vpor xd, xmm1, xmm2
}
// ADDP and SMAXP/SMINP/UMAXP/UMINP: `op` of the pairs of Vn, then those of Vm. Q=0 pairs only the low halves.
void FrostJIT::emit_simd_pairs(const IRInst& inst, LaneOp op, int esize, bool q) {
    const int n = vec_source(0, inst.src1), m = vec_source(1, inst.src2), d = vec_target(0, inst.dest);
    if (esize >= 4) {
        if (!q) {
            vec_op({1, 0x62}, 2, n, m);                 // punpckldq: n0 m0 n1 m1
            vec_shuffle(0, 2, 0xEE);                    // n1 m1
        } else if (esize == 4) {
            movdqa(2, n);
            sse_fp(0xC6, 2, m); emit_byte(0x88);        // shufps: n0 n2 m0 m2
            if (n != 0) movdqa(0, n);
            sse_fp(0xC6, 0, m); emit_byte(0xDD);        // n1 n3 m1 m3
        } else {
            vec_op({1, 0x6C}, 2, n, m);                 // punpcklqdq: n0 m0
            vec_op({1, 0x6D}, 0, n, m);                 // punpckhqdq: n1 m1
        }
        vec_op(op, d, 0, 2);
    } else {
        // In a lane as wide as the pair, the upper element meets the lower one. Sign-extending the low half of that
        // lets the signed pack put the results together without saturating.
        const uint8_t shift = lane_shift(2 * esize);
        const int bits = 8 * esize;
        auto reduce = [&](int dst, int src) {
            vec_shift(shift, kShiftRight, 2, src, bits);
            vec_op(op, dst, src, 2);
            vec_shift(shift, kShiftLeft, dst, dst, bits);
            vec_shift(shift, kShiftRightSigned, dst, dst, bits);
        };
        if (q) {
            reduce(0, n);
            reduce(1, m);
        } else {
            vec_op({1, 0x6C}, 0, n, m);                 // both low halves in one register
            reduce(0, 0);
        }
        vec_op({1, static_cast<uint8_t>(esize == 1 ? 0x63 : 0x6B)}, d, 0, q ? 1 : 0);  // packsswb / packssdw
    }
    vec_commit(d, inst.dest, q);
}
bool FrostJIT::simd_xtn_inline(unsigned subop, unsigned esize) const {
    if (subop == 0) return true;  // XTN: every source size
    if (esize != 2 && esize != 4) return false;
    // SQXTN is SSE2; SQXTUN needs packusdw for 32-bit sources, UQXTN pminuw/pminud.
    return subop == 2 || (subop == 1 && esize == 2) || has_sse41();
}

bool FrostJIT::compile_simd_elements_(const IRInst& inst) {
    switch (inst.op) {
        // ── SIMD 2-REG MISC (CNT/NOT/RBIT/ABS/NEG) ───────────────────
        // imm = subop (0=CNT, 1=NOT, 2=RBIT, 3=ABS, 4=NEG); width = esize (CNT/NOT/RBIT are per byte).
        case IROp::SIMD_2REG: {
            const SimdSubopParams sp = inst.p2reg_params();
            const int esize = static_cast<int>(sp.esize);
            const int subop = static_cast<int>(sp.subop);
            const bool lookup = subop == 0 || subop == 2;
            if ((lookup || (subop == 3 && esize != 8)) && !has_ssse3()) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const int n = vec_source(3, inst.src1);  // XMM3 is free when nothing is cached
            const int d = vec_target(0, inst.dest);
            if (lookup) {
                // Each half of a byte picks from sixteen bytes: how many bits it has, or its bits in reverse.
                static constexpr uint8_t counts[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
                static constexpr uint8_t reversed[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
                emit_mask(2, 0x0F0F0F0F0F0F0F0FULL);
                vec_op({1, 0xDB}, 0, n, 2);                         // pand: the low halves
                vec_shift(lane_shift(2), kShiftRight, 1, n, 4);
                vec_op({1, 0xDB}, 1, 1, 2);                         // the high halves
                emit_mask16(2, subop == 0 ? counts : reversed);
                vec_op({2, 0x00}, 0, 2, 0);                         // pshufb
                vec_op({2, 0x00}, 1, 2, 1);
                if (subop == 2) vec_shift(lane_shift(2), kShiftLeft, 0, 0, 4);  // the low half becomes the high one
                vec_op(subop == 0 ? lane_add(1) : LaneOp{1, 0xEB}, d, 0, 1);    // paddb / por
            } else if (subop == 1) {
                vec_op({1, 0x76}, 0, 0, 0);                         // pcmpeqd: all ones
                vec_op({1, 0xEF}, d, 0, n);
            } else if (subop == 3 && esize != 8) {
                sse2_38(0x1C + lane_index(esize), d, n);            // pabsb/w/d
            } else if (subop == 3) {
                vec_shift(lane_shift(4), kShiftRightSigned, 1, n, 31);
                vec_shuffle(1, 1, 0xF5);                            // the sign of each 64-bit lane
                vec_op({1, 0xEF}, 0, n, 1);
                vec_op(lane_sub(8), d, 0, 1);                       // (x ^ sign) - sign
            } else {
                vec_op({1, 0xEF}, 0, 0, 0);
                vec_op(lane_sub(esize), d, 0, n);                   // 0 - x
            }
            vec_commit(d, inst.dest, sp.q);
            return true;
        }
        // ── SIMD CVTF (SCVTF/UCVTF/FCVTZS/FCVTZU, 32-bit lanes) ──────
        // imm = subop (0=SCVTF s32→f32, 1=UCVTF u32→f32, 2=FCVTZS f32→s32,
        // 3=FCVTZU f32→u32). width is always 4. flags_op = Q.
        case IROp::SIMD_CVTF: {
            const SimdSubopParams sp = inst.cvtf_params();
            const int subop = static_cast<int>(sp.subop);
            const int n = vec_source(2, static_cast<int>(inst.src1)), d = vec_target(0, static_cast<int>(inst.dest));
            switch (subop) {
                case 0:  // SCVTF
                    sse_fp(0x5B, d, n);           // cvtdq2ps
                    break;
                case 1: {  // UCVTF — (float)(x>>16)*65536 + (float)(x&0xFFFF)
                    // Both halves and the power-of-two scale are exact, so the
                    // add is the only rounding. (x>>1)*2+(x&1) rounded twice:
                    // 843382945 gave 0x4e491402 instead of 0x4e491403.
                    movdqa(0, n);
                    vec_shift(0x72, kShiftRight, 2, n, 16);
                    sse_fp(0x5B, 2, 2);           // cvtdq2ps xmm2, xmm2 (exact)
                    emit_mask(1, 0x4780000047800000ULL);  // 65536.0f
                    sse_fp(0x59, 2, 1);           // mulps xmm2, xmm1 (exact)
                    emit_mask(1, 0x0000FFFF0000FFFFULL);
                    sse2_op(0xDB, 0, 1);          // pand xmm0, 0xFFFF
                    sse_fp(0x5B, 0, 0);           // cvtdq2ps xmm0, xmm0 (exact)
                    sse_fp(0x58, 0, 2);           // addps xmm0, xmm2 (one rounding)
                    if (d != 0) movdqa(d, 0);
                    break;
                }
                case 2: {  // FCVTZS: truncate, saturate, NaN gives 0
                    // cvttps2dq gives INT32_MIN for a NaN and every value out of range, which is right for the negative
                    // ones. A negative result from an x without the sign bit was too large: inverting it gives INT32_MAX.
                    sse2_f3(0x5B, 0, n);                                 // cvttps2dq
                    vec_op({1, 0xDF}, 1, n, 0);                          // pandn: ~x & result
                    vec_shift(0x72, kShiftRightSigned, 1, 1, 31);
                    vec_op({1, 0xEF}, 0, 0, 1);
                    movdqa(1, n);
                    sse_fp(0xC2, 1, 1); emit_byte(7);                    // cmpordps: not a NaN
                    vec_op({1, 0xDB}, d, 0, 1);
                    break;
                }
                default: {  // FCVTZU: the same for unsigned lanes; negative values give 0
                    // `small` = cvttps2dq(x) is right below 2^31 and INT32_MIN from there on, where `big` = cvttps2dq(x - 2^31)
                    // has the lower 31 bits, or INT32_MIN itself from 2^32 on. The subtraction is exact where it is used.
                    vec_op({1, 0xEF}, 1, 1, 1);
                    movdqa(0, n);
                    sse_fp(0x5F, 0, 1);                                  // maxps with 0: negative and NaN give 0
                    vec_op({1, 0x76}, 1, 1, 1);
                    vec_shift(0x72, kShiftLeft, 1, 1, 31);
                    sse_fp(0x5B, 1, 1);                                  // cvtdq2ps: -2^31
                    sse_fp(0x58, 1, 0);                                  // addps
                    sse2_f3(0x5B, 0, 0);                                 // small
                    sse2_f3(0x5B, 1, 1);                                 // big
                    vec_shift(0x72, kShiftRightSigned, 2, 1, 31);
                    vec_op({1, 0xEB}, 1, 1, 2);                          // past 2^32: all ones
                    vec_shift(0x72, kShiftRightSigned, 2, 0, 31);
                    vec_op({1, 0xDB}, 1, 1, 2);                          // only where small gave up
                    vec_op({1, 0xEB}, d, 0, 1);
                    break;
                }
            }
            vec_commit(d, static_cast<int>(inst.dest), sp.q);
            return true;
        }
        // ── SIMD ADDP and SMAXP/SMINP/UMAXP/UMINP (pairwise) ─────────
        case IROp::SIMD_ADDP: {
            const SimdAddpParams ap = inst.addp_params();
            emit_simd_pairs(inst, lane_add(ap.esize), ap.esize, ap.q);
            return true;
        }
        case IROp::SIMD_PAIRMIN: {  // imm = 0 SMAXP, 1 SMINP, 2 UMAXP, 3 UMINP; lanes of 1, 2 or 4 bytes
            const SimdBinopParams pp = inst.pairmin_params();
            const LaneOp op = lane_min_max(!(pp.subop & 1), pp.subop >= 2, pp.esize);
            if (op.map == 2 && !has_sse41()) emit_call_interp(inst.arm_pc, false);
            else emit_simd_pairs(inst, op, pp.esize, pp.q);
            return true;
        }
        // ── SIMD XTN (XTN/SQXTUN/SQXTN/UQXTN, narrowing) — native ────
        // width = SOURCE esize (2/4/8); imm = subop (0=XTN, 1=SQXTUN,
        // 2=SQXTN, 3=UQXTN); flags_op = Q (0 → v_lo + zero v_hi, 1 → v_hi,
        // preserving v_lo). Full 128-bit source; 8 result bytes. Cache-aware (vec_inst_operands): the
        // source and Vd go through load_vec/store_vec and the result is one whole-register write.
        case IROp::SIMD_XTN: {
            const SimdSubopParams sp = inst.xtn_params();
            const int esize = static_cast<int>(sp.esize);
            const int subop = static_cast<int>(sp.subop);
            // The vector cache admits only the inline forms (vec_inst_operands); the others run as boundaries.
            if (vec_cache_active_ && !simd_xtn_inline(subop, esize)) { emit_call_interp(inst.arm_pc, false); return true; }
            if (subop != 0) clobber_flags();  // the saturation test
            load_vec(0, static_cast<int>(inst.src1));
            const bool native_sat = esize != 8 &&
                (subop == 2 || (subop == 1 && esize == 2) || has_sse41());
            if (subop != 0 && native_sat) {
                // FPSR.QC: a source lane saturates unless it equals its own
                // narrow value extended back (sign-extended for SQXTN; for
                // SQXTUN/UQXTN its upper half, sign bit included, is zero).
                // Every source lane is active. 64-bit sources interpret.
                const int half = esize * 4;
                const int shift = esize == 2 ? 0x71 : 0x72;  // word / dword
                movdqa(1, 0);
                if (subop == 2) {
                    movdqa(2, 0);
                    sse2_imm(shift, 1, 6, static_cast<uint8_t>(half));  // psll
                    sse2_imm(shift, 1, 4, static_cast<uint8_t>(half));  // psra
                } else {
                    sse2_imm(shift, 1, 2, static_cast<uint8_t>(half));  // psrl
                    sse2_op(0xEF, 2, 2);                                // pxor: zero
                }
                emit_simd_qc_unless_equal(1, 2, true);
            }
            switch (subop) {
                case 0: {  // XTN — truncate
                    if (esize != 8) {
                        // Sign-extending the low half of each lane first keeps the signed pack from saturating.
                        sse2_imm(lane_shift(esize), 0, kShiftLeft, static_cast<uint8_t>(4 * esize));
                        sse2_imm(lane_shift(esize), 0, kShiftRightSigned, static_cast<uint8_t>(4 * esize));
                        sse2_op(esize == 2 ? 0x63 : 0x6B, 0, 0);  // packsswb / packssdw
                    } else {                     // esize 8
                        sse2_op(0x70, 0, 0);      // pshufd xmm0, xmm0, 0x08
                        emit_byte(0x08);          // low 32 of each qword
                    }
                    break;
                }
                case 1: {  // SQXTUN — signed → unsigned saturating
                    if (esize == 2) {
                        sse2_op(0x67, 0, 0);      // packuswb (SSE2)
                    } else if (esize == 4) {
                        if (!has_sse41()) { emit_call_interp(inst.arm_pc, false); return true; }
                        sse2_38(0x2B, 0, 0);      // packusdw (SSE4.1)
                    } else {
                        emit_call_interp(inst.arm_pc, false);
                        return true;
                    }
                    break;
                }
                case 2: {  // SQXTN — signed → signed saturating
                    if (esize == 2) {
                        sse2_op(0x63, 0, 0);      // packsswb
                    } else if (esize == 4) {
                        sse2_op(0x6B, 0, 0);      // packssdw
                    } else {
                        emit_call_interp(inst.arm_pc, false);
                        return true;
                    }
                    break;
                }
                default: {  // UQXTN — unsigned → unsigned saturating
                    if (esize == 2) {
                        if (!has_sse41()) { emit_call_interp(inst.arm_pc, false); return true; }
                        emit_mask(1, 0x00FF00FF00FF00FFULL);
                        sse2_38(0x3A, 0, 1);      // pminuw xmm0, 0x00FF
                        sse2_op(0x67, 0, 0);      // packuswb
                    } else if (esize == 4) {
                        if (!has_sse41()) { emit_call_interp(inst.arm_pc, false); return true; }
                        emit_mask(1, 0x0000FFFF0000FFFFULL);
                        sse2_38(0x3B, 0, 1);      // pminud xmm0, 0x0000FFFF
                        sse2_imm(0x72, 0, 6, 16); // pslld 16
                        sse2_imm(0x72, 0, 4, 16); // psrad 16
                        sse2_op(0x6B, 0, 0);      // packssdw
                    } else {
                        emit_call_interp(inst.arm_pc, false);
                        return true;
                    }
                    break;
                }
            }
            // One 16-byte store at most: a later 16-byte reload cannot be forwarded from two 8-byte stores.
            vec_commit_narrow(0, static_cast<int>(inst.dest), sp.q);
            return true;
        }
        // ── SIMD TBL/TBX (vector table lookup), SSSE3 ────────────────
        // src1 = the first of nregs (1-4) table registers, which wrap past V31; src2 = indices. An index past the table gives 0,
        // or keeps the byte of Vd (TBX).
        case IROp::SIMD_TBL: {
            const SimdTblParams tp = inst.tbl_params();
            if (!has_ssse3()) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const int m = vec_source(3, static_cast<int>(inst.src2)), d = vec_target(0, static_cast<int>(inst.dest));
            const auto bytes = [](unsigned b) { return b * 0x0101010101010101ULL; };
            // pshufb takes an index's low four bits and gives 0 when bit 7 is set: adding 0x70 with saturation sets that for
            // every index from 16 on and leaves the low bits of the others. Flipping bits 4 and 5 brings the indices of another
            // table register down to 0-15 and all others above that.
            emit_mask(2, bytes(0x70));
            for (unsigned k = 0; k < tp.nregs; ++k) {
                const bool done = k + 1u == tp.nregs && !tp.is_tbx;
                const int table = vec_source(4, static_cast<int>((inst.src1 + k) & 31));
                if (k) {
                    emit_mask(1, bytes(16 * k));
                    vec_op({1, 0xEF}, 1, 1, m);
                }
                vec_op({1, 0xDC}, 1, k ? 1 : m, 2);                             // paddusb
                vec_op({2, 0x00}, k ? 1 : done ? d : 0, table, 1);              // pshufb
                if (k) vec_op({1, 0xEB}, done ? d : 0, 0, 1);
            }
            if (tp.is_tbx) {
                emit_mask(1, bytes(16u * tp.nregs));
                vec_op({1, 0xDE}, 2, 1, m);                                     // pmaxub
                vec_op({1, 0x74}, 2, 2, m);                                     // pcmpeqb: past the table
                vec_op({1, 0xDB}, 2, 2, vec_source(4, static_cast<int>(inst.dest)));
                vec_op({1, 0xEB}, d, 0, 2);
            }
            vec_commit(d, static_cast<int>(inst.dest), tp.q);
            return true;
        }
        // ── SIMD INS (element, vector → element) ───────────────────
        // Copies the element at sidx (aux) of src1 into the element at
        // didx (imm / esize) of dest; every other bit of dest is kept.
        // flags_op = Q. A cached op (vec_inst_operands): with the vector
        // cache on, one insert between the pinned XMMs; without it, a GPR
        // read-modify-write on cpu.v_lo/v_hi.
        case IROp::SIMD_INS: {
            const SimdInsParams ip = inst.ins_params();
            const int esize = static_cast<int>(ip.esize);
            if (vec_cache_active_) {
                const int xd = vec_xmm(inst.dest), xs = vec_xmm(inst.src1);
                if (xd < 0 || xs < 0 || fp_cache_active_ ||
                    (esize != 1 && esize != 2 && esize != 4 && esize != 8)) {
                    emit_call_interp(inst.arm_pc, false);
                    return true;
                }
                const int didx = static_cast<int>(ip.dst_off) / esize;
                const int sidx = static_cast<int>(ip.sidx);
                if (esize == 8) {
                    // vshufpd: lane 0 from the first source, lane 1 from the second.
                    if (didx == 0) emit_vex3(1, false, xs, 1, xd, xd, true, 0xC6);  // xd = {xs[sidx], xd[1]}
                    else emit_vex3(1, false, xd, 1, xd, xs, true, 0xC6);            // xd = {xd[0], xs[sidx]}
                    emit_byte(static_cast<uint8_t>(didx == 0 ? (sidx & 1) | 2 : (sidx & 1) << 1));
                } else if (esize == 4) {
                    emit_vex3(3, false, xd, 1, xd, xs, true, 0x21);  // vinsertps xd, xd, xs
                    emit_byte(static_cast<uint8_t>((sidx & 3) << 6 | (didx & 3) << 4));
                } else {
                    // Bytes and halfwords pass through EAX: vpextr then vpinsr.
                    flush_invalidate_host_regs(1u << RAX);
                    if (esize == 2) {
                        emit_vex3(1, false, 0, 1, RAX, xs, true, 0xC5);  // vpextrw eax, xs
                        emit_byte(static_cast<uint8_t>(sidx & 7));
                        emit_vex3(1, false, xd, 1, xd, RAX, true, 0xC4);  // vpinsrw xd, xd, eax
                        emit_byte(static_cast<uint8_t>(didx & 7));
                    } else {
                        emit_vex3(3, false, 0, 1, xs, RAX, true, 0x14);  // vpextrb eax, xs
                        emit_byte(static_cast<uint8_t>(sidx & 15));
                        emit_vex3(3, false, xd, 1, xd, RAX, true, 0x20);  // vpinsrb xd, xd, eax
                        emit_byte(static_cast<uint8_t>(didx & 15));
                    }
                }
                vec_cache_mark_dirty(static_cast<int>(inst.dest));
                return true;
            }
            const int src_byte = static_cast<int>(ip.sidx) * esize;
            const int32_t soff = vlo_off(static_cast<int>(inst.src1)) + src_byte;
            const int dst_byte = static_cast<int>(ip.dst_off);
            const int dq = dst_byte / 8;
            const int b_in_q = dst_byte % 8;               // field offset in the qword
            const int32_t doff = dq ? vhi_off(static_cast<int>(inst.dest)) : vlo_off(static_cast<int>(inst.dest));
            // Mask: keep everything except the esize-byte field at b_in_q.
            const int field_top = b_in_q * 8 + esize * 8;
            const uint64_t keep_high = (field_top < 64) ? (~0ULL << field_top) : 0;
            const uint64_t keep_low = (b_in_q == 0) ? 0 : (~0ULL >> (64 - b_in_q * 8));
            const uint64_t mask = keep_high | keep_low;
            clobber_flags();
            flush_invalidate_host_regs((1u << RAX) | (1u << RCX) | (1u << RDX));
            // Source element → RCX (zero-extended), shifted to its dest field.
            switch (esize) {
                case 1: emit_load8(RCX, CPU_REG, soff); break;
                case 2: emit_load16(RCX, CPU_REG, soff); break;
                case 4: emit_load32(RCX, CPU_REG, soff); break;
                default: emit_load(RCX, CPU_REG, soff); break;
            }
            emit_shift_imm8(RCX, 4, static_cast<uint8_t>(b_in_q * 8));
            emit_load(RAX, CPU_REG, doff);                 // dest qword
            emit_mov_imm64(RDX, mask);
            emit_and_reg(RAX, RDX);                        // dest & mask (clear field)
            emit_or_reg(RAX, RCX);                         // | element << shift
            emit_store(CPU_REG, doff, RAX);
            return true;
        }
        // ── SIMD PERMUTE (ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2) ──────────────
        // Element-wise permute of two source vectors. imm = opc6
        // (0x06 UZP1, 0x0A TRN1, 0x0E ZIP1, 0x16 UZP2, 0x1A TRN2, 0x1E
        // ZIP2). A cached op (vec_inst_operands): with the vector cache on
        // it works between the pinned XMMs (unpack/shufps forms, else
        // a shift and pack or pshufb masks in XMM1/XMM2). Without it, the memory
        // path reads cpu.v_lo/v_hi, so all XMM regs are free scratch;
        // it needs SSSE3 (pshufb): the two 16-byte control masks select
        // bytes from each source (0x80 elsewhere -> 0) and the masked
        // halves POR together. XMM0=A, XMM1=B, XMM2/3=maskA/maskB.
        case IROp::SIMD_PERMUTE: {
            const SimdBinopParams pp = inst.permute_params();
            const int esize = static_cast<int>(pp.esize);
            const bool q = pp.q;
            uint8_t maskA[16], maskB[16];
            build_permute_masks(static_cast<uint8_t>(pp.subop), esize, q,
                                maskA, maskB);
            if (vec_cache_active_) {
                const int xd = vec_xmm(inst.dest), xa = vec_xmm(inst.src1), xb = vec_xmm(inst.src2);
                if (xd < 0 || xa < 0 || xb < 0 || fp_cache_active_) {
                    emit_call_interp(inst.arm_pc, false);
                    return true;
                }
                emit_permute_cached(static_cast<uint8_t>(pp.subop), esize, q, xd, xa, xb, maskA, maskB);
                vec_cache_mark_dirty(static_cast<int>(inst.dest));
                return true;
            }
            if (!has_ssse3()) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            clobber_flags();
            load_vec(0, static_cast<int>(inst.src1));   // X0 = A
            load_vec(1, static_cast<int>(inst.src2));   // X1 = B
            emit_mask16(2, maskA);
            emit_mask16(3, maskB);
            sse2_38(0x00, 0, 2);   // X0 = pshufb(A, maskA)
            sse2_38(0x00, 1, 3);   // X1 = pshufb(B, maskB)
            sse2_op(0xEB, 0, 1);   // X0 |= X1
            store_vec(0, static_cast<int>(inst.dest), q);
            return true;
        }
        default:
            return false;
    }
}
}  // namespace arm64emu
