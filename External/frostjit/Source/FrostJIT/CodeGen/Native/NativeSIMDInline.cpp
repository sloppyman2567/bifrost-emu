// Inline bodies for the hot SIMD_NATIVE_EXTRA kinds. Each matches its
// run<KIND> helper in NativeSIMD.cpp lane for lane; the generated
// jit_native_simd_gen fixture checks both against QEMU. Every source is
// loaded before Vd is written, so aliased registers keep the helper's
// semantics. Cache-compatible bodies use XMM0-2 (or those registers' YMM
// halves) and cache-aware vector loads/stores. The sixteen-byte SatRoundShift
// uses XMM0-3 and is not cache compatible.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/CodeGen/Native/HalfSIMD.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/SIMD/LaneOps.hpp"
namespace arm64emu {
namespace {
bool shift_lanes_inlinable(uint32_t w) {
    // USHL/SSHL with 32- or 64-bit lanes; 8/16-bit lanes have no x86
    // variable shift below AVX-512BW.
    return ((w >> 22) & 3) >= 2;
}
}  // namespace

bool FrostJIT::native_simd_inlinable(uint32_t w) const {
    switch (classify_native_simd(w)) {
        case NativeSimdKind::Extract:
        case NativeSimdKind::CompareFp:
        case NativeSimdKind::CompareZeroFp:
        case NativeSimdKind::ImmediateFp:
        case NativeSimdKind::Reverse:
        case NativeSimdKind::HalvingAdd:
        case NativeSimdKind::TestBits:
        case NativeSimdKind::WidenShift:
        case NativeSimdKind::WidenHigh:
        case NativeSimdKind::NarrowShift:
        case NativeSimdKind::WidenFp:
        case NativeSimdKind::NarrowFp:
        case NativeSimdKind::Sha3:
        case NativeSimdKind::Dot:
            return true;
        case NativeSimdKind::Select:
        case NativeSimdKind::Dup:
        case NativeSimdKind::ReduceAdd:
            return true;
        case NativeSimdKind::Insert:
        case NativeSimdKind::PairwiseFp:
            return has_sse41();                          // pinsr/insertps; SSE4.1 implies haddps
        case NativeSimdKind::CompareZeroInt:
            // CMEQ on 64-bit lanes uses SSE2 dword compares; the ordered tests need pcmpgtq.
            return ((w >> 22) & 3) != 3 || (((w >> 12) & 31) == 9 && !((w >> 29) & 1)) || has_sse42();
        case NativeSimdKind::RoundShift:
            // The scalar D form takes the helper, as does a signed 64-bit shift, which
            // would need an arithmetic qword shift (AVX-512).
            return !((w >> 28) & 1) && !(((w >> 19) & 15) >= 8 && !((w >> 29) & 1));
        case NativeSimdKind::AbsDiffAcc: {
            // |a-b| = max - min: pmaxub/pmaxsw are SSE2, the other lane types SSE4.1.
            const unsigned lane = (w >> 22) & 3;
            return ((w >> 29) & 1) ? (lane == 0 || has_sse41()) : (lane == 1 || has_sse41());
        }
        case NativeSimdKind::MultiplyAdd:
            return ((w >> 22) & 3) != 2 || has_sse41();  // .4s/.2s need pmulld
        case NativeSimdKind::WidenThree:
            return has_sse41();                          // pmovsx/pmovzx, pmulld, pmuldq
        case NativeSimdKind::PairLong:
            return ((w >> 22) & 3) != 2 || has_sse41();  // 32-bit lanes widen with pmovsxdq
        case NativeSimdKind::RoundFp:
            // FRINTN/M/P/Z map to ROUNDPS modes; FRINTA/I/X (U=1) need ties-away
            // or FPCR.RMode and keep the helper.
            return !((w >> 29) & 1) && has_sse41();
        case NativeSimdKind::RoundConvertFp:
            // FCVTN/P/M on the single-precision arrangements. FCVTA rounds ties
            // away from zero, which no ROUNDPS mode does, and .2d has no SSE
            // conversion to 64-bit integers; both keep the helper.
            return !((w >> 22) & 1) && (w & 0x9FBFFC00u) != 0x0E21C800u;
        case NativeSimdKind::HalfFp:
            return cpu_features_.has_f16c();
        case NativeSimdKind::Sha1:
            // SHA1SU0 and SHA1H are plain SSE2; the rest need the SHA extensions.
            return has_sha() || (w & 0xFFE0FC00u) == 0x5E003000u || (w & 0xFFFFFC00u) == 0x5E280800u;
        case NativeSimdKind::Sha256:
            return has_sha();
        case NativeSimdKind::HalfSimd:
        case NativeSimdKind::HalfScalar:
            return has_avx2() && has_fma3() && cpu_features_.has_f16c() && half_plan(w).op != HalfPlan::None;
        case NativeSimdKind::Complex:
            return ((w >> 22) & 3) >= 2 && has_fma3();   // .2s, .4s and .2d; half precision keeps the helper
        case NativeSimdKind::VariableShift:
            return has_avx2() && shift_lanes_inlinable(w);
        case NativeSimdKind::FixedConvert:
            return !((w >> 22) & 1);                      // .2s/.4s; .2d keeps the helper
        case NativeSimdKind::SatAddSub:
            // The .2s/.4s arrangements; .2d and the scalar forms keep the helper.
            return !((w >> 28) & 1) && ((w >> 22) & 3) == 2 && has_sse41();
        case NativeSimdKind::SatMulHigh:
            return !((w >> 28) & 1) && has_sse41();      // the vector forms: pmulhrsw, pmuldq
        case NativeSimdKind::SatRoundShift: {
            // The byte and halfword vector forms, and SRSHL/URSHL .2s/.4s. The saturating word forms (opcode
            // bit 11), the 64-bit lanes and the scalar forms keep the helper.
            const unsigned lane = (w >> 22) & 3;
            return !((w >> 28) & 1) && (lane < 2 || (lane == 2 && !((w >> 11) & 1))) && has_avx2();
        }
        case NativeSimdKind::Reciprocal:
            return !((w >> 22) & 1) && has_fma3();       // .2s/.4s; .2d keeps the helper
        case NativeSimdKind::AcrossLong:
            return ((w >> 22) & 3) == 0 && ((w >> 29) & 1);  // UADDLV of bytes, which ends every popcount
        case NativeSimdKind::AcrossMinMax:
        case NativeSimdKind::PairFp:
            return has_sse41();
        case NativeSimdKind::PairScalar:
            // ADDP Dd and FADDP; the FP max/min pairs keep the helper.
            return !((w >> 29) & 1) || ((w >> 12) & 31) == 0x0D;
        default:
            return false;
    }
}

bool FrostJIT::native_simd_cache_compatible(uint32_t w) const {
    // A sixteen-byte SatRoundShift borrows XMM3. Every other inline body confines scratch to XMM0-2 and accesses
    // architectural vectors through load/store_vec.
    const NativeSimdKind kind = classify_native_simd(w);
    const bool sixteen_bytes = kind == NativeSimdKind::SatRoundShift && ((w >> 30) & 1) && !((w >> 22) & 3);
    return native_simd_inlinable(w) && !sixteen_bytes;
}

bool FrostJIT::emit_native_simd_inline(const IRInst& inst) {
    const uint32_t w = inst.native_simd_opcode();
    if (!native_simd_inlinable(w)) return false;
    const int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    const bool q = (w >> 30) & 1, u = (w >> 29) & 1;
    const unsigned sz = (w >> 22) & 3;
    // cmpps/cmppd dst, src, predicate. 0 EQ_OQ, 1 LT_OS, 2 LE_OS: an
    // unordered (NaN) lane compares false, as on ARM.
    auto fp_compare = [&](int dst, int src, uint8_t predicate, bool is_double) {
        if (is_double) sse2_op(0xC2, dst, src);
        else sse_fp(0xC2, dst, src);
        emit_byte(predicate);
    };
    // With its operands held by the vector cache, an integer body below names the allocator's registers in VEX forms
    // instead of copying them through scratch (the cache needs FMA3, so AVX is there). XMM0-1 stay the only scratch,
    // and Vd is written only once every source has been read. xm means Vm only for the kinds that have one.
    const int xd = vec_xmm(rd), xn = vec_xmm(rn), xm = vec_xmm(rm);
    const bool held = !fp_cache_active_ && xd >= 0 && xn >= 0;
    auto vex = [&](int map, uint8_t op, int dest, int a, int b) { emit_vex3(map, false, a, 1, dest, b, true, op); };
    // The shift-by-immediate group (66 0F 71/72/73 /digit ib) names its destination in VEX.vvvv.
    auto vex_shift = [&](uint8_t op, int digit, int dest, int src, unsigned count) {
        emit_vex3(1, false, dest, 1, digit, src, true, op);
        emit_byte(static_cast<uint8_t>(count));
    };
    // A SHA extension instruction: 0F 38 op, without a prefix.
    auto sha_op = [&](uint8_t op, int dst, int src) {
        emit_xmm_rex(dst, src);
        emit_byte(0x0F); emit_byte(0x38); emit_byte(op);
        modrm3(dst, src);
    };
    auto held_result = [&](bool full) {
        if (!full) emit_vec_zero_upper(xd);
        vec_cache_mark_dirty(rd);
        return true;
    };
    switch (classify_native_simd(w)) {
        case NativeSimdKind::WidenShift:
        case NativeSimdKind::WidenHigh: {
            const bool high = classify_native_simd(w) == NativeSimdKind::WidenHigh;
            const unsigned h = (w >> 19) & 15;
            const unsigned lane = high ? sz : 31u - __builtin_clz(h);
            const unsigned bits = 8u << lane;
            const unsigned shift = high ? bits : ((w >> 16) & 127) - bits;
            if (held) {
                int source = xn;
                if (q) { vex_shift(0x73, 3, 0, xn, 8); source = 0; }        // vpsrldq: upper half
                const int widen = (!high && !u ? 0x20 : 0x30) + (lane == 0 ? 0 : lane == 1 ? 3 : 5);
                vex(2, static_cast<uint8_t>(widen), xd, 0, source);          // vpmov{s,z}x{bw,wd,dq}
                if (shift) vex_shift(static_cast<uint8_t>(0x71 + lane), 6, xd, xd, shift);
                return held_result(true);
            }
            load_vec(0, rn);
            if (q) sse2_imm(0x73, 0, 3, 8);     // selected upper half
            sse2_op(0xEF, 1, 1);
            if (!high && !u)
                sse2_op(0x64 + lane, 1, 0);     // 0 > source: sign extension
            sse2_op(lane == 0 ? 0x60 : lane == 1 ? 0x61 : 0x62, 0, 1);
            if (shift) sse2_imm(0x71 + lane, 0, 6, static_cast<uint8_t>(shift));
            store_vec(0, rd, true);              // Q selects input half, not result width
            return true;
        }
        case NativeSimdKind::NarrowShift: {
            const unsigned lane = 31u - __builtin_clz((w >> 19) & 15);
            const unsigned bits = 8u << lane;
            const unsigned shift = 2 * bits - ((w >> 16) & 127);
            load_vec(0, rn);
            if ((w >> 11) & 1) {
                // RSHRN: (x >> shift) + ((x >> (shift - 1)) & 1) in the source lanes; the
                // sum never exceeds the lane, unlike adding the rounding constant first.
                movdqa(2, 0);
                if (shift > 1) sse2_imm(0x71 + lane, 2, 2, static_cast<uint8_t>(shift - 1));
                sse2_op(0x76, 1, 1);
                sse2_imm(0x71 + lane, 1, 2, static_cast<uint8_t>(2 * bits - 1));  // 1 per lane
                sse2_op(0xDB, 2, 1);
                sse2_imm(0x71 + lane, 0, 2, static_cast<uint8_t>(shift));
                sse2_op(lane == 0 ? 0xFD : lane == 1 ? 0xFE : 0xD4, 0, 2);
            } else {
                sse2_imm(0x71 + lane, 0, 2, static_cast<uint8_t>(shift));
            }
            if (lane == 0) {
                sse2_op(0x76, 1, 1);            // all ones
                sse2_imm(0x71, 1, 2, 8);        // mask to unsigned byte before packing
                sse2_op(0xDB, 0, 1);
                sse2_op(0x67, 0, 0);            // packuswb (no saturation after mask)
            } else if (lane == 1) {
                sse2_imm(0x72, 0, 6, 16);
                sse2_imm(0x72, 0, 4, 16);       // sign extend retained halfword
                sse2_op(0x6B, 0, 0);            // packssdw
            } else {
                sse2_op(0x70, 0, 0); emit_byte(0x88); // low dword of each qword
            }
            if (q) {
                load_vec(1, rd);
                sse2_op(0x6C, 1, 0);            // preserved low half + narrowed high half
                store_vec(1, rd, true);
            } else store_vec(0, rd, false);
            return true;
        }
        case NativeSimdKind::WidenFp:
        case NativeSimdKind::NarrowFp:
        case NativeSimdKind::HalfFp: {
            const auto kind = classify_native_simd(w);
            const bool half = kind == NativeSimdKind::HalfFp;
            const bool widen = kind == NativeSimdKind::WidenFp || (half && (w & 0x1000));
            clobber_flags();
            load_vec(0, rn);
            if (widen && q) sse2_imm(0x73, 0, 3, 8);
            SimdFpGuard special_done;
            if (widen) {
                if (half) emit_vex3(2, false, 0, 1, 0, 0, true, 0x13); // vcvtph2ps
                else sse_fp(0x5A, 0, 0);                              // cvtps2pd
                special_done = emit_simd_fp_nan_guard(inst, half ? 4 : 8, true);
                store_vec(0, rd, true);
            } else {
                // Guard original FP lanes before narrowing. A NaN step sees
                // the original aliased inputs and implements FPCR.DN/payloads.
                special_done = emit_simd_fp_nan_guard(inst, half ? 4 : 8, true);
                if (half) {
                    emit_vex3(3, false, 0, 1, 0, 0, true, 0x1D); // vcvtps2ph
                    emit_byte(4);                              // round as MXCSR.RC says
                } else sse2_op(0x5A, 0, 0);                    // cvtpd2ps
                if (q) {
                    load_vec(1, rd);
                    sse2_op(0x6C, 1, 0);
                    store_vec(1, rd, true);
                } else store_vec(0, rd, false);
            }
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::Extract: {
            const uint8_t off = (w >> 11) & 15;
            if (held && xm >= 0) {
                if (q) {
                    vex(3, 0x0F, xd, xm, xn);                                // vpalignr: (Vm:Vn) >> off bytes
                    emit_byte(off);
                } else {
                    vex(1, 0x6C, 0, xn, xm);                                 // vpunpcklqdq: Vn.8B : Vm.8B
                    vex_shift(0x73, 3, xd, 0, off);                          // vpsrldq
                }
                return held_result(q);
            }
            if (q) {
                load_vec(0, rn);
                load_vec(1, rm);
                sse2_imm(0x73, 0, 3, off);                      // psrldq xmm0, off
                sse2_imm(0x73, 1, 7, static_cast<uint8_t>(16 - off));  // pslldq xmm1, 16-off
                sse2_op(0xEB, 0, 1);                             // por
            } else {
                load_vec(0, rn);
                load_vec(1, rm);
                sse2_op(0x6C, 0, 1);                            // Vn.8B : Vm.8B
                sse2_imm(0x73, 0, 3, off);                      // psrldq xmm0, off
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::CompareFp: {
            const bool is_double = (w >> 22) & 1;
            load_vec(0, rn);
            load_vec(1, rm);
            if (!u) { fp_compare(0, 1, 0, is_double); store_vec(0, rd, q); }  // FCMEQ
            else {
                // FCMGE n>=m is m<=n; FCMGT n>m is m<n.
                fp_compare(1, 0, (w >> 23) & 1 ? 1 : 2, is_double);
                store_vec(1, rd, q);
            }
            return true;
        }
        case NativeSimdKind::CompareZeroFp: {
            const bool is_double = (w >> 22) & 1;
            const unsigned c = (w >> 12) & 3;  // 0 GT/GE, 1 EQ/LE, 2 LT
            load_vec(0, rn);
            sse2_op(0xEF, 1, 1);                                 // pxor xmm1: +0.0
            if (c == 0) {                                        // 0<n (GT), 0<=n (GE)
                fp_compare(1, 0, u ? 2 : 1, is_double);
                store_vec(1, rd, q);
            } else {                                             // n==0, n<=0, n<0
                fp_compare(0, 1, c == 2 ? 1 : (u ? 2 : 0), is_double);
                store_vec(0, rd, q);
            }
            return true;
        }
        case NativeSimdKind::CompareZeroInt: {
            // Opcode bits 16:12: 8 GT (GE when U), 9 EQ (LE when U), 10 LT. GE and LE are
            // the inverse of LT and GT.
            const unsigned opc = (w >> 12) & 31;
            load_vec(0, rn);
            sse2_op(0xEF, 1, 1);
            if (opc == 9 && !u) {
                if (sz < 3) {
                    sse2_op(0x74 + static_cast<int>(sz), 0, 1);  // pcmpeq{b,w,d}
                } else {
                    // 64-bit lanes with SSE2: both dwords of a lane must be zero.
                    sse2_op(0x76, 0, 1);                         // pcmpeqd
                    sse2_op(0x70, 1, 0); emit_byte(0xB1);        // pshufd xmm1, xmm0: swap dwords
                    sse2_op(0xDB, 0, 1);                         // pand
                }
                store_vec(0, rd, q);
                return true;
            }
            const bool less = opc == 10 || (opc == 8 && u);      // CMLT, CMGE (inverted)
            const int result = less ? 1 : 0;
            if (sz < 3) sse2_op(0x64 + static_cast<int>(sz), less ? 1 : 0, less ? 0 : 1);  // pcmpgt{b,w,d}
            else sse2_38(0x37, less ? 1 : 0, less ? 0 : 1);                                // pcmpgtq
            if (u) {
                sse2_op(0x76, 2, 2);
                sse2_op(0xEF, result, 2);                        // invert
            }
            store_vec(result, rd, q);
            return true;
        }
        case NativeSimdKind::ImmediateFp: {
            const unsigned imm = (((w >> 16) & 7) << 5) | ((w >> 5) & 31);
            uint64_t value;
            if (u) {
                value = (uint64_t(imm & 63) << 48) | (uint64_t(imm & 128) << 56) |
                        ((imm & 64) ? 0x3FC0000000000000ULL : 0x4000000000000000ULL);
            } else {
                const uint64_t single = (uint64_t(imm & 63) << 19) | (uint64_t(imm & 128) << 24) |
                                        ((imm & 64) ? 0x3E000000ULL : 0x40000000ULL);
                value = single | (single << 32);
            }
            emit_mask(0, value);
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::Reverse: {
            // REV64/REV32/REV16 reverse the elements of each 8-, 4- or 2-byte container.
            const unsigned container = (w & 0x1000) ? 2 : u ? 4 : 8;
            load_vec(0, rn);
            if (container == 8 && sz == 2) {
                sse2_op(0x70, 0, 0); emit_byte(0xB1);            // pshufd: swap dwords
            } else {
                if (container != 2) {                            // reorder the words of each container
                    const uint8_t order = container == 8 ? 0x1B : 0xB1;
                    sse_f2(0x70, 0, 0); emit_byte(order);        // pshuflw
                    sse2_f3(0x70, 0, 0); emit_byte(order);       // pshufhw
                }
                if (sz == 0) {                                   // then swap bytes in words
                    movdqa(1, 0);
                    sse2_imm(0x71, 0, 6, 8);                     // psllw xmm0, 8
                    sse2_imm(0x71, 1, 2, 8);                     // psrlw xmm1, 8
                    sse2_op(0xEB, 0, 1);                         // por
                }
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::VariableShift: {
            // Each lane shifts by SInt(Vm lane<7:0>): left when positive, right when negative; a magnitude >= lane width
            // gives 0 (or the sign for SSHL). The counts are that byte zero-extended:
            //   left  = n << b           (b >= 128 for a negative shift: 0)
            //   right = n >> (-b & 255)  (>= 129 for a positive one: 0)
            // vpsllv/vpsrlv give 0 for counts >= the lane width, so for USHL left | right is exact (both equal n when
            // b == 0). An arithmetic right shift leaves the sign instead, so SSHL keeps it only in negative-count lanes.
            const int esize = sz == 3 ? 8 : 4, spare = esize * 8 - 8;
            const bool q64 = esize == 8;
            const uint8_t group = lane_shift(esize);
            const int n = vec_source(3, rn), m = vec_source(4, rm), d = vec_target(0, rd);  // XMM3-4 without the cache
            auto shift_by = [&](uint8_t op, int dst, int src, int count) { emit_vex3(2, q64, src, 1, dst, count, true, op); };
            auto right_counts = [&](int x) {                             // -b & 255
                vec_op({1, 0xEF}, x, x, x);
                vec_op(lane_sub(esize), x, x, m);
                vec_shift(group, kShiftLeft, x, x, spare);
                vec_shift(group, kShiftRight, x, x, spare);
            };
            right_counts(2);
            if (u) {
                shift_by(0x45, 0, n, 2);                                 // vpsrlv{d,q}: right
                vec_shift(group, kShiftLeft, 1, m, spare);
            } else if (!q64) {
                shift_by(0x46, 0, n, 2);                                 // vpsravd
                vec_shift(group, kShiftLeft, 1, m, spare);
                vec_shift(group, kShiftRightSigned, 2, 1, 31);           // b < 0
                vec_op({1, 0xDB}, 0, 0, 2);
            } else {
                // No arithmetic 64-bit shift before AVX-512: (n ^ sign) >> c, ^ sign.
                vec_op({1, 0xEF}, 1, 1, 1);
                vec_op({2, 0x37}, 1, 1, n);                              // pcmpgtq: the sign of n
                vec_op({1, 0xEF}, 0, n, 1);
                shift_by(0x45, 0, 0, 2);
                vec_op({1, 0xEF}, 0, 0, 1);
                vec_shift(group, kShiftLeft, 1, m, spare);
                vec_op({1, 0xEF}, 2, 2, 2);
                vec_op({2, 0x37}, 2, 2, 1);                              // b < 0
                vec_op({1, 0xDB}, 0, 0, 2);
            }
            vec_shift(group, kShiftRight, 1, 1, spare);                  // b
            shift_by(0x47, 1, n, 1);                                     // vpsllv{d,q}: left
            vec_op({1, 0xEB}, d, 0, 1);
            vec_commit(d, rd, q);
            return true;
        }
        case NativeSimdKind::AcrossMinMax: {
            // SMAXV/SMINV/UMAXV/UMINV: fold the upper half onto the lower one down to a single lane, and clear the rest.
            const int esize = 1 << sz;
            const LaneOp op = lane_min_max(!((w >> 16) & 1), u, esize);
            int src = vec_source(0, rn);
            for (int bytes = q ? 8 : 4; bytes >= esize; bytes /= 2) {
                vec_shift(kByteShift, kBytesRight, 1, src, bytes);
                vec_op(op, 0, src, 1);
                src = 0;
            }
            vec_shift(kByteShift, kBytesLeft, 0, 0, 16 - esize);
            const int d = vec_target(0, rd);
            vec_shift(kByteShift, kBytesRight, d, 0, 16 - esize);
            vec_commit(d, rd, true);
            return true;
        }
        case NativeSimdKind::PairFp: {
            // FMAXP/FMINP and their NM forms. A NaN takes the cold step, where the two differ.
            const bool is_double = sz & 1, is_min = sz & 2;
            clobber_flags();
            const int n = vec_source(0, rn), m = vec_source(1, rm);
            if (is_double) {
                vec_op({1, 0x6C}, 2, n, m);                              // punpcklqdq: the lower one of each pair
                vec_op({1, 0x6D}, 0, n, m);                              // punpckhqdq: the upper one
            } else if (q) {
                movdqa(2, n);
                sse_fp(0xC6, 2, m); emit_byte(0x88);                     // shufps
                if (n != 0) movdqa(0, n);
                sse_fp(0xC6, 0, m); emit_byte(0xDD);
            } else {
                vec_op({1, 0x62}, 2, n, m);                              // punpckldq: n0 m0 n1 m1
                vec_shuffle(0, 2, 0xEE);
            }
            auto packed = [&](uint8_t opcode, int dst, int src) {
                if (is_double) sse2_op(opcode, dst, src);
                else sse_fp(opcode, dst, src);
            };
            movdqa(1, 0);
            fp_compare(1, 2, 3, is_double);                              // unordered
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, is_double ? 8 : 4, q, true);
            // For equal operands x86 returns the second one. Arm orders the zeros: taking both orders and combining them with
            // AND (max) or OR (min) gives +0 or -0, and changes nothing where the operands are the same or differ.
            movdqa(1, 0);
            packed(is_min ? 0x5D : 0x5F, 1, 2);
            packed(is_min ? 0x5D : 0x5F, 2, 0);
            vec_op({1, static_cast<uint8_t>(is_min ? 0xEB : 0xDB)}, 0, 1, 2);
            emit_fp_minmax_flush(is_double);
            vec_commit(0, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::Select: {
            // BSL d ? n : m, BIT m ? n : d, BIF m ? d : n, as base ^ ((base ^ other) & mask).
            const unsigned which = sz;  // 1 BSL, 2 BIT, 3 BIF
            const int base = which == 1 ? 1 : which == 2 ? 2 : 0;   // m, d, n
            const int other = which == 1 ? 0 : which == 2 ? 0 : 2;  // n, n, d
            const int mask = which == 1 ? 2 : 1;                    // d, m, m
            if (held && xm >= 0) {
                const int reg[3] = {xn, xm, xd};
                vex(1, 0xEF, 0, reg[other], reg[base]);             // vpxor
                vex(1, 0xDB, 0, 0, reg[mask]);                      // vpand
                vex(1, 0xEF, xd, 0, reg[base]);                     // vpxor
                return held_result(q);
            }
            load_vec(0, rn);
            load_vec(1, rm);
            load_vec(2, rd);
            const int t = base == 0 ? other : 0;  // a scratch that is not base
            if (t != other) movdqa(t, other);
            sse2_op(0xEF, t, base);  // pxor: base ^ other
            sse2_op(0xDB, t, mask);  // pand
            sse2_op(0xEF, t, base);  // pxor
            store_vec(t, rd, q);
            return true;
        }
        case NativeSimdKind::HalfSimd:
        case NativeSimdKind::HalfScalar:
            return emit_half_inline(inst);
        case NativeSimdKind::Complex: {
            // Pairs are (real, imaginary). FCADD adds Vm turned by 90 or 270 degrees: its parts change places and one of
            // them its sign. FCMLA multiplies by one part of Vn: rotation 0 and 180 by the real one, 90 and 270 by the
            // imaginary one with Vm turned.
            const bool dbl = sz == 3, element = (w >> 24) & 1, add = !element && ((w >> 13) & 7) == 7;
            const unsigned rotation = add ? ((w >> 12) & 1 ? 3 : 1) : (w >> (element ? 13 : 11)) & 3;
            const bool turned = rotation & 1;
            const int esize = dbl ? 8 : 4;
            auto pick = [&](int x, uint8_t words) { sse2_op(0x70, x, x); emit_byte(words); };  // pshufd
            clobber_flags();
            load_vec(1, rn);
            load_vec(2, rm);
            if (element) pick(2, (w >> 11) & 1 ? (turned ? 0xBB : 0xEE) : (turned ? 0x11 : 0x44));  // one pair everywhere
            else if (turned) pick(2, dbl ? 0x4E : 0xB1);
            if (!add) pick(1, dbl ? (turned ? 0xEE : 0x44) : (turned ? 0xF5 : 0xA0));
            if (turned) {                                                // the sign of the real lanes (90) or the others (270)
                sse2_op(0x76, 0, 0);
                sse2_imm(0x73, 0, 6, 63);                                // psllq: bit 63 of both halves
                if (dbl) sse2_imm(0x73, 0, rotation == 1 ? 3 : 7, 8);    // psrldq, pslldq: of one half
                else if (rotation == 1) sse2_imm(0x73, 0, 2, 32);        // psrlq: bit 31
                sse2_op(0xEF, 2, 0);
            }
            if (add) {
                emit_vex_fp_binop(0, 1, 2, 0x58, dbl);
            } else {
                load_vec(0, rd);
                emit_vex_fma(0, 1, 2, dbl, rotation == 2);
            }
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, esize, q);
            store_vec(0, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::Dot: {
            // PMADDWD sums the even byte products of each word, then the odd ones: neither sum can overflow.
            const bool element = (w >> 24) & 1;
            const auto word = static_cast<uint8_t>((((w >> 11) & 1) << 1 | ((w >> 21) & 1)) * 0x55);
            auto load_m = [&](int x) {
                load_vec(x, rm);
                if (element) { sse2_op(0x70, x, x); emit_byte(word); }       // pshufd: one word everywhere
            };
            auto high_byte = [&](int x) { sse2_imm(0x71, x, u ? 2 : 4, 8); };  // psrlw, psraw
            load_vec(0, rn);
            load_m(1);
            sse2_imm(0x71, 0, 6, 8);                                         // psllw: the even bytes
            sse2_imm(0x71, 1, 6, 8);
            high_byte(0);
            high_byte(1);
            sse2_op(0xF5, 0, 1);                                             // pmaddwd
            load_vec(1, rn);
            load_m(2);
            high_byte(1);
            high_byte(2);
            sse2_op(0xF5, 1, 2);
            sse2_op(0xFE, 0, 1);                                             // paddd
            load_vec(1, rd);
            sse2_op(0xFE, 0, 1);
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::Sha3: {
            const unsigned op = (w >> 21) & 7;  // 0 EOR3, 1 BCAX, 3 RAX1, 4 XAR
            const int ra = (w >> 10) & 31;      // EOR3 and BCAX only
            const auto amount = static_cast<uint8_t>((w >> 10) & 63);
            const int xa = op < 2 ? vec_xmm(ra) : 0;
            if (held && xm >= 0 && xa >= 0) {
                if (op < 2) {
                    vex(1, op ? 0xDF : 0xEF, 0, xa, xm);                     // vpandn (~Va & Vm), vpxor
                    vex(1, 0xEF, xd, 0, xn);                                 // vpxor
                } else if (op == 3) {
                    vex_shift(0x73, 2, 0, xm, 63);                           // vpsrlq
                    vex(1, 0xD4, 1, xm, xm);                                 // vpaddq: Vm << 1
                    vex(1, 0xEF, 0, 0, 1);                                   // vpxor: no bits in common
                    vex(1, 0xEF, xd, 0, xn);
                } else if (!amount) {
                    vex(1, 0xEF, xd, xn, xm);
                } else {
                    vex(1, 0xEF, 0, xn, xm);
                    vex_shift(0x73, 6, 1, 0, 64u - amount);                  // vpsllq
                    vex_shift(0x73, 2, 0, 0, amount);                        // vpsrlq
                    vex(1, 0xEB, xd, 0, 1);                                  // vpor
                }
                return held_result(true);
            }
            load_vec(0, op < 2 ? ra : rn);
            load_vec(1, rm);
            if (op < 2) {
                sse2_op(op ? 0xDF : 0xEF, 0, 1);                             // pandn, pxor
                load_vec(1, rn);
                sse2_op(0xEF, 0, 1);
            } else if (op == 3) {
                movdqa(2, 1);
                sse2_imm(0x73, 2, 2, 63);                                    // psrlq
                sse2_op(0xD4, 1, 1);                                         // paddq: Vm << 1
                sse2_op(0xEF, 0, 1);
                sse2_op(0xEF, 0, 2);
            } else {
                sse2_op(0xEF, 0, 1);
                if (amount) {
                    movdqa(1, 0);
                    sse2_imm(0x73, 1, 6, static_cast<uint8_t>(64 - amount));  // psllq
                    sse2_imm(0x73, 0, 2, amount);                            // psrlq
                    sse2_op(0xEB, 0, 1);                                     // por
                }
            }
            store_vec(0, rd, true);
            return true;
        }
        // x86 keeps the hash state in other lanes than Arm: SHA-1's {A,B,C,D} the other way round, and SHA-256's as {F,E,B,A} and
        // {H,G,D,C}, lowest lane first.
        case NativeSimdKind::Sha1: {
            auto reversed = [&](int dst, int src) { vec_shuffle(dst, src, 0x1B); };
            if (w & (1u << 21)) {
                if ((w >> 12) & 1) {                                         // SHA1SU1
                    reversed(0, vec_source(0, rd));
                    reversed(1, vec_source(1, rn));
                    sha_op(0xCA, 0, 1);                                      // sha1msg2
                    reversed(0, 0);
                } else {                                                     // SHA1H: rotate the low word right by 2
                    sse2_op(0xEF, 0, 0);
                    sse2_f3(0x10, 0, vec_source(1, rn));                     // movss: the other lanes stay zero
                    movdqa(1, 0);
                    sse2_imm(0x72, 0, 6, 30);                                // pslld
                    sse2_imm(0x72, 1, 2, 2);                                 // psrld
                    sse2_op(0xEB, 0, 1);                                     // por
                }
                store_vec(0, rd, true);
                return true;
            }
            const unsigned op = (w >> 12) & 3;  // 0 SHA1C, 1 SHA1P, 2 SHA1M, 3 SHA1SU0
            if (op == 3) {
                load_vec(0, rd);
                sse2_op(0xC6, 0, vec_source(1, rn));                         // shufpd: {Vd's high half, Vn's low half}
                emit_byte(1);
                sse2_op(0xEF, 0, vec_source(1, rd));
                sse2_op(0xEF, 0, vec_source(1, rm));
                store_vec(0, rd, true);
                return true;
            }
            // SHA1RNDS4 adds the round constant, which Vm already holds, and takes E in the first word.
            constexpr uint32_t round_constant[] = {0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC};
            load_vec(2, rm);
            emit_mask(0, round_constant[op] * 0x100000001ull);
            sse2_op(0xFA, 2, 0);                                             // psubd
            sse2_op(0xEF, 0, 0);
            sse2_f3(0x10, 0, vec_source(1, rn));                             // movss: only E
            sse2_op(0xFE, 2, 0);                                             // paddd
            reversed(2, 2);
            reversed(1, vec_source(1, rd));
            emit_byte(0x0F); emit_byte(0x3A); emit_byte(0xCC); modrm3(1, 2); emit_byte(static_cast<uint8_t>(op));  // sha1rnds4
            reversed(1, 1);
            store_vec(1, rd, true);
            return true;
        }
        case NativeSimdKind::Sha256: {
            if (w & (1u << 21)) {                                            // SHA256SU0
                load_vec(0, rd);
                sha_op(0xCC, 0, vec_source(1, rn));                          // sha256msg1
                store_vec(0, rd, true);
                return true;
            }
            const unsigned op = (w >> 12) & 3;  // 0 SHA256H, 1 SHA256H2, 2 SHA256SU1
            if (op == 2) {
                load_vec(0, rm);
                const int low = vec_source(1, rn);
                emit_byte(0x66); emit_xmm_rex(0, low); emit_byte(0x0F); emit_byte(0x3A); emit_byte(0x0F);  // palignr
                modrm3(0, low); emit_byte(4);
                sse2_op(0xFE, 0, vec_source(1, rd));                         // paddd
                sha_op(0xCD, 0, vec_source(1, rm));                          // sha256msg2
                store_vec(0, rd, true);
                return true;
            }
            auto shuffle = [&](int dst, int src, uint8_t lanes) { sse_fp(0xC6, dst, src); emit_byte(lanes); };  // shufps
            constexpr uint8_t low_pairs = 0x11, high_pairs = 0xBB;           // lanes 1, 0 or 3, 2 of both operands
            const int abcd = op ? rn : rd, efgh = op ? rd : rn;
            load_vec(1, efgh);
            load_vec(2, efgh);
            const int top = vec_source(0, abcd);
            shuffle(1, top, high_pairs);                                     // {H,G,D,C}
            shuffle(2, top, low_pairs);                                      // {F,E,B,A}
            load_vec(0, rm);                                                 // SHA256RNDS2 reads two words of XMM0
            sha_op(0xCB, 1, 2);                                              // two rounds: {F,E,B,A} moves to XMM1
            vec_shuffle(0, 0, 0x0E);                                         // the other two words
            sha_op(0xCB, 2, 1);                                              // and back to XMM2
            shuffle(2, 1, op ? low_pairs : high_pairs);
            store_vec(2, rd, true);
            return true;
        }
        case NativeSimdKind::Dup: {
            const unsigned imm5 = (w >> 16) & 31, shift = __builtin_ctz(imm5);
            const unsigned lane = imm5 >> (shift + 1);
            if (held && (shift == 2 || shift == 3)) {
                // VPSHUFD reads the whole source before replacing Vd,
                // including aliases. Repeat one dword or one dword pair.
                vex(1, 0x70, xd, 0, xn);
                emit_byte(shift == 3 ? (lane ? 0xEE : 0x44) : static_cast<uint8_t>(lane * 0x55));
                return held_result(q);
            }
            load_vec(0, rn);
            if (shift == 3) {
                sse2_op(0x70, 0, 0); emit_byte(lane ? 0xEE : 0x44);      // pshufd: qword
            } else if (shift == 2) {
                sse2_op(0x70, 0, 0); emit_byte(static_cast<uint8_t>(lane * 0x55));
            } else {
                if (lane) sse2_imm(0x73, 0, 3, static_cast<uint8_t>(lane << shift)); // psrldq
                if (shift == 0) sse2_op(0x60, 0, 0);                     // punpcklbw: byte pair
                sse_f2(0x70, 0, 0); emit_byte(0);                        // pshuflw: word 0
                sse2_op(0x70, 0, 0); emit_byte(0);                       // pshufd: dword 0
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::ReduceAdd: {
            // ADDV: wrapping sum of the active lanes into lane 0, zero above.
            const unsigned bytes = 1u << sz;
            const int add = 0xFC + static_cast<int>(sz);                 // paddb/w/d
            load_vec(0, rn);
            if (!q) { emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E); emit_byte(0xC0); } // movq
            for (unsigned step = q ? 8 : 4; step >= bytes; step /= 2) {
                movdqa(1, 0);
                sse2_imm(0x73, 1, 3, static_cast<uint8_t>(step));        // psrldq
                sse2_op(add, 0, 1);
            }
            sse2_imm(0x73, 0, 7, static_cast<uint8_t>(16 - bytes));      // pslldq
            sse2_imm(0x73, 0, 3, static_cast<uint8_t>(16 - bytes));      // psrldq
            store_vec(0, rd, true);
            return true;
        }
        case NativeSimdKind::MultiplyAdd: {
            // MLA/MLS: d +- n * m per lane, and MUL: n * m, modulo the lane width.
            if (held && xm >= 0 && sz != 0) {                       // bytes have no multiply: below
                const bool mul_only = (w >> 11) & 1;
                const int product = mul_only ? xd : 0;
                if (sz == 1) vex(1, 0xD5, product, xn, xm);         // vpmullw
                else vex(2, 0x40, product, xn, xm);                 // vpmulld
                if (!mul_only) vex(1, static_cast<uint8_t>((u ? 0xF8 : 0xFC) + sz), xd, xd, 0);  // vpsub/vpadd
                return held_result(q);
            }
            load_vec(0, rn);
            load_vec(1, rm);
            if (sz == 0) {
                // No byte multiply: even bytes are the low bytes of word
                // products, odd bytes the products of the shifted high bytes.
                movdqa(2, 0);
                sse2_op(0xD5, 2, 1);                                     // pmullw: even
                sse2_imm(0x71, 0, 2, 8);                                 // psrlw
                sse2_imm(0x71, 1, 2, 8);
                sse2_op(0xD5, 0, 1);                                     // pmullw: odd
                sse2_imm(0x71, 0, 6, 8);                                 // psllw: to high bytes
                sse2_imm(0x71, 2, 6, 8);                                 // keep even low bytes
                sse2_imm(0x71, 2, 2, 8);
                sse2_op(0xEB, 0, 2);                                     // por
            } else if (sz == 1) {
                sse2_op(0xD5, 0, 1);                                     // pmullw
            } else {
                sse2_38(0x40, 0, 1);                                     // pmulld
            }
            if ((w >> 11) & 1) {                                         // MUL: no accumulator
                store_vec(0, rd, q);
                return true;
            }
            load_vec(1, rd);
            if (u) {
                sse2_op(0xF8 + static_cast<int>(sz), 1, 0);              // MLS: psubb/w/d, Vd - product
                store_vec(1, rd, q);
            } else {
                sse2_op(0xFC + static_cast<int>(sz), 0, 1);              // MLA: paddb/w/d
                store_vec(0, rd, q);
            }
            return true;
        }
        case NativeSimdKind::WidenThree: {
            // S/U ADDL, SUBL, ADDW, SUBW, MLAL, MLSL, MULL (Q = the "2" forms).
            // The narrow lanes of Vn and Vm come from the low half, or from the
            // upper half when Q is set, extended to the double width (ADDW and
            // SUBW keep Vn at full width). Products of extended lanes are exact
            // in the wide lane, so the low-lane multiplies below match the helper.
            const unsigned op = (w >> 12) & 15;
            const bool wide_n = op == 0x1 || op == 0x3;
            const int extend = (u ? 0x30 : 0x20) + (sz == 0 ? 0 : sz == 1 ? 3 : 5);  // pmov{s,z}x{bw,wd,dq}
            const int add = sz == 0 ? 0xFD : sz == 1 ? 0xFE : 0xD4;                  // paddw/d/q
            const int sub = sz == 0 ? 0xF9 : sz == 1 ? 0xFA : 0xFB;                  // psubw/d/q
            if (held && xm >= 0) {
                // A narrow operand, widened into `scratch` from the half Q names.
                auto widened = [&](int source, int scratch) {
                    if (q) { vex_shift(0x73, 3, scratch, source, 8); source = scratch; }
                    vex(2, static_cast<uint8_t>(extend), scratch, 0, source);
                    return scratch;
                };
                const int b = widened(xm, 1);
                const int a = wide_n ? xn : widened(xn, 0);
                if (op <= 0x3) {
                    vex(1, static_cast<uint8_t>(op <= 0x1 ? add : sub), xd, a, b);
                } else {
                    const int product = op == 0xC ? xd : 0;
                    if (sz == 0) vex(1, 0xD5, product, a, b);                // vpmullw
                    else if (sz == 1) vex(2, 0x40, product, a, b);           // vpmulld
                    else if (u) vex(1, 0xF4, product, a, b);                 // vpmuludq
                    else vex(2, 0x28, product, a, b);                        // vpmuldq
                    if (op != 0xC) vex(1, static_cast<uint8_t>(op == 0x8 ? add : sub), xd, xd, 0);
                }
                return held_result(true);
            }
            load_vec(0, rn);
            load_vec(1, rm);
            if (q) {
                if (!wide_n) sse2_imm(0x73, 0, 3, 8);                    // psrldq: upper narrow half
                sse2_imm(0x73, 1, 3, 8);
            }
            if (!wide_n) sse2_38(extend, 0, 0);
            sse2_38(extend, 1, 1);
            switch (op) {
                case 0x0: case 0x1: sse2_op(add, 0, 1); break;
                case 0x2: case 0x3: sse2_op(sub, 0, 1); break;
                default:
                    if (sz == 0) sse2_op(0xD5, 0, 1);                    // pmullw
                    else if (sz == 1) sse2_38(0x40, 0, 1);               // pmulld
                    else if (u) sse2_op(0xF4, 0, 1);                     // pmuludq
                    else sse2_38(0x28, 0, 1);                            // pmuldq
                    if (op != 0xC) {                                     // MLAL / MLSL accumulate into Vd
                        load_vec(2, rd);
                        sse2_op(op == 0x8 ? add : sub, 2, 0);
                        store_vec(2, rd, true);
                        return true;
                    }
                    break;
            }
            store_vec(0, rd, true);
            return true;
        }
        case NativeSimdKind::PairLong: {
            // S/U ADDLP and ADALP: adjacent lane pairs summed into the double-width
            // lane. Only the low half of Vn (and Vd for ADALP) takes part unless Q.
            const bool accumulate = (w >> 14) & 1;
            const int add = sz == 0 ? 0xFD : sz == 1 ? 0xFE : 0xD4;                  // paddw/d/q
            auto movq_low = [&](int x) {                                             // zero the upper half
                emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E); emit_byte(static_cast<uint8_t>(0xC0 | (x << 3) | x));
            };
            load_vec(0, rn);
            if (!q) movq_low(0);
            if (sz == 2) {
                movdqa(1, 0);
                sse2_op(0x70, 1, 1); emit_byte(0xE8);                    // pshufd: even dwords
                sse2_op(0x70, 0, 0); emit_byte(0xED);                    // pshufd: odd dwords
                sse2_38(u ? 0x35 : 0x25, 1, 1);                          // pmov{z,s}xdq
                sse2_38(u ? 0x35 : 0x25, 0, 0);
            } else {
                const unsigned bits = 8u << sz;                          // narrow lane width
                const int lshift = sz == 0 ? 0x71 : 0x72;                // psllw / pslld group
                movdqa(1, 0);
                if (u) {
                    sse2_op(0x76, 2, 2);                                 // all ones
                    sse2_imm(lshift, 2, 2, static_cast<uint8_t>(bits));  // psrl: low-lane mask
                    sse2_op(0xDB, 1, 2);                                 // pand: even lanes
                    sse2_imm(lshift, 0, 2, static_cast<uint8_t>(bits));  // psrl: odd lanes
                } else {
                    sse2_imm(lshift, 1, 6, static_cast<uint8_t>(bits));  // psll
                    sse2_imm(lshift, 1, 4, static_cast<uint8_t>(bits));  // psra: sign-extended even lanes
                    sse2_imm(lshift, 0, 4, static_cast<uint8_t>(bits));  // psra: odd lanes
                }
            }
            sse2_op(add, 0, 1);
            if (accumulate) {
                load_vec(2, rd);
                if (!q) movq_low(2);
                sse2_op(add, 0, 2);
            }
            store_vec(0, rd, true);
            return true;
        }
        case NativeSimdKind::HalvingAdd: {
            // SHADD/UHADD (opcode 0), SRHADD/URHADD (2) and SHSUB/UHSUB (4). Byte and
            // halfword lanes go through pavgb/pavgw, the unsigned (a + b + 1) >> 1:
            //   URHADD = pavg(n, m)              UHADD = ~pavg(~n, ~m)
            //   UHSUB  = pavg(n, ~m) ^ S         S = lane sign bit, M = ~S
            //   SRHADD = pavg(n ^ S, m ^ S) ^ S  SHADD = pavg(n ^ M, m ^ M) ^ M
            //   SHSUB  = pavg(n ^ S, m ^ M) ^ S
            // (adding the bias 2^(bits-1) turns the signed lanes into unsigned ones, and a - b
            // = a' - b'; ~b = 2^bits - 1 - b gives a - b = a + ~b + 1 - 2^bits.) 32-bit lanes use
            // (a >> 1) + (b >> 1) + carry, with arithmetic shifts when signed.
            const unsigned opc = (w >> 11) & 31;  // 0 HADD, 2 RHADD, 4 HSUB
            load_vec(0, rn);
            load_vec(1, rm);
            if (sz == 2) {
                const int shift_kind = u ? 2 : 4;                         // psrld / psrad
                movdqa(2, 0);
                if (opc == 0) sse2_op(0xDB, 2, 1);                        // n & m
                else if (opc == 2) sse2_op(0xEB, 2, 1);                   // n | m
                else sse2_op(0xDF, 2, 1);                                 // ~n & m
                sse2_imm(0x72, 2, 6, 31);
                sse2_imm(0x72, 2, 2, 31);                                 // bit 0 of each lane
                sse2_imm(0x72, 0, shift_kind, 1);
                sse2_imm(0x72, 1, shift_kind, 1);
                sse2_op(opc == 4 ? 0xFA : 0xFE, 0, 1);
                sse2_op(opc == 4 ? 0xFA : 0xFE, 0, 2);
                store_vec(0, rd, q);
                return true;
            }
            const int pavg = sz == 0 ? 0xE0 : 0xE3;                       // pavgb / pavgw
            const uint64_t sign = sz == 0 ? 0x8080808080808080ull : 0x8000800080008000ull;
            auto flip = [&](int x, uint64_t mask) { emit_mask(2, mask); sse2_op(0xEF, x, 2); };
            if (u && opc == 2) {
                sse2_op(pavg, 0, 1);
            } else if (u && opc == 0) {
                sse2_op(0x76, 2, 2);                                      // all ones
                sse2_op(0xEF, 0, 2);
                sse2_op(0xEF, 1, 2);
                sse2_op(pavg, 0, 1);
                sse2_op(0xEF, 0, 2);
            } else if (u) {                                               // UHSUB
                sse2_op(0x76, 2, 2);
                sse2_op(0xEF, 1, 2);                                      // ~m
                sse2_op(pavg, 0, 1);
                flip(0, sign);
            } else if (opc == 2) {                                        // SRHADD
                emit_mask(2, sign);
                sse2_op(0xEF, 0, 2);
                sse2_op(0xEF, 1, 2);
                sse2_op(pavg, 0, 1);
                sse2_op(0xEF, 0, 2);
            } else if (opc == 0) {                                        // SHADD
                emit_mask(2, ~sign);
                sse2_op(0xEF, 0, 2);
                sse2_op(0xEF, 1, 2);
                sse2_op(pavg, 0, 1);
                sse2_op(0xEF, 0, 2);
            } else {                                                      // SHSUB
                flip(0, sign);
                flip(1, ~sign);
                sse2_op(pavg, 0, 1);
                flip(0, sign);
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::RoundShift: {
            // SRSHR/URSHR: RShr(x, s) = (x + 2^(s-1)) >> s, rounding half up.
            //  - bytes widen to words, shift, and pack back (the result fits a byte);
            //  - unsigned bytes/halfwords: RShr = ((x >> (s-1)) + 1) >> 1 = pavgw(x >> (s-1), 0),
            //    which has no intermediate overflow;
            //  - other lanes: (x >> s) + ((x >> (s-1)) & 1).
            const unsigned lane = 31u - __builtin_clz((w >> 19) & 15);    // 0 b, 1 h, 2 s, 3 d
            const unsigned bits = 8u << lane;
            const unsigned amount = 2 * bits - ((w >> 16) & 127);
            const uint8_t before = static_cast<uint8_t>(amount - 1);      // may be 0
            load_vec(0, rn);
            if (lane == 0) {
                movdqa(1, 0);
                if (u) {
                    sse2_op(0xEF, 2, 2);
                    sse2_op(0x60, 0, 2);                                  // punpcklbw: zero extend
                    sse2_op(0x68, 1, 2);                                  // punpckhbw
                    if (before) { sse2_imm(0x71, 0, 2, before); sse2_imm(0x71, 1, 2, before); }
                    sse2_op(0xE3, 0, 2);                                  // pavgw with zero: (y + 1) >> 1
                    sse2_op(0xE3, 1, 2);
                    sse2_op(0x67, 0, 1);                                  // packuswb
                } else {
                    sse2_op(0x60, 0, 0); sse2_imm(0x71, 0, 4, 8);         // sign extend low bytes
                    sse2_op(0x68, 1, 1); sse2_imm(0x71, 1, 4, 8);         // and high bytes
                    if (before) { sse2_imm(0x71, 0, 4, before); sse2_imm(0x71, 1, 4, before); }
                    sse2_op(0x76, 2, 2);
                    sse2_imm(0x71, 2, 2, 15);                             // 1 per word
                    sse2_op(0xFD, 0, 2); sse2_op(0xFD, 1, 2);             // y + 1 (|y| <= 128)
                    sse2_imm(0x71, 0, 4, 1); sse2_imm(0x71, 1, 4, 1);
                    sse2_op(0x63, 0, 1);                                  // packsswb
                }
            } else if (lane == 1 && u) {
                sse2_op(0xEF, 2, 2);
                if (before) sse2_imm(0x71, 0, 2, before);
                sse2_op(0xE3, 0, 2);
            } else {
                movdqa(1, 0);
                sse2_op(0x76, 2, 2);
                sse2_imm(0x70 + lane, 2, 2, static_cast<uint8_t>(bits - 1));  // 1 per lane
                if (before) sse2_imm(0x70 + lane, 1, 2, before);
                sse2_op(0xDB, 1, 2);                                      // rounding bit
                sse2_imm(0x70 + lane, 0, u ? 2 : 4, static_cast<uint8_t>(amount));
                sse2_op(lane == 1 ? 0xFD : lane == 2 ? 0xFE : 0xD4, 0, 1);
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::TestBits: {
            // CMTST: all ones where Vn & Vm is nonzero.
            load_vec(0, rn);
            load_vec(1, rm);
            sse2_op(0xDB, 0, 1);
            sse2_op(0xEF, 1, 1);
            if (sz < 3) {
                sse2_op(0x74 + static_cast<int>(sz), 0, 1);               // zero lanes -> ones
            } else {
                sse2_op(0x76, 0, 1);                                      // pcmpeqd
                sse2_op(0x70, 1, 0); emit_byte(0xB1);                     // pshufd: swap dwords
                sse2_op(0xDB, 0, 1);
            }
            sse2_op(0x76, 1, 1);
            sse2_op(0xEF, 0, 1);                                          // invert
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::AbsDiffAcc: {
            // SABA/UABA: Vd += max(n, m) - min(n, m), modulo the lane width.
            load_vec(0, rn);
            load_vec(1, rm);
            movdqa(2, 0);
            auto select = [&](bool is_max, int dst) {
                if (u) {
                    if (sz == 0) sse2_op(is_max ? 0xDE : 0xDA, dst, 1);   // pmaxub / pminub
                    else sse2_38(sz == 1 ? (is_max ? 0x3E : 0x3A) : (is_max ? 0x3F : 0x3B), dst, 1);
                } else {
                    if (sz == 1) sse2_op(is_max ? 0xEE : 0xEA, dst, 1);   // pmaxsw / pminsw
                    else sse2_38(sz == 0 ? (is_max ? 0x3C : 0x38) : (is_max ? 0x3D : 0x39), dst, 1);
                }
            };
            select(true, 0);
            select(false, 2);
            sse2_op(0xF8 + static_cast<int>(sz), 0, 2);                   // psubb/w/d
            load_vec(1, rd);
            sse2_op(0xFC + static_cast<int>(sz), 0, 1);                   // paddb/w/d
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::FixedConvert: {
            // SCVTF/UCVTF, FCVTZS/FCVTZU .2s/.4s with fraction bits.
            const bool to_int = (w >> 12) & 1;
            const unsigned fbits = 64 - ((w >> 16) & 127);                // 1..32
            auto splat = [&](int x, uint32_t bits) { emit_mask(x, static_cast<uint64_t>(bits) << 32 | bits); };
            constexpr uint32_t two31 = 0x4F000000u, two16 = 0x47800000u;
            load_vec(0, rn);
            if (!to_int) {
                if (u) {
                    // Each 16-bit half converts exactly, so only their sum rounds.
                    movdqa(1, 0);
                    sse2_imm(0x72, 1, 2, 16);
                    sse2_imm(0x72, 0, 6, 16);
                    sse2_imm(0x72, 0, 2, 16);
                    sse_fp(0x5B, 0, 0);                                   // cvtdq2ps
                    sse_fp(0x5B, 1, 1);
                    splat(2, two16);
                    sse_fp(0x59, 1, 2);                                   // mulps
                    sse_fp(0x58, 0, 1);                                   // addps
                } else {
                    sse_fp(0x5B, 0, 0);
                }
                splat(1, (127 - fbits) << 23);                            // 2^-fbits
                sse_fp(0x59, 0, 1);
                store_vec(0, rd, q);
                return true;
            }
            splat(1, (127 + fbits) << 23);                                // 2^fbits; an overflow saturates below
            sse_fp(0x59, 0, 1);
            if (!u) {
                // cvttps2dq gives INT32_MIN for a NaN and for every value out of range.
                movdqa(2, 0);
                splat(1, two31);
                sse_fp(0xC2, 1, 0); emit_byte(2);                         // 2^31 <= x
                sse_fp(0xC2, 2, 2); emit_byte(7);                         // x is not a NaN
                sse2_f3(0x5B, 0, 0);                                      // cvttps2dq
                sse2_op(0xEF, 0, 1);                                      // too large: INT32_MAX
                sse2_op(0xDB, 0, 2);                                      // NaN: 0
            } else {
                sse2_op(0xEF, 1, 1);
                sse_fp(0x5F, 0, 1);                                       // maxps with 0: negative and NaN give 0
                splat(1, two31);
                movdqa(2, 1);
                sse_fp(0xC2, 2, 0); emit_byte(2);                         // 2^31 <= x
                sse2_op(0xDB, 1, 2);
                sse_fp(0x5C, 0, 1);                                       // subps: those lanes lose 2^31
                splat(1, two31);
                sse_fp(0xC2, 1, 0); emit_byte(2);                         // still >= 2^31: x >= 2^32
                sse2_f3(0x5B, 0, 0);
                sse2_imm(0x72, 2, 6, 31);
                sse2_op(0xEF, 0, 2);                                      // put 2^31 back
                sse2_op(0xEB, 0, 1);                                      // saturate
            }
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::SatAddSub: {
            // S/U QADD and QSUB .2s/.4s. Q=0 zeroes the unused lanes first, so they
            // cannot report saturation.
            const bool sub = (w >> 13) & 1;
            clobber_flags();
            load_vec(0, rn);
            load_vec(1, rm);
            if (!q) { sse2_f3(0x7E, 0, 0); sse2_f3(0x7E, 1, 1); }       // movq
            if (u && !sub) {                                              // UQADD
                movdqa(2, 0);
                sse2_op(0xFE, 2, 1);                                      // sum
                sse2_38(0x3F, 0, 2);                                      // pmaxud: n where sum < n
                sse2_op(0x76, 0, 2);                                      // ones where no carry
                sse2_op(0x76, 1, 1);
                sse2_op(0xEF, 0, 1);                                      // carry lanes
                emit_simd_qc_if_nonzero(0);
                sse2_op(0xEB, 2, 0);
                store_vec(2, rd, q);
            } else if (u) {                                               // UQSUB: max(n, m) - m
                movdqa(2, 0);
                sse2_38(0x3F, 0, 1);                                      // pmaxud
                sse2_op(0xEF, 2, 0);                                      // nonzero where n < m
                emit_simd_qc_if_nonzero(2);
                sse2_op(0xFA, 0, 1);
                store_vec(0, rd, q);
            } else {                                                      // SQADD, SQSUB
                movdqa(2, 0);
                sse2_op(sub ? 0xFA : 0xFE, 2, 1);                         // wrapped result r
                sse2_op(0xEF, 1, 0);                                      // n ^ m
                sse2_op(0xEF, 0, 2);                                      // n ^ r
                sse2_op(sub ? 0xDB : 0xDF, 1, 0);                         // overflow in the sign bit
                sse2_imm(0x72, 1, 4, 31);                                 // overflowed lanes
                emit_simd_qc_if_nonzero(1);
                // An overflowed lane becomes (r >> 31) ^ INT32_MIN.
                movdqa(0, 2);
                sse2_imm(0x72, 0, 4, 31);
                sse2_op(0xEF, 0, 2);
                sse2_op(0xDB, 0, 1);
                sse2_op(0xEF, 2, 0);
                sse2_imm(0x72, 1, 6, 31);
                sse2_op(0xEF, 2, 1);
                store_vec(2, rd, q);
            }
            return true;
        }
        case NativeSimdKind::SatMulHigh: {
            // SQDMULH/SQRDMULH, vector and by element: (2ab [+ half]) >> esize. Only
            // MIN * MIN overflows, and it is the only product that gives MIN.
            const bool element = (w >> 24) & 1;
            const bool round = element ? (w >> 12) & 1 : u;
            clobber_flags();
            load_vec(0, rn);
            if (element) {
                const unsigned index = sz == 1 ? (((w >> 11) & 1) << 2) | (((w >> 21) & 1) << 1) | ((w >> 20) & 1)
                                               : (((w >> 11) & 1) << 1) | ((w >> 21) & 1);
                load_vec(1, sz == 1 ? (w >> 16) & 15 : rm);
                if (sz == 2) {
                    sse2_op(0x70, 1, 1); emit_byte(static_cast<uint8_t>(index * 0x55));      // pshufd
                } else {
                    if (index < 4) sse_f2(0x70, 1, 1);                    // pshuflw
                    else sse2_f3(0x70, 1, 1);                             // pshufhw
                    emit_byte(static_cast<uint8_t>((index & 3) * 0x55));
                    sse2_op(0x70, 1, 1); emit_byte(index < 4 ? 0x00 : 0xAA);
                }
            } else {
                load_vec(1, rm);
            }
            if (!q) { sse2_f3(0x7E, 0, 0); sse2_f3(0x7E, 1, 1); }       // movq
            if (sz == 1) {
                if (round) {
                    sse2_38(0x0B, 0, 1);                                  // pmulhrsw
                } else {
                    movdqa(2, 0);
                    sse2_op(0xE5, 2, 1);                                  // pmulhw
                    sse2_op(0xD5, 0, 1);                                  // pmullw
                    sse2_imm(0x71, 2, 6, 1);
                    sse2_imm(0x71, 0, 2, 15);
                    sse2_op(0xEB, 0, 2);                                  // product >> 15
                }
                sse2_op(0x76, 1, 1);
                sse2_imm(0x71, 1, 6, 15);                                 // 0x8000 per halfword
                sse2_op(0x75, 1, 0);                                      // pcmpeqw
                sse2_op(0xEF, 0, 1);                                      // 0x8000 -> 0x7FFF
                emit_simd_qc_if_nonzero(1);
                store_vec(0, rd, q);
                return true;
            }
            movdqa(2, 0);
            sse2_38(0x28, 2, 1);                                          // pmuldq: lanes 0, 2
            sse2_imm(0x73, 0, 2, 32);
            sse2_imm(0x73, 1, 2, 32);
            sse2_38(0x28, 0, 1);                                          // lanes 1, 3
            if (round) {
                sse2_op(0x76, 1, 1);
                sse2_imm(0x73, 1, 6, 63);
                sse2_imm(0x73, 1, 2, 33);                                 // 2^30 per qword
                sse2_op(0xD4, 2, 1);
                sse2_op(0xD4, 0, 1);
            }
            sse2_imm(0x73, 2, 2, 31);                                     // even results: bits 62:31 to dwords 0, 2
            sse2_imm(0x73, 0, 6, 1);                                      // odd results: bits 62:31 to dwords 1, 3
            emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A); emit_byte(0x0E);
            modrm3(2, 0); emit_byte(0xCC);                                // pblendw xmm2, xmm0
            sse2_op(0x76, 1, 1);
            sse2_imm(0x72, 1, 6, 31);                                     // INT32_MIN per word
            sse2_op(0x76, 1, 2);                                          // pcmpeqd
            sse2_op(0xEF, 2, 1);                                          // MIN -> MAX
            emit_simd_qc_if_nonzero(1);
            store_vec(2, rd, q);
            return true;
        }
        case NativeSimdKind::SatRoundShift: {
            // The count b is SInt(Vm lane<7:0>): left by b when positive, right by -b when negative.
            if (sz < 2) {
                // SQSHL, SRSHL, SQRSHL and their U forms on bytes and halfwords, which x86 can't shift by a register below
                // AVX-512BW: eight lanes at a time widen to dwords in YMM0-2, where no shifted lane overflows, and narrow back.
                const bool saturates = (w >> 11) & 1, rounds = (w >> 12) & 1;
                const unsigned bits = 8u << sz;
                if (saturates) clobber_flags();
                auto ymm = [&](int map, uint8_t op, int dest, int a, int b) {
                    emit_vex3(map, false, a, 1, dest, b, true, op, true);
                };
                auto ymm_shift = [&](int digit, int dest, int src, unsigned count) {  // 2 psrld, 4 psrad, 6 pslld
                    emit_vex3(1, false, dest, 1, digit, src, true, 0x72, true);
                    emit_byte(static_cast<uint8_t>(count));
                };
                auto ymm_ones = [&](int dest) { ymm(1, 0x76, dest, dest, dest); };      // vpcmpeqd
                // Eight lanes of Vn and Vm, from their start or their byte 8, leave eight halfwords in XMM0.
                auto eight_lanes = [&](bool upper) {
                    load_vec(0, rn);
                    load_vec(1, rm);
                    if (!q) { sse2_f3(0x7E, 0, 0); sse2_f3(0x7E, 1, 1); }       // movq: unused lanes can't saturate
                    if (upper) { sse2_imm(0x73, 0, 3, 8); sse2_imm(0x73, 1, 3, 8); }
                    if (sz == 1) { sse2_imm(0x71, 1, 6, 8); sse2_imm(0x71, 1, 4, 8); }   // the count is the low byte
                    ymm(2, sz ? 0x23 : 0x21, 1, 0, 1);                          // vpmovsx{wd,bd} ymm1: b
                    ymm(2, static_cast<uint8_t>((u ? 0x30 : 0x20) + (sz ? 3 : 1)), 0, 0, 0);   // ymm0: n
                    if (saturates) {
                        // A left shift by more than the lane's width saturates like one by the width, which a dword holds.
                        ymm_ones(2); ymm_shift(2, 2, 2, 31); ymm_shift(6, 2, 2, 3 + sz);
                        ymm(2, 0x39, 1, 1, 2);                                  // vpminsd: b <= bits
                    }
                    if (rounds) {
                        // n << b, 0 for a negative b, or'ed with (y + 1) >> 1 for y = n >> ~b, which is 0 for b >= 0.
                        ymm_ones(2);
                        ymm(1, 0xEF, 2, 2, 1);                                  // ~b
                        ymm(2, 0x46, 2, 0, 2);                                  // vpsravd: y
                        ymm(2, 0x47, 0, 0, 1);                                  // vpsllvd
                        ymm_ones(1);
                        ymm(1, 0xFA, 2, 2, 1);                                  // y + 1
                        ymm_shift(4, 2, 2, 1);
                        ymm(1, 0xEB, 0, 0, 2);                                  // vpor
                    } else {
                        // SQSHL: left by max(b, 0), then right by max(b, 0) - b.
                        ymm(1, 0xEF, 2, 2, 2);
                        ymm(2, 0x3D, 2, 2, 1);                                  // vpmaxsd
                        ymm(2, 0x47, 0, 0, 2);
                        ymm(1, 0xFA, 1, 2, 1);
                        ymm(2, 0x46, 0, 0, 1);
                    }
                    int result = 0;
                    if (saturates) {
                        result = 1;
                        ymm_ones(1);
                        ymm_shift(2, 1, 1, (u ? 32 : 33) - bits);               // the lane's maximum
                        ymm(2, u ? 0x3B : 0x39, 1, 0, 1);                       // vpmin{u,s}d
                        if (!u) {
                            ymm_ones(2); ymm_shift(6, 2, 2, bits - 1);          // and minimum
                            ymm(2, 0x3D, 1, 1, 2);
                        }
                        ymm(1, 0xEF, 2, 0, 1);                                  // nonzero where a lane was clamped
                        emit_simd_qc_if_nonzero(2, true);
                    } else {
                        ymm_shift(6, 0, 0, 32 - bits); ymm_shift(4, 0, 0, 32 - bits);   // truncate; the pack is then exact
                    }
                    emit_vex3(3, false, 0, 1, result, 2, true, 0x39, true); emit_byte(1);     // vextracti128 xmm2: lanes 4-7
                    if (saturates && u && sz) emit_vex3(2, false, result, 1, 0, 2, true, 0x2B);   // vpackusdw
                    else emit_vex3(1, false, result, 1, 0, 2, true, 0x6B);                        // vpackssdw
                    emit_byte(0xC5); emit_byte(0xF8); emit_byte(0x77);          // vzeroupper
                };
                const int to_bytes = saturates && u ? 0x67 : 0x63;              // pack{us,ss}wb
                eight_lanes(false);
                if (sz == 0 && q) {
                    movdqa(3, 0);                                               // free here: not cache compatible
                    eight_lanes(true);
                    sse2_op(to_bytes, 3, 0);
                    store_vec(3, rd, true);
                    return true;
                }
                if (sz == 0) sse2_op(to_bytes, 0, 0);
                store_vec(0, rd, q);
                return true;
            }
            // SRSHL/URSHL .2s/.4s. With b = SInt(Vm lane<7:0>): left n << b, which
            // vpsllvd makes 0 for a negative b; right (y >> 1) + (y & 1) with
            // y = n >> (-b - 1), which holds for every count from 1 up.
            auto count = [&]() {                                          // xmm1 = b
                load_vec(1, rm);
                sse2_imm(0x72, 1, 6, 24);
                sse2_imm(0x72, 1, 4, 24);
            };
            load_vec(0, rn);
            count();
            sse2_op(0x76, 2, 2);
            sse2_op(0xFA, 2, 1);                                          // -1 - b
            emit_vex3(2, false, 0, 1, 2, 2, true, u ? 0x45 : 0x46);       // y = vps{r,ra}vd xmm0, xmm2
            movdqa(1, 2);
            sse2_imm(0x72, 1, u ? 2 : 4, 1);                              // y >> 1
            sse2_imm(0x72, 2, 6, 31);
            sse2_imm(0x72, 2, 2, 31);                                     // y & 1
            sse2_op(0xFE, 2, 1);                                          // right
            count();
            emit_vex3(2, false, 0, 1, 0, 1, true, 0x47);                  // vpsllvd xmm0, xmm0, xmm1
            sse2_imm(0x72, 1, 4, 31);                                     // b < 0
            sse2_op(0xDB, 2, 1);
            sse2_op(0xEB, 0, 2);
            store_vec(0, rd, q);
            return true;
        }
        case NativeSimdKind::PairScalar: {
            const bool is_double = !u || ((w >> 22) & 1);
            if (u) clobber_flags();
            load_vec(0, rn);
            movdqa(1, 0);
            sse2_imm(0x73, 1, 3, is_double ? 8 : 4);                      // psrldq: lane 1
            if (!u) {                                                     // ADDP Dd
                sse2_op(0xD4, 0, 1);
                store_vec(0, rd, false);
                return true;
            }
            // FADDP: a NaN result takes the interpreter step. Everything above the result is zeroed.
            if (is_double) {
                sse_f2(0x58, 0, 1);                                       // addsd
                sse2_f3(0x7E, 0, 0);                                      // movq
            } else {
                sse2_f3(0x58, 0, 1);                                      // addss
                sse2_imm(0x73, 0, 7, 12);
                sse2_imm(0x73, 0, 3, 12);
            }
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, is_double ? 8 : 4, false);
            store_vec(0, rd, true);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::Insert: {
            // INS Vd.T[lane], Rn: imm5 (the Vm field) is the lane number above a one that marks the size.
            const unsigned log = __builtin_ctz(rm), lane = static_cast<unsigned>(rm) >> (log + 1);
            const bool in_place = !fp_cache_active_ && xd >= 0;
            const int x = in_place ? xd : 0;
            if (!in_place) load_vec(0, rd);
            auto insert = [&](int map, bool wide, uint8_t op, int src, unsigned imm) {
                if (in_place) emit_vex3(map, wide, x, 1, x, src, true, op);
                else {
                    emit_byte(0x66);
                    if (wide) emit_byte(0x48);
                    emit_byte(0x0F);
                    if (map == 3) emit_byte(0x3A);
                    emit_byte(op); emit_byte(modrm(3, x, src));
                }
                emit_byte(static_cast<uint8_t>(imm));
            };
            if (rn == 31 && log >= 2) {
                // Common in vec3 code (w = 0): insertps copies lane 0 onto itself and clears the lanes in its mask.
                insert(3, false, 0x21, x, log == 2 ? 1u << lane : 3u << (2 * lane));
            } else {
                flush_invalidate_host_regs(1u << RAX);
                if (rn == 31) emit_mov_imm32_zext(RAX, 0);
                else load_vreg_to_reg(RAX, static_cast<uint16_t>(rn));  // the current mapping, which can be a loop pin
                if (log == 1) insert(1, false, 0xC4, RAX, lane);         // pinsrw
                else insert(3, log == 3, log == 0 ? 0x20 : 0x22, RAX, lane);  // pinsrb/d/q
            }
            if (in_place) vec_cache_mark_dirty(rd);
            else store_vec(0, rd, true);
            return true;
        }
        case NativeSimdKind::PairwiseFp: {
            // FADDP: the pairs of Vn, then those of Vm, which is what haddps/haddpd compute.
            const bool is_double = (w >> 22) & 1;
            clobber_flags();
            load_vec(0, rn);
            load_vec(1, rm);
            if (!q) { sse2_op(0x6C, 0, 1); movdqa(1, 0); }                // .2s: both low halves in one register
            if (is_double) sse2_op(0x7C, 0, 1);
            else sse_f2(0x7C, 0, 1);
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, is_double ? 8 : 4, q);
            store_vec(0, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::RoundConvertFp: {
            // FCVTN/P/M .4s/.2s: round each lane to an integer, then cvttps2dq.
            // That pair is exact for an in-range lane, so the lanes that need
            // ARM's saturation or its IOC bit take the interpreter step: any
            // NaN, any |rounded| >= 2^31, and for the unsigned forms any
            // negative lane (their low bound is 0 and the sign bit is the test;
            // -0 goes the same way, which costs a step and nothing else). The
            // unsigned forms give up their 2^31..2^32 half this way because a
            // float32 cannot subtract 2^31 exactly, and buys exactness with it.
            // FPCR.FZ
            // also takes the step, because it flushes denormal inputs to zero
            // and reports IDC, which the in-range path below does not model.
            const bool is_unsigned = (w >> 29) & 1;
            const uint32_t form = w & 0x9FBFFC00u;
            const uint8_t mode = form == 0x0EA1A800u ? 2    // FCVTP: roundps up
                               : form == 0x0E21B800u ? 1    // FCVTM: roundps down
                               : 0;                         // FCVTN: nearest even
            const uint32_t lanes = q ? 15u : 3u;
            clobber_flags();
            flush_invalidate_host_regs(1u << RAX);   // the FPCR test below uses EAX
            clobber_host_reg(RAX);
            load_vec(0, rn);
            if (!q) { emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E); emit_byte(0xC0); } // movq: lanes 2-3 are not part of .2s
            auto roundps = [&](int dst, int src) {
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A); emit_byte(0x08);
                emit_byte(static_cast<uint8_t>(0xC0 | (dst << 3) | src));
                emit_byte(static_cast<uint8_t>(mode | 8));   // precision exception off
            };
            // Guard mask in XMM1: |rounded| >= bound (NLT_US, so NaN too).
            roundps(1, 0);
            sse2_imm(0x72, 1, 6, 1);                                // pslld xmm1, 1
            sse2_imm(0x72, 1, 2, 1);                                // psrld xmm1, 1: |rounded|
            emit_mask(2, 0x4F0000004F000000ull);                    // 2^31 in every lane
            fp_compare(1, 2, 5, false);
            if (is_unsigned) {
                roundps(2, 0);
                sse2_imm(0x72, 2, 4, 31);                           // psrad: sign lanes
                sse2_op(0xEB, 1, 2);                                // por
            }
            emit_byte(0x8B); emit_modrm_disp(0, CPU_REG, FPCR_OFF); // mov eax, [cpu+FPCR]
            emit_byte(0x25); emit_u32(1u << 24);                    // and eax, FZ
            emit_byte(0xC1); emit_byte(0xE0); emit_byte(7);         // shl eax, 7: 0x80000000
            emit_vmovq_gpr_to_xmm(2, RAX);
            sse2_op(0xEB, 1, 2);                                    // por: FZ set -> step
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, 4, q, true);
            // Every lane is in range: only the inexact bit can be added.
            roundps(1, 0);
            movdqa(2, 1);
            fp_compare(2, 0, 4, false);                             // rounded != x
            emit_byte(0x0F); emit_byte(0x50); emit_byte(0xC2);      // movmskps eax, xmm2
            emit_byte(0x25); emit_u32(lanes);
            emit_byte(0xF7); emit_byte(0xD8);                       // neg eax
            emit_byte(0x19); emit_byte(0xC0);                       // sbb eax, eax: 1 if any
            emit_byte(0x83); emit_byte(0xE0); emit_byte(16);        // and eax, IXC
            emit_byte(0x09); emit_modrm_disp(0, CPU_REG, FPSR_OFF); // or [cpu+FPSR], eax
            emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x5B); emit_byte(0xC9); // cvttps2dq xmm1, xmm1 (F3 0F 5B /r)
            store_vec(1, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::AcrossLong: {
            // UADDLV Hd, Vn.8b/.16b: psadbw against zero sums each half.
            const int src = held ? xn : 0;
            if (!held) load_vec(0, rn);
            if (has_fma3()) {
                vex(1, 0xEF, 1, 1, 1);                                   // vpxor xmm1
                vex(1, 0xF6, 0, src, 1);                                 // vpsadbw xmm0, src, xmm1
            } else {
                sse2_op(0xEF, 1, 1);
                sse2_op(0xF6, 0, 1);
            }
            if (q) {
                movdqa(1, 0);
                sse2_imm(0x73, 1, 3, 8);                                 // psrldq: the upper half's sum
                sse2_op(0xFE, 0, 1);                                     // paddd
            }
            store_vec(0, rd, false);
            return true;
        }
        case NativeSimdKind::Reciprocal: {
            // Ordinary lanes only; the rest (NaN, infinity, zero, a result out of range) take the helper, which also
            // knows every FPSR bit. XMM1 collects the lanes that need it.
            const bool step = (w >> 10) & 1;                             // FRECPS/FRSQRTS, else the estimates
            const bool sqrt = step ? (w >> 23) & 1 : u;
            clobber_flags();
            flush_invalidate_host_regs(1u << RAX);
            clobber_host_reg(RAX);
            auto splat = [&](int xmm, uint32_t bits) {
                emit_mov_imm32_zext(RAX, bits);
                emit_vmovq_gpr_to_xmm(xmm, RAX);
                emit_vex3(1, false, 0, 1, xmm, xmm, true, 0x70); emit_byte(0);   // vpshufd
            };
            auto source = [&](int scratch, int vreg, int pinned) {
                if (!fp_cache_active_ && pinned >= 0) return pinned;
                load_vec(scratch, vreg);
                return scratch;
            };
            if (step) {
                // FRECPS = 2 - n*m, FRSQRTS = (3 - n*m) / 2, rounded once: halving is exact for a result this size.
                splat(0, sqrt ? 0x40400000u : 0x40000000u);
                const int a = source(1, rn, xn), b = source(2, rm, xm);
                emit_vex_fma(0, a, b, false, true);                      // xmm0 -= n*m
                if (sqrt) {
                    splat(1, 0x3F000000u);
                    emit_vex_fp_binop(0, 0, 1, 0x59, false);             // vmulps by 0.5
                }
                // Exponent bit 30 is clear exactly when |result| < 2. That excludes NaN, infinity and every overflow.
                vex_shift(0x72, 6, 1, 0, 1);
                vex_shift(0x72, 4, 1, 1, 31);
                // The result is almost always inexact. IXC accumulates, so once it is set there is nothing to report;
                // until then, and under FPCR.FZ (IDC), the helper decides. One word holds FZ (bit 0) and IXC (bit 12).
                static_assert(FPSR_OFF == FPCR_OFF + 4);
                emit_byte(0x0F); emit_byte(0xB7); emit_modrm_disp(RAX, CPU_REG, FPCR_OFF + 3);  // movzx eax, word
                emit_byte(0x25); emit_u32(0x1001);                       // and
                emit_byte(0x35); emit_u32(0x1000);                       // xor: zero when IXC is set and FZ clear
                emit_vmovq_gpr_to_xmm(2, RAX);
                vex(1, 0xEB, 1, 1, 2);                                   // vpor
            } else {
                // Arm's estimate is 1/x or 1/sqrt(x) at the middle of the interval that x's leading fraction bits name
                // (8 of them, 7 for the root), rounded to 8 fraction bits. No such value is near a rounding boundary,
                // so the host's division and square root give it in every rounding mode.
                const uint8_t low = sqrt ? 16 : 15;
                const int x = source(0, rn, xn);
                splat(1, 1u << (low - 1));
                vex_shift(0x72, 2, 0, x, low);
                vex_shift(0x72, 6, 0, 0, low);
                vex(1, 0xEB, 0, 0, 1);                                   // the middle
                if (sqrt) emit_vex3(1, false, 0, 0, 0, 0, true, 0x51);   // vsqrtps
                splat(2, 0x3F800000u);
                emit_vex_fp_binop(0, 2, 0, 0x5E, false);                 // vdivps
                if (sqrt) vex_shift(0x72, 2, 1, 1, 1);                   // half of the last kept bit: 0x4000
                vex(1, 0xFE, 0, 0, 1);                                   // vpaddd
                vex_shift(0x72, 2, 0, 0, 15);
                vex_shift(0x72, 6, 0, 0, 15);
                if (sqrt) {
                    // A positive normal x gives less than 2^63. Zero, a subnormal, a negative or a NaN gives that or
                    // more, or a sign, which is more again as an unsigned number.
                    splat(2, 0x5F000000u);
                    vex(2, 0x3F, 1, 0, 2);                               // vpmaxud
                    vex(1, 0x76, 1, 1, 0);                               // vpcmpeqd: the result is the larger
                } else {
                    // Exponents 1 to 252 have a normal estimate: (|x| << 1) - (1 << 24) is below 0xFC000000 for them.
                    splat(2, 0x01000000u);
                    const int again = source(1, rn, xn);
                    vex_shift(0x72, 6, 1, again, 1);
                    vex(1, 0xFA, 1, 1, 2);                               // vpsubd
                    vex_shift(0x72, 4, 1, 1, 26);
                    vex(1, 0x76, 2, 2, 2);
                    vex(1, 0x76, 1, 1, 2);                               // six leading ones
                }
            }
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, 4, q, true);
            store_vec(0, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case NativeSimdKind::RoundFp: {
            // FRINTN/M/P/Z: (sz bit 23, opcode bit 12) is ROUNDPS mode 0-3.
            // NaN lanes take the exact interpreter step (payloads, FPCR.DN).
            const bool is_double = (w >> 22) & 1;
            const uint8_t mode = static_cast<uint8_t>((((w >> 23) & 1) << 1) | ((w >> 12) & 1));
            clobber_flags();
            load_vec(0, rn);
            emit_byte(0x66); emit_byte(0x0F); emit_byte(0x3A);
            emit_byte(is_double ? 0x09 : 0x08); emit_byte(0xC0);             // roundp{s,d} xmm0,xmm0
            emit_byte(mode | 8);                                             // precision exception off
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, is_double ? 8 : 4, q);
            store_vec(0, rd, q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        default:
            return false;
    }
}
}  // namespace arm64emu
