// IR.hpp — Intermediate Representation for FrostJIT.
//
// The IR is a list of micro-operations that represent the semantics
// of ARM64 instructions. Each ARM64 instruction translates into 1-N
// IR ops. The IR is then:
//   1. Optimized (DCE, constant folding, copy propagation, peephole)
//   2. Compiled to native x86-64 code by FrostJIT.cpp (the real JIT).
//
// ── Design ────────────────────────────────────────────────────────────
//
// Virtual registers (vregs) are indices into a per-block value table.
//   vreg 0..30  → ARM64 X0..X30   (live across the block)
//   vreg 31     → SP               (live across the block)
//   vreg 32     → XZR              (always 0; writes are discarded)
//   vreg 33..   → scratch temporaries (local to one ARM64 instruction)
//
// The translator reads ARM64 register state into vregs with LOAD_REG,
// performs computation in vreg space, then writes results back with
// STORE_REG. The optimizer can eliminate LOAD_REG/STORE_REG pairs
// when the value is already in a vreg, and can fold IMM + ALU chains
// into a single IMM.
//
// IR ops are deliberately close to x86 semantics so codegen is a
// near 1:1 mapping. This is what makes the JIT fast: each IR op
// typically emits 1-3 x86 instructions, and the optimizer removes
// redundant loads/stores between consecutive ARM64 instructions.
#pragma once
#include "FrostJIT/CodeGen/Native/NativeStructure.hpp"
#include "Interpreter/Decoder/Decoder.hpp"
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <vector>
#include <utility>
namespace arm64emu {
// Forward declaration for IRInst's friend passes (defined below).
struct IRBlock;
// IR opcodes. Keep this list tight — every opcode must be handled in
// FrostJIT.cpp (codegen).
enum class IROp : uint8_t {
    NOP,            // no operation (used by optimizer as a tombstone)
    MEMORY_BARRIER, // order guest memory accesses; preserves registers/NZCV
    CLEAR_EXCLUSIVE, // CLREX: drop this CPU's exclusive reservation; preserves registers/NZCV
    IMM,            // dest = imm                          (constant)
    MOV,            // dest = src1                         (copy)
    LOAD_REG,       // dest = arm64_reg[src1]              (read ARM64 reg)
    STORE_REG,      // arm64_reg[dest] = src1              (write ARM64 reg)
    LOAD_MEM,       // dest = mem[src1 + imm]              (width in `width`)
    STORE_MEM,      // mem[src1 + imm] = src2              (width in `width`)
    ADD,            // dest = src1 + src2
    SUB,            // dest = src1 - src2
    MUL,            // dest = src1 * src2      (low 64 bits)
    AND,            // dest = src1 & src2
    OR,             // dest = src1 | src2
    XOR,            // dest = src1 ^ src2
    SHL,            // dest = src1 << (src2 & 63)
    SHR,            // dest = src1 >> (src2 & 63)   (unsigned)
    SAR,            // dest = src1 >> (src2 & 63)   (signed)
    ROR,            // dest = ROR(src1, src2 & 63)
    NOT,            // dest = ~src1
    NEG,            // dest = -src1
    SEXT,           // dest = sign_extend(src1, imm=bits)
    ZEXT,           // dest = zero_extend(src1, imm=bits)
    CLZ,            // dest = count_leading_zeros(src1)
    CLS,            // dest = count_leading_sign_bits(src1)
    RBIT,           // dest = bit_reverse(src1)
    REV16,          // dest = byte_reverse_16(src1)
    REV32,          // dest = byte_reverse_32(src1)
    REV64,          // dest = byte_reverse_64(src1)
    CRC32,          // dest = CRC32/CRC32C(src1.W, low bytes of src2), zero-extended
    // Flag-setting ops (compute result + set NZCV in cpu.pstate)
    ADDS,           // dest = src1 + src2, set flags.   flags_op=0
    SUBS,           // dest = src1 - src2, set flags.   flags_op=1
    ADCS,           // dest = src1 + src2 + C,  set flags
    SBCS,           // dest = src1 - src2 - 1 + C, set flags
    TST,            // set flags from src1 & src2 (no dest write)
    TST_ZERO,       // set Z flag from (src1 == 0), clear N/C/V (for CBZ/CBNZ)
    BRCOND_ZERO,    // if (src1 == 0) == (cond==EQ) : pc = imm  [no flag deps]
    BRCOND_BIT,     // if ((src1 >> imm) & 1) == (cond==NE) : pc = imm  [no flag deps]
    // Conditional
    CSEL,           // dest = cond ? src1 : src2
    CSINC,          // dest = cond ? src1 : (src2 + 1)
    CSINV,          // dest = cond ? src1 : ~src2
    CSNEG,          // dest = cond ? src1 : -src2
    CCMP,           // if cond: set flags from src1 - src2; else: imm=nzcv
    // Bitfield
    BFM,            // dest = (src1 & ~mask) | (src2 << immr & mask)
    UBFM,           // dest = (src1 ror immr) & mask   (mask from imms)
    SBFM,           // dest = sign_extend((src1 ror immr) & mask, width)
    EXTR,           // dest = (src1:src2) >> immr
    // Branch
    BR,             // pc = src1 (unconditional, register)
    BRCOND,         // if cond(imm): pc = target(imm)  (also arm_pc for fallthrough bookkeeping)
    BRCOND_FALLTHRU,// direct B/BL. aux 1/2: followed BL/proven RET, stop check instead of a block end
    BRCOND_SKIP,    // mid-block conditional skip (leaf inlining). if cond(imm):
                    // jump over the next `imm` IR ops (to the op right after
                    // the skip region). Does NOT end the block — both paths
                    // stay inline. Used to flatten a leaf's forward branch.
                    // cond = ARM64 condition code; imm = number of IR ops in
                    // the skipped region; arm_pc = the branch's ARM PC.
    BL_CALL,        // BL within block — call target block, continue after return.
                    // imm = target PC, arm_pc = BL's PC (LR = arm_pc + 4).
                    // Does NOT end the block. Caller-saved ARM regs (x0-x18, x30)
                    // are invalidated after the call. Callee-saved (x19-x28) survive
                    // if cached in callee-saved host regs (R12/R13/R15).
    BLR_CALL,       // BLR within block — call block at src1 (a register target),
                    // continue after return. Same semantics as BL_CALL (arm_pc =
                    // BLR's PC, LR = arm_pc + 4, does NOT end the block) but the
                    // target is dynamic (function pointer in a GPR), so codegen
                    // loads src1 into the arg reg at the call site instead of an
                    // immediate. Mirrors BL_CALL's invalidate/cache rules.
    // Interpreter fallback (single instruction)
    CALL_INTERP,    // call interpreter for ARM instruction at arm_pc
    // Syscall (treated as block-ending side effect)
    SVC,            // call syscall handler; pc may change
    // FMOV (general ↔ FP register) — native JIT support
    FMOV_G2F,      // v[dest].lo = src1; v[dest].hi = 0  (GPR → FP, 64-bit)
    FMOV_F2G,      // dest = v[src1].lo                    (FP → GPR, 64-bit)
    FMOV_G2FHI,    // v[dest].hi = src1                    (GPR → FP high half)
    FMOV_FHI2G,    // dest = v[src1].hi                    (FP high half → GPR)
    // Native FP scalar arithmetic (operate on v_lo/v_hi directly)
    FP_BINOP,      // v[dest].lo = op(v[src1].lo, v[src2].lo); v[dest].hi=0
                   // imm = opcode (0=mul,1=div,2=add,3=sub,4=max,5=min,6=nmul)
                   // width = ftype (0=S, 1=D)
    FP_UNOP,       // v[dest].lo = op(v[src1].lo); v[dest].hi=0
                   // imm = opcode (0=mov,1=abs,2=neg,3=sqrt)
                   // width = ftype (0=S, 1=D)
    FP_MOV,        // FP↔FP register move: v[dest].lo = v[src1].lo
                    // width = ftype (0=S single: v[dest].lo = (float)v[src1].lo,
                    // v[dest].hi = 0; 1=D double: v_lo/v_hi both copied).
                    // One IR op instead of the old 4-op
                    // FMOV_F2G→(IMM/AND)→FMOV_G2F(→FHI2G/G2FHI) round-trip —
                    // noise3/grad3 alone emit 67 fmovs per body.
    // Native SIMD/NEON ops (operate on v_lo/v_hi directly via SSE2/AVX)
    SIMD_LOGICAL,  // v[dest].lo,v[dest].hi = src1 OP src2
                   // imm = opcode (0=and,1=orr,2=xor,3=bic,4=orn,5=eon)
    SIMD_NATIVE_STRUCT, // structured vector memory helper, terminates block
    SIMD_STRUCT_MEM, // LD2-LD4/ST2-ST4 multiple structures, native, does not end the block:
                     // src1 = base address vreg, imm = NativeStructureParams (first register,
                     // count, element size, q, load). Post-index writeback is separate IR.
    SIMD_STRUCT_LANE, // single-lane LD1/ST1 and LD2-LD4/ST2-ST4 single structure, native, does not
                     // end the block: src1 = base address vreg, imm = NativeStructureParams (first
                     // register, count, element size, lane, q, load). Register i takes or gives the
                     // element at base + i*size; every other lane keeps its value (QEMU keeps the
                     // upper half of a 64-bit arrangement). Post-index writeback is separate IR.
    SIMD_NATIVE_EXTRA, // dedicated compiled SIMD helper (no interpreter dispatch)
    SIMD_SCALAR_DUP, // SimdScalarDupParams: copy one lane, clear remaining bits
    SIMD_DUP,      // v[dest].lo = v[dest].hi = src1 (broadcast 64-bit)
    SIMD_UMOV,     // regs[dest] = element[imm] of vector src1 (v_lo/v_hi)
                   // width = element size in bytes (1, 2, 4, 8);
                   // imm = lane index (0..15/esize-1); flags_op = Q
                   // (0=W d zero-extended, 1=X d — codegen reads the full
                   // element regardless, mirroring the interpreter)
    SIMD_SMOV,     // regs[dest] = SIGN-extended element[imm] of vector src1
                    // (SMOV). width = element size in bytes (1, 2, 4 — the
                    // .D form is UNALLOCATED and never emitted); imm = lane
                    // index; flags_op = Q (0=Wd sext to 32 bits, 1=Xd sext
                    // to 64 bits)
    SIMD_SATADDSUB,// v[dest].lo,v[dest].hi = SATURATING src1 +/- src2
                    // imm = subop (0=SQADD, 1=UQADD, 2=SQSUB, 3=UQSUB);
                    // width = element size in bytes (1 or 2 ONLY — the table
                    // guard `size < 2` keeps 32/64-bit lanes on the interp,
                    // which has no pre-AVX512 native form); flags_op = Q
    SIMD_MOVI,     // v[dest].lo,v[dest].hi = broadcast of imm (MOVI/MVNI)
                   // imm = pre-expanded 64-bit lane pattern; flags_op = Q
                   // (1=128-bit: v_hi = pattern; 0=64-bit: v_hi = 0)
    SIMD_ORRIMM,   // v[dest].lo,v[dest].hi = dest OR/BIC imm (read-modify-write:
                   // ORR/BIC (vector, immediate) read the DESTINATION as their
                   // source, like the interpreter). imm = lane pattern;
                   // cond = 0=ORR, 1=BIC; flags_op = Q.
    SIMD_LDST,     // Load/store 128-bit from memory
                   // dest = vreg index, src1 = addr vreg, imm = offset
                   // width = 0 (store), 1 (load)
    SIMD_LD16,     // 16-byte vector load: v[dest].lo&v[dest].hi = mem[src1+imm]
                   // single bounds-check + one 16-byte load (unlike two
                   // 8-byte LOAD_MEM). src2 ignored.
    SIMD_ST16,     // 16-byte vector store: mem[src1+imm] = v[src2].lo&v[src2].hi
                   // single bounds-check + one 16-byte store.
                   // flags_op = register count (1..4, contiguous regs src2+i);
                   // cond=1 → broadcast (`stp q0,q0`): every half stores the
                   // SAME src2 vector (nregs halves span 16*nregs bytes).
    SIMD_ARITH,    // v[dest].lo,v[dest].hi = src1 OP src2 (integer lane-wise)
                   // imm = opcode (0=add,1=sub,2=mul,3=umin,4=umax,5=smin,6=smax,
                   //                7=orr_imm_lo,8=orr_imm_hi)  — see JIT
                   // width = element size in bytes (1, 2, 4, 8)
                   //   size=8 only valid for add/sub (no pmul etc.)
    SIMD_CMP,      // v[dest].lo,v[dest].hi = compare(src1, src2) ? all-ones : 0
                   // imm = opcode (0=eq CMEQ, 1=gt_s CMGT, 2=ge_s CMGE,
                   //              3=gt_u CMHI, 4=ge_u CMHS)
                   // width = element size in bytes (1, 2, 4, 8)
                   // flags_op = Q (1=128-bit: process v_lo AND v_hi; 0=64-bit:
                   // process v_lo only and ZERO v_hi — matches the interp)
    // Native SIMD vector shifts by immediate:
    //   SHL:  dest = src1 << shift   (logical left)
    //   USHR: dest = src1 >> shift   (logical right, unsigned)
    //   SSHR: dest = src1 >>> shift  (arithmetic right, signed)
    //   USRA: dest = dest + (src1 >> shift)            (logical right + accumulate)
    //   SSRA: dest = dest + (src1 >>> shift)           (arithmetic right + accumulate)
    //   SLI:  dest = (src1 << shift) | (dest & ((1<<shift)-1))  (shift-left insert)
    //   SRI:  dest = (src1 >> shift) | (dest & ~((1<<(esize*8-shift))-1))  (shift-right insert)
    // All operate lane-wise; width = element size in bytes (1, 2, 4, 8);
    // imm = shift amount (0..esize*8-1); flags_op = Q (1=128-bit; 0=64-bit,
    // the result's v_hi is ZERO). The JIT shifts the whole register with
    // 128-bit instructions (SIMD/Shifts.cpp).
    SIMD_SHL,      // dest = src1 << imm  (per-lane logical left shift)
    SIMD_USHR,     // dest = src1 >> imm  (per-lane logical right shift)
    SIMD_SSHR,     // dest = src1 >>> imm (per-lane arithmetic right shift)
    SIMD_USRA,     // dest += src1 >> imm (unsigned logical right + accumulate)
    SIMD_SSRA,     // dest += src1 >>> imm (signed arithmetic right + accumulate)
    SIMD_URSRA,    // dest += round(src1 >> imm) (unsigned, round-half-up)
    SIMD_SRSRA,    // dest += round(src1 >>> imm) (signed, round-half-up)
    SIMD_SLI,      // dest = (src1 << imm) | (dest & ((1<<imm)-1))
    SIMD_SRI,      // dest = (src1 >> imm) | (dest & ~((1<<(esize*8-imm))-1))
    // Native SIMD FP lane-wise arithmetic. Same shape as
    // SIMD_ARITH but for FP elements. Operates on v_lo/v_hi (each 8
    // bytes) across all lanes; JIT emits SSE addps/subps/mulps/divps/
    // minps/maxps (single) or addpd/... (double). FABD = sub + clear
    // sign bit.
    //   imm  = opcode (0=fadd,1=fsub,2=fmul,3=fdiv,4=fmax,5=fmin,
    //          6=fmaxnm,7=fminnm,0xB=fmulx,0xD=fabd)
    //   width = element size in bytes (4=float, 8=double)
    //   flags_op = Q (0=64-bit operand, 1=128-bit: process v_lo AND v_hi)
    SIMD_FP_ARITH,
    SIMD_FP_UNARY, // packed FABS/FNEG/FSQRT; SimdSubopParams
    // Native SIMD FP fused 3-source (FMLA/FMLS). Accumulates
    // into dest: dest = dest ± src1*src2 per lane. Same shape as
    // SIMD_FP_ARITH but reads the OLD dest as the accumulator.
    //   imm  = opcode (0=fmla, 1=fmls)
    //   width = element size in bytes (4=float, 8=double)
    //   flags_op = Q (0=64-bit operand, 1=128-bit: process v_lo AND v_hi)
    SIMD_FP_FMA,
    // Native SIMD 2-register misc (CNT/NOT/RBIT/ABS/NEG).
    // Unary lane-wise ops on the FULL 128-bit source (v_lo + v_hi).
    //   imm  = opcode (0=CNT, 1=NOT, 2=RBIT, 3=ABS, 4=NEG)
    //   width = element size in bytes (1..8; CNT/NOT/RBIT only valid 1/2/4,
    //           ABS/NEG valid 1/2/4/8)
    //   flags_op = Q (0=64-bit operand: process v_lo only, ZERO v_hi;
    //                 1=128-bit: process v_lo AND v_hi)
    SIMD_2REG,
    // Native SIMD vector int<->FP converts (SCVTF/UCVTF/FCVTZS/FCVTZU,
    // Operates on the FULL 128-bit source.
    //   imm  = opcode (0=SCVTF s32->f32, 1=UCVTF u32->f32, 2=FCVTZS f32->s32,
    //                  3=FCVTZU f32->u32)
    //   width = element size in bytes (4 only; the 8-byte 2D/1D forms stay
    //           on the interpreter)
    //   flags_op = Q (0=64-bit operand: process v_lo only, ZERO v_hi;
    //                 1=128-bit: process v_lo AND v_hi)
    SIMD_CVTF,
    // Native SIMD integer ADDP (vector pairwise add, wrapping). Results
    // are Vn's pair sums followed by Vm's (the interpreter is the reference).
    //   width = element size in bytes (1/2/4; 8 only with Q=1)
    //   flags_op = Q (0=64-bit operands: results in v_lo, ZERO v_hi;
    //                 1=128-bit: Vn pairs in v_lo, Vm pairs in v_hi)
    SIMD_ADDP,
    // Native SIMD narrowing (XTN/SQXTN/SQXTUN/UQXTN). Reads the
    // FULL 128-bit source (both 64-bit halves) and narrows each element to
    // half width. Dest element size = width/2.
    //   imm  = opcode (0=XTN, 1=SQXTUN, 2=SQXTN, 3=UQXTN)
    //   width = SOURCE element size in bytes (2, 4, 8)
    //   flags_op = Q (0=low 64 bits written, v_hi=0; 1=HIGH 64 bits written,
    //                 v_lo preserved — the *2 forms)
    SIMD_XTN,
    // Native SIMD TBL/TBX (vector table lookup). Two forms:
    // one or two source table regs (TBL1/TBX1 vs TBL2/TBX2). Vn (rn) is the
    // TABLE, Vm (rm) is the INDEX vector (Dispatch.cpp case 0x0E000000).
    //   Vd[i] = table[index[i]]; out-of-range -> 0 (TBL) / keep old (TBX).
    //   src1 = table vreg (rn, first of nregs); src2 = index vreg (rm).
    //   flags_op = (is_tbx << 1) | Q; imm = number of table regs
    //          (1 = TBL1/TBX1, 2 = TBL2/TBX2)
    SIMD_TBL,
    // Native SIMD INS (element, vector -> element). Copies one
    // element of src1 into dest at a byte offset: the interp's
    // read-modify-write on v_lo/v_hi. GPR-mediated (NOT vec-cache pinned).
    //   src1 = source vector (Vn), src2 = read-modify-write dest (= dest)
    //   width = element size in bytes (1, 2, 4, 8)
    //   imm   = destination element byte offset (didx * esize)
    //   aux   = source element index (sidx)
    //   flags_op = Q (1=128-bit destination, 0=64-bit)
    // Typed form: SimdInsParams + make_ins/ins_params (like SIMD_TBL).
    SIMD_INS,
    // Native SIMD permute (ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2).
    // Element-wise permute of two source vectors into dest (the interp's
    // permute-pairs block in Dispatch.cpp is the semantic reference).
    //   src1 = source A (rn), src2 = source B (rm)
    //   width = element size in bytes (1, 2, 4, 8)
    //   imm  = opc6 (bits[15:10] of the encoding): 0x06=UZP1, 0x0A=TRN1,
    //          0x0E=ZIP1, 0x16=UZP2, 0x1A=TRN2, 0x1E=ZIP2
    //   flags_op = Q (0=64-bit operands: process v_lo only, ZERO v_hi;
    //                 1=128-bit: process v_lo AND v_hi)
    SIMD_PERMUTE,
    // Native SIMD pairwise max/min (SMAXP/SMINP/UMAXP/UMINP).
    // Element-wise min/max of adjacent pairs within each source (the
    // interp's pairwise block in Dispatch.cpp is the semantic reference).
    // Q=1: Vd = pairwise(Vn) ++ pairwise(Vm) (first half then second half);
    // Q=0: Vd low 8 bytes = {pairwise(Vn), pairwise(Vm)} (both sources
    // contribute; Vm half is NOT zeroed — real-ARM semantics).
    //   src1 = source A (rn), src2 = source B (rm)
    //   width = element size in bytes (1, 2, 4 — size==3 has no valid
    //           encoding, gas rejects .1d/.2d)
    //   imm  = subop (0=SMAXP, 1=SMINP, 2=UMAXP, 3=UMINP)
    //   flags_op = Q (0=64-bit operands, 1=128-bit)
    SIMD_PAIRMIN,
    // SIMD widening abs-diff / abs-diff-accumulate (SABDL/UABDL/SABAL/
    // UABAL). src1=rn, src2=rm; width = SOURCE esize (1/2/4);
    // imm = subop (0=SABDL, 1=UABDL, 2=SABAL, 3=UABAL); flags_op = Q
    // (Q selects which SOURCE half; dest is always full 128-bit).
    SIMD_ABDL,
    // Same-width absolute difference (SABD/UABD). src1=rn, src2=rm;
    // width = esize; imm = subop (0=S signed, 1=U unsigned); flags_op = Q.
    SIMD_ABD,
    // Widening add/sub with narrow source (SADDW/UADDW/SSUBW/USUBW).
    // width = SOURCE esize (2/4); imm = subop (0=SADDW, 1=UADDW,
    // 2=SSUBW, 3=USUBW); flags_op = Q (source-half select).
    SIMD_ADDW,
    // Add/sub and narrow high (ADDHN/RADDHN/SUBHN/RSUBHN).
    // width = INPUT esize (2/4/8); imm = subop (0=ADDHN, 1=RADDHN,
    // 2=SUBHN, 3=RSUBHN); flags_op = Q (dest-half select: Q=1 writes
    // v_hi and preserves v_lo — the "2" variants).
    SIMD_ADDHN,
    // Saturating narrowing shift-by-immediate (SQSHRN/UQSHRN/SQRSHRN/
    // URQSHRN/SQSHRUN/SQRSHRUN). width = SOURCE esize; imm = subop |
    // (shift << 8) where shift = esize_src*16 − (immh:immb), 1..esize*8;
    // flags_op = Q (dest-half select).
    SIMD_SHRN_SAT,
    // Integer by-element multiply family (vector x indexed element):
    // MUL/MLA/MLS/SMULL/UMULL/SMLAL/UMLAL/SMLSL/UMLSL/SQDMULH/SQRDMULH/
    // SQDMULL. src1=rn, src2=rm; width = SOURCE esize (1/2/4);
    // imm = subop | (lane_index << 8); flags_op = Q.
    SIMD_MUL_ELEM,
    // Native FP↔int conversions
    FP_F2I,        // regs[dest] = (int/uint)(v[src1].lo)
                   // imm = 0 (signed), 1 (unsigned); width = ftype
                   // flags_op = sf (JIT ignores this; the translator emits
                   //                an explicit ZEXT after FP_F2I when sf=0)
    FP_I2F,        // v[dest].lo = (float/double)(regs[src1]); v_hi=0
                   // imm = 0 (signed), 1 (unsigned); width = ftype
                   // flags_op = sf (0=32-bit GPR source, 1=64-bit GPR source)
    // Native FP↔int fixed-point conversions (FCVTZS/FCVTZU/SCVTF/UCVTF with
    // a 6-bit scale field). These are the fixed-point variants — the integer
    // variants use FP_F2I/FP_I2F above. The fixed-point form scales the FP
    // value by 2^fbits before/after conversion (fbits = 64 - scale, where
    // scale comes from bits[15:10] of the ARM encoding).
    //
    // These used to route to CALL_INTERP (~20% overhead on workloads
    // that use them, like MD5 K-table init and audio DSP). Native IR ops
    // avoid the interpreter round-trip.
    FP_F2I_FIXED,  // regs[dest] = sat_trunc(v[src1].lo * 2^fbits, signedness/range)
                   // imm = 0 (signed), 1 (unsigned); width = ftype
                   // flags_op = sf (0=32-bit dest, 1=64-bit dest)
                   // immr = fbits (1..64)
    FP_I2F_FIXED,  // v[dest].lo = (float/double)(regs[src1]) / 2^fbits; v_hi=0
                   // imm = 0 (signed), 1 (unsigned); width = ftype
                   // flags_op = sf (0=32-bit GPR source, 1=64-bit GPR source)
                   // immr = fbits (1..64)
    FP_CMP,        // compare v[src1].lo vs v[src2].lo, set pstate
                   // imm bit 0 = 1 for FCMP Dn,#0.0 form, 0 for register form;
                   // width = ftype
    FP_MOVI,       // v[dest].lo = imm (decoded FP immediate); v_hi=0
                   // width = ftype (0=S, 1=D)
    // Native division (x86 div/idiv)
    UDIV,          // dest = src1 / src2 (unsigned, 64-bit)
    SDIV,          // dest = src1 / src2 (signed, 64-bit)
    // Native multiply high (128-bit result, high 64 bits)
    SMULH,         // dest = bits[127:64] of (int128)src1 * (int128)src2
    UMULH,         // dest = bits[127:64] of (uint128)src1 * (uint128)src2
    // Native FP conversions (float <-> double, via x86 cvtss2sd/cvtsd2ss)
    FCVT_S2D,      // v[dest].lo = (double)(float)v[src1].lo
    FCVT_D2S,      // v[dest].lo = (float)(double)v[src1].lo
    // Native FP round to integer (via x86 roundss/roundsd)
    FRINT,         // v[dest].lo = round(v[src1].lo); imm = rounding mode
                   // 0=N(nearest), 1=P(+inf), 2=M(-inf), 3=Z(0), 4=I(current), 5=X(exact)
    // Native FP fused multiply-add (via x86 vfmadd or decomposition)
    // FMADD:  v[dest].lo =  v[src2].lo * v[src1].lo + v[acc].lo; width=ftype
    // FMSUB:  v[dest].lo =  v[acc].lo - v[src2].lo * v[src1].lo; width=ftype
    // FNMADD: v[dest].lo = -(v[src2].lo * v[src1].lo + v[acc].lo); width=ftype
    // FNMSUB: v[dest].lo =  v[src2].lo * v[src1].lo - v[acc].lo; width=ftype
    //
    // On x86 with FMA3 (Haswell+, 2013+): emit vfmadd231ss/sd (FMADD),
    // vfmsub231ss/sd (FMSUB), vfnmadd231ss/sd (FNMADD), vfnmsub231ss/sd
    // (FNMSUB) — single-rounded, IEEE 754-correct fused mul-add.
    //
    // Without FMA3: decompose into mulsd+addsd (double-rounded, NOT
    // IEEE 754-correct for edge cases — a known limitation).
    // The decomposition path produces the same numerical result as the
    // interpreter (which also decomposes), so JIT/interpreter agree.
    FMADD,         // v[dest].lo = v[src2].lo * v[src1].lo + v[acc].lo; width=ftype
    FMSUB,         // v[dest].lo = -v[src2].lo * v[src1].lo + v[acc].lo; width=ftype
    FNMADD,        // v[dest].lo = -v[src2].lo * v[src1].lo + v[acc].lo; width=ftype (negated product)
    FNMSUB,        // v[dest].lo = -v[src2].lo * v[src1].lo - v[acc].lo; width=ftype
    // System register access (TPIDR_EL0, NZCV, FPCR, FPSR)
    MRS,           // dest = system_reg[imm]  (imm = reg index)
    MSR,           // system_reg[imm] = src1, or CFINV/AXFLAG/XAFLAG on NZCV (src1 unused)
    // Native LSE atomics (via x86 lock-prefixed instructions)
    // ATOMIC: atomic operation on mem[src1].
    //   src1 = base address vreg
    //   src2 = operand vreg (rs for non-CAS; desired=rt for CAS)
    //   dest = destination vreg (old value, 0 if store-only)
    //   width = 1/2/4/8
    //   cond = atom_op (0=LDADD,1=LDCLR,2=LDEOR,3=LDSET,4=SMAX,5=SMIN,
    //                    6=UMAX,7=UMIN,8=SWP,0xC-0xF=CAS)
    //   flags_op = is_load (1=return old value, 0=store-only)
    //   imm = ARM reg index for slow-path result reload (rt for non-CAS,
    //         rs for CAS — also the expected-value source for CAS)
    ATOMIC,
    // Fast LL/SC via C helpers (bypass interpreter decode overhead)
    LDXR_FAST,     // dest = jit_ldxr(emu, cpu, src1, width); marks reservation
                   // width = 1/2/4/8; also loads to ARM reg dest
    STXR_FAST,     // dest = jit_stxr(emu, cpu, src1, src2, width); 0=ok, 1=fail
                   // src1=addr, src2=value, dest=ARM reg for status (rs)
    STLR_FAST,     // jit_stlr(emu, cpu, src1, src2, width); store-release
                   // src1=addr, src2=value
    // Native ARMv8 Crypto Extensions (AES-NI / PCLMULQDQ).
    // These operate on the full 128-bit V register (v_lo + v_hi).
    // dest = result vreg; src1 = state vreg; src2 = key vreg (AES) or
    // second operand (PMULL).
    // imm = sub-opcode:
    //   0 = AESE  (AddRoundKey + SubBytes + ShiftRows)
    //   1 = AESD  (AddRoundKey + InvSubBytes + InvShiftRows)
    //   2 = AESMC (MixColumns)
    //   3 = AESIMC (InvMixColumns)
    //   4 = PMULL  (low 64-bit poly mul → 128-bit)
    //   5 = PMULL2 (high 64-bit poly mul → 128-bit)
    //   6/7 = PMULL/PMULL2 (eight low/high byte products → eight halfwords)
    // On hosts with AES-NI/PCLMULQDQ, the JIT emits native aesenc/aesdec
    // /aesimc/aesmc / pclmulqdq. On hosts without, it falls back to
    // CALL_INTERP (which calls the interpreter's software table-driven
    // implementation in Crypto.hpp).
    AES_CRYPTO,
    FP_CSEL,  // fcsel Sd/Dd,Sn,Sm,cond → v[d].lo = cond ? v[n].lo : v[m].lo; v[d].hi=0
    GUEST_PC_IMM, // relocatable guest address; never a foldable scalar constant
};
// Condition codes (same encoding as ARM64 cond field).
// 0=EQ, 1=NE, 2=CS, 3=CC, 4=MI, 5=PL, 6=VS, 7=VC,
// 8=HI, 9=LS, 10=GE, 11=LT, 12=GT, 13=LE, 14=AL, 15=NV
static inline const char* cond_name(uint8_t c) {
    static const char* names[16] = {
        "EQ","NE","CS","CC","MI","PL","VS","VC",
        "HI","LS","GE","LT","GT","LE","AL","NV"
    };
    return names[c & 15];
}
// A direct branch normally ends the block. Carry may keep going
// through a call or a return with a proven target.
enum class FollowedEdge : uint16_t { None, Call, Return };

// A single IR instruction.
struct IRInst {
    // ── Public dataflow fields ────────────────────────────────────
    // Everyone may read/write these: they carry vreg plumbing, never
    // per-op parameter contracts.
    IROp    op;
    uint16_t dest;   // destination vreg (0 if no dest)  [was uint8_t]
    uint16_t src1;   // source vreg 1                     [was uint8_t]
    uint16_t src2;   // source vreg 2                     [was uint8_t]
    uint16_t aux;    // auxiliary operand: SIMD element or lane number (FMA lane + 1); never a vreg
    uint64_t arm_pc; // PC of the original ARM instruction (for CALL_INTERP, BRCOND, SVC)
 private:
    // ── Private parameter fields ──────────────────────────────────
    // Per-op contracts (see each factory). NOBODY outside this struct
    // and the three friends below may touch these: translators pack via
    // factories, codegen unpacks via readers. This is what makes a
    // pack/unpack mismatch a compile error instead of a miscompile.
    uint8_t width;   // (see factories — meaning varies per op)
    uint8_t cond;    // (see factories — meaning varies per op)
    uint8_t flags_op;// (see factories — meaning varies per op)
    uint64_t imm;    // (see factories — meaning varies per op)
    // Optional metadata used by the optimizer. Defaults to zero.
    uint8_t immr = 0;   // for BFM/UBFM/SBFM: rotate amount
    uint8_t imms = 0;   // for BFM/UBFM/SBFM: field width selector
    uint8_t sf   = 0;   // 1 if 64-bit, 0 if 32-bit (for masking)
    // Generic passes with legitimate raw access: the validator (checks
    // packing), the disassembler (prints raw), the optimizer (folds and
    // rewrites generically). Everything else goes through factories.
    friend bool validate_ir_block(const IRBlock& block, FILE* out);
    friend void dump_ir(const IRBlock& block, FILE* out);
    friend void optimize_ir(IRBlock& block);
 public:

    // ── Typed per-op factories/readers ──────────────────────────────
    // The raw parameter fields above carry a different contract per op
    // (see each IROp comment). Factories pack a typed param struct into
    // those fields; readers unpack. Both are total functions (no traps)
    // so codegen can use readers on its hot path; range checking lives
    // in validate_ir_block(). Ops migrate one by one — unmigrated ops
    // keep using the raw fields directly.
    static IRInst make_tbl(uint16_t dest, uint16_t table, uint16_t index,
                           const struct SimdTblParams& p, uint64_t arm_pc);
    struct SimdTblParams tbl_params() const;
    static IRInst make_ins(uint16_t dest, uint16_t src_vec, uint16_t rmw_dest,
                           const struct SimdInsParams& p, uint64_t arm_pc);
    struct SimdInsParams ins_params() const;
    static IRInst make_2reg(uint16_t dest, uint16_t src,
                            const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams p2reg_params() const;
    static IRInst make_cvtf(uint16_t dest, uint16_t src,
                            const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams cvtf_params() const;
    static IRInst make_xtn(uint16_t dest, uint16_t src,
                           const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams xtn_params() const;
    static IRInst make_permute(uint16_t dest, uint16_t src1, uint16_t src2,
                               const struct SimdBinopParams& p,
                               uint64_t arm_pc);
    struct SimdBinopParams permute_params() const;
    static IRInst make_pairmin(uint16_t dest, uint16_t src1, uint16_t src2,
                               const struct SimdBinopParams& p,
                               uint64_t arm_pc);
    struct SimdBinopParams pairmin_params() const;
    static IRInst make_addp(uint16_t dest, uint16_t src1, uint16_t src2,
                            const struct SimdAddpParams& p, uint64_t arm_pc);
    struct SimdAddpParams addp_params() const;
    static IRInst make_arith(uint16_t dest, uint16_t src1, uint16_t src2,
                             const struct SimdArithParams& p, uint64_t arm_pc);
    struct SimdArithParams arith_params() const;
    static IRInst make_native_structure(const NativeStructureParams&, uint64_t arm_pc);
    static IRInst make_struct_mem(uint16_t base, const NativeStructureParams&, uint64_t arm_pc);
    static IRInst make_struct_lane(uint16_t base, const NativeStructureParams&, uint64_t arm_pc);
    NativeStructureParams native_structure_params() const { return NativeStructureParams::unpack(imm); }
    static IRInst make_native_simd(uint32_t opcode, uint64_t arm_pc);
    uint32_t native_simd_opcode() const { return static_cast<uint32_t>(imm); }
    static IRInst make_logical(uint16_t dest, uint16_t src1, uint16_t src2,
                               const struct SimdLogicParams& p,
                               uint64_t arm_pc);
    struct SimdLogicParams logical_params() const;
    static IRInst make_shift(IROp op, uint16_t dest, uint16_t src,
                             const struct SimdShiftParams& p,
                             uint64_t arm_pc);
    struct SimdShiftParams shift_params() const;
    static IRInst make_umov(uint16_t dest, uint16_t src_vec,
                            const struct SimdMovParams& p, uint64_t arm_pc);
    struct SimdMovParams umov_params() const;
    static IRInst make_smov(uint16_t dest, uint16_t src_vec,
                            const struct SimdMovParams& p, uint64_t arm_pc);
    struct SimdMovParams smov_params() const;
    static IRInst make_orrimm(uint16_t dest, const struct SimdOrrImmParams& p,
                              uint64_t arm_pc);
    struct SimdOrrImmParams orrimm_params() const;
    static IRInst make_movi(uint16_t dest, const struct SimdMoviParams& p,
                            uint64_t arm_pc);
    struct SimdMoviParams movi_params() const;
    static IRInst make_scalar_dup(uint16_t dest, uint16_t src,
                                  const struct SimdScalarDupParams& p, uint64_t arm_pc);
    struct SimdScalarDupParams scalar_dup_params() const;
    static IRInst make_dup(uint16_t dest, uint16_t src,
                           const struct SimdDupParams& p, uint64_t arm_pc);
    struct SimdDupParams dup_params() const;
    static IRInst make_shrn_sat(uint16_t dest, uint16_t src,
                                const struct SimdShrnSatParams& p,
                                uint64_t arm_pc);
    struct SimdShrnSatParams shrn_sat_params() const;
    static IRInst make_mul_elem(uint16_t dest, uint16_t src1, uint16_t src2,
                                const struct SimdMulElemParams& p,
                                uint64_t arm_pc);
    struct SimdMulElemParams mul_elem_params() const;
    static IRInst make_bf(IROp op, uint16_t dest, uint16_t src,
                          const struct BfParams& p, uint64_t arm_pc);
    struct BfParams bf_params() const;
    static IRInst make_sext(uint16_t dest, uint16_t src, uint8_t bits,
                            uint64_t arm_pc);
    uint8_t sext_bits() const;
    static IRInst make_zext(uint16_t dest, uint16_t src, uint8_t bits,
                            uint64_t arm_pc);
    uint8_t zext_bits() const;
    static IRInst make_csel(uint16_t dest, uint16_t src1, uint16_t src2,
                            const struct CselParams& p, uint64_t arm_pc);
    struct CselParams csel_params() const;
    static IRInst make_ccmp(uint16_t src1, uint16_t src2,
                            const struct CcmpParams& p, uint64_t arm_pc);
    struct CcmpParams ccmp_params() const;
    static IRInst make_addsub(IROp op, uint16_t dest, uint16_t src1,
                              uint16_t src2, const struct AddSubParams& p,
                              uint64_t arm_pc);
    struct AddSubParams addsub_params() const;
    static IRInst make_tst(uint16_t src1, uint16_t src2,
                           const struct TstParams& p, uint64_t arm_pc);
    struct TstParams tst_params() const;
    static IRInst make_gpr_shift(IROp op, uint16_t dest, uint16_t src1,
                                 uint16_t src2, const struct GprShiftParams& p,
                                 uint64_t arm_pc);
    struct GprShiftParams gpr_shift_params() const;
    static IRInst make_clz(uint16_t dest, uint16_t src,
                           const struct ClzParams& p, uint64_t arm_pc);
    struct ClzParams clz_params() const;
    static IRInst make_rev64(uint16_t dest, uint16_t src,
                             const struct ClzParams& p, uint64_t arm_pc);
    struct ClzParams rev64_params() const;
    static IRInst make_aes(uint16_t dest, uint16_t src1, uint16_t src2,
                           const struct AesParams& p, uint64_t arm_pc);
    struct AesParams aes_params() const;
    static IRInst make_memory_barrier(const struct BarrierParams& p, uint64_t arm_pc);
    struct BarrierParams barrier_params() const;
    static IRInst make_crc32(uint16_t dest, uint16_t seed, uint16_t data,
                            const struct Crc32Params& p, uint64_t arm_pc);
    struct Crc32Params crc32_params() const;
    static IRInst make_load_mem(uint16_t dest, uint16_t base,
                                const struct MemParams& p, uint64_t arm_pc);
    struct MemParams load_mem_params() const;
    static IRInst make_store_mem(uint16_t base, uint16_t value,
                                 const struct MemParams& p, uint64_t arm_pc);
    struct MemParams store_mem_params() const;
    static IRInst make_atomic(uint16_t dest, uint16_t base, uint16_t operand,
                              const struct AtomicParams& p, uint64_t arm_pc);
    struct AtomicParams atomic_params() const;
    static IRInst make_ldst(uint16_t dest, uint16_t lo, uint16_t hi_or_zero,
                            const struct LdStParams& p, uint64_t arm_pc);
    bool ldst_is_load() const;
    static IRInst make_ld16(uint16_t dest, uint16_t base,
                            const struct Ld16Params& p, uint64_t arm_pc);
    struct Ld16Params ld16_params() const;
    static IRInst make_st16(uint16_t base, uint16_t src,
                            const struct St16Params& p, uint64_t arm_pc);
    struct St16Params st16_params() const;
    static IRInst make_div(IROp op, uint16_t dest, uint16_t src1,
                           uint16_t src2, const struct DivParams& p,
                           uint64_t arm_pc);
    uint8_t div_bits() const;
    static IRInst make_brcond(const struct BrCondParams& p, uint64_t arm_pc);
    struct BrCondParams brcond_params() const;
    static IRInst make_brcond_zero(uint16_t src,
                                   const struct BrCondZeroParams& p,
                                   uint64_t arm_pc);
    struct BrCondZeroParams brcond_zero_params() const;
    static IRInst make_brcond_bit(uint16_t src,
                                  const struct BrCondBitParams& p,
                                  uint64_t arm_pc);
    struct BrCondBitParams brcond_bit_params() const;
    static IRInst make_brcond_fallthru(uint64_t target, uint64_t arm_pc, FollowedEdge edge = FollowedEdge::None);
    struct BrCondFallthruParams fallthru_params() const;
    static IRInst make_brcond_skip(uint8_t cond, uint64_t arm_pc);
    struct BrCondSkipParams brcond_skip_params() const;
    static IRInst make_bl_call(uint64_t target, uint64_t arm_pc);
    struct BlParams bl_params() const;
    static IRInst make_load_reg(uint16_t dest, uint16_t src, bool is_fp,
                                uint64_t arm_pc = 0);
    bool is_fp_load() const;
    static IRInst make_store_reg(uint16_t dest, uint16_t src, bool is_fp,
                                 uint64_t arm_pc = 0);
    bool is_fp_store() const;
    static IRInst make_imm(uint16_t dest, uint64_t value,
                           uint64_t arm_pc = 0);
    uint64_t imm_value() const;
    static IRInst make_llsc(IROp op, uint16_t dest, uint16_t address,
                            uint16_t value, uint8_t width, bool exclusive,
                            uint64_t arm_pc);
    bool llsc_exclusive() const { return flags_op != 0; }
    uint8_t llsc_width() const;
    uint8_t csin_rd() const;
    uint8_t swar_rd() const;
    static IRInst make(IROp op, uint16_t dest = 0, uint16_t src1 = 0,
                       uint16_t src2 = 0, uint16_t aux = 0,
                       uint64_t arm_pc = 0);
    static IRInst make_mrs(uint16_t dest, SystemOp reg, uint64_t arm_pc);
    SystemOp mrs_reg() const;
    static IRInst make_msr(uint16_t src, SystemOp reg, uint64_t arm_pc);
    SystemOp msr_reg() const;
    uint64_t branch_target() const;
    void set_skip_count(uint64_t n);
    static IRInst make_fp_binop(uint16_t dest, uint16_t src1, uint16_t src2,
                                const struct FpBinopParams& p,
                                uint64_t arm_pc);
    struct FpBinopParams fp_binop_params() const;
    static IRInst make_fp_unop(uint16_t dest, uint16_t src,
                               const struct FpUnopParams& p, uint64_t arm_pc);
    struct FpUnopParams fp_unop_params() const;
    static IRInst make_fp_mov(uint16_t dest, uint16_t src,
                              const struct FpMovParams& p, uint64_t arm_pc);
    struct FpMovParams fp_mov_params() const;
    static IRInst make_fp_cmp(uint16_t dest, uint16_t src1, uint16_t src2,
                              const struct FpCmpParams& p, uint64_t arm_pc);
    struct FpCmpParams fp_cmp_params() const;
    static IRInst make_fp_movi(uint16_t dest, const struct FpMoviParams& p,
                               uint64_t arm_pc);
    struct FpMoviParams fp_movi_params() const;
    static IRInst make_fp_csel(uint16_t dest, uint16_t src1, uint16_t src2,
                               const struct FpCselParams& p, uint64_t arm_pc);
    struct FpCselParams fp_csel_params() const;
    static IRInst make_fp_f2i(uint16_t dest, uint16_t src,
                              const struct FpF2IParams& p, uint64_t arm_pc);
    struct FpF2IParams fp_f2i_params() const;
    static IRInst make_fp_i2f(uint16_t dest, uint16_t src,
                              const struct FpI2FParams& p, uint64_t arm_pc);
    struct FpI2FParams fp_i2f_params() const;
    static IRInst make_fp_f2i_fixed(uint16_t dest, uint16_t src,
                                    const struct FpFixedParams& p,
                                    uint64_t arm_pc);
    struct FpFixedParams fp_f2i_fixed_params() const;
    static IRInst make_fp_i2f_fixed(uint16_t dest, uint16_t src,
                                    const struct FpFixedParams& p,
                                    uint64_t arm_pc);
    struct FpFixedParams fp_i2f_fixed_params() const;
    static IRInst make_fp_frint(uint16_t dest, uint16_t src,
                                const struct FpFrintParams& p,
                                uint64_t arm_pc);
    struct FpFrintParams fp_frint_params() const;
    static IRInst make_fp_fused(IROp op, uint16_t dest, uint16_t src1,
                              uint16_t src2, const struct FpFusedParams& p,
                              uint64_t arm_pc);
    struct FpFusedParams fp_fused_params() const;
    static IRInst make_cmp(uint16_t dest, uint16_t src1, uint16_t src2,
                           const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams cmp_params() const;
    static IRInst make_fp_arith(uint16_t dest, uint16_t src1, uint16_t src2,
                                const struct SimdFpArithParams& p,
                                uint64_t arm_pc);
    struct SimdFpArithParams fp_arith_params() const;
    static IRInst make_fp_unary(uint16_t dest, uint16_t src1,
                                const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams fp_unary_params() const;
    static IRInst make_fp_fma(uint16_t dest, uint16_t src1, uint16_t src2,
                              const struct SimdFpArithParams& p,
                              uint64_t arm_pc);
    struct SimdFpArithParams fp_fma_params() const;
    static IRInst make_sataddsub(uint16_t dest, uint16_t src1, uint16_t src2,
                                 const struct SimdSubopParams& p,
                                 uint64_t arm_pc);
    struct SimdSubopParams sataddsub_params() const;
    static IRInst make_abdl(uint16_t dest, uint16_t src1, uint16_t src2,
                            const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams abdl_params() const;
    static IRInst make_abd(uint16_t dest, uint16_t src1, uint16_t src2,
                           const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams abd_params() const;
    static IRInst make_addw(uint16_t dest, uint16_t src1, uint16_t src2,
                            const struct SimdSubopParams& p, uint64_t arm_pc);
    struct SimdSubopParams addw_params() const;
    static IRInst make_addhn(uint16_t dest, uint16_t src1, uint16_t src2,
                             const struct SimdSubopParams& p,
                             uint64_t arm_pc);
    struct SimdSubopParams addhn_params() const;
};
} // namespace arm64emu
// Typed parameter structs and the inline factories/readers that pack them
// into IRInst fields: the IR parameter contract.
#include "FrostJIT/IR/Parameters.hpp"
#include "FrostJIT/IR/Factories.hpp"
namespace arm64emu {
// An IR block: a list of IR instructions translated from a basic block
// of ARM64 code.
struct IRBlock {
    uint64_t start_pc = 0;
    int count = 0;  // number of ARM64 instructions translated (for fall-through PC)
    std::vector<IRInst> insts;
    bool ends_with_branch = false;
    // Optimization stats (filled by optimize_ir)
    int dce_removed = 0;
    int fold_subst  = 0;
    bool fwd_enabled = false;  // load-forwarding ran (BIFROST_BLOCK_TRACE reports it)
    bool keep_guest_pc = false;  // disk recording preserves PC provenance
    IRBlock() = default;
};
// Translate a single ARM64 instruction into IR ops.
// Appends 1+ IRInst to `block->insts`. Returns true if the instruction
// ends the block (branch/ret/svc).
bool translate_to_ir(IRBlock& block, const DecodedInst& d, uint64_t cur_pc);
// Emits the four instructions at pc as one ATOMIC (kAtomExclusiveOr) when they are an LDXR/ORR/STXR/CBNZ loop.
bool translate_exclusive_or(IRBlock& block, const uint32_t (&w)[4], uint64_t pc);
// Reset the per-block vreg allocator. Call at the start of each block.
void ir_reset_vreg_alloc();
// Optimize an IR block in place. Performs:
//   - Constant folding (IMM + ALU → IMM)
//   - Copy propagation (MOV chains)
//   - Dead code elimination (unused stores/scratch ops)
//   - Peephole (load+op fusion, mask elimination when sf=1)
//   - Local register caching (LOAD_REG → reuse cached vreg if value is live)
void optimize_ir(IRBlock& block);
// Move a compare or test past the plain integer ops after it, to just before the access, branch or select that ends them. Those ops
// overwrite RFLAGS, so NZCV would be stored before them and read back. Only for a block without BRCOND_SKIP joins.
void sink_flag_setters(IRBlock& block);
// Validate an IR block's per-op parameter contracts (see the typed
// factories above). Only migrated ops are checked; unmigrated ops are
// skipped. Violations are reported to `out` (returns false if any found)
// but compilation continues — print-and-continue, matching the project's
// other debug diagnostics. Intended for BIFROST_IR_VALIDATE runs, not
// the hot path.
bool validate_ir_block(const IRBlock& block, FILE* out = stderr);
// Dump an IR block to stderr for debugging.
void dump_ir(const IRBlock& block, FILE* out = stderr);
} // namespace arm64emu
