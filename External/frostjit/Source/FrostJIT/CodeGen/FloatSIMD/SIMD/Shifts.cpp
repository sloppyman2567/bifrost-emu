// SIMD shift-by-immediate family (SHL/USHR/SSHR/USRA/SSRA/URSRA/SRSRA/SLI/SRI) and AES.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/SIMD/LaneOps.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace arm64emu {
// What AES_CRYPTO compiles inline with cached operands. The byte products of PMULL .8h (6, 7) are inline too, but borrow XMM3.
bool FrostJIT::aes_inline(unsigned subop) const {
    if (subop <= 3) return has_aesni();
    return subop <= 5 && has_pclmulqdq();
}
bool FrostJIT::compile_simd_shifts_(const IRInst& inst) {
    switch (inst.op) {
        case IROp::SIMD_SHL:
        case IROp::SIMD_USHR:
        case IROp::SIMD_SSHR:
        case IROp::SIMD_USRA:
        case IROp::SIMD_SSRA:
        case IROp::SIMD_URSRA:
        case IROp::SIMD_SRSRA:
        case IROp::SIMD_SLI:
        case IROp::SIMD_SRI: {
            const SimdShiftParams sp = inst.shift_params();
            int esize = static_cast<int>(sp.esize);
            uint8_t shift = sp.shift;
            bool q = sp.q;
            // Fall back to CALL_INTERP for unsupported element sizes.
            //  - esize=8 SSHR/SSRA/SRSRA: 64-bit arithmetic shifts need
            //    PSRAQ, which is AVX-512F only (NOT SSE2/AVX2 — a plain
            //    `66 0F 73 /4 ib` = PSRAQ SIGILLs the host).
            //  - Invalid esize: shouldn't happen, but be safe.
            // Bytes have no PSLLB/PSRLB/PSRAB; emit_lane_shift composes them
            // from word shifts on the SSE2 path.
            if (esize != 1 && esize != 2 && esize != 4 && esize != 8) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            if ((inst.op == IROp::SIMD_SSHR || inst.op == IROp::SIMD_SSRA ||
                 inst.op == IROp::SIMD_SRSRA) && esize == 8) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            // Decode the shift group subop (0x71/0x72/0x73) plus the primary
            // reg field (6=PSLL, 2=PSRL, 4=PSRA) applied to Vn.
            uint8_t subop = 0;
            uint8_t reg_field = 0;
            uint8_t padd_op = 0;
            if (esize == 1)      { subop = 0x71; padd_op = 0xFC; }  // word shifts; paddb
            else if (esize == 2) { subop = 0x71; padd_op = 0xFD; }  // paddw
            else if (esize == 4) { subop = 0x72; padd_op = 0xFE; }  // paddd
            else                 { subop = 0x73; padd_op = 0xD4; }  // paddq (esize == 8)
            if (inst.op == IROp::SIMD_SHL || inst.op == IROp::SIMD_SLI) {
                reg_field = 6;   // PSLL (shift left)
            } else if (inst.op == IROp::SIMD_USHR ||
                       inst.op == IROp::SIMD_USRA ||
                       inst.op == IROp::SIMD_URSRA ||
                       inst.op == IROp::SIMD_SRI) {
                reg_field = 2;   // PSRL (logical shift right)
            } else {             // SIMD_SSHR / SIMD_SSRA / SIMD_SRSRA
                reg_field = 4;   // PSRA (arithmetic shift right)
            }
            // URSRA/SRSRA are rounding shift-accumulates: the rounded
            // right-shift RShr(x, s) = (x >> s) + ((x >> (s-1)) & 1),
            // i.e. add the top bit of the discarded low `s` bits. Native
            // pipeline: shifted = Vn >> s; round_bit = (Vn >> (s-1)) & mask;
            // Vd = Vd + shifted + round_bit. (No overflow: the rounding
            // carry never re-enters the shifted value.)
            bool is_rounding = (inst.op == IROp::SIMD_URSRA ||
                                inst.op == IROp::SIMD_SRSRA);
            uint8_t insert_shift = static_cast<uint8_t>(esize * 8) - shift;
            clobber_flags();
            // SIMD shifts use XMM regs only (PSRL/PSLL/PSRA pipeline plus
            // the rounding round-trip). The translator already routed
            // non-native cases to CALL_INTERP, which self-flushes. No GPR
            // flush needed.
            // 66 0F <subop> <modrm(3, rf, xmmN)> <imm8>  (PSLL/PSRL/PSRA)
            auto emit_shift_imm = [&](int x, uint8_t rf, uint8_t sh) {
                emit_byte(0x66); emit_byte(0x0F); emit_byte(subop);
                emit_byte(0xC0 | (rf << 3) | x);
                emit_byte(sh);
            };
            // Lane shift of xmm<x> on the SSE2 path. Bytes are built from
            // word shifts: the low byte of each word is moved to the top,
            // shifted and moved back in a temp; the high byte is shifted in
            // place with its low byte cleared; then the halves are ORed.
            // Word shift counts >= 16 give 0 (PSLLW/PSRLW) or the sign
            // (PSRAW), which is the ARM result for a full-byte shift. The
            // temp is XMM1, or XMM2 when shifting XMM1; callers keep it free.
            auto emit_lane_shift = [&](int x, uint8_t rf, uint8_t sh) {
                if (esize != 1) { emit_shift_imm(x, rf, sh); return; }
                const int t = x == 1 ? 2 : 1;
                const uint8_t wide = static_cast<uint8_t>(8 + sh);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6F);
                emit_byte(0xC0 | (t << 3) | x);                     // movdqa t, x
                if (rf == 6) {          // left
                    emit_shift_imm(t, 6, wide); emit_shift_imm(t, 2, 8);
                    emit_shift_imm(x, 2, 8);    emit_shift_imm(x, 6, wide);
                } else if (rf == 2) {   // logical right
                    emit_shift_imm(t, 6, 8);    emit_shift_imm(t, 2, wide);
                    emit_shift_imm(x, 2, wide); emit_shift_imm(x, 6, 8);
                } else {                // arithmetic right
                    emit_shift_imm(t, 6, 8);    emit_shift_imm(t, 4, sh);
                    emit_shift_imm(t, 2, 8);
                    emit_shift_imm(x, 4, wide); emit_shift_imm(x, 6, 8);
                }
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0xEB);
                emit_byte(0xC0 | (x << 3) | t);                     // por x, t
            };
            auto emit_padd = [&](int d, int s) {
                emit_byte(0x66); emit_byte(0x0F); emit_byte(padd_op);
                emit_byte(0xC0 | (d << 3) | s);
            };
            auto emit_por = [&](int d, int s) {
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0xEB);
                emit_byte(0xC0 | (d << 3) | s);
            };
            const bool plain = inst.op == IROp::SIMD_SHL ||
                               inst.op == IROp::SIMD_USHR ||
                               inst.op == IROp::SIMD_SSHR;
            const int xd = vec_xmm(inst.dest), xn = vec_xmm(inst.src1);
            if (plain && esize != 1 && xd >= 0 && xn >= 0) {
                // VEX.128.66.0F vpsll/vpsrl/vpsra xd, xn, imm (vvvv names the
                // destination, ModRM.reg the operation): no copy first. A
                // cached register means FMA3, so AVX.
                emit_vex3(1, false, xd, 1, reg_field, xn, true, subop);
                emit_byte(shift);
                if (!q) emit_vec_zero_upper(xd);
                vec_cache_mark_dirty(inst.dest);
                return true;
            }
            // Everything else works on the whole 16-byte register in XMM0-2,
            // from the cache or from CPU::v (load_vec, store_vec). Byte shifts
            // borrow XMM1/2; load the accumulator only after those scratch
            // uses, and keep Vd intact until all inputs are read.
            load_vec(0, inst.src1);
            if (is_rounding) {
                movdqa(2, 0);
                emit_lane_shift(2, 2, shift - 1);
                emit_lane_shift(2, 6, static_cast<uint8_t>(esize * 8) - 1);
                emit_lane_shift(2, 2, static_cast<uint8_t>(esize * 8) - 1);
            }
            emit_lane_shift(0, reg_field, shift);
            if (plain) {
                store_vec(0, inst.dest, q);
                return true;
            }
            if (is_rounding) emit_padd(0, 2);
            load_vec(1, inst.dest);
            // SLI/SRI keep Vd's bits in the vacated positions (SLI the low
            // `shift` bits, SRI the top ones): shifting Vd by esize - shift
            // out and back isolates them. One shift would read the wrong half.
            if (inst.op == IROp::SIMD_SLI || inst.op == IROp::SIMD_SRI) {
                emit_lane_shift(1, inst.op == IROp::SIMD_SLI ? 6 : 2, insert_shift);
                emit_lane_shift(1, inst.op == IROp::SIMD_SLI ? 2 : 6, insert_shift);
                emit_por(1, 0);
            } else {
                emit_padd(1, 0);
            }
            store_vec(1, inst.dest, q);
            return true;
        }
        // ── AES and PMULL ────────────────────────────────────────────
        // imm: 0 AESE, 1 AESD, 2 AESMC, 3 AESIMC, 4/5 PMULL{2} .1q, 6/7 PMULL{2} .8h. AESE and AESD add the key before the byte
        // substitution, x86's last rounds after it: the key goes in first and the round's own is zero. Only the inverse MixColumns
        // has an instruction of its own. The forward one is a last decryption round followed by an encryption round, whose
        // substitutions and row shifts cancel out.
        case IROp::AES_CRYPTO: {
            const uint8_t sub_op = inst.aes_params().subop;
            if (sub_op == 6 || sub_op == 7) {
                // Eight independent polynomial byte products, widened to
                // halfwords. SSE2 is sufficient; ordinary integer multiply
                // would propagate carries and produce a different result.
                // The vector cache does not admit it, so XMM3 is available
                // as well as the usual XMM0-2 scratch set.
                // Load BOTH selected halves before writing an aliased Vd.
                const int32_t half = sub_op == 6 ? 0 : 8;  // lo or hi qword
                emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E);
                emit_modrm_disp(0, CPU_REG, vlo_off(static_cast<int>(inst.src1)) + half);
                emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E);
                emit_modrm_disp(1, CPU_REG, vlo_off(static_cast<int>(inst.src2)) + half);
                auto sse = [&](uint8_t opcode, int dest, int src) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(opcode);
                    emit_byte(static_cast<uint8_t>(0xC0 | (dest << 3) | src));
                };
                auto shift = [&](int reg, int operation, uint8_t amount) {
                    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x71);
                    emit_byte(static_cast<uint8_t>(0xC0 | (operation << 3) | reg));
                    emit_byte(amount);
                };
                sse(0xEF, 2, 2);  // pxor xmm2,xmm2: zero, then product
                sse(0x60, 0, 2);  // punpcklbw xmm0,xmm2: eight uint16 lanes
                sse(0x60, 1, 2);
                for (int bit = 0; bit < 8; ++bit) {
                    sse(0x6F, 3, 1);  // movdqa xmm3,xmm1
                    shift(3, 6, 15);   // psllw: current multiplier bit to sign
                    shift(3, 4, 15);   // psraw: expand to a full halfword mask
                    sse(0xDB, 3, 0);  // pand xmm3,xmm0
                    sse(0xEF, 2, 3);  // pxor xmm2,xmm3: carry-less addition
                    if (bit != 7) {
                        shift(0, 6, 1);
                        shift(1, 2, 1);
                    }
                }
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0xD6);
                emit_modrm_disp(2, CPU_REG, vlo_off(static_cast<int>(inst.dest)));
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x73);
                emit_byte(0xDA); emit_byte(0x08);  // psrldq xmm2,8
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0xD6);
                emit_modrm_disp(2, CPU_REG, vhi_off(static_cast<int>(inst.dest)));
                return true;
            }
            if (!aes_inline(sub_op)) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const int dest = static_cast<int>(inst.dest), d = vec_target(0, dest);
            const int n = vec_source(0, static_cast<int>(inst.src1));
            if (sub_op <= 1) {
                vec_op({1, 0xEF}, 0, n, vec_source(1, static_cast<int>(inst.src2)));
                vec_op({1, 0xEF}, 1, 1, 1);
                vec_op({2, static_cast<uint8_t>(sub_op == 0 ? 0xDD : 0xDF)}, d, 0, 1);  // aesenclast / aesdeclast
            } else if (sub_op == 2) {
                vec_op({1, 0xEF}, 1, 1, 1);
                vec_op({2, 0xDF}, 0, n, 1);  // aesdeclast
                vec_op({2, 0xDC}, d, 0, 1);  // aesenc
            } else if (sub_op == 3) {
                sse2_38(0xDB, d, n);         // aesimc
            } else {                         // PMULL multiplies the low halves, PMULL2 the high ones
                const int m = vec_source(1, static_cast<int>(inst.src2));
                if (n != 0) movdqa(0, n);
                emit_byte(0x66); emit_xmm_rex(0, m); emit_byte(0x0F); emit_byte(0x3A); emit_byte(0x44);  // pclmulqdq
                modrm3(0, m); emit_byte(sub_op == 5 ? 0x11 : 0x00);
                if (d != 0) movdqa(d, 0);
            }
            vec_commit(d, dest, true);
            return true;
        }
        default:
            return false;
    }
}
}  // namespace arm64emu
