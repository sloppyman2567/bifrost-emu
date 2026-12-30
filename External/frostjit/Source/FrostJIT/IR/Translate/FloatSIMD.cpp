// FloatSIMD.cpp — FP/SIMD translation cases for the ARM64 → IR
// translator.
//
// Extracted from Integer.cpp to keep that file under 1000 lines.
// translate_to_ir() delegates InstClass::FP_SCALAR, FMOV_VD1/RVD1,
// SIMD_LOGICAL, SIMD_DUP, SIMD_LD1/ST1, and SIMD_DP to translate_fp().
//
// translate_fp() returns true when handled. Structured memory helpers
// terminate their block so a guest fault can return a dynamic signal PC;
// translate_to_ir() recognizes that operation and ends the block.
// Returning `false` from translate_fp() means "InstClass not handled
// here; let the main switch in Integer.cpp deal with it".
//
// See Integer.cpp for the header comment covering translator-wide
// design rules (vreg mapping, ZEXT-after-32-bit-ops, etc.).
#include "FrostJIT/IR/Builder.hpp"        // emit/load_imm/swar helpers + g_alloc
#include "FrostJIT/IR/IR.hpp"      // public IR types
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "Generated/SIMDTable.hpp" // generated SIMD_DP decode table (Tools/CodeGen/opgen.py)
#include "Generated/FixedPointTable.hpp" // generated fixed-point convert table (Tools/CodeGen/fpgen.py)
namespace arm64emu {
// SCVTF/UCVTF with Rn=31 convert XZR: +0.0 for every fbits, exact (no FPSR flags), rest of Vd zeroed, which is the
// zero FP_MOVI.
static void emit_fp_zero_from_xzr(IRBlock& block, uint16_t rd, uint8_t ftype, uint64_t cur_pc) {
    FpMoviParams mp;
    mp.ftype = ftype;
    mp.bits = 0;
    emit_fp_movi(block, rd, mp, cur_pc);
}
// The constant of a MOVI, MVNI, FMOV (vector), ORR or BIC immediate, one 64-bit half of it. False: unallocated.
bool expand_modified_immediate(uint32_t op, uint64_t& pattern, bool& orr_bic) {
    pattern = 0;
    orr_bic = false;
    uint8_t cmode = (op >> 12) & 0xF;
    uint8_t imm8 = static_cast<uint8_t>(
        (((op >> 16) & 0x7) << 5) | ((op >> 5) & 0x1F));
    bool opbit = (op >> 29) & 1;
    const bool q = (op >> 30) & 1;
    if ((cmode & 0x9) == 0x0) {
        // 0xx0: MOVI/MVNI 32-bit LSL #((cmode>>1)&3)*8
        uint32_t imm = static_cast<uint32_t>(imm8)
                       << (((cmode >> 1) & 3) * 8);
        if (opbit) imm = ~imm;
        pattern = (uint64_t)imm | ((uint64_t)imm << 32);
    } else if ((cmode & 0x9) == 0x1) {
        // 0xx1: ORR/BIC 32-bit LSL (read Vd)
        uint32_t imm = static_cast<uint32_t>(imm8)
                       << (((cmode >> 1) & 3) * 8);
        pattern = (uint64_t)imm | ((uint64_t)imm << 32);
        orr_bic = true;
    } else if ((cmode & 0xD) == 0x8) {
        // 10x0: MOVI/MVNI 16-bit LSL #((cmode&2)?8:0)
        uint64_t imm = static_cast<uint16_t>(
            static_cast<uint16_t>(imm8) << ((cmode & 2) ? 8 : 0));
        if (opbit) imm = static_cast<uint16_t>(~imm) & 0xFFFFu;
        pattern = imm | (imm << 16) | (imm << 32) | (imm << 48);
    } else if ((cmode & 0xD) == 0x9) {
        // 10x1: ORR/BIC 16-bit LSL (read Vd)
        uint64_t imm = static_cast<uint16_t>(
            static_cast<uint16_t>(imm8) << ((cmode & 2) ? 8 : 0));
        pattern = imm | (imm << 16) | (imm << 32) | (imm << 48);
        orr_bic = true;
    } else if ((cmode & 0xE) == 0xC) {
        // 110x: MOVI/MVNI 32-bit MSL #((cmode&1)+1)*8
        int shift = ((cmode & 1) + 1) * 8;
        uint32_t ones = (shift == 16) ? 0xFFFFu : 0xFFu;
        uint32_t imm = (static_cast<uint32_t>(imm8) << shift) | ones;
        if (opbit) imm = ~imm;
        pattern = (uint64_t)imm | ((uint64_t)imm << 32);
    } else if (cmode == 0xE && !opbit) {
        // MOVI 8-bit: replicate imm8 across all bytes
        for (int i = 0; i < 8; i++)
            pattern |= static_cast<uint64_t>(imm8) << (i * 8);
    } else if (cmode == 0xE && opbit) {
        // MOVI 64-bit: each imm8 bit selects 0x00/0xFF byte
        for (int i = 0; i < 8; i++)
            if (imm8 & (1u << i))
                pattern |= 0xFFULL << (i * 8);
    } else if (!opbit) {
        // FMOV .2S/.4S: AdvSIMDExpandImm's single-precision
        // constant (sign, NOT(b), b x5, cdefgh, zeros) per lane.
        uint32_t imm = (static_cast<uint32_t>(imm8 & 0x80) << 24) |
                       (static_cast<uint32_t>(imm8 & 0x3F) << 19) |
                       ((imm8 & 0x40) ? 0x3E000000u : 0x40000000u);
        pattern = (uint64_t)imm | ((uint64_t)imm << 32);
    } else if (q) {
        // FMOV .2D: the double-precision constant in both lanes.
        pattern = (static_cast<uint64_t>(imm8 & 0x3F) << 48) |
                  ((imm8 & 0x80) ? 0x8000000000000000ULL : 0) |
                  ((imm8 & 0x40) ? 0x3FC0000000000000ULL
                                 : 0x4000000000000000ULL);
    } else {
        return false;
    }
    return true;
}
// Returns `true` if `d.cls` was one of the FP/SIMD cases handled here
// (structured memory operations also terminate the block). Returns false
// to let the caller
// handle the InstClass itself.
bool translate_fp(IRBlock& block, const DecodedInst& d, uint64_t cur_pc) {
    // Vector FMLA/FMLS by element: the native vector FMA with Vm's element
    // broadcast (before the native SIMD table, whose IndexedFma kind is an
    // out-of-line helper).
    if (d.cls == InstClass::SIMD_DP) {
        if (const auto el = fp_decode::vector_fp_fma_by_element(d.raw); el.ok) {
            SimdFpArithParams fp;
            fp.subop = el.sub ? 1 : 0;
            fp.esize = el.dbl ? 8 : 4;
            fp.q = (d.raw >> 30) & 1;
            fp.lane = static_cast<int8_t>(el.lane);
            emit_fp_fma(block, d.rd, d.rn, (d.raw >> 16) & 31, fp, cur_pc);
            return true;
        }
    }
    if ((d.cls == InstClass::SIMD_DP || d.cls == InstClass::FP_SCALAR) &&
        classify_native_simd(d.raw) != NativeSimdKind::None) {
        block.insts.push_back(IRInst::make_native_simd(d.raw, cur_pc));
        return true;
    }
    // FJCVTZS, and the half-precision words that take or give a general register or NZCV.
    if (d.cls == InstClass::FP_SCALAR &&
        ((d.raw & 0xFFFFFC00) == 0x1E7E0000 || fp_decode::is_half_scalar(d.raw))) {
        block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
        return true;
    }
    if ((d.cls==InstClass::SIMD_LD1 || d.cls==InstClass::SIMD_ST1) &&
        (d.simd_struct >= 2 || d.is_single_struct)) {
                NativeStructureParams p;
                p.first=d.rt; p.base=d.rn; p.offset_reg=d.rm;
                p.count=d.simd_count; p.structure=d.simd_struct;
                p.q=d.Q; p.load=d.is_load; p.post=d.post_indexed;
                p.single=d.is_single_struct; p.replicate=d.is_ld1r;
                p.size=1<<d.size;
                // LD1R {Vt.T}: a guarded element load broadcast with the native
                // DUP; the base moves after the load, so a fault leaves Vt and
                // Xn as they were. LD2R-LD4R and the .1D form keep the helper.
                if(p.replicate && p.load && p.structure==1 && p.count==1 && (p.q || p.size<8)) {
                    const uint16_t base=load_arm_reg(block,d.rn,true), val=g_alloc.alloc();
                    MemParams mp;
                    mp.width=static_cast<uint8_t>(p.size);
                    emit_load_mem(block,val,base,mp,cur_pc);
                    SimdDupParams dp;
                    dp.esize=static_cast<uint8_t>(p.size); dp.q=p.q;
                    emit_dup(block,d.rt,val,dp,cur_pc);
                    if(p.post) {
                        const uint16_t off=d.rm==31 ? load_imm(block,p.size) : load_arm_reg(block,d.rm);
                        const uint16_t nb=g_alloc.alloc();
                        block.insts.push_back(IRInst::make(IROp::ADD,nb,base,off));
                        store_arm_reg(block,d.rn,nb,true);
                    }
                    return true;
                }
                if(p.single && !p.replicate) {
                    unsigned scale=(d.raw>>14)&3, s=(d.raw>>12)&1, sz=(d.raw>>10)&3;
                    if(scale==0) { p.size=1; p.lane=(unsigned(d.Q)<<3)|(s<<2)|sz; }
                    else if(scale==1) { p.size=2; p.lane=(unsigned(d.Q)<<2)|(s<<1)|(sz>>1); }
                    else if(scale==2 && !(sz&2)) {
                        p.size=(sz&1)?8:4; p.lane=(sz&1)?unsigned(d.Q):(unsigned(d.Q)<<1)|s;
                    } else {
                        block.insts.push_back(IRInst::make(IROp::CALL_INTERP,0,0,0,0,cur_pc));
                        return true;
                    }
                    // One element per named register, at base + i*size; every other lane keeps its
                    // value (QEMU keeps the upper half of a 64-bit arrangement). The block stays
                    // alive: the guard steps the instruction on a fault, so no register has changed.
                    // For LD1/ST1 of a D lane, Q selects the lane, not the vector width.
                    // Keep the helper for wrapping lists and low D lanes of LD2–4/ST2–4.
                    if((p.size!=8 || p.q || p.count==1) && unsigned(p.first)+p.count<=32) {
                        const uint16_t base=load_arm_reg(block,d.rn,true);
                        block.insts.push_back(IRInst::make_struct_lane(base,p,cur_pc));
                        if(p.post) {
                            const unsigned total=p.count*p.size;
                            const uint16_t off=d.rm==31 ? load_imm(block,total) : load_arm_reg(block,d.rm);
                            const uint16_t nb=g_alloc.alloc();
                            block.insts.push_back(IRInst::make(IROp::ADD,nb,base,off));
                            store_arm_reg(block,d.rn,nb,true);
                        }
                        return true;
                    }
                }
                // LD2-LD4 / ST2-ST4 multiple structures stay in the block: one guard over the whole
                // span (any failure steps the guest instruction), a native de-interleave or
                // interleave, then the post-index base update as ordinary IR. A register list that
                // wraps past V31 keeps the helper; decode() refuses the .1D arrangement.
                if(!p.single && p.structure>=2 && p.structure<=4 && p.count==p.structure &&
                   unsigned(p.first)+p.count<=32 && (p.q || p.size<8)) {
                    const uint16_t base=load_arm_reg(block,d.rn,true);
                    block.insts.push_back(IRInst::make_struct_mem(base,p,cur_pc));
                    if(p.post) {
                        const unsigned total=p.count*(p.q?16u:8u);
                        const uint16_t off=d.rm==31 ? load_imm(block,total) : load_arm_reg(block,d.rm);
                        const uint16_t nb=g_alloc.alloc();
                        block.insts.push_back(IRInst::make(IROp::ADD,nb,base,off));
                        store_arm_reg(block,d.rn,nb,true);
                    }
                    return true;
                }
                block.insts.push_back(IRInst::make_native_structure(p,cur_pc));
                return true;
            }
    switch (d.cls) {
        case InstClass::FMOV_VD1: {
            // FMOV Vd.D[1], Rn → v[Vd].hi = regs[Rn]
            uint16_t val = load_arm_reg(block, d.rn);
            block.insts.push_back(IRInst::make(IROp::FMOV_G2FHI, d.rd, val, 0, 0, cur_pc));
            return true;
        }
        case InstClass::FMOV_RVD1: {
            // FMOV Rn, Vm.D[1] → regs[Rn] = v[Vm].hi
            uint16_t v = g_alloc.alloc();
            block.insts.push_back(IRInst::make(IROp::FMOV_FHI2G, v, d.rn, 0, 0, cur_pc));
            store_arm_reg(block, d.rd, v);
            return true;
        }
        // ── FP_SCALAR — native FP arithmetic ────────────────────────
        // Decode specific FP op from raw bits and emit native IR ops.
        // Falls back to CALL_INTERP for ops we don't handle natively.
        case InstClass::FP_SCALAR: {
            uint32_t op = d.raw;
            if (fp_decode::is_reciprocal(op)) {
                block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
                return true;
            }
            uint8_t ftype = (op >> 22) & 3;
            uint8_t rd = op & 0x1F;
            uint8_t rn = (op >> 5) & 0x1F;
            uint8_t rm = (op >> 16) & 0x1F;
            uint8_t opcode = (op >> 12) & 0xF;
            // Scalar FMUL/FMULX/FMLA/FMLS by element: the scalar op with Vm's
            // element as its second source. FMULX differs from FMUL only for
            // 0 * inf, whose x86 NaN takes the cold step that interprets the
            // real instruction. FMLA/FMLS are fused (Vd + or - Vn * Vm[i]).
            if (const auto el = fp_decode::scalar_fp_by_element(op); el.kind != fp_decode::ScalarFpElem::None) {
                if (el.kind == fp_decode::ScalarFpElem::Mul || el.kind == fp_decode::ScalarFpElem::MulX) {
                    FpBinopParams bp;
                    bp.opcode = 0;
                    bp.ftype = el.dbl;
                    bp.lane = static_cast<int8_t>(el.lane);
                    emit_fp_binop(block, rd, rn, rm, bp, cur_pc);
                } else {
                    FpFusedParams fp;
                    fp.bits = el.dbl ? 64 : 32;
                    fp.acc = rd;
                    fp.lane = static_cast<int8_t>(el.lane);
                    emit_fp_fused(block, el.kind == fp_decode::ScalarFpElem::Mla ? IROp::FMADD : IROp::FMSUB,
                                  rd, rn, rm, fp, cur_pc);
                }
                return true;
            }
            // Scalar DUP/MOV lane: imm5's lowest set bit encodes element size.
            if ((op & 0xFF20FC00) == 0x5E000400) {
                unsigned imm5 = (op >> 16) & 31;
                if (imm5 && imm5 != 16) {
                    unsigned shift = __builtin_ctz(imm5);
                    SimdScalarDupParams p{static_cast<uint8_t>(1u << shift),
                                         static_cast<uint8_t>(imm5 >> (shift + 1))};
                    block.insts.push_back(IRInst::make_scalar_dup(rd, rn, p, cur_pc));
                    return true;
                }
            }
            // FMOV (general ↔ FP, 64-bit): may reach here via FP_SCALAR.
            // Bit[18]=1 distinguishes FMOV from SCVTF/UCVTF (bit[18]=0).
            // Bit[17]=1 additionally excludes FCVTAS (0x9E640020, bit17=0),
            // which would otherwise be misdecoded as a raw GPR↔FP bit copy.
            if ((op & 0xFFE0FC00) == 0x9E600000 && (op & (1u << 18))
                && (op & (1u << 17))) {
                bool to_fp = (op >> 16) & 1;
                if (to_fp) {
                    uint16_t val = load_arm_reg(block, rn);
                    block.insts.push_back(IRInst::make(IROp::FMOV_G2F, rd, val, 0, 0, cur_pc));
                } else {
                    uint16_t v = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::FMOV_F2G, v, rn, 0, 0, cur_pc));
                    store_arm_reg(block, rd, v);
                }
                return true;
            }
            // FMOV (general ↔ FP, 32-bit): native path.
            // Encoding: 0x1E200000 with bit 16 = to_fp (1) or to_gpr (0).
            // Bit[18]=1 distinguishes FMOV from SCVTF/UCVTF (bit[18]=0),
            // mirroring the 64-bit check above. Without this guard,
            // `scvtf s0, w0` (0x1E220000) and `ucvtf s0, w0` (0x1E230000)
            // match this mask and get misdecoded as a raw GPR↔FP bit copy.
            // FMOV Sn, Wn → v[rd].lo = (uint32_t)regs[rn]; v[rd].hi = 0
            // FMOV Wd, Sn → regs[rd] = (uint32_t)v[rn].lo
            // Bit[17]=1 additionally excludes FCVTAS (0x1E240000, bit17=0),
            // which would otherwise be misdecoded as a raw GPR↔FP bit copy.
            if ((op & 0xFFE0FC00) == 0x1E200000 && (op & (1u << 18))
                && (op & (1u << 17))) {
                bool to_fp = (op >> 16) & 1;
                if (to_fp) {
                    // Wn → Sn: mask GPR to 32 bits before storing to v[rd].lo.
                    uint16_t val = load_arm_reg(block, rn);
                    uint16_t mask = load_imm(block, 0xFFFFFFFFULL);
                    uint16_t masked = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::AND, masked, val, mask));
                    block.insts.push_back(IRInst::make(IROp::FMOV_G2F, rd, masked, 0, 0, cur_pc));
                } else {
                    // Sn → Wd: load v[rn].lo (full 64 bits), mask to 32 bits.
                    uint16_t v = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::FMOV_F2G, v, rn, 0, 0, cur_pc));
                    uint16_t mask = load_imm(block, 0xFFFFFFFFULL);
                    uint16_t masked = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::AND, masked, v, mask));
                    store_arm_reg(block, rd, masked);
                }
                return true;
            }
            // FMOV (FP↔FP register): native path.
            // Encoding: 0x1E604000 (double) or 0x1E204000 (single).
            // FMOV Dd, Dn → v[rd].lo = v[rn].lo; v[rd].hi = 0
            // FMOV Sd, Sn → v[rd].lo = v[rn].lo (low 32 bits); v[rd].hi = 0
            // Single FP_MOV IR op (codegen = vmovsd/vmovss between the v_lo/
            // v_hi slots). The old 4-op FMOV_F2G→(IMM/AND)→FMOV_G2F(→FHI2G/
            // G2FHI) round-trip through a GPR scratch cost ~4 memory accesses
            // per fmov — noise3/grad3 emit 67 fmovs per body, so this was a
            // large chunk of the worldgen cost.
            if ((op & 0xFFFFFC00) == 0x1E604000) {
                FpMovParams mp;
                mp.ftype = ftype;
                emit_fp_mov(block, rd, rn, mp, cur_pc);
                return true;
            }
            if ((op & 0xFFFFFC00) == 0x1E204000) {
                FpMovParams mp;
                mp.ftype = ftype;
                emit_fp_mov(block, rd, rn, mp, cur_pc);
                return true;
            }
            if ((op & 0xFF200C00) == 0x1E200400 && ftype <= 1) {
                FpCmpParams cp;
                cp.ftype = ftype; cp.conditional = true;
                cp.condition = (op >> 12) & 15; cp.nzcv = op & 15;
                emit_fp_cmp(block, 0, rn, rm, cp, cur_pc);
                return true;
            }
            // FCMP/FCMPE — uses shared fp_decode helper.
            //
            // The #0.0 form vs register form is distinguished by bits[4:0]:
            //   #0.0 form:    bits[4:0] = 0b01000
            //   register form: bits[4:0] = 0b00000, rm in bits[20:16]
            //
            // We pass src2 = rm for the register form (including rm == 0,
            // which means "compare against d0"), and src2 = 0 plus a
            // sentinel bit in the `imm` field (bit 0) for the #0.0 form.
            // The JIT checks `inst.imm & 1` to distinguish the two cases;
            // without this sentinel, FCMP Dn, D0 would be confused with
            // FCMP Dn, #0.0 because both have IR src2 == 0.
            if (fp_decode::is_fcmp(op)) {
                bool with_zero = fp_decode::fcmp_with_zero(op);
                if (with_zero) {
                    FpCmpParams cp;
                    cp.ftype = ftype;
                    cp.with_zero = true;
                    emit_fp_cmp(block, 0, rn, 0, cp, cur_pc);
                } else {
                    FpCmpParams cp;
                    cp.ftype = ftype;
                    cp.with_zero = false;
                    emit_fp_cmp(block, 0, rn, rm, cp, cur_pc);
                }
                return true;
            }
            // FP arithmetic (2-source): bit[21]=1, bits[11:10]=0b10,
            // AND bits[31:24]=0x1E (NOT 0x1F — that's the FMA encoding space).
            //
            // The ARM ARM distinguishes FP 2-source (FMUL/FADD/etc.) from
            // FMA (FMADD/FMSUB/FNMADD/FNMSUB) by bits[31:24]:
            //   0x1E = FP 2-source (FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FNMUL)
            //   0x1F = FMA 3-source (FMADD/FMSUB/FNMADD/FNMSUB)
            //
            // Both have bit[21]=1. bits[11:10]=0b10 separates 2-source from
            // FCVTZS/SCVTF (bits[11:10]=0b00): without it `fcvtzs w1, d0` (0x1e780001)
            // would decode as `fmul d1, d0, d24`. It ALSO matches FMA instructions when
            // Ra's low 2 bits happen to be 0b10 (e.g. Ra=2, 6, 10, ...), so FNMADD with
            // Ra=2 would decode as FP_BINOP (FMUL) and silently produce a*b instead of
            // -a*b+c. Requiring bits[31:24]=0x1E excludes the FMA space; FMA instructions
            // are handled by the dedicated check further below.
            if (((op >> 21) & 1) == 1 && ((op >> 10) & 0x3) == 0b10
                && (op & 0xFF000000) == 0x1E000000) {
                // FADD=0x2, FSUB=0x3, FMUL=0x0, FDIV=0x1, FMAX=0x4, FMIN=0x5,
                // FMAXNM=0x6, FMINNM=0x7, FNMUL=0x8.
                if (opcode <= 8 && ftype <= 1) {
                    FpBinopParams bp;
                    bp.opcode = opcode;
                    bp.ftype = ftype;
                    emit_fp_binop(block, rd, rn, rm, bp, cur_pc);
                    return true;
                }
            }
            // SIMD scalar/vector 2-source FP (0x7E group): FABD.
            // Encoding: bits[31:24]=0x7E, bits[15:12]=0xD (FABD opcode),
            // bits[11:10]=0b01. bit22: 0=single, 1=double.
            // We handle FABD (single/double) natively as FP_BINOP with
            // opcode 0xD. Without this, musl's fabsf(got-want) (which the
            // compiler lowers to `fabd s_, s0, s1`) returns the first
            // operand unchanged, breaking float comparisons.
            if ((op & 0xFF00FC00) == 0x7E00D400) {
                bool is_double = (op >> 22) & 1;
                uint8_t ft = is_double ? 1 : 0;  // IR ftype: 0=S, 1=D
                FpBinopParams bp;
                bp.opcode = 0xD;
                bp.ftype = ft;
                emit_fp_binop(block, rd, rn, rm, bp, cur_pc);
                return true;
            }
            // FP 1-source: uses shared fp_decode helper.
            // FABS=1, FNEG=2, FSQRT=3. FRINT* (4+) is handled by the
            // dedicated FRINT block further below.
            if (fp_decode::is_fp_1source(op)) {
                uint8_t fp1_opcode = fp_decode::fp_1source_opcode(op);
                if (fp1_opcode >= 1 && fp1_opcode <= 3 && ftype <= 1) {
                    FpUnopParams up;
                    up.opcode = fp1_opcode;
                    up.ftype = ftype;
                    emit_fp_unop(block, rd, rn, up, cur_pc);
                    return true;
                }
                // FRINT* (opcode 0x08-0x0F): handle natively in JIT.
                //
                // to the FRINT IR op — do NOT use load_arm_reg/store_arm_reg.
                // Those helpers allocate vregs (indices >= 33) and emit
                // LOAD_REG/STORE_REG which access cpu.regs[] (GPR array),
                // not cpu.v[].lo (FP array). The JIT codegen
                // treats inst.dest/inst.src1 as ARM FP reg indices
                // (0-31) and accesses vlo_off(idx) — same convention as
                // FP_BINOP/FP_UNOP. Passing vregs caused out-of-bounds
                // writes to v[33+].lo and broke floor/ceil/round/trunc
                // under JIT. The masked this by falling back
                // to CALL_INTERP; this is the proper fix.
                //
                // off by one. The actual A64 FRINT opcodes (verified via
                // binutils) are:
                //   0x08=FRINTN, 0x09=FRINTP, 0x0A=FRINTM, 0x0B=FRINTZ,
                //   0x0C=FRINTA, 0x0E=FRINTX, 0x0F=FRINTI  (0x0D unused)
                // wrong. Also, `is_fp_1source` used to reject FRINTA/X/I
                // (bit[17]=1), so they were silently NOP'd — now fixed in
                // Decoder.hpp.
                if (fp1_opcode >= 0x08 && fp1_opcode <= 0x0F && ftype <= 1) {
                    uint8_t frint_mode;
                    switch (fp1_opcode) {
                        case 0x08: frint_mode = 0; break;  // FRINTN (nearest)
                        case 0x09: frint_mode = 1; break;  // FRINTP (+inf/ceil)
                        case 0x0A: frint_mode = 2; break;  // FRINTM (-inf/floor)
                        case 0x0B: frint_mode = 3; break;  // FRINTZ (truncate)
                        case 0x0C: frint_mode = 6; break;  // FRINTA (ties-away)
                        case 0x0E: frint_mode = 5; break;  // FRINTX (FPCR+inexact)
                        case 0x0F: frint_mode = 4; break;  // FRINTI (FPCR)
                        default: frint_mode = 0; break;    // 0x0D unused
                    }
                    // Pass rd (dest) and rn (src1) as ARM FP reg indices.
                    // The JIT reads/writes vlo_off(idx) directly.
                    FpFrintParams fp;
                    fp.bits = ftype ? 64 : 32;
                    fp.mode = frint_mode;
                    emit_fp_frint(block, rd, rn, fp, cur_pc);
                    return true;
                }
            }
            // FMOV (scalar, immediate) — uses shared fp_decode helper.
            //
            // MUST be checked BEFORE FCVTZS/SCVTF — the SCVTF mask
            // 0x7F3F0000 also matches FMOV imm (since both have bit[21]=1
            // and similar high bits), causing FMOV imm to be misdecoded
            // as SCVTF (int→FP conversion). This bug caused `fmov d1, #5.0`
            // to be treated as `scvtf d1, x0` (reading garbage from x0),
            // which made every subsequent FP comparison against an
            // immediate-loaded register fail.
            if (fp_decode::is_fmov_imm(op)) {
                uint8_t imm8 = (op >> 13) & 0xFF;
                uint64_t bits = fp_decode::vfp_expand_imm(imm8, ftype);
                FpMoviParams mp;
                mp.ftype = ftype;
                mp.bits = bits;
                emit_fp_movi(block, rd, mp, cur_pc);
                return true;
            }
            // FCVT{N,P,M,Z,A}{S,U}: FP→int with explicit rounding mode.
            // Encoding (integer variant, bit 21 = 1):
            //   0x1E200000 = FCVTNS, 0x1E280000 = FCVTPS,
            //   0x1E300000 = FCVTMS, 0x1E240000 = FCVTAS,
            //   0x1E380000 = FCVTZS/FCVTZU.
            // rmode = bits[20:19]: 00=N(nearest even), 01=P(+inf), 10=M(-inf),
            // 11=Z(toward zero); bit[18]=A (nearest, ties away); bit[16]=U.
            // Mask 0x7F220000 leaves rmode, A and U free so every variant
            // matches (the old mask 0x7F3E0000 == 0x1E380000 only matched
            // FCVTZS/FCVTZU — fcvtms/fcvtps/fcvtns fell back to CALL_INTERP,
            // and floor() compiles to FCVTMS, so Minecraft-style chunk/mesh
            // math ran half in the interpreter). bits[15:10]==0 excludes
            // FCSEL (0x1E200C00) and FCVT D↔S (0x1E6240C0).
            if ((op & 0x7F220000) == 0x1E200000 && ((op >> 10) & 0x3F) == 0) {
                bool is_away = (op >> 18) & 1;
                uint8_t rmode = (op >> 19) & 3;
                bool is_unsigned = (op >> 16) & 1;
                uint8_t sf = (op >> 31) & 1;
                if (ftype <= 1) {
                    // FCVTA{S,U} exist with rmode 00 only; the reference path raises SIGILL for the rest.
                    if (is_away && rmode != 0) {
                        block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
                        return true;
                    }
                    // For 32-bit dest (sf=0), the JIT's CVTTSD2SI produces a
                    // 64-bit result. AArch64 32-bit register writes must zero
                    // the upper 32 bits — otherwise a subsequent 64-bit read
                    // of Xd would see sign-extension instead of zero-extension,
                    // and a cbz/cbnz w0 test on the 32-bit result could see
                    // stale high bits from a previous computation. We emit a
                    // ZEXT after FP_F2I when sf=0 to enforce this.
                    uint16_t tmp = g_alloc.alloc();
                    // Rounding mode rides in `cond`: (is_away<<2) | rmode.
                    FpF2IParams fp;
                    fp.ftype = ftype;
                    fp.rounding = static_cast<uint8_t>((is_away << 2) | rmode);
                    fp.sf = sf != 0;
                    fp.is_unsigned = is_unsigned;
                    fp.rd = static_cast<uint8_t>(rd);
                    emit_fp_f2i(block, tmp, rn, fp, cur_pc);
                    if (!sf) {
                        uint16_t z = g_alloc.alloc();
                        emit_zext(block, z, tmp, 32);
                        store_arm_reg(block, rd, z);
                    } else {
                        store_arm_reg(block, rd, tmp);
                    }
                    return true;
                }
            }
            // ── Fixed-point int↔FP conversions (SCVTF/UCVTF/FCVTZS/FCVTZU #fbits) ──
            // Classified by the generated table (Tools/CodeGen/fp_fixconv.txt →
            // Include/Generated/FixedPointTable.hpp) so interp, IR translator and the JIT
            // gate share one mask set. Subops:
            //   0 = SCVTF/UCVTF int→FP, GPR source (FP_I2F_FIXED, src1 = GPR vreg)
            //   1 = FCVTZS/FCVTZU FP→int, GPR dest (FP_F2I_FIXED, src1 = FP reg)
            //   2 = SCVTF/UCVTF int→FP, FP source+dest (FP_I2F_FIXED, FP-src flag)
            //   3 = FCVTZS/FCVTZU FP→int, FP source+dest (FP_F2I_FIXED, FP-dest flag)
            //
            // For subops 2/3 the source integer lives in an FP register
            // (e.g. GCC's `scvtf s0, s0, #1` in (float)x hit tests) so the
            // JIT codegen must read/write v[].lo instead of a GPR; that is
            // signalled via inst.imms bit 0.
            {
                fpfixed::Op fc = fpfixed::classify(op);
                if (fc.family == fpfixed::Family::FIXCONV) {
                    if (ftype <= 1) {
                        bool is_unsigned;
                        uint8_t w, sf, fbits;
                        if (fc.subop <= 1) {
                            is_unsigned = (op >> 16) & 1;
                            sf = (op >> 31) & 1;
                            fbits = 64 - ((op >> 10) & 0x3F);
                            w = ftype;
                        } else {
                            is_unsigned = (op >> 29) & 1;
                            sf = (op >> 22) & 1;   // size bit = 64-bit int width
                            fbits = 64 - ((op >> 16) & 0x3F);
                            w = (op >> 22) & 1;
                        }
                        if (fc.subop == 0) {
                            // FP_I2F_FIXED's src1 is an architectural GPR index, where 31 would read SP.
                            if (rn == 31) { emit_fp_zero_from_xzr(block, rd, w, cur_pc); return true; }
                            FpFixedParams fp;
                            fp.w = w;
                            fp.is_unsigned = is_unsigned;
                            fp.sf = sf != 0;
                            fp.fbits = fbits;
                            fp.fp_reg = false;
                            emit_fp_i2f_fixed(block, rd, rn, fp, cur_pc);
                            return true;
                        }
                        if (fc.subop == 1) {
                            uint16_t tmp = g_alloc.alloc();
                            FpFixedParams fp;
                            fp.w = w;
                            fp.is_unsigned = is_unsigned;
                            fp.sf = sf != 0;
                            fp.fbits = fbits;
                            fp.fp_reg = false;
                            emit_fp_f2i_fixed(block, tmp, rn, fp, cur_pc);
                            if (!sf) {
                                uint16_t z = g_alloc.alloc();
                                emit_zext(block, z, tmp, 32);
                                store_arm_reg(block, rd, z);
                            } else {
                                store_arm_reg(block, rd, tmp);
                            }
                            return true;
                        }
                        if (fc.subop == 2) {
                            FpFixedParams fp;
                            fp.w = w;
                            fp.is_unsigned = is_unsigned;
                            fp.sf = sf != 0;
                            fp.fbits = fbits;
                            fp.fp_reg = true;  // FP register source
                            emit_fp_i2f_fixed(block, rd, rn, fp, cur_pc);
                            return true;
                        }
                        // subop 3
                        FpFixedParams fp;
                        fp.w = w;
                        fp.is_unsigned = is_unsigned;
                        fp.sf = sf != 0;
                        fp.fbits = fbits;
                        fp.fp_reg = true;  // FP register dest
                        emit_fp_f2i_fixed(block, rd, rn, fp, cur_pc);
                        return true;
                    }
                    // ftype=3 (half) → fall through to CALL_INTERP.
                    block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
                    return true;
                }
            }
            // ── SIMD scalar int↔FP conversions, FP source/dest (0x5E200800) ──
            // "Advanced SIMD scalar two-register miscellaneous" group
            // (bits[31:24]=0x5E, Q=bit30=1). The integer lives in an FP
            // register (Dn/Sn) instead of a GPR — GCC/clang emit these for
            // `(float)int_var` when the int is already in an FP register
            // (e.g. the voxel game's chunk math does `scvtf sN, sN` on
            // every coordinate). Group mask mirrors Dispatch.cpp:
            //   (op & 0xDF3E0C00) == 0x5E200800
            //   opcode = bits[16:12]: 0x1D = SCVTF/UCVTF (int→FP),
            //                          0x1B = FCVTZS/FCVTZU (FP→int)
            //   size = bit 22 (also = 64-bit int width), U = bit 29.
            // Reuse FP_I2F_FIXED/FP_F2I_FIXED with imms=1 (FP source/dest)
            // and immr=0. In the fixed-point table immr = fbits is always
            // 1..64, so the JIT treats immr==0 as "plain integer form" and
            // skips the 2^fbits scale entirely — the conversion is exact.
            if ((op & 0xDF3E0C00) == 0x5E200800) {
                uint8_t gopc = (op >> 12) & 0x1F;
                bool is_unsigned = (op >> 29) & 1;
                bool is_double = (op >> 22) & 1;
                // bit 23 (o2) selects FRECPE over SCVTF and FCVTZS over
                // FCVTMS; only SCVTF/UCVTF and FCVTZS/FCVTZU are native.
                bool o2 = (op >> 23) & 1;
                if (gopc == 0x1D && !o2) {  // SCVTF/UCVTF: int bits in FP reg → FP
                    FpFixedParams fp;
                    fp.w = is_double ? 1 : 0;
                    fp.is_unsigned = is_unsigned;
                    fp.sf = is_double;
                    fp.fbits = 0;   // fbits = 0 (integer form)
                    fp.fp_reg = true;  // FP register source
                    emit_fp_i2f_fixed(block, rd, rn, fp, cur_pc);
                    return true;
                }
                if (gopc == 0x1B && o2) {  // FCVTZS/FCVTZU: FP → int bits in FP reg
                    FpFixedParams fp;
                    fp.w = is_double ? 1 : 0;
                    fp.is_unsigned = is_unsigned;
                    fp.sf = is_double;
                    fp.fbits = 0;   // fbits = 0 (integer form)
                    fp.fp_reg = true;  // FP register dest
                    emit_fp_f2i_fixed(block, rd, rn, fp, cur_pc);
                    return true;
                }
                // Other opcodes (FRINTN, FABS, …) live in the 0x1E… group,
                // not here — fall through to CALL_INTERP if ever seen.
            }
            // FCVT (float ↔ double conversion).
            // Encoding: 0x1E624000 (D→S) or 0x1E22C000 (S→D).
            // SCVTF mask 0x7F3E0000 also matches FCVT (0x1E22C000 &
            // 0x7F3E0000 == 0x1E220000 == SCVTF mask), causing FCVT to be
            // misidentified as SCVTF (int→FP) and emitted as FP_I2F instead
            // of FCVT_S2D/FCVT_D2S. This was the root cause of all 32-bit
            // FP loads from memory reading as 0.0 under the JIT: the LDR S0
            // loaded the float correctly, but the subsequent FCVT D0,S0 was
            // treated as SCVTF D0,X0 (reading garbage from x0 instead of
            // the float in v0).
            if ((op & 0xFFFFFC00) == 0x1E624000) {
                // FCVT Sd, Dn (double → single)
                block.insts.push_back(IRInst::make(IROp::FCVT_D2S, rd, rn, 0, 0, cur_pc));
                return true;
            }
            if ((op & 0xFFFFFC00) == 0x1E22C000) {
                // FCVT Dd, Sn (single → double)
                block.insts.push_back(IRInst::make(IROp::FCVT_S2D, rd, rn, 0, 0, cur_pc));
                return true;
            }
            // SCVTF/UCVTF: int→FP
            // Encoding: (op & 0x7F3EFC00) == 0x1E220000
            // Mask 0x7F3EFC00 excludes bit 16 so both SCVTF (bit 16=0)
            // and UCVTF (bit 16=1) match, and requires bits[15:10]==0.
            // The 0xFC00 bits are essential: FCSEL (0x1E220C01, bits[15:10]
            // = 0b0011) matched the old loose mask 0x7F3E0000 and was
            // emitted as FP_I2F (int→FP), converting the hash GPR into an
            // FP register and breaking grad3's `fcsel s1, s0, s2, eq`.
            // The previous mask 0x7F3F0000
            // included bit 16, so UCVTF (0x1E230000) did NOT match
            // 0x1E220000 and was silently NOP'd.
            // We pass sf (bit 31) via flags_op so the JIT can choose
            // between 32-bit (CVTSI2SS eax) and 64-bit (CVTSI2SS rax)
            // source forms. Without this, `scvtf s0, w0` with w0=-1
            // would convert 0x00000000FFFFFFFF (4294967295) instead of
            // -1, producing 4.29e+09 instead of -1.0f.
            // Checked AFTER FMOV imm (which has a tighter mask and must
            // match first to avoid collision).
            if ((op & 0x7F3EFC00) == 0x1E220000) {
                bool is_unsigned = (op >> 16) & 1;
                uint8_t sf = (op >> 31) & 1;
                if (ftype <= 1) {
                    // FP_I2F's src1 is an architectural GPR index, where 31 would read SP.
                    if (rn == 31) { emit_fp_zero_from_xzr(block, rd, ftype, cur_pc); return true; }
                    FpI2FParams fp;
                    fp.ftype = ftype;
                    fp.sf = sf != 0;
                    fp.is_unsigned = is_unsigned;
                    emit_fp_i2f(block, rd, rn, fp, cur_pc);
                    return true;
                }
            }
            // FMADD/FMSUB/FNMADD/FNMSUB (FP fused multiply-add/subtract).
            // Encoding: (op & 0xFF000000) == 0x1F000000.
            //   bit 15 (o1): 0 = ADD-form, 1 = SUB-form
            //   bit 21 (o2): 0 = positive product, 1 = negative product
            // ra = bits[14:10]. Operands: a=Vn, b=Vm, c=Va.
            //
            //   o2=0, o1=0: FMADD  → dest = a*b + c      (c + a*b)
            //   o2=0, o1=1: FMSUB  → dest = c - a*b      (c - a*b)
            //   o2=1, o1=0: FNMADD → dest = -c - a*b     (= -(a*b + c))
            //   o2=1, o1=1: FNMSUB → dest = a*b - c
            //
            // which silently dropped FNMADD/FNMSUB (o2=1) — they fell
            // through to the "Unknown FP instruction — NOP" path in the
            // interpreter, returning whatever was already in Vd. This
            // broke any guest program that used FNMADD/FNMSUB (e.g.
            // musl's __muldf3 fallback for long double).
            if ((op & 0xFF000000) == 0x1F000000) {
                uint8_t ra = (op >> 10) & 0x1F;
                bool sub = (op >> 15) & 1;   // o1
                bool neg = (op >> 21) & 1;   // o2
                if (ftype <= 1) {
                    IROp op_e;
                    if      (!neg && !sub) op_e = IROp::FMADD;
                    else if (!neg &&  sub) op_e = IROp::FMSUB;
                    else if ( neg && !sub) op_e = IROp::FNMADD;
                    else                   op_e = IROp::FNMSUB;
                    // Pass FP register indices directly — the JIT reads
                    // operands from vlo_off(idx). Do NOT use
                    // load_arm_reg (that loads GPRs, not FP regs).
                    FpFusedParams fp;
                    fp.bits = ftype ? 64 : 32;
                    fp.acc = ra;
                    emit_fp_fused(block, op_e, rd, rn, rm, fp, cur_pc);
                    return true;
                }
            }
            // FCVT is checked above SCVTF (the SCVTF mask would catch it first);
            // FRINT* is handled earlier, in the is_fp_1source block above.
            // FCSEL (FP conditional select).
            // Encoding: (op & 0xFF200C00) == 0x1E200C00, cond in bits[15:12].
            // FCSEL Sd/Dd, Sn, Sm, cond → if cond: dest = n else dest = m.
            // Native FP_CSEL → VBLENDVPS/VPD in the JIT.
            if ((op & 0xFF200C00) == 0x1E200C00 && ftype <= 1) {
                uint8_t cond = (op >> 12) & 0xF;
                FpCselParams fp;
                fp.ftype = ftype;
                fp.cond = cond;
                emit_fp_csel(block, rd, rn, rm, fp, cur_pc);
                return true;
            }
            // Scalar 64-bit shift-by-immediate (SHL/USHR/SSHR Dd, Dn, #imm).
            // The 64-bit-element shift encodings live in the FP space
            // (bits[28:24] = 11111), so the decoder routes them to FP_SCALAR
            // and they used to CALL_INTERP on every execution (the game's
            // `ushr dN, dM, #32` was the top remaining SIMD/FP fallback).
            // Reuse the SIMD shift IR ops with a single 64-bit lane
            // (esize=8, q=0): v[rd].lo = shift(v[rn].lo); v[rd].hi = 0.
            //   SHL  (op & 0xFF00FC00) == 0x5F005400: shift = immh:immb - 64
            //   USHR (op & 0xFF00FC00) == 0x7F000400: shift = 128 - immh:immb
            //   SSHR (op & 0xFF00FC00) == 0x5F000400: shift = 128 - immh:immb
            // shift == 64 (all bits shifted out) falls back to the
            // interpreter, which clears (SHL/USHR) / sign-fills (SSHR) the
            // lane exactly — the SSE2 imm-shift opcode masks the count to 6
            // bits and would silently no-op.
            {
                uint8_t immh = (op >> 20) & 0xF;
                uint8_t immb = (op >> 16) & 0xF;
                int imm = (immh << 4) | immb;
                IROp sshift_op = IROp::SIMD_SHL;
                int sshift = 0;
                if ((op & 0xFF00FC00) == 0x5F005400) {
                    sshift_op = IROp::SIMD_SHL;
                    sshift = imm - 64;
                    // shift < 1 is an UNALLOCATED SHL encoding (the
                    // interpreter DecodeErrors it) — route it to the
                    // CALL_INTERP fallback below, do NOT clamp to a
                    // silent shift-by-0.
                    if (sshift < 1) sshift = 64;
                } else if ((op & 0xFF00FC00) == 0x7F000400) {
                    sshift_op = IROp::SIMD_USHR;
                    sshift = 128 - imm;
                    if (sshift < 0) sshift = 0;
                } else if ((op & 0xFF00FC00) == 0x5F000400) {
                    sshift_op = IROp::SIMD_SSHR;
                    sshift = 128 - imm;
                    if (sshift < 0) sshift = 0;
                } else {
                    sshift = 64;  // not a scalar shift -> fall through
                }
                if (sshift < 64) {
                    SimdShiftParams sp;
                    sp.shift = static_cast<uint8_t>(sshift);
                    sp.esize = 8;
                    sp.q = false;
                    emit_simd_shift(block, sshift_op, rd, rn, sp, cur_pc);
                    return true;
                }
            }
            // Everything else (rare FP ops) falls back to interpreter.
            block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
            return true;
        }
        // ── SIMD LOGICAL (AND/ORR/EOR/BIC/ORN/EON) — native ────────
        case InstClass::SIMD_LOGICAL: {
            uint32_t op = d.raw;
            uint8_t opcode = (op >> 12) & 0xF;
            // ARM SIMD logical opcodes: AND=3, BIC=0, ORR=1, ORN=2,
            //                           EOR=7, EON=6, BIF=8, BIT=9, BSL=10
            // Map to our SIMD_LOGICAL imm: 0=and,1=orr,2=xor,3=bic,4=orn,5=eon
            uint8_t simd_op;
            switch (opcode) {
                case 0x3: simd_op = 0; break; // AND
                case 0x1: simd_op = 1; break; // ORR
                case 0x7: simd_op = 2; break; // EOR
                case 0x0: simd_op = 3; break; // BIC
                case 0x2: simd_op = 4; break; // ORN
                case 0x6: simd_op = 5; break; // EON
                default:
                    block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
                    return true;
            }
            SimdLogicParams lp;
            lp.subop = simd_op;
            lp.q = (op >> 30) & 1;
            emit_logical(block, d.rd, d.rn, d.rm, lp, cur_pc);
            return true;
        }
        // ── SIMD DUP — native ──────────────────────────────────────
        case InstClass::SIMD_DUP: {
            // dup Vd.2d, Rn → broadcast Rn to both halves
            uint16_t val = load_arm_reg(block, d.rn);
            SimdDupParams dp;
            dp.esize = 8;
            dp.q = true;
            emit_dup(block, d.rd, val, dp, cur_pc);
            return true;
        }
        // ── SIMD LD1/ST1 — native (128-bit load/store) ─────────────
        // Handles multi-register forms: LD1/ST1 {Vt..Vt+n-1} stores n×16
        // bytes (n = d.simd_count, 1..4). Each 128-bit register is moved
        // with ONE 16-byte memory access (SIMD_LD16/SIMD_ST16 — single
        // bounds-check + movupd in the JIT). Q=0 (.2s/.2d/.8b/.4h, 64-bit)
        // transfers only v_lo (8 bytes) and zeroes v_hi.
        case InstClass::SIMD_LD1: {
            // LD2/LD3/LD4 (de-interleaved multi-structure) are not native:
            // the LD16 fast path assumes registers are stored consecutively.
            // Fall back to the interpreter, which de-interleaves element-wise.
            uint16_t base = load_arm_reg(block, d.rn, true);
            bool is_64bit = (d.Q == 0);
            if (is_64bit) {
                for (uint8_t i = 0; i < d.simd_count; i++) {
                    uint8_t reg = (d.rt + i) & 0x1F;
                    uint16_t lo = g_alloc.alloc();
                    MemParams mp;
                    mp.width = 8;
                    mp.offset = static_cast<uint64_t>(i * 8);
                    emit_load_mem(block, lo, base, mp, cur_pc);
                    // 64-bit form: v_hi = 0 (src2 = a real zero vreg via
                    // load_imm — literal 0 is guest X0 (vreg 0), not zero).
                    uint16_t zero = load_imm(block, 0);
                    emit_ldst(block, reg, lo, zero, LdStParams{true}, cur_pc);
                }
            } else {
                // 128-bit form: ONE 16-byte load per reg, single
                // bounds-check across the whole count (flags_op = count).
                emit_ld16(block, d.rt, base, Ld16Params{d.simd_count, 0}, cur_pc);
            }
            // Post-index writeback: Xn += nregs*vec_bytes (Rm==0b11111),
            // or += Xm (any of X0-X30).
            if (d.post_indexed) {
                uint16_t offv = 0;
                if (d.rm == 31) {
                    offv = load_imm(block,
                        (uint64_t)d.simd_count * (is_64bit ? 8u : 16u));
                } else {
                    offv = load_arm_reg(block, d.rm);
                }
                uint16_t nb = g_alloc.alloc();
                block.insts.push_back(IRInst::make(IROp::ADD, nb, base, offv));
                store_arm_reg(block, d.rn, nb, true);
            }
            return true;
        }
        case InstClass::SIMD_ST1: {
            // LD2/LD3/LD4 (de-interleaved multi-structure) are not native:
            // the ST16 fast path assumes registers are stored consecutively.
            // Fall back to the interpreter, which de-interleaves element-wise.
            if (d.simd_struct >= 2 || d.is_single_struct) {
                block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
                return true;
            }
            uint16_t base = load_arm_reg(block, d.rn, true);
            bool is_64bit = (d.Q == 0);
            if (is_64bit) {
                for (uint8_t i = 0; i < d.simd_count; i++) {
                    uint8_t reg = (d.rt + i) & 0x1F;
                    uint16_t lo = g_alloc.alloc();
                    // src2 = fresh scratch for the unused v_hi half — literal
                    // 0 is guest X0 (vreg 0) and set_vreg_reg would clobber it.
                    uint16_t hi_scratch = g_alloc.alloc();
                    emit_ldst(block, reg, lo, hi_scratch, LdStParams{false}, cur_pc);
                    MemParams mp2;
                    mp2.width = 8;
                    mp2.offset = static_cast<uint64_t>(i * 8);
                    emit_store_mem(block, base, lo, mp2, cur_pc);
                }
            } else {
                // 128-bit form: ONE 16-byte store per reg, single
                // bounds-check across the whole count (flags_op = count).
                emit_st16(block, base, d.rt, St16Params{d.simd_count, false, 0}, cur_pc);
            }
            // Post-index writeback: Xn += nregs*vec_bytes (Rm==0b11111),
            // or += Xm (any of X0-X30).
            if (d.post_indexed) {
                uint16_t offv = 0;
                if (d.rm == 31) {
                    offv = load_imm(block,
                        (uint64_t)d.simd_count * (is_64bit ? 8u : 16u));
                } else {
                    offv = load_arm_reg(block, d.rm);
                }
                uint16_t nb = g_alloc.alloc();
                block.insts.push_back(IRInst::make(IROp::ADD, nb, base, offv));
                store_arm_reg(block, d.rn, nb, true);
            }
            return true;
        }
        // ── SIMD data-processing (integer add/sub/mul/min/max/cmp) ───
        // Common encodings that we can JIT natively via SIMD_ARITH /
        // SIMD_CMP:
        //   ADD (vector): 0x0E208400  (size 0/1/2/3 = 8/16/32/64-bit)
        //   SUB (vector): 0x2E208400
        //   MUL (vector): 0x0E209C00  (size 0/1/2 = 8/16/32-bit; 64-bit
        //                               not in SSE2)
        //   CMGT (signed >):   0x0E203400  (U=0, opcode=0x34)
        //   CMGE (signed >=):  0x0E203C00  (U=0, opcode=0x3C)
        //   CMEQ (==):         0x2E208C00  (U=1, opcode=0x8C)
        //   CMHI (unsigned >): 0x2E203400  (U=1, opcode=0x34)
        //   CMHS (unsigned >=):0x2E203C00  (U=1, opcode=0x3C)
        // These are the most common SIMD arithmetic and compare ops.
        // Other SIMD_DP encodings fall through to CALL_INTERP.
        case InstClass::SIMD_DP: {
            uint32_t op = d.raw;
            bool Q = (op >> 30) & 1;
            uint8_t size = (op >> 22) & 3;
            int esize = 1 << size;
            // Native-family dispatch from the generated decode table
            // (arm64emu::simd::classify, Tools/CodeGen/simd_dp.txt). The family
            // + per-op sub-code are the single source of truth on the JIT
            // side. The interpreter's SIMD_DP switch stays an independent
            // implementation, so interp-vs-JIT divergence is still
            // detectable. Anything UNKNOWN falls through to the interpreter.
            auto ct = simd::classify(op);
            switch (ct.family) {
            case simd::Family::INT_ARITH: {
                // arith_op = ct.subop (0..6). MUL 64-bit (size==3) is
                // excluded by the table's guard and lands on CALL_INTERP.
                SimdArithParams ap;
                ap.subop = ct.subop;
                ap.esize = static_cast<uint8_t>(esize);
                ap.q = Q;
                emit_arith(block, d.rd, d.rn, d.rm, ap, cur_pc);
                return true;
            }
            case simd::Family::INT_CMP: {
                // subop = ct.subop (0=CMEQ, 1=CMGT, 2=CMGE, 3=CMHI, 4=CMHS).
                // flags_op threads Q so the JIT zeroes v_hi for Q=0 (.8b etc.)
                // exactly like the interpreter's SIMD_DP compare block.
                SimdSubopParams cp;
                cp.subop = ct.subop;
                cp.esize = static_cast<uint8_t>(esize);
                cp.q = Q;
                emit_cmp(block, d.rd, d.rn, d.rm, cp, cur_pc);
                return true;
            }
            case simd::Family::LOGIC: {
                // Q=0 preserves the computed low half and clears v_hi.
                SimdLogicParams lp;
                lp.subop = ct.subop;
                lp.q = Q;
                emit_logical(block, d.rd, d.rn, d.rm, lp, cur_pc);
                return true;
            }
            case simd::Family::DUP:
                // GPR->vector broadcast, native for all element sizes. The
                // lowest set imm5 bit is the size; the table guard rejects
                // the reserved x0000 and Q=0 .1d forms. width = esize,
                // flags_op = Q.
                {
                    uint16_t val = load_arm_reg(block, d.rn);
                    uint8_t esize = static_cast<uint8_t>(1u << __builtin_ctz((op >> 16) & 0xF));
                    uint8_t q = static_cast<uint8_t>((op >> 30) & 1);
                    SimdDupParams dp;
                    dp.esize = esize;
                    dp.q = q != 0;
                    emit_dup(block, d.rd, val, dp, cur_pc);
                    return true;
                }
            case simd::Family::UMOV: {
                // UMOV (vector element -> GPR). imm5 = esize | (index <<
                // log2(esize)); the low set bit gives the element size and
                // the remaining bits the lane index (interp reference:
                // Dispatch.cpp case 0x0E003C00). Q=0 writes Wd (zero-
                // extended 32-bit), Q=1 writes Xd. rd==31 (XZR) discards.
                uint8_t imm5 = static_cast<uint8_t>((op >> 16) & 0x1F);
                // Bounded loop mirroring Dispatch.cpp's UMOV decode: imm5
                // always has a set bit for valid encodings, but an imm5==0
                // encoding (UNDEFINED per ARM, still admitted by the guard)
                // must not hang the translator — the interp degrades to
                // esize=1, index=0, so match it.
                int esize_log2 = 0;
                for (int b = 0; b < 5; b++) {
                    if (imm5 & (1u << b)) { esize_log2 = b; break; }
                }
                uint8_t esize = static_cast<uint8_t>(1u << esize_log2);
                uint8_t index = static_cast<uint8_t>(imm5 >> (esize_log2 + 1));
                uint8_t qbit = static_cast<uint8_t>((op >> 30) & 1);
                if (d.rd != 31) {
                    SimdMovParams mp;
                    mp.esize = esize;
                    mp.index = index;
                    mp.q = qbit != 0;
                    emit_umov(block, d.rd, d.rn, mp, cur_pc);
                }
                return true;
            }
            case simd::Family::SMOV: {
                // SMOV (vector element -> GPR, sign-extended). Same imm5
                // decode as UMOV; the table guard admits only esize
                // 1/2/4 (the .D form is UNALLOCATED and stays UNKNOWN ->
                // interpreter -> DecodeError). Q=0 writes Wd (sign-extended
                // 32-bit), Q=1 writes Xd (sign-extended 64-bit).
                uint8_t imm5 = static_cast<uint8_t>((op >> 16) & 0x1F);
                int esize_log2 = 0;
                for (int b = 0; b < 5; b++) {
                    if (imm5 & (1u << b)) { esize_log2 = b; break; }
                }
                uint8_t esize = static_cast<uint8_t>(1u << esize_log2);
                uint8_t index = static_cast<uint8_t>(imm5 >> (esize_log2 + 1));
                uint8_t qbit = static_cast<uint8_t>((op >> 30) & 1);
                if (d.rd != 31) {
                    SimdMovParams mp;
                    mp.esize = esize;
                    mp.index = index;
                    mp.q = qbit != 0;
                    emit_smov(block, d.rd, d.rn, mp, cur_pc);
                }
                return true;
            }
            case simd::Family::SATADDSUB: {
                // SQADD/UQADD/SQSUB/UQSUB, byte/halfword lanes only
                // (table guard `size < 2`; 32/64-bit saturating forms
                // never classify here and stay on the interpreter).
                // width = esize, imm = subop, flags_op = Q.
                SimdSubopParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(esize);
                sp.q = Q;
                emit_sataddsub(block, d.rd, d.rn, d.rm, sp, cur_pc);
                return true;
            }
            case simd::Family::MODIMM: {
                // AdvSIMD modified immediate (MOVI/MVNI/ORR/BIC + MSL).
                // Mirror of the interpreter's block in Dispatch.cpp
                // (cmode = bits[15:12], imm8 = bits[18:16]:bits[9:5],
                // op = bit29, Q = bit30). MOVI/MVNI and FMOV write a
                // broadcast constant; ORR/BIC read-modify-write the
                // DESTINATION. cmode=0xF with op=1 and Q=0 is the one
                // unallocated form: the interpreter raises SIGILL for it.
                uint64_t pattern = 0;
                bool orr_bic = false;  // ORR/BIC read Vd as their source
                if (!expand_modified_immediate(op, pattern, orr_bic)) break;  // unallocated: the interpreter raises SIGILL
                const bool opbit = (op >> 29) & 1, q = Q;
                if (orr_bic) {
                    SimdOrrImmParams op;
                    op.pattern = pattern;
                    op.invert = opbit;
                    op.q = q;
                    emit_orrimm(block, d.rd, op, cur_pc);
                } else {
                    SimdMoviParams mp;
                    mp.pattern = pattern;
                    mp.q = q;
                    emit_movi(block, d.rd, mp, cur_pc);
                }
                return true;
            }
            case simd::Family::FP_UNARY: {
                SimdSubopParams p{ct.subop, static_cast<uint8_t>((op & (1u << 22)) ? 8 : 4), Q != 0};
                block.insts.push_back(IRInst::make_fp_unary(d.rd,d.rn,p,cur_pc));
                return true;
            }
            case simd::Family::FP_INDEXED: {
                SimdFpArithParams p;
                p.subop = 2; p.esize = (op & (1u << 22)) ? 8 : 4; p.q = Q;
                p.lane = p.esize == 4 ? (((op >> 11) & 1) << 1) | ((op >> 21) & 1) : ((op >> 11) & 1);
                emit_fp_arith(block,d.rd,d.rn,d.rm,p,cur_pc);
                return true;
            }
            case simd::Family::FP: {
                // Vector FP 2-source / FMA. bit22: 0=single, 1=double.
                bool is_double = (op >> 22) & 1;
                uint64_t fesize = is_double ? 8 : 4;
                if (ct.subop == 0xE || ct.subop == 0xF) {
                    // FMLA/FMLS: accumulate into dest (3-source).
                    SimdFpArithParams fp;
                    fp.subop = static_cast<uint8_t>(ct.subop - 0xE);
                    fp.esize = static_cast<uint8_t>(fesize);
                    fp.q = Q;
                    emit_fp_fma(block, d.rd, d.rn, d.rm, fp, cur_pc);
                } else {
                    SimdFpArithParams fp;
                    fp.subop = ct.subop;
                    fp.esize = static_cast<uint8_t>(fesize);
                    fp.q = Q;
                    emit_fp_arith(block, d.rd, d.rn, d.rm, fp, cur_pc);
                }
                return true;
            }
            case simd::Family::SHIFT: {
                // Vector shift-by-immediate. immh/immb encode element size
                // and shift amount (matches the interpreter's decoding).
                uint8_t immh = (op >> 20) & 0xF;
                uint8_t immb = (op >> 16) & 0xF;
                uint8_t esize_bytes = 0;
                if      (immh == 0) esize_bytes = 1;
                else if (immh == 1) esize_bytes = 2;
                else if (immh == 2 || immh == 3) esize_bytes = 4;
                else if (immh >= 4) esize_bytes = 8;
                if (esize_bytes == 0) break;  // invalid immh -> interpreter
                uint8_t qbit = (op >> 30) & 1;
                // subop 0/5 are left-shift (SHL/SLI); the rest right-shift.
                bool left = (ct.subop == 0 || ct.subop == 5);
                uint32_t imm = (uint32_t)((immh << 4) | immb);
                uint32_t shift_amount = left
                    ? imm - (uint32_t)esize_bytes * 8
                    : (uint32_t)esize_bytes * 8 * 2 - imm;
                IROp shift_op;
                switch (ct.subop) {
                    case 0: shift_op = IROp::SIMD_SHL;  break;
                    case 1: shift_op = IROp::SIMD_USHR; break;
                    case 2: shift_op = IROp::SIMD_SSHR; break;
                    case 3: shift_op = IROp::SIMD_USRA; break;
                    case 4: shift_op = IROp::SIMD_SSRA; break;
                    case 5: shift_op = IROp::SIMD_SLI;  break;
                    case 6: shift_op = IROp::SIMD_SRI;  break;
                    case 7: shift_op = IROp::SIMD_URSRA; break;
                    default: shift_op = IROp::SIMD_SRSRA; break;  // subop 8
                }
                SimdShiftParams sp;
                sp.shift = static_cast<uint8_t>(shift_amount);
                sp.esize = esize_bytes;
                sp.q = qbit != 0;
                emit_simd_shift(block, shift_op, d.rd, d.rn, sp, cur_pc);
                return true;
            }
            case simd::Family::CRYPTO:
                // subop 0 = AESE, which covers AESD/AESMC/AESIMC via
                // bits[13:12]; subops 4/5 = wide PMULL{2}, 6/7 = byte PMULL{2}.
                if (ct.subop == 0) {
                    uint8_t sub_op = static_cast<uint8_t>((op >> 12) & 3);
                    AesParams ap;
                    ap.subop = sub_op;
                    // AESE and AESD change the state in Vd with the key in Vn; the column mixes read Vn alone.
                    if (sub_op <= 1) emit_aes(block, d.rd, d.rd, d.rn, ap, cur_pc);
                    else emit_aes(block, d.rd, d.rn, 0, ap, cur_pc);
                } else {
                    AesParams ap;
                    ap.subop = ct.subop;
                    emit_aes(block, d.rd, d.rn, d.rm, ap, cur_pc);
                }
                return true;
            case simd::Family::PMISC: {
                // CNT/NOT/RBIT/ABS/NEG (2-reg misc). imm = ct.subop
                // (0=CNT, 1=NOT, 2=RBIT, 3=ABS, 4=NEG). width = esize,
                // flags_op = Q. Full 128-bit source; Q=0 zeroes v_hi.
                SimdSubopParams p;
                p.subop = ct.subop;
                p.esize = static_cast<uint8_t>(esize);
                p.q = Q;
                emit_2reg(block, d.rd, d.rn, p, cur_pc);
                return true;
            }
            case simd::Family::CVTF: {
                // SCVTF/UCVTF/FCVTZS/FCVTZU (2-reg misc). imm = ct.subop
                // (0=SCVTF, 1=UCVTF, 2=FCVTZS, 3=FCVTZU). The table guard
                // restricts to size==0 (SCVTF/UCVTF) / size==2 (FCVTZS/ZU),
                // so width is always 4 bytes (f32<->s32/u32); the 8-byte
                // 2D/1D forms fall back to the interpreter. flags_op = Q.
                SimdSubopParams p;
                p.subop = ct.subop;
                p.esize = 4;
                p.q = Q;
                emit_cvtf(block, d.rd, d.rn, p, cur_pc);
                return true;
            }
            case simd::Family::ADDP: {
                // ADDP (vector, integer). The classifier guard excludes the
                // reserved .1D form (size == 3, Q == 0).
                SimdAddpParams p;
                p.q = Q;
                p.esize = static_cast<uint8_t>(1u << size);
                emit_addp(block, d.rd, d.rn, d.rm, p, cur_pc);
                return true;
            }
            case simd::Family::XTN: {
                // XTN/SQXTUN/SQXTN/UQXTN (narrowing). width = SOURCE esize
                // (2/4/8 bytes); imm = ct.subop (0=XTN, 1=SQXTUN, 2=SQXTN,
                // 3=UQXTN); flags_op = Q (0=low half + zero high, 1=high
                // half + preserve low). Full 128-bit source.
                uint8_t src_esize = static_cast<uint8_t>(2 << size);
                SimdSubopParams p;
                p.subop = ct.subop;
                p.esize = src_esize;
                p.q = Q;
                emit_xtn(block, d.rd, d.rn, p, cur_pc);
                return true;
            }
            case simd::Family::TBL: {
                // TBL/TBX (table lookup). src1 = table (rn), src2 = index
                // (rm). flags_op = (is_tbx << 1) | Q (is_tbx = bit12);
                // imm = nregs (1-4), the table registers rn, rn+1, ...
                bool is_tbx = (op & 0x1000) != 0;
                int nregs = ((op >> 13) & 0x3) + 1;
                SimdTblParams tp;
                tp.nregs = static_cast<uint8_t>(nregs);
                tp.is_tbx = is_tbx;
                tp.q = Q;
                emit_tbl(block, d.rd, d.rn, d.rm, tp, cur_pc);
                return true;
            }
            case simd::Family::INS: {
                // INS (element, vector). imm5 = (didx << (size+1)) | (1<<size):
                // lowest set bit = esize, upper bits = dest index. src byte
                // offset = bits[14:11], sidx = src_off / esize. flags_op = Q.
                // GPR-mediated read-modify-write (not vec-cache pinned).
                // Typed emit via emit_ins.
                uint8_t imm5 = static_cast<uint8_t>((op >> 16) & 0x1F);
                int esize_log2 = 0;
                for (int b = 0; b < 5; b++) {
                    if (imm5 & (1u << b)) { esize_log2 = b; break; }
                }
                uint8_t ins_esize = static_cast<uint8_t>(1u << esize_log2);
                int didx = imm5 >> (esize_log2 + 1);
                int src_off = (op >> 11) & 0xF;
                int sidx = src_off / ins_esize;
                SimdInsParams ip;
                ip.esize = ins_esize;
                ip.dst_off = static_cast<uint8_t>(didx * ins_esize);
                ip.sidx = static_cast<uint16_t>(sidx);
                ip.q = ((op >> 30) & 1) != 0;
                emit_ins(block, d.rd, d.rn, d.rd, ip, cur_pc);
                return true;
            }
            case simd::Family::PERMUTE: {
                // ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2 (permute pairs). src1 = rn,
                // src2 = rm; imm = ct.subop = opc6 (0x06/0x0A/0x0E/0x16/
                // 0x1A/0x1E); width = esize; flags_op = Q. decode() refuses
                // the reserved .1D form, and the table guard `Q || size != 3`
                // leaves it out as well.
                SimdBinopParams p;
                p.subop = ct.subop;
                p.esize = static_cast<uint8_t>(esize);
                p.q = Q;
                emit_permute(block, d.rd, d.rn, d.rm, p, cur_pc);
                return true;
            }
            case simd::Family::PAIRMIN: {
                // SMAXP/SMINP/UMAXP/UMINP (pairwise max/min). src1 = rn,
                // src2 = rm; imm = ct.subop (0=SMAXP, 1=SMINP, 2=UMAXP,
                // 3=UMINP); width = esize; flags_op = Q. Q=1: Vd =
                // pairwise(Vn) ++ pairwise(Vm); Q=0: Vd low 8 bytes =
                // {pairwise(Vn), pairwise(Vm)} (both sources contribute).
                // size==3 has no valid encoding (gas rejects the
                // .1d/.2d pairwise forms), so esize is always 1/2/4 here.
                SimdBinopParams p;
                p.subop = ct.subop;
                p.esize = static_cast<uint8_t>(esize);
                p.q = Q;
                emit_pairmin(block, d.rd, d.rn, d.rm, p, cur_pc);
                return true;
            }
            case simd::Family::ABDL: {
                // SABDL/UABDL/SABAL/UABAL (widening absolute difference).
                // src1 = rn, src2 = rm; width = SOURCE esize; imm = subop;
                // flags_op = Q (source-half select). Dest always 128-bit.
                SimdSubopParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(esize);
                sp.q = Q;
                emit_abdl(block, d.rd, d.rn, d.rm, sp, cur_pc);
                return true;
            }
            case simd::Family::ABD: {
                // SABD/UABD (same-width absolute difference).
                SimdSubopParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(esize);
                sp.q = Q;
                emit_abd(block, d.rd, d.rn, d.rm, sp, cur_pc);
                return true;
            }
            case simd::Family::ADDW: {
                // SADDW/UADDW/SSUBW/USUBW (widening add/sub, narrow src).
                // width = SOURCE esize (guard keeps size 1..2).
                SimdSubopParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(esize);
                sp.q = Q;
                emit_addw(block, d.rd, d.rn, d.rm, sp, cur_pc);
                return true;
            }
            case simd::Family::ADDHN: {
                // ADDHN/RADDHN/SUBHN/RSUBHN (add/sub + narrow high).
                // width = INPUT esize (2<<size; guard keeps size<3);
                // flags_op = Q selects DEST half.
                SimdSubopParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(esize * 2);
                sp.q = Q;
                emit_addhn(block, d.rd, d.rn, d.rm, sp, cur_pc);
                return true;
            }
            case simd::Family::SHRN_SAT: {
                // SQSHRN/UQSHRN/SQRSHRN/UQRSHRN/SQSHRUN/SQRSHRUN (vector). immh (bits
                // 22:19, 1..7 by the table guard) gives the DESTINATION lane size; the
                // source lanes are twice as wide and all of them are read (Q only picks
                // the destination half). shift = source bits - immh:immb, 1..dest bits.
                // width = SOURCE esize; imm = subop | (shift << 8); flags_op = Q.
                // 64-bit source lanes (immh 4..7) have no packed arithmetic shift: the interpreter steps those.
                const uint32_t immh = (op >> 19) & 0xF, immb = (op >> 16) & 7;
                if (immh >= 4) break;
                const int dst_bytes = immh >= 2 ? 2 : 1;
                SimdShrnSatParams sp;
                sp.subop = ct.subop;
                sp.esize = static_cast<uint8_t>(dst_bytes * 2);
                sp.shift = static_cast<uint8_t>(16 * dst_bytes - static_cast<int>((immh << 3) | immb));
                sp.q = Q;
                emit_shrn_sat(block, d.rd, d.rn, sp, cur_pc);
                return true;
            }
            case simd::Family::MUL_ELEM: {
                // Integer by-element multiply family (table guard: halfword
                // or word elements). width = SOURCE esize; imm = subop |
                // (lane_index << 8). Index bits: H=bit11, L=bit21, M=bit20.
                //   .h[idx] = H:L:M, Vm = Rm (bits 19:16, v0-v15)
                //   .s[idx] = H:L,   Vm = M:Rm (bits 20:16, v0-v31)
                uint32_t H = (op >> 11) & 1, L = (op >> 21) & 1, M = (op >> 20) & 1;
                uint32_t rm_reg = size == 1 ? (op >> 16) & 0xF : (op >> 16) & 0x1F;
                uint32_t idx = size == 1 ? (H << 2) | (L << 1) | M : (H << 1) | L;
                SimdMulElemParams mp;
                mp.subop = ct.subop;
                mp.lane = static_cast<uint8_t>(idx);
                mp.esize = static_cast<uint8_t>(esize);
                mp.q = Q;
                emit_mul_elem(block, d.rd, d.rn, (uint16_t)rm_reg, mp,
                              cur_pc);
                return true;
            }
            default:
                break;
            }
            // Remaining SIMD_DP encodings fall back to the interpreter.
            // This includes the SHA-1/SHA-256 family (software impl in
            // Crypto.hpp; native SHA-NI codegen is future work).
            block.insts.push_back(IRInst::make(IROp::CALL_INTERP, 0, 0, 0, 0, cur_pc));
            return true;
        }
        // (End of SIMD_DP case — the crypto checks below are BEFORE the
        //  fallthrough, in the sub3_noq checks above. If we reach here,
        //  we already emitted CALL_INTERP.)
        default:
            // Not an FP/SIMD case — let the main translator handle it.
            return false;
    }
}
} // namespace arm64emu
