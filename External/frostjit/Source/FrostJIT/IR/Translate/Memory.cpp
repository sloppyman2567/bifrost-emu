// Memory.cpp — memory load/store translation cases for the
// ARM64 → IR translator.
//
// Extracted from Integer.cpp to keep that file under 1000 lines.
// translate_to_ir() delegates InstClass::LDR_*, STR_*, LDP, STP, LDXR,
// STXR, LDAXR, STLXR, LDAR, STLR, and LSE_ATOMIC to translate_mem().
//
// All cases handled here are non-terminating (none of them set
// `block.ends_with_branch` or return true from translate_to_ir), so
// translate_mem() returns `true` (= "handled") to signal that
// translate_to_ir() should itself return `false` (= "block continues").
// Returning `false` from translate_mem() means "InstClass not handled
// here; let the main switch in Integer.cpp deal with it".
//
// See Integer.cpp for the header comment covering translator-wide
// design rules (vreg mapping, ZEXT-after-32-bit-ops, etc.).
#include "FrostJIT/IR/Builder.hpp"        // emit/load_imm/swar helpers + g_alloc
#include "FrostJIT/IR/IR.hpp"      // public IR types
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
namespace arm64emu {
// The register value of a sign-extending load: opc 10 extends to 64 bits, opc 11 to 32 with bits 63:32 zero.
static uint16_t sign_extend_loaded(IRBlock& block, const DecodedInst& d, uint16_t value) {
    const uint16_t extended = g_alloc.alloc();
    emit_sext(block, extended, value, static_cast<uint8_t>(8 << d.size));
    if (!(d.opc_ls & 1)) return extended;
    const uint16_t word = g_alloc.alloc();
    emit_zext(block, word, extended, 32);
    return word;
}
// Returns `true` if `d.cls` was one of the memory load/store cases
// handled here (in which case translate_to_ir() returns `false` — none
// of the extracted cases terminate a block). Returns `false` to let the
// caller handle the InstClass itself.
bool translate_mem(IRBlock& block, const DecodedInst& d, uint64_t cur_pc) {
    switch (d.cls) {
        // ── LDR/STR (all forms) ──────────────────────────────────────
        case InstClass::LDR_IMM: case InstClass::LDR_UNS: case InstClass::LDR_REG:
        case InstClass::LDRSW: case InstClass::LDRSB: case InstClass::LDRSH:
        case InstClass::STR_IMM: case InstClass::STR_UNS: case InstClass::STR_REG: {
            // SIMD&FP LDR/STR (B/H/S/D/Q) are translated natively below.
            // previously these fell back to CALL_INTERP
            // because the GPR path below reads/writes cpu.regs[d.rt] while
            // vector instructions address cpu.v_lo/v[d.rt].hi. The vector
            // branch handles the vreg storage (SIMD_LD16/ST16 for 16-byte
            // Q forms, FMOV_G2F/FMOV_F2G + LOAD_MEM/STORE_MEM for B/H/S/D).
            bool is_load = (d.cls == InstClass::LDR_IMM || d.cls == InstClass::LDR_UNS ||
                            d.cls == InstClass::LDR_REG || d.cls == InstClass::LDRSW ||
                            d.cls == InstClass::LDRSB || d.cls == InstClass::LDRSH);
            int width = 1 << d.size;
            // SIMD&FP load/store width — mirror the interpreter exactly:
            //   is_q = (opc_ls & 2) && size == 0 → 16 bytes (Q form)
            //   else nbytes = 1 << size  (B=1, H=2, S=4, D=8).
            bool vec_q = false;
            int vec_nbytes = 0;
            if (d.is_vec) {
                vec_q = (d.opc_ls & 2) && d.size == 0;
                vec_nbytes = vec_q ? 16 : (1 << d.size);
            }
            uint16_t base = d.pc_relative ? load_imm(block, cur_pc)
                : load_arm_reg(block, d.rn, true);  // base reg 31 = SP
            // ── Compute the load/store address ──
            // For post-index (mode=1): load/store from `base`, writeback `base + disp`.
            // For pre-index  (mode=2): load/store from `base + disp`, writeback `base + disp`.
            // For offset     (mode=0): load/store from `base + disp`, no writeback.
            uint16_t addr;
            bool post_index = (d.mode == 1 && d.writeback);
            if (d.cls == InstClass::LDR_REG || d.cls == InstClass::STR_REG) {
                // Register offset: addr = base + extend_reg(rm, option, S ? size : 0)
                uint16_t idx = load_arm_reg(block, d.rm);
                // Apply extend (UXTB..SXTX). For LDR/STR register-offset,
                // S=1 shifts by the access size's log2: d.size, except a
                // 128-bit Q access (size 00), which scales by 16 (LSL #4).
                uint8_t shift_amt = (d.shift & 1) ? (vec_q ? 4 : d.size) : 0;
                uint16_t ext = apply_extend(block, idx, d.extend, shift_amt);
                addr = g_alloc.alloc();
                block.insts.push_back(IRInst::make(IROp::ADD, addr, base, ext));
            } else if (post_index) {
                // Post-index: load/store from base (no offset).
                addr = base;
            } else {
                // for offset and pre-index
                // modes, fold the displacement into the LOAD_MEM/STORE_MEM
                // imm field instead of emitting a separate IMM+ADD. The
                // executor and JIT both handle `mem[base + imm]` directly.
                // This cuts 2 IR ops per load/store and lets the optimizer
                // skip the address computation entirely.
                addr = base;
            }
            // Compute the mem op's immediate offset.
            // For post-index: 0 (load from base, writeback handles disp).
            // For offset/pre-index: disp (load from base+disp).
            int64_t mem_off = post_index ? 0 : d.disp;
            if (d.is_vec) {
                // ── SIMD&FP LDR/STR (B/H/S/D/Q) — native ───────────────
                // Q (16 bytes): SIMD_LD16/SIMD_ST16 — one bounds-check +
                // movupd, same machinery as LD1/ST1 128-bit.
                // B/H/S/D (<16 bytes): LOAD_MEM/STORE_MEM for the bytes,
                // plus FMOV_G2F/FMOV_F2G for the register half: a load zeroes
                // v_hi (the interp sets v_hi = (nbytes >= 16) ? hi : 0) and a
                // store reads v_lo. Both are cache-aware, so a block holding
                // scalar FP loads/stores keeps its XMM cache.
                if (is_load) {
                    if (vec_q) {
                        emit_ld16(block, d.rt, addr, Ld16Params{1, static_cast<uint64_t>(mem_off)}, cur_pc);
                    } else {
                        uint16_t lo = g_alloc.alloc();
                        MemParams mp;
                        mp.width = static_cast<uint8_t>(vec_nbytes);
                        mp.offset = static_cast<uint64_t>(mem_off);
                        emit_load_mem(block, lo, addr, mp, cur_pc);
                        // LOAD_MEM zero-extends into the vreg and FMOV_G2F
                        // zeroes v_hi, matching the interpreter (v_hi = 0 for
                        // nbytes < 16).
                        block.insts.push_back(IRInst::make(IROp::FMOV_G2F, d.rt, lo, 0, 0, cur_pc));
                    }
                } else {
                    if (vec_q) {
                        emit_st16(block, addr, d.rt, St16Params{1, false, static_cast<uint64_t>(mem_off)}, cur_pc);
                    } else {
                        // Store: read v[d.rt].lo into a scratch vreg.
                        uint16_t lo = g_alloc.alloc();
                        block.insts.push_back(IRInst::make(IROp::FMOV_F2G, lo, d.rt, 0, 0, cur_pc));
                        MemParams mp;
                        mp.width = static_cast<uint8_t>(vec_nbytes);
                        mp.offset = static_cast<uint64_t>(mem_off);
                        emit_store_mem(block, addr, lo, mp, cur_pc);
                    }
                }
            } else if (is_load) {
                uint16_t val = g_alloc.alloc();
                MemParams mp;
                mp.width = static_cast<uint8_t>(width);
                mp.offset = static_cast<uint64_t>(mem_off);
                emit_load_mem(block, val, addr, mp, cur_pc);
                // Sign-extend check: for non-vector loads, opc_ls bit 2
                // (i.e. opc_ls & 2) indicates LDRSW/LDRSB/LDRSH (sign-
                // extending loads). The decoder does NOT set d.cls to
                // LDRSW/LDRSB/LDRSH — it leaves the class as LDR_IMM/
                // LDR_UNS/LDR_REG and uses d.opc_ls to distinguish
                // sign-extended loads. (Matching the interpreter, which
                // checks `opc_ls & 2` directly.)
                bool sign_ext = d.opc_ls & 2;
                if (sign_ext) {
                    store_arm_reg(block, d.rt, sign_extend_loaded(block, d, val));
                } else if (width < 8) {
                    uint16_t ext = g_alloc.alloc();
                    emit_zext(block, ext, val, static_cast<uint8_t>(width * 8));
                    store_arm_reg(block, d.rt, ext);
                } else {
                    store_arm_reg(block, d.rt, val);
                }
            } else {
                uint16_t val = load_arm_reg(block, d.rt);
                MemParams mp;
                mp.width = static_cast<uint8_t>(width);
                mp.offset = static_cast<uint64_t>(mem_off);
                emit_store_mem(block, addr, val, mp, cur_pc);
            }
            // Writeback.
            if (d.writeback) {
                // For load/store, rn=31 means SP (not XZR).
                bool rn_is_sp = (d.rn == 31);
                if (post_index) {
                    // rn = base + disp
                    uint16_t off = load_imm(block, static_cast<uint64_t>(d.disp));
                    uint16_t new_base = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::ADD, new_base, base, off));
                    store_arm_reg(block, d.rn, new_base, rn_is_sp);
                } else {
                    // Pre-index: rn = base + disp.
                    uint16_t off = load_imm(block, static_cast<uint64_t>(d.disp));
                    uint16_t new_base = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::ADD, new_base, base, off));
                    store_arm_reg(block, d.rn, new_base, rn_is_sp);
                }
            }
            return true;
        }
        // ── LDP/STP ──────────────────────────────────────────────────
        // Native IR translation for GPR pair load/store.
        // SIMD LDP/STP (is_vec=true) now gets native IR
        // translation using LOAD_MEM/STORE_MEM + FMOV_G2F/FMOV_F2G. This eliminates a major
        // CALL_INTERP fallback for FP/SIMD-heavy code (function
        // prologues/epilogues that save/restore D8-D15 pairs).
        case InstClass::LDP: case InstClass::STP: {
            if (d.is_vec) {
                // SIMD LDP/STP: opc=0 → S (32-bit), opc=1 → D (64-bit),
                // opc=2 → Q (128-bit). The decoder doesn't set d.Q for
                // LDP/STP, so we derive it from opc here.
                uint8_t opc = (d.raw >> 30) & 3;
                bool Q = (opc == 2);  // 128-bit
                // opc=0 → S (32-bit, stride 4), opc=1 → D (64-bit, stride 8),
                // opc=2 → Q (128-bit, stride 16 via two 8-byte halves).
                int esize = (opc == 0) ? 4 : 8;
                bool is_load = d.is_load;
                uint16_t base = load_arm_reg(block, d.rn, true);
                bool post_index = (d.mode == 1);
                bool pre_index = (d.mode == 3);
                int64_t mem_off = post_index ? 0 : d.disp;
                int stride = Q ? 16 : esize;
                if (Q) {
                    // Q (128-bit): reuse SIMD_LD16/SIMD_ST16 directly — one
                    // bounds-check + movupd per 16-byte half, NO GPR
                    // round-trip. The old path emitted SIMD_LDST +
                    // 2× STORE_MEM per 8-byte half (4 SIMD_LDST + 8
                    // STORE_MEM for a `stp q0,q0` pair), which made the
                    // hot guest memset loop (~21% of chunk-load) generate
                    // ~1169 bytes of x86 per 4-instr iteration. Both the
                    // load (v_lo+v_hi filled, matching interp) and store
                    // (16-byte movupd) semantics are handled by these ops.
                    // When both halves of a STP come from the SAME register
                    // (`stp q0,q0`, the memset zero-fill pattern), merge the
                    // pair into ONE SIMD_ST16 with nregs=2 (flags_op) and
                    // cond=1 (broadcast): a single bounds check for the whole
                    // 32-byte span and the vec-cache pinned source is emitted
                    // once, not twice. The JIT codegen reads `cond` to keep
                    // src2 constant across both halves instead of src2+i.
                    if (is_load) {
                        emit_ld16(block, d.rt, base, Ld16Params{1, static_cast<uint64_t>(mem_off)}, cur_pc);
                        emit_ld16(block, d.rt2, base, Ld16Params{1, static_cast<uint64_t>(mem_off + stride)}, cur_pc);
                    } else if (d.rt == d.rt2) {
                        emit_st16(block, base, d.rt, St16Params{2, true, static_cast<uint64_t>(mem_off)}, cur_pc);
                    } else {
                        emit_st16(block, base, d.rt, St16Params{1, false, static_cast<uint64_t>(mem_off)}, cur_pc);
                        emit_st16(block, base, d.rt2, St16Params{1, false, static_cast<uint64_t>(mem_off + stride)}, cur_pc);
                    }
                } else if (is_load) {
                    // S/D LDP: load rt (S/D width), zero the upper half.
                    // Both loads complete before either register is written: a
                    // fault on the second half then leaves the architectural state
                    // as it was before the pair, so the instruction restarts whole
                    // (also when Rt is the base register).
                    uint16_t lo1 = g_alloc.alloc();
                    MemParams mp;
                    mp.width = static_cast<uint8_t>(esize);
                    mp.offset = static_cast<uint64_t>(mem_off);
                    emit_load_mem(block, lo1, base, mp, cur_pc);
                    uint16_t lo2 = g_alloc.alloc();
                    MemParams mp2;
                    mp2.width = static_cast<uint8_t>(esize);
                    mp2.offset = static_cast<uint64_t>(mem_off + stride);
                    emit_load_mem(block, lo2, base, mp2, cur_pc);
                    block.insts.push_back(IRInst::make(IROp::FMOV_G2F, d.rt, lo1, 0, 0, cur_pc));
                    block.insts.push_back(IRInst::make(IROp::FMOV_G2F, d.rt2, lo2, 0, 0, cur_pc));
                } else {
                    // S/D STP: store rt's low bytes to [base+mem_off] and
                    // rt2's to [base+mem_off+stride].
                    uint16_t lo1 = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::FMOV_F2G, lo1, d.rt, 0, 0, cur_pc));
                    MemParams mp;
                    mp.width = static_cast<uint8_t>(esize);
                    mp.offset = static_cast<uint64_t>(mem_off);
                    emit_store_mem(block, base, lo1, mp, cur_pc);
                    uint16_t lo2 = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::FMOV_F2G, lo2, d.rt2, 0, 0, cur_pc));
                    MemParams mp2;
                    mp2.width = static_cast<uint8_t>(esize);
                    mp2.offset = static_cast<uint64_t>(mem_off + stride);
                    emit_store_mem(block, base, lo2, mp2, cur_pc);
                }
                // Writeback
                if (d.writeback || post_index || pre_index) {
                    bool rn_is_sp = (d.rn == 31);
                    uint16_t off = load_imm(block, static_cast<uint64_t>(d.disp));
                    uint16_t new_base = g_alloc.alloc();
                    block.insts.push_back(IRInst::make(IROp::ADD, new_base, base, off));
                    store_arm_reg(block, d.rn, new_base, rn_is_sp);
                }
                return true;
            }
            // GPR LDP/STP: decode esize from opc (bits[31:30])
            uint8_t opc = (d.raw >> 30) & 3;
            int esize = (opc == 2) ? 8 : 4;
            int width = esize;
            bool is_load = d.is_load;
            uint16_t base = load_arm_reg(block, d.rn, true);  // rn=31 → SP
            // Compute address based on addressing mode.
            // d.mode: 1=post-index, 2=signed offset, 3=pre-index
            bool post_index = (d.mode == 1);
            bool pre_index = (d.mode == 3);
            uint16_t addr;
            if (post_index) {
                // Load/store from base (no offset), writeback base+disp
                addr = base;
            } else {
                // Offset or pre-index: addr = base + disp
                // Use LOAD_MEM/STORE_MEM imm field for the displacement.
                addr = base;
            }
            int64_t mem_off = post_index ? 0 : d.disp;
            if (is_load) {
                uint16_t val1 = g_alloc.alloc();
                MemParams mp;
                mp.width = static_cast<uint8_t>(width);
                mp.offset = static_cast<uint64_t>(mem_off);
                emit_load_mem(block, val1, addr, mp, cur_pc);
                // Both loads complete before Rt or Rt2 is written (see the S/D
                // pair above): a fault on the second half restarts the whole pair.
                uint16_t val2 = g_alloc.alloc();
                MemParams mp2;
                mp2.width = static_cast<uint8_t>(width);
                mp2.offset = static_cast<uint64_t>(mem_off + esize);
                emit_load_mem(block, val2, addr, mp2, cur_pc);
                // 32-bit pairs: opc=01 is LDPSW (sign-extend to 64), opc=00
                // is LDP Wt (zero-extend).
                const bool ldpsw = (opc == 1);
                if (width < 8) {
                    uint16_t ext1 = g_alloc.alloc();
                    if (ldpsw) emit_sext(block, ext1, val1, 32);
                    else       emit_zext(block, ext1, val1, static_cast<uint8_t>(width * 8));
                    store_arm_reg(block, d.rt, ext1);
                } else {
                    store_arm_reg(block, d.rt, val1);
                }
                if (width < 8) {
                    uint16_t ext2 = g_alloc.alloc();
                    if (ldpsw) emit_sext(block, ext2, val2, 32);
                    else       emit_zext(block, ext2, val2, static_cast<uint8_t>(width * 8));
                    store_arm_reg(block, d.rt2, ext2);
                } else {
                    store_arm_reg(block, d.rt2, val2);
                }
            } else {
                // STP: store rt, rt2
                uint16_t val1 = load_arm_reg(block, d.rt);
                uint16_t val2 = load_arm_reg(block, d.rt2);
                MemParams mp;
                mp.width = static_cast<uint8_t>(width);
                mp.offset = static_cast<uint64_t>(mem_off);
                emit_store_mem(block, addr, val1, mp, cur_pc);
                MemParams mp2;
                mp2.width = static_cast<uint8_t>(width);
                mp2.offset = static_cast<uint64_t>(mem_off + esize);
                emit_store_mem(block, addr, val2, mp2, cur_pc);
            }
            // Writeback
            if (d.writeback || post_index || pre_index) {
                bool rn_is_sp = (d.rn == 31);
                uint16_t off = load_imm(block, static_cast<uint64_t>(d.disp));
                uint16_t new_base = g_alloc.alloc();
                block.insts.push_back(IRInst::make(IROp::ADD, new_base, base, off));
                store_arm_reg(block, d.rn, new_base, rn_is_sp);
            }
            return true;
        }
        // ── Atomics (LDXR/STXR/LDAR/STLR/LSE_ATOMIC) ───────────────
        // Native helper paths share the interpreter's exclusive monitor;
        // acquire/release ordering is stronger than required via shard locks.
        case InstClass::LDXR: case InstClass::STXR:
        case InstClass::LDAXR: case InstClass::STLXR:
        case InstClass::LDAR: case InstClass::STLR: {
            uint16_t address = load_arm_reg(block, d.rn, true);
            if (d.disp) {  // LDAPUR, STLUR
                const uint16_t sum = g_alloc.alloc();
                block.insts.push_back(IRInst::make(IROp::ADD, sum, address, load_imm(block, static_cast<uint64_t>(d.disp))));
                address = sum;
            }
            bool exclusive = !d.acquire || d.excl_low6 != 0x3F;
            uint8_t bytes = 1 << d.size;
            if (d.is_load) {
                uint16_t value = g_alloc.alloc();
                block.insts.push_back(IRInst::make_llsc(IROp::LDXR_FAST,
                    value, address, 0, bytes, exclusive, cur_pc));
                if (d.opc_ls & 2) value = sign_extend_loaded(block, d, value);
                store_arm_reg(block, d.rt, value);
            } else {
                uint16_t value = load_arm_reg(block, d.rt);
                uint16_t status = g_alloc.alloc();
                block.insts.push_back(IRInst::make_llsc(
                    exclusive ? IROp::STXR_FAST : IROp::STLR_FAST,
                    status, address, value, bytes, exclusive, cur_pc));
                if (exclusive) store_arm_reg(block, d.rs, status);
            }
            return true;
        }
        // One exclusive access covers both registers. A W pair is a doubleword with Rt in its lower half; an X pair is an
        // access of width 16 whose upper word passes through the CPU state (LOAD_PAIR_HI, STORE_PAIR_HI). Both registers of a
        // load are written after it, so a fault restarts it with its base intact.
        case InstClass::LDXP: case InstClass::STXP: {
            const bool x_pair = d.size & 1;
            const uint8_t bytes = x_pair ? 16 : 8;
            const uint16_t address = load_arm_reg(block, d.rn, true);
            if (d.is_load) {
                const uint16_t value = g_alloc.alloc();
                block.insts.push_back(IRInst::make_llsc(IROp::LDXR_FAST, value, address, 0, bytes, true, cur_pc));
                const uint16_t second = g_alloc.alloc();
                if (x_pair) {
                    block.insts.push_back(IRInst::make(IROp::LOAD_PAIR_HI, second));
                    store_arm_reg(block, d.rt, value);
                } else {
                    const uint16_t first = g_alloc.alloc();
                    emit_zext(block, first, value, 32);
                    block.insts.push_back(IRInst::make(IROp::SHR, second, value, load_imm(block, 32)));
                    store_arm_reg(block, d.rt, first);
                }
                store_arm_reg(block, d.rt2, second);
            } else {
                uint16_t value = load_arm_reg(block, d.rt);
                const uint16_t second = load_arm_reg(block, d.rt2);
                if (x_pair) {
                    block.insts.push_back(IRInst::make(IROp::STORE_PAIR_HI, 0, second));
                } else {
                    const uint16_t low = g_alloc.alloc(), high = g_alloc.alloc(), both = g_alloc.alloc();
                    emit_zext(block, low, value, 32);
                    block.insts.push_back(IRInst::make(IROp::SHL, high, second, load_imm(block, 32)));
                    block.insts.push_back(IRInst::make(IROp::OR, both, low, high));
                    value = both;
                }
                const uint16_t status = g_alloc.alloc();
                block.insts.push_back(IRInst::make_llsc(IROp::STXR_FAST, status, address, value, bytes, true, cur_pc));
                store_arm_reg(block, d.rs, status);
            }
            return true;
        }
        case InstClass::LSE_ATOMIC: {
            // LSE atomics: native x86 lock-prefixed instructions.
            // Fields:
            //   d.atom_op: 0=LDADD,1=LDCLR,2=LDEOR,3=LDSET,4=SMAX,5=SMIN,
            //               6=UMAX,7=UMIN,8=SWP,0xC-0xF=CAS
            //   d.rs: source operand register
            //   d.rt: destination register (old value, if is_load)
            //   d.rn: base address register
            //   d.is_load: 1=LD variant (return old value), 0=ST variant
            //   d.size: 0=byte,1=half,2=word,3=double
            uint16_t base = load_arm_reg(block, d.rn, true);  // rn=31 → SP
            uint16_t src = load_arm_reg(block, d.rs);
            int width_bytes = 1 << d.size;
            if (d.atom_op >= 0xC) {
                // CAS: old=[Xn]; if old==Ws(rs), [Xn]=Wt(rt); Ws=old.
                // IR: src1=base, src2=desired(rt), imm=rs (expected input
                // AND old-value output). The JIT loads expected from
                // the current architectural mapping, which can be a loop pin.
                uint16_t desired = load_arm_reg(block, d.rt);
                uint16_t dest = g_alloc.alloc();
                AtomicParams ap;
                ap.width = static_cast<uint8_t>(width_bytes);
                ap.atom_op = d.atom_op;
                ap.is_load = true;  // CAS always returns old
                ap.reg_idx = d.rs;  // ARM reg: expected (in) + old (out)
                // desired (rt) → [mem] on match.
                emit_atomic(block, dest, base, desired, ap, cur_pc);
                store_arm_reg(block, d.rs, dest);  // rs = old value
            } else {
                // Non-CAS LSE atomics (LDADD/LDCLR/LDEOR/LDSET/SWP/MAX/MIN).
                // is_load = (rt != 31): LD* variants return old value to rt;
                // ST* variants (rt=31/XZR) discard it. This lets the JIT
                // use faster codegen for ST* (e.g., STADD → lock add instead
                // of lock xadd, STSET → lock or instead of CAS-loop).
                uint16_t dest = g_alloc.alloc();
                AtomicParams ap;
                ap.width = static_cast<uint8_t>(width_bytes);
                ap.atom_op = d.atom_op;
                ap.is_load = (d.rt != 31);
                ap.reg_idx = d.rt;
                emit_atomic(block, dest, base, src, ap, cur_pc);
                store_arm_reg(block, d.rt, dest);
            }
            return true;
        }
        default:
            // Not a memory load/store case — let the main translator handle it.
            return false;
    }
}
// What compilers make of fetch_or, fetch_add, fetch_sub and exchange without LSE:
//   ldxr/ldaxr t, [n];  orr/add/sub d, t, m  (or add/sub d, t, #imm);  stxr/stlxr s, d, [n];  cbnz s, <the load>
//   ldxr/ldaxr t, [n];  stxr/stlxr s, m, [n];  cbnz s, <the load>
// The registers must be distinct, so that a retry computes the same as the first pass.
unsigned translate_exclusive_loop(IRBlock& block, const uint32_t (&w)[4], uint64_t pc) {
    const bool x = (w[0] >> 30) & 1;
    if ((w[0] & 0xBFFF7C00u) != 0x885F7C00u) return 0;                            // LDXR/LDAXR Wt/Xt
    const auto is_store = [&](uint32_t word) { return (word & 0xBFE07C00u) == 0x88007C00u && ((word >> 30) & 1) == x; };  // STXR/STLXR
    const bool swap = is_store(w[1]);
    const unsigned length = swap ? 3 : 4;
    const uint32_t store = w[length - 2], retry = w[length - 1];
    if (!is_store(store) || (retry & 0xFFFFFFE0u) != (swap ? 0x35FFFFC0u : 0x35FFFFA0u)) return 0;  // CBNZ Ws, the load
    const unsigned t = w[0] & 31, n = (w[0] >> 5) & 31;
    const unsigned d = store & 31, s = (store >> 16) & 31;
    if (((store >> 5) & 31) != n || (retry & 31) != s) return 0;
    if (t == 31 || s == 31 || n == t || n == s || s == t || s == d) return 0;
    uint8_t atom_op = kAtomExclusiveSwap;
    bool subtract = false, immediate = false;
    unsigned m = d;  // the operand's register; a swap's is what it stores
    uint64_t constant = 0;
    if (swap) {
        if (m == t) return 0;
    } else {
        const uint32_t op = w[1];
        if (((op >> 31) & 1) != x || (op & 31) != d || d == 31 || n == d) return 0;
        const unsigned a = (op >> 5) & 31, b = (op >> 16) & 31;
        subtract = (op >> 30) & 1;
        if ((op & 0x3F800000u) == 0x11000000u) {                                  // ADD/SUB (immediate)
            if (a != t) return 0;
            immediate = true;
            constant = static_cast<uint64_t>((op >> 10) & 0xFFF) << ((op >> 22) & 1 ? 12 : 0);
            atom_op = kAtomExclusiveAdd;
        } else {
            if ((op & 0x7FE0FC00u) == 0x2A000000u) atom_op = kAtomExclusiveOr;    // ORR (register, no shift)
            else if ((op & 0x3FE0FC00u) == 0x0B000000u) atom_op = kAtomExclusiveAdd;  // ADD/SUB (register, no shift)
            else return 0;
            if (atom_op == kAtomExclusiveOr) subtract = false;
            if ((a == t) == (b == t) || (subtract && a != t)) return 0;
            m = a == t ? b : a;
            if (m == d || m == s) return 0;
        }
    }
    const uint16_t base = load_arm_reg(block, n, true);
    uint16_t operand;
    if (immediate) {
        operand = load_imm(block, subtract ? 0 - constant : constant);
    } else {
        operand = load_arm_reg(block, m);
        if (subtract) {
            const uint16_t zero = load_imm(block, 0), negated = g_alloc.alloc();
            block.insts.push_back(IRInst::make(IROp::SUB, negated, zero, operand));
            operand = negated;
        }
    }
    const uint16_t old = g_alloc.alloc();
    AtomicParams ap;
    ap.width = x ? 8 : 4;
    ap.atom_op = atom_op;
    ap.is_load = true;
    ap.reg_idx = static_cast<uint8_t>(t);
    emit_atomic(block, old, base, operand, ap, pc);
    if (swap || t != d) store_arm_reg(block, t, old);
    if (!swap) {
        uint16_t value = g_alloc.alloc();
        block.insts.push_back(IRInst::make(atom_op == kAtomExclusiveOr ? IROp::OR : IROp::ADD, value, old, operand));
        if (!x) {
            const uint16_t wide = value;
            value = g_alloc.alloc();
            emit_zext(block, value, wide, 32);
        }
        store_arm_reg(block, d, value);
    }
    store_arm_reg(block, s, load_imm(block, 0));
    return length;
}
} // namespace arm64emu
