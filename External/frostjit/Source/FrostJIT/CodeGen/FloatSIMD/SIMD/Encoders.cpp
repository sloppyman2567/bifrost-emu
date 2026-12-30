// SSE/VEX encoding helpers shared by the SIMD codegen families.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace arm64emu {
// Scratch vectors are assembled completely before a tentative FP result
// is committed. A NaN exit must see the original instruction's inputs.
void FrostJIT::load_fp_vector(int xmm, int v, bool q) {
    if (q) {
        load_v16(xmm, v);
        return;
    }
    emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E);  // movq: zeroes bits 127:64
    emit_modrm_disp(xmm, CPU_REG, vlo_off(v));
}
void FrostJIT::store_fp_vector(int v, bool q) {
    if (q) {
        store_v16(0, v);
    } else {
        emit_byte(0x66); emit_byte(0x0F); emit_byte(0xD6);
        emit_modrm_disp(0, CPU_REG, vlo_off(v));
        emit_push(RAX); emit_mov_imm32_zext(RAX, 0);
        emit_store(CPU_REG, vhi_off(v), RAX); emit_pop(RAX);
    }
}
// ── Local emit helpers for the memory-path SIMD ops ──
// Cache-compatible callers reserve XMM0-2 for scratch. Other callers may
// use all XMM registers. The encoding helpers handle REX.R/REX.B.
void FrostJIT::emit_xmm_rex(int dst, int src) {
    uint8_t rex = 0x40;
    if (dst >= 8) rex |= 0x04;   // REX.R
    if (src >= 8) rex |= 0x01;   // REX.B
    if (rex != 0x40) emit_byte(rex);
}
void FrostJIT::modrm3(int dst, int src) {
    emit_byte(0xC0 | ((dst & 7) << 3) | (src & 7));
}
// SSE2 two-operand integer op: 66 [REX] 0F op reg,reg
void FrostJIT::sse2_op(int op, int dst, int src) {
    emit_byte(0x66); emit_xmm_rex(dst, src); emit_byte(0x0F);
    emit_byte(static_cast<uint8_t>(op)); modrm3(dst, src);
}
// SSSE3/SSE4.1 two-operand integer op in the 0F 38 map.
void FrostJIT::sse2_38(int op, int dst, int src) {
    emit_byte(0x66); emit_xmm_rex(dst, src); emit_byte(0x0F); emit_byte(0x38);
    emit_byte(static_cast<uint8_t>(op)); modrm3(dst, src);
}
// Scalar SSE FP op (0F map, no 66): 0F [REX] op reg,reg [ib]
void FrostJIT::sse_fp(int op, int dst, int src) {
    emit_xmm_rex(dst, src); emit_byte(0x0F);
    emit_byte(static_cast<uint8_t>(op)); modrm3(dst, src);
}
// Truncating SSE FP→int (F3 prefix): F3 [REX] 0F op reg,reg
// (cvttps2dq/cvttpd2dq — 66 0F 5B cvtps2dq ROUNDS; F3 0F 5B truncates)
void FrostJIT::sse2_f3(int op, int dst, int src) {
    emit_byte(0xF3); emit_xmm_rex(dst, src); emit_byte(0x0F);
    emit_byte(static_cast<uint8_t>(op)); modrm3(dst, src);
}
// Word shuffles share opcode 0x70 with pshufd but need legacy
// prefixes: F2 0F 70 = pshuflw (low 64 bits), F3 0F 70 = pshufhw
// (high 64 bits). sse2_op emits 66 0F 70 = pshufd — using it for a
// word shuffle silently shuffles DWORDS instead (neverball IDCT
// miscompile: every .h MUL_ELEM lane picked the wrong coefficient).
void FrostJIT::sse_f2(int op, int dst, int src) {
    emit_byte(0xF2); emit_xmm_rex(dst, src); emit_byte(0x0F);
    emit_byte(static_cast<uint8_t>(op)); modrm3(dst, src);
}
// Imm-shift in the 0F 71/72/73 group: 66 [REX] 0F op /digit ib.
// kind: SHL=4, SHR=5, SAR=7 (see emit_shift_imm8).
void FrostJIT::sse2_imm(int op, int dst, int digit, uint8_t cnt) {
    emit_byte(0x66); emit_xmm_rex(0, dst); emit_byte(0x0F);
    emit_byte(static_cast<uint8_t>(op)); modrm3(digit, dst);
    emit_byte(cnt);
}
// movdqa dst, src (register form).
void FrostJIT::movdqa(int dst, int src) { sse2_op(0x6F, dst, src); }
// A whole Vn (16 contiguous bytes at vlo_off): movups xmm, [v] / movups [v], xmm.
void FrostJIT::load_v16(int xmm, int vreg) {
    emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x10);
    emit_modrm_disp(xmm & 7, CPU_REG, vlo_off(vreg));
}
void FrostJIT::store_v16(int xmm, int vreg) {
    emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x11);
    emit_modrm_disp(xmm & 7, CPU_REG, vlo_off(vreg));
}
// 64-bit loads/stores to the guest vreg memory space (movsd/movhpd).
void FrostJIT::load_lo(int xmm, int off) {
    emit_byte(0xF2); emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x10);
    emit_modrm_disp(xmm & 7, CPU_REG, off);
}
void FrostJIT::load_hi(int xmm, int off) {
    emit_byte(0x66); emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x16);
    emit_modrm_disp(xmm & 7, CPU_REG, off);
}
void FrostJIT::store_lo(int xmm, int off) {
    emit_byte(0xF2); emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x11);
    emit_modrm_disp(xmm & 7, CPU_REG, off);
}
void FrostJIT::store_hi(int xmm, int off) {
    emit_byte(0x66); emit_xmm_rex(xmm, 0); emit_byte(0x0F); emit_byte(0x17);
    emit_modrm_disp(xmm & 7, CPU_REG, off);
}
// Load a full 16-byte vector (v_lo + v_hi) into an XMM reg.
void FrostJIT::load_vec(int xmm, int vreg) {
    const int pinned = vec_xmm(vreg);
    if (pinned >= 0 && !fp_cache_active_) {
        movdqa(xmm, pinned);
        return;
    }
    load_v16(xmm, vreg);
}
// Store an XMM reg to a vector: all 16 bytes for Q=1, the low 8 bytes with v_hi zeroed for Q=0 (clobbers the XMM's upper half).
void FrostJIT::store_vec(int xmm, int vreg, bool q) {
    const int pinned = vec_xmm(vreg);
    if (pinned >= 0 && !fp_cache_active_) {
        if (q) movdqa(pinned, xmm);
        else emit_vex3(1, false, 0, 2, pinned, xmm, true, 0x7E);  // vmovq: zeroes bits 127:64
        vec_cache_mark_dirty(vreg);
        return;
    }
    if (!q) {
        // movq xmm, xmm zeroes bits 127:64, so the register is one 16-byte store. Two 8-byte stores (lo, then a zero hi)
        // cannot be forwarded to the 16-byte reload that usually follows. Callers do not use the XMM's upper half afterwards.
        emit_byte(0xF3); emit_xmm_rex(xmm, xmm); emit_byte(0x0F); emit_byte(0x7E);
        modrm3(xmm, xmm);
    }
    store_v16(xmm, vreg);
}
void FrostJIT::vec_op(LaneOp op, int dst, int a, int b) {
    if (has_fma3()) {
        emit_vex3(op.map, false, a, 1, dst, b, true, op.op);
        return;
    }
    const int to = dst == b && dst != a ? 7 : dst;  // no AVX, so no cache: XMM7 is free
    if (to != a) movdqa(to, a);
    if (op.map == 2) sse2_38(op.op, to, b);
    else sse2_op(op.op, to, b);
    if (to != dst) movdqa(dst, to);
}
void FrostJIT::vec_shift(uint8_t group, int digit, int dst, int src, int count) {
    if (has_fma3()) {
        emit_vex3(1, false, dst, 1, digit, src, true, group);  // the destination is in VEX.vvvv
        emit_byte(static_cast<uint8_t>(count));
        return;
    }
    if (dst != src) movdqa(dst, src);
    sse2_imm(group, dst, digit, static_cast<uint8_t>(count));
}
void FrostJIT::vec_shuffle(int dst, int src, uint8_t order) {
    sse2_op(0x70, dst, src);
    emit_byte(order);
}
int FrostJIT::vec_source(int scratch, int vreg) {
    const int pinned = vec_xmm(vreg);
    if (pinned >= 0 && !fp_cache_active_) return pinned;
    load_v16(scratch, vreg);
    return scratch;
}
int FrostJIT::vec_target(int scratch, int vreg) const {
    const int pinned = vec_xmm(vreg);
    return pinned >= 0 && !fp_cache_active_ ? pinned : scratch;
}
void FrostJIT::vec_commit(int xmm, int vreg, bool q) {
    if (vec_xmm(vreg) != xmm) {
        store_vec(xmm, vreg, q);
        return;
    }
    if (!q) emit_vec_zero_upper(xmm);
    vec_cache_mark_dirty(vreg);
}
void FrostJIT::vec_commit_narrow(int xmm, int vreg, bool q) {
    if (!q) {
        vec_commit(xmm, vreg, false);
        return;
    }
    const int d = vec_source(xmm == 1 ? 0 : 1, vreg);
    sse2_op(0x6C, d, xmm);  // punpcklqdq: Vd keeps its low half
    vec_commit(d, vreg, true);
}
// Broadcast a 64-bit constant into both halves of an XMM register:
// movabs RAX, c; vmovq xmm, rax; punpcklqdq xmm, xmm
void FrostJIT::emit_mask(int xmm, uint64_t c) {
    flush_invalidate_host_regs(1u << RAX);
    clobber_host_reg(RAX);
    emit_mov_imm64(RAX, c);
    emit_vmovq_gpr_to_xmm(xmm, RAX);
    sse2_op(0x6C, xmm, xmm);  // punpcklqdq
}
// Load an arbitrary 16-byte constant (two 64-bit halves) into an XMM register.
void FrostJIT::emit_mask16(int xmm, const uint8_t m[16]) {
    uint64_t lo = 0, hi = 0;
    memcpy(&lo, m, 8);
    memcpy(&hi, m + 8, 8);
    flush_invalidate_host_regs(1u << RAX);
    clobber_host_reg(RAX);
    emit_mov_imm64(RAX, lo);
    emit_vmovq_gpr_to_xmm(xmm, RAX);
    emit_mov_imm64(RAX, hi);
    if (has_sse41()) {
        emit_byte(0x66); emit_byte(rex(true, xmm >= 8, false, false));  // pinsrq xmm, rax, 1
        emit_byte(0x0F); emit_byte(0x3A); emit_byte(0x22); emit_byte(modrm(3, xmm & 7, RAX)); emit_byte(1);
    } else {
        emit_vmovq_gpr_to_xmm(5, RAX);  // nothing is cached without SSE4.1
        sse2_op(0x6C, xmm, 5);          // punpcklqdq
    }
}
// Saturating integer ops: set FPSR.QC unless every active byte of xa equals
// xb (the result had the caller's non-saturated value). Q=0 tests the low
// 8 bytes. Clobbers xa, xb and host flags (callers have committed lazy NZCV);
// live GPRs are preserved.
void FrostJIT::emit_simd_qc_unless_equal(int xa, int xb, bool q) {
    sse2_op(0x74, xa, xb);                      // pcmpeqb xa, xb
    size_t skip;
    if (has_sse41()) {
        sse2_op(0x74, xb, xb);                  // pcmpeqb xb, xb: all ones
        if (!q) {                               // movq xb, xb: low half only
            emit_byte(0xF3); emit_xmm_rex(xb, xb); emit_byte(0x0F); emit_byte(0x7E);
            modrm3(xb, xb);
        }
        sse2_38(0x17, xa, xb);                  // ptest xa, xb: CF = all equal
        skip = emit_jcc_rel8_placeholder(0x2);  // JC
    } else {
        emit_push(RAX);
        sse2_op(0xD7, RAX, xa);                 // pmovmskb eax, xa
        if (q) { emit_byte(0x3D); emit_u32(0xFFFF); }  // cmp eax, 0xFFFF
        else { emit_byte(0x3C); emit_byte(0xFF); }     // cmp al, 0xFF
        emit_pop(RAX);                          // POP leaves the flags intact
        skip = emit_jcc_rel8_placeholder(0x4);  // JE
    }
    emit_byte(0x81); emit_modrm_disp(1, CPU_REG, FPSR_OFF);  // or dword [cpu+FPSR], QC
    emit_u32(1u << 27);
    patch_jcc_rel8(skip, static_cast<int8_t>(code_buf_used_ - (skip + 2)));
}
// The same for an emitter that already has a mask of the saturated lanes: set
// FPSR.QC unless xmm (the whole ymm when asked) is all zero. Needs SSE4.1, or
// AVX for a ymm; clobbers host flags only.
void FrostJIT::emit_simd_qc_if_nonzero(int xmm, bool ymm) {
    if (ymm) emit_vex3(2, false, 0, 1, xmm, xmm, true, 0x17, true);  // vptest
    else sse2_38(0x17, xmm, xmm);               // ptest: ZF = all zero
    const size_t skip = emit_jcc_rel8_placeholder(0x4);  // JZ
    emit_byte(0x81); emit_modrm_disp(1, CPU_REG, FPSR_OFF);  // or dword [cpu+FPSR], QC
    emit_u32(1u << 27);
    patch_jcc_rel8(skip, static_cast<int8_t>(code_buf_used_ - (skip + 2)));
}
}  // namespace arm64emu
