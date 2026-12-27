// Inline half-precision arithmetic (FEAT_FP16, FEAT_FHM) with F16C. Operands widen to single, one operation runs, the
// result is narrowed as MXCSR says. HalfFloat.hpp is the reference; a lane that this cannot do exactly takes its helper.
//
// Rounding to single and then to half equals one rounding for +, -, *, / and the square root (24 >= 2 * 11 + 2). A fused
// sum can differ in one case: single rounded it onto the midpoint of two halves. MulAdd below finds those lanes.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/CodeGen/Native/HalfSIMD.hpp"
#include "Interpreter/FloatSIMD/HalfFloat.hpp"
namespace arm64emu {
HalfPlan half_plan(uint32_t w) {
    HalfPlan p;
    const unsigned u = (w >> 29) & 1, a = (w >> 23) & 1, q = (w >> 30) & 1;
    const auto rm = static_cast<int8_t>((w >> 16) & 31), rd = static_cast<int8_t>(w & 31);
    p.n = static_cast<int8_t>((w >> 5) & 31);
    if (fp_decode::is_half_scalar(w)) {
        if ((w >> 24) & 1) {                                         // FMADD, FMSUB, FNMADD, FNMSUB
            p.op = HalfPlan::MulAdd;
            p.m = rm;
            p.acc = static_cast<int8_t>((w >> 10) & 31);
            p.negate_acc = (w >> 21) & 1;
            p.negate_product = ((w >> 21) ^ (w >> 15)) & 1;
        } else if (((w >> 10) & 3) == 2) {
            static constexpr HalfPlan::Op kOps[] = {HalfPlan::Mul, HalfPlan::Div, HalfPlan::Add, HalfPlan::Sub, HalfPlan::Max,
                                                    HalfPlan::Min, HalfPlan::Max, HalfPlan::Min, HalfPlan::Mul};
            const unsigned opcode = (w >> 12) & 15;
            p.op = kOps[opcode];
            p.m = rm;
            p.flip_sign = opcode == 8;
        } else if (((w >> 10) & 7) == 4) {
            p.op = HalfPlan::Immediate;
            p.immediate = half_immediate((w >> 13) & 0xFF);
        } else if (((w >> 10) & 31) == 16) {
            const unsigned opcode = (w >> 15) & 63;
            static constexpr HalfPlan::Op kOps[] = {HalfPlan::Move, HalfPlan::Abs, HalfPlan::Neg, HalfPlan::Sqrt};
            static constexpr uint8_t kRounding[] = {0, 2, 1, 3};     // FRINTN, P, M, Z; A, X and I keep the helper
            if (opcode < 4) p.op = kOps[opcode];
            else if (opcode >= 8 && opcode < 12) { p.op = HalfPlan::Round; p.rounding = kRounding[opcode - 8]; }
        }
        return p;
    }
    const bool scalar = (w >> 28) & 1;
    p.lanes = scalar ? 1 : q ? 8 : 4;
    const bool widen_element = (w & 0xBFC0B400) == (u ? 0x2F808000u : 0x0F800000u);
    if (widen_element || (w & 0xBF60FC00) == (u ? 0x2E20CC00u : 0x0E20EC00u)) {
        p.op = HalfPlan::WidenAdd;
        p.lanes = q ? 4 : 2;
        p.acc = rd;
        p.upper = u;
        p.negate_product = (w >> (widen_element ? 14 : 23)) & 1;
        p.m = widen_element ? rm & 15 : rm;
        if (widen_element) p.index = static_cast<int8_t>(((w >> 11) & 1) << 2 | ((w >> 21) & 1) << 1 | ((w >> 20) & 1));
        return p;
    }
    auto compare = [&](HalfPlan::Op op, bool swap) { p.op = op; p.swap = swap; };
    if (!((w >> 24) & 1)) {
        if ((w & 0x0060C400) == 0x00400400) {                        // three same
            p.m = rm;
            switch (u << 4 | a << 3 | ((w >> 11) & 7)) {
                case 0x00: case 0x06: p.op = HalfPlan::Max; break;
                case 0x08: case 0x0E: p.op = HalfPlan::Min; break;
                case 0x01: case 0x09: p.op = HalfPlan::MulAdd; p.acc = rd; p.negate_product = a; break;
                case 0x02: p.op = HalfPlan::Add; break;
                case 0x0A: p.op = HalfPlan::Sub; break;
                case 0x03: case 0x13: p.op = HalfPlan::Mul; break;   // FMULX: infinity * 0 is a NaN here, so the helper's
                case 0x17: p.op = HalfPlan::Div; break;
                case 0x1A: p.op = HalfPlan::Sub; p.clear_sign = true; break;
                case 0x04: compare(HalfPlan::Equal, false); break;
                case 0x14: compare(HalfPlan::GreaterEqual, false); break;
                case 0x1C: compare(HalfPlan::Greater, false); break;
                case 0x15: compare(HalfPlan::GreaterEqual, false); p.magnitude = true; break;
                case 0x1D: compare(HalfPlan::Greater, false); p.magnitude = true; break;
                default: break;
            }
        } else if ((w & 0x007E0C00) == 0x00780800) {                 // two-register miscellaneous
            p.is_unsigned = u;
            switch (u << 6 | a << 5 | ((w >> 12) & 31)) {
                case 0x18: case 0x38: case 0x19: case 0x39:          // FRINTN, FRINTP, FRINTM, FRINTZ
                    p.op = HalfPlan::Round; p.rounding = static_cast<uint8_t>(a << 1 | ((w >> 12) & 1)); break;
                case 0x1A: case 0x1B: case 0x3A: case 0x3B: case 0x5A: case 0x5B: case 0x7A: case 0x7B:  // FCVT{N,M,P,Z}{S,U}
                    p.op = HalfPlan::ToInteger; p.rounding = static_cast<uint8_t>(a << 1 | ((w >> 12) & 1)); break;
                case 0x1D: case 0x5D: p.op = HalfPlan::FromInteger; break;
                case 0x2C: compare(HalfPlan::Greater, false); break;
                case 0x2D: compare(HalfPlan::Equal, false); break;
                case 0x2E: compare(HalfPlan::Greater, true); break;
                case 0x6C: compare(HalfPlan::GreaterEqual, false); break;
                case 0x6D: compare(HalfPlan::GreaterEqual, true); break;
                case 0x2F: p.op = HalfPlan::Abs; break;
                case 0x6F: p.op = HalfPlan::Neg; break;
                case 0x7F: p.op = HalfPlan::Sqrt; break;
                default: break;
            }
            p.zero = p.op >= HalfPlan::Equal && p.op <= HalfPlan::Greater;
        }
    } else if (!scalar && !u && (w & 0x00F8FC00) == 0x0000FC00) {
        p.op = HalfPlan::Immediate;
        p.immediate = half_immediate(((w >> 16) & 7) << 5 | ((w >> 5) & 31));
    } else if ((w & 0x00C00400) == 0) {                              // by element
        const unsigned opcode = (w >> 12) & 15;
        p.op = opcode == 9 ? HalfPlan::Mul : HalfPlan::MulAdd;
        if (opcode != 9) { p.acc = rd; p.negate_product = opcode == 5; }
        p.m = rm & 15;
        p.index = static_cast<int8_t>(((w >> 11) & 1) << 2 | ((w >> 21) & 1) << 1 | ((w >> 20) & 1));
    }
    if (p.op == HalfPlan::Immediate) p.n = -1;
    return p;
}

// XMM0 becomes the result, XMM1 the lanes that need the helper, XMM2 is free. Every vector is read before Vd is written.
bool FrostJIT::emit_half_inline(const IRInst& inst) {
    const uint32_t w = inst.native_simd_opcode();
    const HalfPlan p = half_plan(w);
    const int rd = w & 31;
    const bool widen = p.op == HalfPlan::WidenAdd, scalar = p.lanes == 1, full = widen ? p.lanes == 4 : p.lanes == 8;
    const bool wide = p.lanes == 8;  // eight singles: YMM
    auto vex = [&](int map, int pp, uint8_t op, int dest, int a, int b) { emit_vex3(map, false, a, pp, dest, b, true, op, wide); };
    auto vex128 = [&](int map, uint8_t op, int dest, int a, int b) { emit_vex3(map, false, a, 1, dest, b, true, op); };
    auto shift = [&](uint8_t op, int digit, int dest, int src, int count) {
        emit_vex3(1, false, dest, 1, digit, src, true, op, wide);
        emit_byte(static_cast<uint8_t>(count));
    };
    auto shift128 = [&](uint8_t op, int digit, int dest, int src, int count) {
        emit_vex3(1, false, dest, 1, digit, src, true, op);
        emit_byte(static_cast<uint8_t>(count));
    };
    auto low_lane = [&](int x) { vex128(2, 0x34, x, 0, x); };        // vpmovzxwq: the first half, the other lanes 0
    auto high_half = [&](int dest, int src) { emit_vex3(3, false, 0, 1, src, dest, true, 0x39, true); emit_byte(1); };  // vextracti128
    // All operands are fetched, with legacy SSE, before the first one widens and dirties the upper YMM halves.
    auto fetch = [&](int x, int reg, int index, bool upper) {
        load_vec(x, reg);
        const int first = index >= 0 ? index : upper ? p.lanes : 0;
        if (first) shift128(0x73, 3, x, x, 2 * first);               // vpsrldq
        if (scalar) low_lane(x);
        else if (index >= 0) vex128(2, 0x79, x, 0, x);               // vpbroadcastw
    };
    auto to_single = [&](int x) { vex(2, 1, 0x13, x, 0, x); };       // vcvtph2ps
    // A 256-bit mask in 1 to 128 bits, and VZEROUPPER ahead of the legacy SSE that follows.
    auto end_wide = [&](bool has_mask) {
        if (!wide) return;
        if (has_mask) { high_half(2, 1); vex128(1, 0xEB, 1, 1, 2); }
        emit_byte(0xC5); emit_byte(0xF8); emit_byte(0x77);
    };
    // FPCR.FZ16 (bit 19) flushes subnormal halves, which F16C does not: the helper runs then.
    auto add_flush_mode = [&](bool has_mask) {
        const int x = has_mask ? 2 : 1;
        emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6E); emit_modrm_disp(x, CPU_REG, FPCR_OFF);  // movd
        shift128(0x72, 6, x, x, 12);
        shift128(0x72, 2, x, x, 31);
        if (has_mask) vex128(1, 0xEB, 1, 1, 2);
    };
    auto unordered = [&] { vex(1, 0, 0xC2, 1, 0, 0); emit_byte(3); };  // vcmpunordps ymm1,ymm0,ymm0
    auto narrow = [&] {
        emit_vex3(3, false, 0, 1, 0, 0, true, 0x1D, wide); emit_byte(4);  // vcvtps2ph, rounding as MXCSR says
        if (scalar) low_lane(0);                                     // 0 - 0 may have left -0 in the unused lanes
    };
    // Eight or four dwords in 0 to words.
    auto pack = [&](bool is_unsigned) {
        int second = 0;
        if (wide) { high_half(2, 0); second = 2; }
        if (is_unsigned) vex128(2, 0x2B, 0, 0, second); else vex128(1, 0x6B, 0, 0, second);
    };
    auto sign_bits = [&](int x) { vex128(1, 0x75, x, x, x); shift128(0x71, 6, x, x, 15); };  // 0x8000 in every word
    auto commit = [&](bool guarded, int guard_all) {
        if (!guarded) { store_vec(0, rd, full); return; }
        const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, 4, guard_all, true);
        store_vec(0, rd, full);
        finish_simd_fp_guard(special_done);
    };
    clobber_flags();
    switch (p.op) {
        case HalfPlan::Immediate:
        case HalfPlan::MulAdd:                                       // needs a constant
            flush_invalidate_host_regs(1u << RAX);
            clobber_host_reg(RAX);
            break;
        default: break;
    }
    switch (p.op) {
        case HalfPlan::Immediate:
            emit_mov_imm64(RAX, scalar ? p.immediate : p.immediate * 0x0001000100010001ull);
            emit_vmovq_gpr_to_xmm(0, RAX);
            if (full) vex128(1, 0x6C, 0, 0, 0);                      // vpunpcklqdq
            commit(false, false);
            return true;
        case HalfPlan::Move: case HalfPlan::Abs: case HalfPlan::Neg:
            load_vec(0, p.n);
            if (scalar) low_lane(0);
            if (p.op != HalfPlan::Move) {
                sign_bits(1);
                if (p.op == HalfPlan::Abs) vex128(1, 0xDF, 0, 1, 0); else vex128(1, 0xEF, 0, 0, 1);  // vpandn, vpxor
                if (scalar) low_lane(0);
            }
            commit(false, false);
            return true;
        case HalfPlan::FromInteger:                                  // exact in single
            load_vec(0, p.n);
            if (scalar) low_lane(0);
            vex(2, 1, p.is_unsigned ? 0x33 : 0x23, 0, 0, 0);         // vpmov{z,s}xwd
            vex(1, 0, 0x5B, 0, 0, 0);                                // vcvtdq2ps
            narrow();
            end_wide(false);
            commit(false, false);
            return true;
        case HalfPlan::Equal: case HalfPlan::GreaterEqual: case HalfPlan::Greater: {
            fetch(1, p.n, -1, false);
            if (!p.zero) fetch(2, p.m, -1, false);
            to_single(1);
            if (p.zero) vex(1, 1, 0xEF, 2, 2, 2); else to_single(2);
            if (p.magnitude)
                for (int x = 1; x <= 2; ++x) { shift(0x72, 6, x, x, 1); shift(0x72, 2, x, x, 1); }
            // cmpps knows less-than and less-or-equal: the second operand goes first, unless the plan swaps them.
            vex(1, 0, 0xC2, 0, p.swap ? 1 : 2, p.swap ? 2 : 1);
            emit_byte(p.op == HalfPlan::Equal ? 0 : p.op == HalfPlan::Greater ? 1 : 2);
            pack(false);
            if (scalar) low_lane(0);
            end_wide(false);
            add_flush_mode(false);
            commit(true, true);
            return true;
        }
        case HalfPlan::ToInteger:
            fetch(0, p.n, -1, false);
            to_single(0);
            if (p.rounding != 3) { emit_vex3(3, false, 0, 1, 0, 0, true, 0x08, wide); emit_byte(p.rounding | 8); }  // vroundps
            vex(1, 2, 0x5B, 0, 0, 0);                                // vcvttps2dq
            shift(0x72, 6, 1, 0, 1);                                 // 0x80000000 (NaN, infinity) alone has bit 31 != bit 30
            vex(1, 1, 0xEF, 1, 1, 0);
            shift(0x72, 2, 1, 1, 31);
            if (wide) { high_half(2, 1); vex128(1, 0xEB, 1, 1, 2); }
            pack(p.is_unsigned);
            end_wide(false);
            add_flush_mode(true);
            commit(true, true);
            return true;
        case HalfPlan::Max: case HalfPlan::Min: {
            // maxps and minps return their second operand for a NaN and for zeros of either sign. Both orders together
            // show the NaN, and AND (OR for the minimum) gives +0 (-0) for zeros of different signs.
            const uint8_t op = p.op == HalfPlan::Max ? 0x5F : 0x5D;
            fetch(1, p.n, -1, false);
            fetch(2, p.m, -1, false);
            to_single(1);
            to_single(2);
            vex(1, 0, op, 0, 1, 2);
            vex(1, 0, op, 1, 2, 1);
            vex(1, 0, 0xC2, 2, 0, 1); emit_byte(3);
            vex(1, 0, p.op == HalfPlan::Max ? 0x54 : 0x56, 0, 0, 1);
            vex(1, 0, 0x28, 1, 0, 2);
            narrow();
            end_wide(true);
            add_flush_mode(true);
            commit(true, true);
            return true;
        }
        default: break;
    }
    if (widen) {                                                     // the product is exact, so this is Arm's one rounding
        fetch(1, p.n, -1, p.upper);
        fetch(2, p.m, p.index, p.upper);
        load_vec(0, p.acc);
        to_single(1);
        to_single(2);
        emit_vex_fma(0, 1, 2, false, p.negate_product);
        unordered();
        add_flush_mode(true);
        commit(true, full);
        return true;
    }
    if (p.op == HalfPlan::MulAdd) {
        fetch(1, p.n, -1, false);
        fetch(2, p.m, p.index, false);
        fetch(0, p.acc, -1, false);
        for (int x = 0; x <= 2; ++x) to_single(x);
        vex(2, 1, static_cast<uint8_t>(0xB8 + (p.negate_product ? 4 : 0) + (p.negate_acc ? 2 : 0)), 0, 1, 2);
        // Lanes whose single result lies exactly between two halves may have been rounded there. For a normal half that is
        // 1 followed by twelve zeros below its last bit; below 2^-14 the place moves, so every such result counts.
        // Smaller than 2^-24 the sum was exact.
        vex(1, 1, 0xFE, 1, 0, 0);                                    // vpaddd: magnitude << 1
        vex(1, 1, 0x76, 2, 2, 2);
        vex(1, 1, 0xFE, 1, 1, 2);                                    // minus 1, so that 0 is the largest
        emit_mov_imm32_zext(RAX, 0x70FFFFFEu);
        emit_vex3(1, true, 0, 1, 2, RAX, true, 0x6E);                // vmovq
        vex(2, 1, 0x58, 2, 0, 2);                                    // vpbroadcastd
        vex(2, 1, 0x3B, 2, 2, 1);                                    // vpminud
        vex(1, 1, 0x76, 1, 1, 2);                                    // vpcmpeqd: below 2^-14 and not 0
        shift(0x72, 6, 2, 0, 19);
        vex(2, 1, 0x1E, 2, 0, 2);                                    // vpabsd keeps the sign of 0x80000000 alone
        vex(1, 1, 0xEB, 1, 1, 2);
        vex(1, 0, 0xC2, 2, 0, 0); emit_byte(3);
        vex(1, 1, 0xEB, 1, 1, 2);
        shift(0x72, 2, 1, 1, 31);
        narrow();
        end_wide(true);
        add_flush_mode(true);
        commit(true, true);
        return true;
    }
    fetch(1, p.n, -1, false);
    if (p.m >= 0) fetch(2, p.m, p.index, false);
    to_single(1);
    if (p.m >= 0) to_single(2);
    const int pp = scalar ? 2 : 0;                                   // the unused lanes of a scalar are 0: 0 / 0 must not run
    switch (p.op) {
        case HalfPlan::Sqrt: vex(1, 0, 0x51, 0, 0, 1); break;
        case HalfPlan::Round: emit_vex3(3, false, 0, 1, 0, 1, true, 0x08, wide); emit_byte(p.rounding | 8); break;
        default: {
            const uint8_t op = p.op == HalfPlan::Add ? 0x58 : p.op == HalfPlan::Sub ? 0x5C : p.op == HalfPlan::Mul ? 0x59 : 0x5E;
            vex(1, pp, op, 0, 1, 2);
        }
    }
    unordered();
    narrow();
    end_wide(true);
    if (p.clear_sign || p.flip_sign) {
        sign_bits(2);
        if (p.clear_sign) vex128(1, 0xDF, 0, 2, 0); else vex128(1, 0xEF, 0, 0, 2);
        if (scalar) low_lane(0);
    }
    add_flush_mode(true);
    commit(true, true);
    return true;
}
}  // namespace arm64emu
