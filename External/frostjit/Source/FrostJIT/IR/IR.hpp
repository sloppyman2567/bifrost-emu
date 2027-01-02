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
// Every op has a row in Ops.def: what its fields hold, what it does to NZCV
// and what the passes may assume about it (OpInfo.hpp).
//
// Virtual registers (vregs) are indices into a per-block value table.
//   vreg 0..30  → ARM64 X0..X30   (live across the block)
//   vreg 31     → SP               (live across the block)
//   vreg 32     → XZR              (always 0; writes are discarded)
//   vreg 33..   → scratch temporaries (local to one ARM64 instruction)
// A field can hold a guest register's number instead of a vreg; ask
// dest_operand(), src1_operand() or src2_operand() which it is.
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
#include "FrostJIT/IR/OpInfo.hpp"
#include "Interpreter/Decoder/Decoder.hpp"
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <vector>
#include <utility>
namespace arm64emu {
// Forward declaration for IRInst's friend passes (defined below).
struct IRBlock;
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
// ReturnOut: a RET to the caller of the block, not of a call the block followed.
enum class FollowedEdge : uint16_t { None, Call, Return, Jump, ReturnOut };

// A single IR instruction.
struct IRInst {
    // ── Public dataflow fields ────────────────────────────────────
    // Everyone may read/write these: they carry vreg plumbing, never
    // per-op parameter contracts.
    IROp    op;
    uint16_t dest;   // what the op writes; its kind is dest_operand()
    uint16_t src1;   // what the op reads; src1_operand()
    uint16_t src2;   // what the op reads; src2_operand()
    uint16_t aux;    // SIMD element or lane number (FMA lane + 1), FollowedEdge, or 1 on a mid-block exit; never a vreg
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
    uint8_t immr = 0;   // for UBFM/SBFM: rotate amount
    uint8_t imms = 0;   // for UBFM/SBFM: field width selector
    uint8_t sf   = 0;   // 1 if 64-bit, 0 if 32-bit (for masking)
    // Generic passes with legitimate raw access: the validator (checks
    // packing), the disassembler (prints raw), the optimizer (folds and
    // rewrites generically). Everything else goes through factories.
    friend bool validate_ir_block(const IRBlock& block, FILE* out);
    friend void dump_ir(const IRBlock& block, FILE* out);
    friend void optimize_ir(IRBlock& block);
 public:
    // ── What the fields hold ────────────────────────────────────────
    // The op's row in Ops.def, with Varies and MaybeValue settled from the
    // parameters: these return None, Value, Gpr, Vec or Packed.
    Operand dest_operand() const;
    Operand src1_operand() const;
    Operand src2_operand() const;
    bool writes_value() const { return dest_operand() == Operand::Value; }
    // Writes guest register `dest` itself, with no STORE_REG after it.
    bool writes_gpr_directly() const { return dest <= 30 && writes_value(); }
    bool reads_nzcv() const;
    bool writes_nzcv() const;

    // ── Typed per-op factories/readers ──────────────────────────────
    // The raw parameter fields above carry a different contract per op
    // (see each IROp comment). Factories pack a typed param struct into
    // those fields; readers unpack. Both are total functions (no traps)
    // so codegen can use readers on its hot path; range checking lives
    // in validate_ir_block(). Ops without parameters are built with make().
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
    static IRInst make_br_expect(uint16_t src, uint64_t target, uint64_t arm_pc, FollowedEdge edge);
    struct BrExpectParams br_expect_params() const;
    static IRInst make_brcond_skip(uint8_t cond, uint64_t arm_pc);
    struct BrCondSkipParams brcond_skip_params() const;
    static IRInst make_bl_call(uint64_t target, uint64_t arm_pc);
    struct BlParams bl_params() const;
    static IRInst make_load_reg(uint16_t dest, uint16_t src,
                                uint64_t arm_pc = 0);
    static IRInst make_store_reg(uint16_t dest, uint16_t src,
                                 uint64_t arm_pc = 0);
    static IRInst make_imm(uint16_t dest, uint64_t value,
                           uint64_t arm_pc = 0);
    uint64_t imm_value() const;
    static IRInst make_llsc(IROp op, uint16_t dest, uint16_t address,
                            uint16_t value, uint8_t width, bool exclusive,
                            uint64_t arm_pc);
    bool llsc_exclusive() const { return flags_op != 0; }
    uint8_t llsc_width() const;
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
    uint64_t return_pc = 0;    // of the BL or BLR that ends the block (0: another end, or a call the block follows)
    bool ends_in_ret = false;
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
// Emits the instructions at pc as one ATOMIC (kAtomExclusive*) when they are an LDXR/STXR/CBNZ loop that sets bits, adds, subtracts
// or swaps. Returns how many it took, 0 for any other code.
unsigned translate_exclusive_loop(IRBlock& block, const uint32_t (&w)[4], uint64_t pc);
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
// Validate an IR block: that dest, src1 and src2 hold what the op's row in
// Ops.def says, and the per-op parameter contracts (see the typed factories
// above). Violations are reported to `out` (returns false if any found)
// but compilation continues — print-and-continue, matching the project's
// other debug diagnostics. Intended for BIFROST_IR_VALIDATE runs, not
// the hot path.
bool validate_ir_block(const IRBlock& block, FILE* out = stderr);
// Dump an IR block to stderr for debugging.
void dump_ir(const IRBlock& block, FILE* out = stderr);
} // namespace arm64emu
