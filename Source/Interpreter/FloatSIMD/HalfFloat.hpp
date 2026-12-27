// HalfFloat.hpp — half-precision arithmetic (FEAT_FP16), the widening multiply-adds (FEAT_FHM) and the complex
// instructions of every precision (FEAT_FCMA), for the interpreter and the JIT's native SIMD helpers.
//
// An operand widens to double exactly, the shared Arm helpers of FloatCommon.hpp compute in double, and the result is
// rounded to half as FPCR.RMode says. Both steps round the same way, so directed modes cannot differ from one rounding.
// To nearest: sums and products of halves are exact in double; 53 bits are more than the 2 * 11 + 2 that quotients and
// square roots need; and a fused sum too wide for 53 bits has an addend whose half grid the product cannot move it off.
// A widened subnormal is a normal double, so only FPCR.FZ16 flushes here, never FPCR.FZ.
#pragma once
#include "Interpreter/FloatSIMD/FloatCommon.hpp"
namespace arm64emu {
// An operand of arithmetic. A NaN keeps its payload and stays signalling, for the NaN rules of the shared helpers.
static inline double half_operand(uint16_t h, uint32_t fpcr) {
    const uint16_t magnitude = h & 0x7FFF;
    if (magnitude > 0x7C00) return fp_from<double>(static_cast<uint64_t>(h & 0x8000) << 48 | 0x7FF0000000000000ull |
                                                   static_cast<uint64_t>(h & 0x3FF) << 42);
    if ((fpcr & (1u << 19)) && magnitude < 0x400) h &= 0x8000;
    return h2f(h);
}
static inline uint16_t half_result(double v, uint32_t fpcr) {
    if ((fpcr & (1u << 19)) && std::fabs(v) < 0x1p-14) return std::signbit(v) ? 0x8000 : 0;
    return d2h(v, fpcr);
}
// (-1)^negative * magnitude / 2^fraction_bits with one rounding: the bits below double's 53 are kept as a sticky bit.
static inline uint16_t half_from_integer(uint64_t magnitude, bool negative, int fraction_bits, uint32_t fpcr) {
    if (!magnitude) return 0;
    const int excess = 11 - __builtin_clzll(magnitude);
    if (excess > 0) {
        const bool sticky = magnitude & ((1ull << excess) - 1);
        magnitude = magnitude >> excess | sticky;
        fraction_bits -= excess;
    }
    const double v = std::ldexp(static_cast<double>(magnitude), -fraction_bits);
    return half_result(negative ? -v : v, fpcr);
}
// VFPExpandImm for half precision.
static inline uint16_t half_immediate(unsigned imm8) {
    const unsigned b = (imm8 >> 6) & 1;
    return static_cast<uint16_t>((imm8 >> 7) << 15 | (b ? 0x3000 : 0x4000) | (imm8 & 0x3F) << 6);
}
// The rounding of an FCVT to integer, by the mode numbers of arm_frint: 0 N, 1 A, 2 M, 4 Z, 6 P. NaN gives 0.
static inline double half_to_integral(uint16_t h, int mode, uint32_t fpcr) {
    const double v = half_operand(h, fpcr);
    return std::isnan(v) ? 0 : arm_frint(mode, v, false);
}
static inline uint16_t saturate_to_16(double integral, bool is_unsigned) {
    const double lo = is_unsigned ? 0 : -32768, hi = is_unsigned ? 65535 : 32767;
    return static_cast<uint16_t>(static_cast<int32_t>(integral < lo ? lo : integral > hi ? hi : integral));
}
static inline uint16_t half_binop(ArmFpOp op, uint16_t a, uint16_t b, uint32_t fpcr) {
    return half_result(arm_fp_binop(op, half_operand(a, fpcr), half_operand(b, fpcr), (fpcr >> 25) & 1), fpcr);
}
static inline uint16_t half_muladd(uint16_t addend, uint16_t a, uint16_t b, uint32_t fpcr) {
    return half_result(arm_fp_muladd(half_operand(addend, fpcr), half_operand(a, fpcr), half_operand(b, fpcr),
                                     (fpcr >> 25) & 1), fpcr);
}
// One lane of the one-operand instructions, by U, bit 23 and opcode<16:12> of the AdvSIMD form. False when unallocated.
static inline bool half_unary(CPU& cpu, unsigned u, unsigned a, unsigned opcode, uint16_t h, uint16_t& out) {
    const uint32_t fpcr = cpu.fpcr;
    const bool dn = (fpcr >> 25) & 1;
    const double v = half_operand(h, fpcr);
    auto mask = [&](bool set) { out = set ? 0xFFFF : 0; return true; };
    auto round = [&](int mode) { out = half_result(arm_frint(mode, v, dn), fpcr); return true; };
    auto convert = [&](int mode) { out = saturate_to_16(half_to_integral(h, mode, fpcr), u); return true; };
    switch (u << 6 | a << 5 | opcode) {
        case 0x18: return round(0);                                           // FRINTN
        case 0x19: return round(2);                                           // FRINTM
        case 0x38: return round(6);                                           // FRINTP
        case 0x39: return round(4);                                           // FRINTZ
        case 0x58: return round(1);                                           // FRINTA
        case 0x59: out = half_result(arm_frint_current(cpu, v, true), fpcr); return true;    // FRINTX
        case 0x79: out = half_result(arm_frint_current(cpu, v, false), fpcr); return true;   // FRINTI
        case 0x1A: case 0x5A: return convert(0);                              // FCVTNS, FCVTNU
        case 0x1B: case 0x5B: return convert(2);                              // FCVTMS, FCVTMU
        case 0x1C: case 0x5C: return convert(1);                              // FCVTAS, FCVTAU
        case 0x3A: case 0x7A: return convert(6);                              // FCVTPS, FCVTPU
        case 0x3B: case 0x7B: return convert(4);                              // FCVTZS, FCVTZU
        case 0x1D: {                                                          // SCVTF
            const int16_t i = static_cast<int16_t>(h);
            out = half_from_integer(static_cast<uint64_t>(i < 0 ? -i : i), i < 0, 0, fpcr);
            return true;
        }
        case 0x5D: out = half_from_integer(h, false, 0, fpcr); return true;   // UCVTF
        case 0x2C: return mask(v > 0);                                        // FCMGT, FCMEQ, FCMLT, FCMGE, FCMLE with zero
        case 0x2D: return mask(v == 0);
        case 0x2E: return mask(v < 0);
        case 0x6C: return mask(v >= 0);
        case 0x6D: return mask(v <= 0);
        case 0x2F: out = h & 0x7FFF; return true;                             // FABS
        case 0x6F: out = h ^ 0x8000; return true;                             // FNEG
        case 0x7F: out = half_result(arm_fp_sqrt(v, dn), fpcr); return true;  // FSQRT
        case 0x3D: case 0x7D:                                                 // FRECPE, FRSQRTE
            out = half_result(arm_recip_estimate(cpu, v, u), fpcr);
            return true;
        case 0x3F: {                                                          // FRECPX
            const unsigned exponent = (h >> 10) & 0x1F;
            out = std::isnan(v) ? half_result(v, fpcr)
                                : static_cast<uint16_t>((h & 0x8000) | (exponent ? ~exponent & 0x1F : 0x1E) << 10);
            return true;
        }
        default: return false;
    }
}
// One lane of the three-same instructions that are not pairwise, by U, bit 23 and opcode<13:11>.
static inline bool half_binary(CPU& cpu, unsigned u, unsigned a, unsigned opcode, uint16_t d, uint16_t n, uint16_t m, uint16_t& out) {
    const uint32_t fpcr = cpu.fpcr;
    const double x = half_operand(n, fpcr), y = half_operand(m, fpcr);
    auto mask = [&](bool set) { out = set ? 0xFFFF : 0; return true; };
    auto binop = [&](ArmFpOp op) { out = half_binop(op, n, m, fpcr); return true; };
    switch (u << 4 | a << 3 | opcode) {
        case 0x00: return binop(ArmFpOp::MaxNum);
        case 0x01: out = half_muladd(d, n, m, fpcr); return true;                                    // FMLA
        case 0x02: return binop(ArmFpOp::Add);
        case 0x03: return binop(ArmFpOp::MulX);
        case 0x04: return mask(x == y);                                                              // FCMEQ
        case 0x06: return binop(ArmFpOp::Max);
        case 0x07: case 0x0F: out = half_result(arm_recip_step(cpu, x, y, a), fpcr); return true;    // FRECPS, FRSQRTS
        case 0x08: return binop(ArmFpOp::MinNum);
        case 0x09: out = half_muladd(d, n ^ 0x8000, m, fpcr); return true;                           // FMLS
        case 0x0A: return binop(ArmFpOp::Sub);
        case 0x0E: return binop(ArmFpOp::Min);
        case 0x13: return binop(ArmFpOp::Mul);
        case 0x14: return mask(x >= y);                                                              // FCMGE
        case 0x15: return mask(std::fabs(x) >= std::fabs(y));                                        // FACGE
        case 0x17: return binop(ArmFpOp::Div);
        case 0x1A: out = half_binop(ArmFpOp::Sub, n, m, fpcr) & 0x7FFF; return true;                // FABD: rounded, then the sign
        case 0x1C: return mask(x > y);                                                               // FCMGT
        case 0x1D: return mask(std::fabs(x) > std::fabs(y));                                         // FACGT
        default: return false;
    }
}
struct HalfLanes { uint16_t h[8]{}; };
static inline HalfLanes read_halves(const CPU& cpu, unsigned reg) {
    HalfLanes v;
    memcpy(v.h, &cpu.v[reg].lo, 8);
    memcpy(v.h + 4, &cpu.v[reg].hi, 8);
    return v;
}
static inline void write_halves(CPU& cpu, unsigned reg, const HalfLanes& v) {
    memcpy(&cpu.v[reg].lo, v.h, 8);
    memcpy(&cpu.v[reg].hi, v.h + 4, 8);
}
// FMLAL, FMLAL2, FMLSL, FMLSL2: single += half * half with one rounding. The product is exact in single.
static inline bool exec_half_widening(uint32_t op, CPU& cpu) {
    const bool element = (op >> 24) & 1, u = (op >> 29) & 1, q = (op >> 30) & 1;
    bool subtract;
    if (element) {
        if ((op & 0xBFC0B400) != (u ? 0x2F808000u : 0x0F800000u)) return false;
        subtract = (op >> 14) & 1;
    } else {
        if ((op & 0xBF60FC00) != (u ? 0x2E20CC00u : 0x0E20EC00u)) return false;
        subtract = (op >> 23) & 1;
    }
    const uint32_t fpcr = cpu.fpcr;
    const unsigned rd = op & 31, lanes = q ? 4 : 2, first = u ? lanes : 0;
    const unsigned index = ((op >> 11) & 1) << 2 | ((op >> 21) & 1) << 1 | ((op >> 20) & 1);
    const HalfLanes n = read_halves(cpu, (op >> 5) & 31), m = read_halves(cpu, (op >> 16) & (element ? 15 : 31));
    float acc[4]{};
    memcpy(acc, &cpu.v[rd].lo, 8);
    memcpy(acc + 2, &cpu.v[rd].hi, 8);
    auto single = [&](uint16_t h) {
        if ((h & 0x7FFF) > 0x7C00) return fp_from<float>(static_cast<uint32_t>(h & 0x8000) << 16 | 0x7F800000u |
                                                         static_cast<uint32_t>(h & 0x3FF) << 13);
        return static_cast<float>(half_operand(h, fpcr));
    };
    float out[4]{};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint16_t a = n.h[first + i] ^ (subtract ? 0x8000 : 0), b = m.h[element ? index : first + i];
        out[i] = arm_fp_muladd(acc[i], single(a), single(b), (fpcr >> 25) & 1);
    }
    memcpy(&cpu.v[rd].lo, out, 8);
    memcpy(&cpu.v[rd].hi, out + 2, 8);
    return true;
}
// Every AdvSIMD half-precision data-processing instruction, vector and scalar. False for any other encoding.
static inline bool exec_half_simd(uint32_t op, CPU& cpu) {
    const uint32_t group = (op >> 24) & 0x9F, scalar_group = (op >> 24) & 0xDF;
    const bool scalar = scalar_group == 0x5E || scalar_group == 0x5F;
    if (!scalar && group != 0x0E && group != 0x0F) return false;
    if (!scalar && exec_half_widening(op, cpu)) return true;
    const unsigned u = (op >> 29) & 1, a = (op >> 23) & 1, q = (op >> 30) & 1;
    const unsigned rd = op & 31, lanes = scalar ? 1 : q ? 8 : 4;
    const HalfLanes n = read_halves(cpu, (op >> 5) & 31);
    HalfLanes out;
    if (!((op >> 24) & 1)) {
        if ((op & 0x0060C400) == 0x00400400) {                       // three same
            const HalfLanes m = read_halves(cpu, (op >> 16) & 31), d = read_halves(cpu, rd);
            const unsigned opcode = (op >> 11) & 7;
            if (scalar && !(0x34308098u >> (u << 4 | a << 3 | opcode) & 1)) return false;
            if (u && (opcode == 0 || opcode == 6 || (opcode == 2 && !a))) {  // pairs of Vm:Vn, Vn's first
                const ArmFpOp pair = opcode == 2 ? ArmFpOp::Add : opcode == 0 ? (a ? ArmFpOp::MinNum : ArmFpOp::MaxNum)
                                                                               : (a ? ArmFpOp::Min : ArmFpOp::Max);
                for (unsigned i = 0; i < lanes; ++i) {
                    const HalfLanes& from = i < lanes / 2 ? n : m;
                    const unsigned at = 2 * (i % (lanes / 2));
                    out.h[i] = half_binop(pair, from.h[at], from.h[at + 1], cpu.fpcr);
                }
            } else {
                for (unsigned i = 0; i < lanes; ++i)
                    if (!half_binary(cpu, u, a, opcode, d.h[i], n.h[i], m.h[i], out.h[i])) return false;
            }
        } else if ((op & 0x007E0C00) == 0x00780800) {                // two-register miscellaneous
            const unsigned opcode = (op >> 12) & 31;
            const uint32_t scalar_ops = u ? (a ? 0x2C003000u : 0x3C000000u) : (a ? 0xAC007000u : 0x3C000000u);
            if (scalar ? !(scalar_ops >> opcode & 1) : (!u && a && opcode == 0x1F)) return false;  // FRECPX is scalar only
            for (unsigned i = 0; i < lanes; ++i)
                if (!half_unary(cpu, u, a, opcode, n.h[i], out.h[i])) return false;
        } else if (!u && (op & 0x007E0C00) == 0x00300800) {          // across lanes, and the scalar pairs
            const unsigned opcode = (op >> 12) & 31;
            ArmFpOp pair;
            if (opcode == 0x0C) pair = a ? ArmFpOp::MinNum : ArmFpOp::MaxNum;
            else if (opcode == 0x0F) pair = a ? ArmFpOp::Min : ArmFpOp::Max;
            else if (opcode == 0x0D && scalar && !a) pair = ArmFpOp::Add;
            else return false;
            HalfLanes left = n;
            for (unsigned count = scalar ? 2 : lanes; count > 1; count /= 2)
                for (unsigned i = 0; i < count / 2; ++i)
                    left.h[i] = half_binop(pair, left.h[2 * i], left.h[2 * i + 1], cpu.fpcr);
            out.h[0] = left.h[0];
        } else {
            return false;
        }
    } else if ((op & 0x00F00400) == 0x00100400) {                    // fixed point, immh = 001x
        const unsigned opcode = (op >> 11) & 31;
        const int fraction_bits = 32 - static_cast<int>((op >> 16) & 0x1F);
        if (opcode != 0x1C && opcode != 0x1F) return false;
        for (unsigned i = 0; i < lanes; ++i) {
            const uint16_t h = n.h[i];
            if (opcode == 0x1C) {                                    // SCVTF, UCVTF
                const bool negative = !u && (h & 0x8000);
                out.h[i] = half_from_integer(negative ? 0x10000u - h : h, negative, fraction_bits, cpu.fpcr);
            } else {                                                 // FCVTZS, FCVTZU
                const double v = half_operand(h, cpu.fpcr);
                out.h[i] = std::isnan(v) ? 0 : saturate_to_16(std::trunc(std::ldexp(v, fraction_bits)), u);
            }
        }
    } else if (!scalar && !u && (op & 0x00F8FC00) == 0x0000FC00) {   // FMOV (vector, immediate)
        const uint16_t h = half_immediate(((op >> 16) & 7) << 5 | ((op >> 5) & 31));
        for (unsigned i = 0; i < lanes; ++i) out.h[i] = h;
    } else if ((op & 0x00C00400) == 0) {                             // by element
        const unsigned opcode = (op >> 12) & 15;
        const uint16_t e = read_halves(cpu, (op >> 16) & 15).h[((op >> 11) & 1) << 2 | ((op >> 21) & 1) << 1 | ((op >> 20) & 1)];
        const HalfLanes d = read_halves(cpu, rd);
        if (opcode != 9 && (u || (opcode != 1 && opcode != 5))) return false;
        for (unsigned i = 0; i < lanes; ++i)
            out.h[i] = opcode == 9 ? half_binop(u ? ArmFpOp::MulX : ArmFpOp::Mul, n.h[i], e, cpu.fpcr)
                                   : half_muladd(d.h[i], n.h[i] ^ (opcode == 5 ? 0x8000 : 0), e, cpu.fpcr);
    } else {
        return false;
    }
    write_halves(cpu, rd, out);
    return true;
}
// The scalar floating-point group with ptype 11 (fp_decode::is_half_scalar); decode() has refused what is unallocated.
static inline bool exec_half_scalar(uint32_t op, CPU& cpu) {
    if (!fp_decode::is_half_scalar(op)) return false;
    const unsigned rd = op & 31, rn = (op >> 5) & 31, rm = (op >> 16) & 31;
    const bool wide = op >> 31;
    const uint32_t fpcr = cpu.fpcr;
    const uint16_t n = static_cast<uint16_t>(cpu.v[rn].lo), m = static_cast<uint16_t>(cpu.v[rm].lo);
    auto to_vector = [&](uint16_t h) { cpu.v[rd].lo = h; cpu.v[rd].hi = 0; return true; };
    auto to_general = [&](uint64_t v) { if (rd != 31) cpu.regs[rd] = wide ? v : static_cast<uint32_t>(v); return true; };
    auto to_integer = [&](double integral, bool is_unsigned) {
        return to_general(is_unsigned ? fp_to_unsigned_sat(integral, wide)
                                      : static_cast<uint64_t>(fp_to_signed_sat(integral, wide)));
    };
    auto from_integer = [&](bool is_unsigned, int fraction_bits) {
        const uint64_t x = wide ? cpu.regs[rn] : is_unsigned ? static_cast<uint32_t>(cpu.regs[rn])
                                               : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(cpu.regs[rn])));
        const bool negative = !is_unsigned && x >> 63;
        return to_vector(half_from_integer(negative ? 0 - x : x, negative, fraction_bits, fpcr));
    };
    auto compare = [&](uint16_t second) {
        const double x = half_operand(n, fpcr), y = half_operand(second, fpcr);
        cpu.set_nzcv((x < y ? 8u : x == y ? 6u : x > y ? 2u : 3u) << 28);
        return true;
    };
    if ((op >> 24) & 1) {                                            // FMADD, FMSUB, FNMADD, FNMSUB
        const uint16_t negate = 0x8000, addend = static_cast<uint16_t>(cpu.v[(op >> 10) & 31].lo);
        const bool minus_product = ((op >> 21) ^ (op >> 15)) & 1, minus_addend = (op >> 21) & 1;
        return to_vector(half_muladd(minus_addend ? addend ^ negate : addend, minus_product ? n ^ negate : n, m, fpcr));
    }
    if (!((op >> 21) & 1)) {                                         // fixed point
        const int fraction_bits = 64 - static_cast<int>((op >> 10) & 0x3F);
        const bool is_unsigned = (op >> 16) & 1;
        if (!((op >> 19) & 3)) return from_integer(is_unsigned, fraction_bits);
        const double v = half_operand(n, fpcr);
        return to_integer(std::isnan(v) ? 0 : std::trunc(std::ldexp(v, fraction_bits)), is_unsigned);
    }
    switch ((op >> 10) & 3) {
        case 1:                                                      // FCCMP, FCCMPE
            if (cond_true((op >> 12) & 15, cpu.nzcv())) return compare(m);
            cpu.set_nzcv((op & 15) << 28);
            return true;
        case 3: return to_vector(cond_true((op >> 12) & 15, cpu.nzcv()) ? n : m);  // FCSEL
        case 2: {
            static constexpr ArmFpOp kOps[] = {ArmFpOp::Mul, ArmFpOp::Div, ArmFpOp::Add, ArmFpOp::Sub, ArmFpOp::Max,
                                               ArmFpOp::Min, ArmFpOp::MaxNum, ArmFpOp::MinNum};
            const unsigned opcode = (op >> 12) & 15;
            return to_vector(opcode == 8 ? half_binop(ArmFpOp::Mul, n, m, fpcr) ^ 0x8000  // FNMUL
                                         : half_binop(kOps[opcode], n, m, fpcr));
        }
    }
    if (!((op >> 10) & 0x3F)) {                                      // to and from general registers
        const unsigned rmode = (op >> 19) & 3, opcode = (op >> 16) & 7;
        static constexpr int kModes[] = {0, 6, 2, 4};
        switch (opcode) {
            case 0: case 1: return to_integer(half_to_integral(n, kModes[rmode], fpcr), opcode & 1);
            case 2: case 3: return from_integer(opcode & 1, 0);
            case 4: case 5: return to_integer(half_to_integral(n, 1, fpcr), opcode & 1);
            case 6: return to_general(n);
            default: return to_vector(static_cast<uint16_t>(cpu.regs[rn]));
        }
    }
    if (((op >> 10) & 15) == 8) return compare((op & 8) ? 0 : m);    // FCMP, FCMPE
    if (((op >> 10) & 7) == 4) return to_vector(half_immediate((op >> 13) & 0xFF));
    // One source, by the AdvSIMD form of the same operation.
    static constexpr struct { uint8_t u, a, opcode; } kUnary[16] = {
        {}, {0, 1, 0x0F}, {1, 1, 0x0F}, {1, 1, 0x1F}, {}, {}, {}, {},                    // FMOV, FABS, FNEG, FSQRT
        {0, 0, 0x18}, {0, 1, 0x18}, {0, 0, 0x19}, {0, 1, 0x19}, {1, 0, 0x18}, {}, {1, 0, 0x19}, {1, 1, 0x19}};  // FRINT N P M Z A X I
    const unsigned opcode = (op >> 15) & 15;
    uint16_t out = n;
    if (opcode) half_unary(cpu, kUnary[opcode].u, kUnary[opcode].a, kUnary[opcode].opcode, n, out);
    return to_vector(out);
}
// FCADD and FCMLA (vector, and FCMLA by element) on pairs of lanes, real part first.
template <typename U, typename Add, typename MulAdd>
static inline void complex_lanes(uint32_t op, CPU& cpu, bool element, Add add, MulAdd muladd) {
    constexpr U sign = U(U{1} << (8 * sizeof(U) - 1));
    constexpr unsigned count = 16 / sizeof(U);
    const unsigned rd = op & 31, lanes = (op >> 30) & 1 ? count : count / 2;
    U n[count], m[count], d[count], out[count]{};
    auto read = [&](U* to, unsigned reg) {
        memcpy(to, &cpu.v[reg].lo, 8);
        memcpy(reinterpret_cast<uint8_t*>(to) + 8, &cpu.v[reg].hi, 8);
    };
    read(n, (op >> 5) & 31);
    read(m, (op >> 16) & 31);
    read(d, rd);
    const unsigned h = (op >> 11) & 1, l = (op >> 21) & 1, index = sizeof(U) == 2 ? h << 1 | l : h;
    const bool is_add = !element && ((op >> 13) & 7) == 7;
    const unsigned rotation = is_add ? ((op >> 12) & 1 ? 3 : 1) : (op >> (element ? 13 : 11)) & 3;
    for (unsigned re = 0; re < lanes; re += 2) {
        const unsigned from = element ? 2 * index : re, im = re + 1;
        // The two factors out of Vm: turned by the rotation.
        const U first = rotation & 1 ? m[from + 1] : m[from], second = rotation & 1 ? m[from] : m[from + 1];
        const U x = rotation == 1 || rotation == 2 ? U(first ^ sign) : first, y = rotation >= 2 ? U(second ^ sign) : second;
        if (is_add) {
            out[re] = add(n[re], x);
            out[im] = add(n[im], y);
        } else {
            const U part = rotation & 1 ? n[im] : n[re];
            out[re] = muladd(d[re], part, x);
            out[im] = muladd(d[im], part, y);
        }
    }
    memcpy(&cpu.v[rd].lo, out, 8);
    memcpy(&cpu.v[rd].hi, reinterpret_cast<uint8_t*>(out) + 8, 8);
}
static inline bool exec_complex(uint32_t op, CPU& cpu) {
    const bool element = (op & 0xBF009400) == 0x2F001000, q = (op >> 30) & 1;
    if (!element && (op & 0xBF20EC00) != 0x2E00E400 && (op & 0xBF20E400) != 0x2E00C400) return false;
    const unsigned size = (op >> 22) & 3;
    if (size == 0 || (size == 3 && (element || !q))) return false;
    if (element && (size == 1 ? !q && ((op >> 11) & 1) : !q || ((op >> 21) & 1))) return false;
    const uint32_t fpcr = cpu.fpcr;
    const bool dn = (fpcr >> 25) & 1;
    if (size == 1) {
        complex_lanes<uint16_t>(op, cpu, element, [&](uint16_t a, uint16_t b) { return half_binop(ArmFpOp::Add, a, b, fpcr); },
                                [&](uint16_t a, uint16_t b, uint16_t c) { return half_muladd(a, b, c, fpcr); });
    } else if (size == 2) {
        auto f = [](uint32_t v) { return fp_from<float>(v); };
        complex_lanes<uint32_t>(op, cpu, element, [&](uint32_t a, uint32_t b) { return fp_bits(arm_fp_binop(ArmFpOp::Add, f(a), f(b), dn)); },
                                [&](uint32_t a, uint32_t b, uint32_t c) { return fp_bits(arm_fp_muladd(f(a), f(b), f(c), dn)); });
    } else {
        auto f = [](uint64_t v) { return fp_from<double>(v); };
        complex_lanes<uint64_t>(op, cpu, element, [&](uint64_t a, uint64_t b) { return fp_bits(arm_fp_binop(ArmFpOp::Add, f(a), f(b), dn)); },
                                [&](uint64_t a, uint64_t b, uint64_t c) { return fp_bits(arm_fp_muladd(f(a), f(b), f(c), dn)); });
    }
    return true;
}
} // namespace arm64emu
