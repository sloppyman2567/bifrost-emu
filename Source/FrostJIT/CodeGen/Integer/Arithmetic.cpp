// Arithmetic.cpp — FrostJIT ALU/arithmetic IR-op codegen.
//
// split out of FrostJIT.cpp. This file holds the
// arithmetic / logic / bitfield case bodies of the IR-op switch,
// extracted into a separate method (compile_ir_alu) for readability.
// The main switch in FrostJIT.cpp dispatches to this method before its
// residual cases.
//
// No behavior change — pure file split. The method is a member of
// FrostJIT (declared in Source/FrostJIT/Compiler/FrostJIT.hpp) so it has full access
// to the JIT's emit_*, alloc_*, flush_*, etc. helpers.
//
// Return value (int — see FrostJIT.hpp):
//   -1 = op not handled here (caller falls through to next dispatcher)
//    0 = op handled, does NOT end the block
//    1 = op handled AND ends the block
// All ALU ops in this file return 0 (handled, does not end block).
//
// Cases handled:
//   IMM, MOV, ADD, SUB, AND, OR, XOR, MUL, SHL, SHR, SAR, ROR,
//   NOT, NEG, SEXT, ZEXT, CLZ, REV64, CSEL,
//   SBFM, UBFM, BFM, EXTR, RBIT, CLS, REV16, REV32,
//   CCMP, UDIV, SDIV
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/Emulator.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "System/Core/DebugFlags.hpp"
#include <cstddef>
#include <cstdint>
#include <array>
namespace arm64emu {
namespace {
constexpr std::array<uint32_t, 256> crc_table(uint32_t polynomial) {
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((0u - (crc & 1)) & polynomial);
        table[i] = crc;
    }
    return table;
}
// The portable backend also handles IEEE CRC, which x86 CRC32 does not
// implement. No instruction decoding or architectural CPU state is involved.
uint64_t crc32_software(uint64_t seed, uint64_t data, uint64_t bytes, uint64_t castagnoli) {
    static constexpr auto ieee = crc_table(0xedb88320u);
    static constexpr auto cast = crc_table(0x82f63b78u);
    const auto& table = castagnoli ? cast : ieee;
    uint32_t crc = static_cast<uint32_t>(seed);
    for (uint64_t byte = 0; byte < bytes; ++byte) {
        crc = table[(crc ^ data) & 255] ^ (crc >> 8);
        data >>= 8;
    }
    return crc;
}
}
// ── FrostJIT::compile_ir_alu ───────────────────────────────────────────
// The shift a SHL left for an ADD that did not take it as an index scale.
void FrostJIT::materialize_scaled() {
    if (scaled_vreg_ < 0) return;
    const int v = scaled_vreg_;
    const int from = scaled_index_reg_;
    scaled_vreg_ = -1;
    scaled_index_reg_ = -1;
    clobber_flags();  // may spill v; the shift below overwrites host flags
    int r;
    if (from >= 0) {
        // The unshifted value was left in the pin: copy it out before shifting it in place.
        r = alloc_reg_excluding(from, -1);
        emit_mov_reg(r, from);
    } else {
        r = ensure_vreg(v);
    }
    emit_shift_imm8(r, 4, static_cast<uint8_t>(scaled_shift_));
    set_vreg_reg(v, r);
    vreg_dirty_[v] = true;
    dirty_host_regs_ |= (1u << r);
}
// One AArch64 ANDS (immediate), split by the translator into three
// adjacent operations. Fold IMM/TST only if the AND's existing x86
// immediate path must consume it, so no vreg can be left unreadable.
const IRInst* FrostJIT::fold_ands_imm(size_t i) const {
    if (!cur_insts_ || i + 2 >= kill_ops_ || !skip_fixups_.empty()) return nullptr;
    const auto& im = (*cur_insts_)[i];
    const auto& tst = (*cur_insts_)[i + 1];
    const auto& alu = (*cur_insts_)[i + 2];
    if (im.op != IROp::IMM || tst.op != IROp::TST || alu.op != IROp::AND ||
        !im.arm_pc || im.arm_pc != tst.arm_pc || tst.arm_pc != alu.arm_pc ||
        im.dest <= 32 || im.dest > vreg_last_use_high_ || im.dest != tst.src2 || tst.src2 != alu.src2 ||
        tst.src1 != alu.src1 || alu.src1 == alu.src2 || alu.dest == alu.src2 ||
        vreg_last_use_op_[im.dest] != static_cast<int>(i + 2))
        return nullptr;
    const uint64_t mask = im.imm_value();
    if (mask > INT32_MAX || wide_guest_pc(mask)) return nullptr;
    return &tst;
}
// A plain AND cannot set high result bits that the mask does not have.
// This is the additional immediate range that does not sign-extend to X.
static bool unsigned_and_imm(IROp op, uint64_t mask) {
    return op == IROp::AND && mask > INT32_MAX && mask <= UINT32_MAX;
}

int FrostJIT::compile_ir_alu(const IRInst& inst) {
    // Reuse a consumed scratch value instead of allocating, spilling and
    // copying it. Architectural values and pinned loop state stay live.
    auto result_reg = [&](int source, int home, int excluded = -1) {
        if (inst.dest != source)
            if (const int pin = pin_for_dest(inst.dest, home, excluded); pin >= 0) return pin;
        if (home != excluded && (inst.dest == source ||
            (source > 32 && vreg_last_use_this_op(source) &&
             !(pinned_host_regs_ & (1u << home))))) return home;
        return alloc_reg_excluding(home, excluded);
    };
    const auto emit_rorx_imm = [&](int d, int s, bool wide, uint8_t count) {
        // VEX.LZ.F2.0F3A F0 /r ib; R and B are inverted.
        emit_byte(0xC4);
        emit_byte(0x43 | (d < 8 ? 0x80 : 0) | (s < 8 ? 0x20 : 0));
        emit_byte(wide ? 0xFB : 0x7B);
        emit_byte(0xF0);
        emit_byte(modrm(3, d & 7, s & 7));
        emit_byte(count);
    };
    switch (inst.op) {
        case IROp::CRC32: {
            const auto p = inst.crc32_params();
            if (p.castagnoli && has_sse42()) {
                int seed, data;
                ensure_two_vregs(inst.src1, inst.src2, &seed, &data);
                int dest = result_reg(inst.src1, seed, data);
                if (dest != seed) emit_mov_reg(dest, seed);
                // CRC32C preserves flags and always zero-extends its W result.
                // A REX prefix selects low byte registers (SIL/DIL/BPL/SPL),
                // never their legacy high-byte aliases.
                emit_byte(0xF2);
                if (p.bytes == 2) emit_byte(0x66);
                if (p.bytes == 8 || dest >= 8 || data >= 8 || (p.bytes == 1 && data >= 4))
                    emit_byte(rex(p.bytes == 8, dest >= 8, false, data >= 8));
                emit_byte(0x0F); emit_byte(0x38); emit_byte(p.bytes == 1 ? 0xF0 : 0xF1);
                emit_byte(static_cast<uint8_t>(0xC0 | ((dest & 7) << 3) | (data & 7)));
                set_vreg_reg(inst.dest, dest);
            } else {
                clobber_flags();
                flush_invalidate_host_regs(CALLER_SAVED_MASK);
                load_vreg_to_reg(RDI, inst.src1);
                load_vreg_to_reg(RSI, inst.src2);
                emit_mov_imm32(RDX, p.bytes);
                emit_mov_imm32(RCX, p.castagnoli);
                emit_push(WIN_REG);
                emit_call_aligned(&crc32_software, 1);
                emit_pop(WIN_REG);
                invalidate_host_regs(CALLER_SAVED_MASK);
                int dest = alloc_reg_for(inst.dest, RAX);
                if (dest != RAX) emit_mov_reg(dest, RAX);
                set_vreg_reg(inst.dest, dest);
            }
            return 0;
        }
        case IROp::GUEST_PC_IMM:
            if (inst.dest) {
                const int dest = alloc_reg_for(inst.dest, -1);
                emit_mov_imm64(dest, inst.imm_value());
                note_host_reloc(HostReloc::GuestPc);
            }
            return 0;
        case IROp::IMM:
            if (inst.dest) {
                // A recording compile keeps constants that could be guest PCs
                // (wide_guest_pc) out of the fold and rematerialization paths
                // and emits them as imm64, the only form a relocation can patch.
                const bool wide = wide_guest_pc(inst.imm_value());
                if (inst.dest > 32 && inst.dest < 4096 && !wide)
                    jit_consts_.set(inst.dest, inst.imm_value());
                if (!wide && fold_ands_imm(cur_op_index_)) return 0;
                // Fold lookahead: when the immediately-following op folds
                // this constant into an x86 immediate form (dead src2), the
                // mov we'd emit here is dead code — skip it. The pre-scan
                // (BlockCompiler.cpp) only marks IMMs whose dest's ONLY read
                // is that foldable consumer, so the conditions here match
                // the consumer's fold guards EXACTLY (including the ALU
                // immediate's signed fit or unsigned AND case): a skipped mov whose
                // consumer then did NOT fold would leave the vreg unmapped
                // and the consumer's ensure_vreg would reload garbage.
                if (cur_op_index_ < fold_ahead_kind_.size() && !wide) {
                    uint8_t fa = fold_ahead_kind_[cur_op_index_];
                    if (fa == 4) return 0;  // the STORE_REG after this stores the immediate itself
                    if (fa == 1) {
                        const uint64_t bits = inst.imm_value();
                        const int64_t c = static_cast<int64_t>(bits);
                        if (static_cast<int64_t>(static_cast<int32_t>(c)) == c ||
                            (cur_insts_ && cur_op_index_ + 1 < cur_insts_->size() &&
                             unsigned_and_imm((*cur_insts_)[cur_op_index_ + 1].op, bits)))
                            return 0;
                    } else if (fa == 2 || fa == 3) {
                        return 0;
                    }
                }
                int d = alloc_reg_for(inst.dest, -1);
                if (wide) emit_mov_imm64(d, inst.imm_value());
                else emit_mov_const(d, inst.imm_value());
            }
            return 0;
        case IROp::MOV:
            if (inst.dest) {
                int s = ensure_vreg(inst.src1);
                int d = result_reg(inst.src1, s);
                if (d != s) {
                    emit_mov_reg(d, s);
                }
                set_vreg_reg(inst.dest, d);
            }
            return 0;
        // ── Binary ALU ops ──
        // Use src1 and src2 in whatever host regs they're already cached in.
        // Reuse dead scratch inputs before allocating a fresh result register.
        // This avoids the old "force everything into RAX/RCX" pattern that
        // caused massive stack spilling — values now stay in their host regs
        // across ALU ops, and the register allocator's caching actually pays
        // off.
        //
        // Commutative ops (ADD/AND/OR/XOR/MUL) can swap operands, so
        // dest == src2 is handled by computing in src2's reg. Non-commutative
        // ops (SUB) need a fresh reg when dest == src2 (because we'd lose
        // src2 before the subtraction).
        case IROp::ADD: case IROp::SUB: case IROp::AND:
        case IROp::OR:  case IROp::XOR: case IROp::MUL: {
            // LEA preserves host flags. Keep lazy NZCV across ADD and a
            // foldable SUB, avoiding materialization and its three spills.
            // Negating INT32_MIN does not fit LEA's signed displacement.
            // W-form fusion (zext32_fused_): 32-bit encodings; the next ZEXT
            // 32 then needs no instruction.
            const auto* folded_tst = inst.op == IROp::AND && cur_op_index_ >= 2 ?
                fold_ands_imm(cur_op_index_ - 2) : nullptr;
            const bool w32 = (folded_tst && !folded_tst->tst_params().sf) ||
                (cur_op_index_ < zext32_fused_.size() && zext32_fused_[cur_op_index_]);
            // A shift left for this op to scale (scaled_add_): any other
            // consumer gets the shifted value first.
            const bool scaled = scaled_vreg_ >= 0 && inst.op == IROp::ADD &&
                                inst.src2 == scaled_vreg_ && inst.src1 != inst.src2;
            if (scaled_vreg_ >= 0 && !scaled) materialize_scaled();
            bool lea_sub = false;
            if (inst.op == IROp::SUB && inst.dest != inst.src2 &&
                inst.src1 != inst.src2 && vreg_last_use_this_op(inst.src2)) {
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end()) {
                    int64_t c = static_cast<int64_t>(cit->second);
                    lea_sub = c > INT32_MIN && c <= INT32_MAX;
                }
            }
            // Every register below comes from the allocator, not fixed scratch.
            if (inst.op != IROp::ADD && !lea_sub) clobber_flags(false, /*preserve_gprs=*/true);
            // ── Constant-src2 immediate folding ──
            // If src2 is a block-local IMM constant (dead after this op and
            // not the dest), fold it into an x86 immediate form. Normally
            // the constant must survive sign-extension from imm32. A plain
            // AND with an unsigned 32-bit mask has no high bits in its
            // result, so a 32-bit AND can use the full immediate range.
            if (inst.dest != inst.src2 &&
                inst.src1 != inst.src2) {
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end() && vreg_last_use_this_op(inst.src2)) {
                    const uint64_t mask = cit->second;
                    const int64_t c = static_cast<int64_t>(mask);
                    const bool narrow_and = !folded_tst && unsigned_and_imm(inst.op, mask);
                    if (static_cast<int64_t>(static_cast<int32_t>(c)) == c || narrow_and) {
                        const int32_t imm = static_cast<int32_t>(c);
                        int kind = (inst.op == IROp::ADD) ? 0
                                : (inst.op == IROp::OR)  ? 1
                                : (inst.op == IROp::AND) ? 4
                                : (inst.op == IROp::SUB) ? 5 : 6;
                        kill_vreg(inst.src2);  // free the dead const vreg's reg
                        int s1 = ensure_vreg(inst.src1);
                        int d;
                        if (inst.dest == inst.src1) {
                            d = s1;
                        } else {
                            d = result_reg(inst.src1, s1);
                            if (d != s1 && inst.op != IROp::MUL &&
                                inst.op != IROp::ADD && !lea_sub) emit_mov_reg(d, s1);
                        }
                        alu_w32_ = w32 || narrow_and;  // encodings only; operands are set up
                        if (inst.op == IROp::MUL) {
                            // IMUL r64,r/m64,imm8/imm32 sign-extends its
                            // immediate; the fit check above is mandatory.
                            emit_alu_rex(d >= 8, false, s1 >= 8);
                            const bool byte_imm = imm >= -128 && imm <= 127;
                            emit_byte(byte_imm ? 0x6B : 0x69);
                            emit_byte(modrm(3, d & 7, s1 & 7));
                            if (byte_imm) emit_byte(static_cast<uint8_t>(imm));
                            else emit_u32(static_cast<uint32_t>(imm));
                        } else if (inst.op == IROp::ADD || lea_sub) {
                            if (flags_in_host_ || d != s1) {
                                emit_alu_rex(d >= 8, false, s1 >= 8);
                                emit_byte(0x8D);
                                emit_modrm_disp(d, s1, lea_sub ? -imm : imm);
                            } else emit_alu_imm(d, kind, imm);
                        } else emit_alu_imm(d, kind, imm);
                        alu_w32_ = false;
                        if (folded_tst) {
                            // AND and TEST in the same width set the same
                            // N/Z and clear V/C. Publish as for TST.
                            flags_in_host_ = true;
                            flags_match_pstate_ = false;
                            flags_from_sub_ = false;
                        }
                        if (inst.dest == inst.src1) {
                            vreg_dirty_[inst.dest] = true;
                            dirty_host_regs_ |= (1u << d);
                            vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
                        } else {
                            set_vreg_reg(inst.dest, d);
                        }
                        return 0;
                    }
                }
            }
            bool commutative = (inst.op != IROp::SUB);
            // Variant-2-safe operand ensure (2026-08-21 audit): the old
            // `s1 = ensure_vreg(src1); s2 = ensure_vreg(src2);` pair left
            // s1 stale whenever the second ensure Belady-evicted a
            // dead-after-this-op src1 (every alloc reg occupied) — the
            // emitter then read src2's register as src1. ensure_two_vregs
            // re-reads both homes after the last evicting call.
            int s1, s2;
            if (scaled && scaled_index_reg_ >= 0) {
                // The shifted operand never left its pin (see the SHL case): name it directly.
                s1 = ensure_vreg(inst.src1);
                s2 = scaled_index_reg_;
            } else {
                ensure_two_vregs(inst.src1, inst.src2, &s1, &s2);
            }
            int d;
            if (inst.op == IROp::ADD) {
                // dest == src1 computes in place (a pinned register's update must stay in its pin).
                if (inst.dest == inst.src2 || (inst.dest != inst.src1 && pin_for_dest(inst.dest) < 0 && inst.src2 > 32 &&
                    vreg_last_use_this_op(inst.src2) &&
                    !(pinned_host_regs_ & (1u << s2)))) d = s2;
                else d = result_reg(inst.src1, s1, s2 == s1 ? -1 : s2);
                alu_w32_ = w32;
                if (scaled) {
                    // lea d, [s1 + s2*2^n]: s2 holds the unshifted operand.
                    scaled_vreg_ = -1;
                    scaled_index_reg_ = -1;
                    const bool disp = (s1 & 7) == 5;
                    emit_alu_rex(d >= 8, s2 >= 8, s1 >= 8);
                    emit_byte(0x8D);
                    emit_byte(modrm(disp ? 1 : 0, d & 7, 4));
                    emit_byte(sib(static_cast<uint8_t>(scaled_shift_), s2 & 7, s1 & 7));
                    if (disp) emit_byte(0);
                } else if (flags_in_host_ || d != s1) {
                    // Allocatable registers exclude RSP. R12 is a valid
                    // SIB index with REX.X; R13 as base needs disp8=0.
                    const bool disp = (s1 & 7) == 5;
                    emit_alu_rex(d >= 8, s2 >= 8, s1 >= 8);
                    emit_byte(0x8D);
                    emit_byte(modrm(disp ? 1 : 0, d & 7, 4));
                    emit_byte(sib(0, s2 & 7, s1 & 7));
                    if (disp) emit_byte(0);
                } else emit_add_reg(d, s2);
                alu_w32_ = false;
                set_vreg_reg(inst.dest, d);
                return 0;
            }
            // emit_alu_op: emit `d = d op src` for the current inst.op.
            auto emit_alu_op = [&](int d, int src) {
                alu_w32_ = w32;
                switch (inst.op) {
                    case IROp::ADD: emit_add_reg(d, src); break;
                    case IROp::SUB: emit_sub_reg(d, src); break;
                    case IROp::AND: emit_and_reg(d, src); break;
                    case IROp::OR:  emit_or_reg(d, src);  break;
                    case IROp::XOR: emit_xor_reg(d, src); break;
                    case IROp::MUL: emit_imul_reg(d, src); break;
                    default: break;
                }
                alu_w32_ = false;
            };
            if (inst.dest == inst.src1) {
                // dest == src1: compute in s1 (in-place modify).
                d = s1;
                emit_alu_op(d, s2);
                vreg_dirty_[inst.dest] = true;
                dirty_host_regs_ |= (1u << d);
                vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
            } else if (inst.dest == inst.src2 && commutative) {
                // dest == src2, commutative: compute in s2 (swap operands).
                d = s2;
                emit_alu_op(d, s1);
                vreg_dirty_[inst.dest] = true;
                dirty_host_regs_ |= (1u << d);
                vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
            } else {
                // dest != src1 (and not the commutative src2 case):
                // Prefer a dead scratch input, otherwise preserve both
                // operands before moving src1 and applying the operation.
                if (commutative && inst.src2 > 32 &&
                    vreg_last_use_this_op(inst.src2) &&
                    !(pinned_host_regs_ & (1u << s2))) {
                    d = s2;
                    emit_alu_op(d, s1);
                } else {
                    d = result_reg(inst.src1, s1, s2 == s1 ? -1 : s2);
                    if (d != s1) emit_mov_reg(d, s1);
                    emit_alu_op(d, s2);
                }
                set_vreg_reg(inst.dest, d);
            }
            return 0;
        }
        case IROp::SHL: case IROp::SHR:
        case IROp::SAR: case IROp::ROR: {
            // A 64-bit `lsl #1..3` read only by the next ADD becomes that
            // ADD's index scale (scaled_add_): the result vreg takes the
            // register the shift would have worked in, without the shift,
            // and host flags stay as they are.
            if (inst.op == IROp::SHL && cur_op_index_ < scaled_add_.size() &&
                scaled_add_[cur_op_index_] && inst.dest != inst.src2 && inst.src1 != inst.src2 &&
                inst.gpr_shift_params().width != 32) {
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end() && vreg_last_use_this_op(inst.src2) &&
                    cit->second >= 1 && cit->second <= 3) {
                    const int count = static_cast<int>(cit->second);
                    kill_vreg(inst.src2);
                    const int s1 = ensure_vreg(inst.src1);
                    if (inst.src1 <= 30 && arch_pin_[inst.src1] == s1) {
                        // A pinned guest register is already in a register the ADD can name as its
                        // SIB index, and the pin survives until then: no copy. The result vreg stays
                        // unmapped, since its only reader is the ADD (scaled_add_). materialize_scaled()
                        // copies the pin out if the ADD does not take it after all.
                        drop_vreg(inst.dest);
                        scaled_vreg_ = inst.dest;
                        scaled_shift_ = count;
                        scaled_index_reg_ = s1;
                        return 0;
                    }
                    const int d = result_reg(inst.src1, s1);
                    if (d != s1) emit_mov_reg(d, s1);
                    set_vreg_reg(inst.dest, d);
                    scaled_vreg_ = inst.dest;
                    scaled_shift_ = count;
                    scaled_index_reg_ = -1;
                    return 0;
                }
            }
            const auto emit_bmi2_shift = [&](int d, int value, int count) {
                const int pp = inst.op == IROp::SHL ? 1 : inst.op == IROp::SAR ? 2 : 3;
                // VEX.0F38 F7 /r, inverted R/B and vvvv (the count).
                emit_byte(0xC4);
                emit_byte(0x42 | (d < 8 ? 0x80 : 0) | (value < 8 ? 0x20 : 0));
                emit_byte((inst.gpr_shift_params().width == 32 ? 0 : 0x80) | ((count ^ 15) << 3) | pp);
                emit_byte(0xF7);
                emit_byte(modrm(3, d, value));
            };
            // SHL would force live NZCV out of RFLAGS. SHLX leaves it intact for
            // a following select or branch. Only reuse a consumed scratch value
            // and an unused count register: allocating here could evict the input.
            if (inst.op == IROp::SHL && flags_in_host_ && has_bmi2() && !dbg().no_bmi2_shift &&
                inst.gpr_shift_params().width != 32 && inst.dest > 32 && inst.dest < 4096 &&
                inst.dest != inst.src1 && inst.dest != inst.src2 && inst.src1 != inst.src2 &&
                inst.src1 > 32 && inst.src1 < 4096 && inst.src1 <= max_vreg_ &&
                vreg_last_use_this_op(inst.src1) && vreg_last_use_this_op(inst.src2)) {
                const auto imm = jit_consts_.find(inst.src2);
                const int value = vreg_home_[inst.src1];
                if (imm != jit_consts_.end() && imm->second >= 4 && imm->second < 64 &&
                    value >= 0 && reg_vreg_[value] == inst.src1 && !(pinned_host_regs_ & (1u << value))) {
                    for (int count : ALLOC_REGS) {
                        if (reg_vreg_[count] != -1 || (pinned_host_regs_ & (1u << count))) continue;
                        kill_vreg(inst.src2);
                        emit_mov_imm32_zext(count, static_cast<uint32_t>(imm->second));
                        emit_bmi2_shift(value, value, count);
                        set_vreg_reg(inst.dest, value);
                        return 0;
                    }
                }
            }
            // ── Constant-count immediate shift ──
            // If src2 is a block-local IMM constant (dead after this op and
            // not the dest), emit `shl/shr/sar/ror r, imm8` and skip the
            // RCX/CL dance entirely. Counts are masked mod 64 (mod 32 for
            // all W-form shifts and rotates) exactly as the CL path does.
            if (inst.dest != inst.src2 && inst.src1 != inst.src2) {
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end() && vreg_last_use_this_op(inst.src2)) {
                    uint64_t cnt = cit->second;
                    // The immediate form uses only allocated registers, not fixed CL.
                    clobber_flags(false, /*preserve_gprs=*/true);
                    kill_vreg(inst.src2);
                    int s1 = ensure_vreg(inst.src1);
                    int d;
                    if (inst.dest == inst.src1) {
                        d = s1;
                    } else {
                        d = result_reg(inst.src1, s1);
                    }
                    const bool is_32bit = inst.gpr_shift_params().width == 32;
                    const uint8_t count = static_cast<uint8_t>(cnt & (is_32bit ? 0x1F : 0x3F));
                    // Only replace the copy plus rotate. A same-register
                    // ROR is shorter; a zero count keeps the old W-write rule.
                    const bool rorx = d != s1 && count && inst.op == IROp::ROR &&
                                      has_bmi2() && !dbg().no_rorx;
                    if (d != s1 && !rorx) emit_mov_reg(d, s1);
                    int kind = (inst.op == IROp::SHL) ? 4
                             : (inst.op == IROp::SHR) ? 5
                             : (inst.op == IROp::SAR) ? 7 : 1;
                    if (rorx) {
                        emit_rorx_imm(d, s1, !is_32bit, count);
                    } else if (is_32bit) {
                        // 32-bit op: count mod 32 (ARM W-shift semantics),
                        // 32-bit form (no REX.W) so upper container zeroes.
                        if (count) {  // shl/shr/sar/ror r32d, imm8
                            if (d >= 8) emit_byte(0x41);
                            emit_byte(0xC1); emit_byte(modrm(3, kind, d & 7)); emit_byte(count);
                        } else if (cur_op_index_ < zext32_fused_.size() && zext32_fused_[cur_op_index_]) {
                            // A skipped shift still owes its fused zero extension.
                            if (d >= 8) emit_byte(0x45);
                            emit_byte(0x89); emit_byte(modrm(3, d & 7, d & 7));
                        }
                    } else {
                        emit_shift_imm8(d, kind, count);
                    }
                    if (inst.dest == inst.src1) {
                        vreg_dirty_[inst.dest] = true;
                        dirty_host_regs_ |= (1u << d);
                        vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
                    } else {
                        set_vreg_reg(inst.dest, d);
                    }
                    return 0;
                }
            }
            clobber_flags();
            // BMI2 takes the count directly from a register and masks it to
            // five or six bits according to width. ROR still needs CL.
            if (inst.op != IROp::ROR && has_bmi2() && !dbg().no_bmi2_shift) {
                int value, count;
                ensure_two_vregs(inst.src1, inst.src2, &value, &count);
                const int d = result_reg(inst.src1, value, value == count ? -1 : count);
                emit_bmi2_shift(d, value, count);
                set_vreg_reg(inst.dest, d);
                return 0;
            }
            // x86 variable shifts use CL for the count. We force src2 into
            // RCX (clobbering its previous occupant), but leave src1 in
            // whatever reg it's cached in. dest is computed in src1's reg
            // when dest == src1, else in a fresh reg excluding src1 and RCX.
            int s1 = ensure_vreg(inst.src1);
            // If s1 is in RCX, move it elsewhere first so forcing src2 into
            // RCX doesn't lose src1.
            if (s1 == RCX) {
                // excl2 = RCX must stay intact (tmp receives s1 moved OUT of
                // RCX); excl1 = -1 (no in-place-safe operand here).
                int tmp = alloc_reg_excluding(-1, RCX);
                emit_mov_reg(tmp, RCX);
                reg_vreg_[RCX] = -1;
                vreg_home_[inst.src1] = tmp;
                reg_vreg_[tmp] = inst.src1;
                vreg_last_use_[inst.src1] = ++regalloc_lru_counter_;
                if (vreg_dirty_[inst.src1]) {
                    dirty_host_regs_ &= ~(1u << RCX);
                    dirty_host_regs_ |= (1u << tmp);
                }
                s1 = tmp;
            }
            // Force src2 into RCX (evict current occupant if any).
            force_vreg_to_reg(inst.src2, RCX);
            // x86 shifts/rotates already mask the count to 5/6 bits.
            // Preserve RCX: it still holds src2's cached, possibly live
            // value (zstd packs Huffman bits above the count in this value).
            auto emit_shift = [&](int d) {
                bool is_32bit = (inst.gpr_shift_params().width == 32);
                int kind = (inst.op == IROp::SHL) ? 4
                         : (inst.op == IROp::SHR) ? 5
                         : (inst.op == IROp::SAR) ? 7 : 1;
                if (is_32bit) {
                    // 32-bit op: ARM LSLV/LSRV/ASRV/RORV take the count mod
                    // 32, so mask CL to 5 bits and use the 32-bit form (no
                    // REX.W) — it also zeroes the upper container, matching
                    // AArch64 W-write semantics. (A 64-bit shift masked to
                    // 6 bits silently miscompiles counts >= 32: glibc
                    // _int_malloc's binmap `lsl w8,w2,w8` with bin 107
                    // produced 0 instead of 0x800 → shredded guest heap.)
                    emit_rex_if_needed(false, false, d >= 8);
                    emit_byte(0xD3);
                    emit_byte(modrm(3, kind, d & 7));
                } else {
                    emit_shift_cl(d, kind);
                }
            };
            int d;
            if (inst.dest == inst.src1) {
                d = s1;
                emit_shift(d);
                vreg_dirty_[inst.dest] = true;
                dirty_host_regs_ |= (1u << d);
                vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
            } else {
                d = alloc_reg_excluding(s1, RCX);
                if (d != s1) emit_mov_reg(d, s1);
                emit_shift(d);
                set_vreg_reg(inst.dest, d);
            }
            return 0;
        }
        case IROp::NOT: {
            clobber_flags();
            int s = ensure_vreg(inst.src1);
            int d = result_reg(inst.src1, s);
            if (d != s) emit_mov_reg(d, s);
            alu_w32_ = cur_op_index_ < zext32_fused_.size() && zext32_fused_[cur_op_index_];
            emit_not_reg(d);
            alu_w32_ = false;
            set_vreg_reg(inst.dest, d);
            return 0;
        }
        case IROp::NEG: {
            clobber_flags();
            int s = ensure_vreg(inst.src1);
            int d = result_reg(inst.src1, s);
            if (d != s) emit_mov_reg(d, s);
            emit_neg_reg(d);
            set_vreg_reg(inst.dest, d);
            return 0;
        }
        case IROp::SEXT: {
            int bits = inst.sext_bits();
            // MOVSX/MOVSXD extend in one instruction and keep RFLAGS (lazy
            // NZCV survives); other widths use the shift pair.
            const bool movsx = bits == 8 || bits == 16 || bits == 32;
            if (!movsx) clobber_flags();  // shifts clobber RFLAGS
            int s = ensure_vreg(inst.src1);
            int d = result_reg(inst.src1, s);
            if (cur_op_index_ > 0 && sext_load_done_ == cur_op_index_ - 1) {
                // The load before this op already extended (sext_load_).
                if (d != s) emit_mov_reg(d, s);
            } else if (movsx) {
                // A REX prefix is always present, so byte sources 4-7 are
                // SPL..DIL. Fused with a following ZEXT 32 (8/16-bit only),
                // MOVSX r32 extends into bits 31:0 and clears bits 63:32.
                const bool w32 = bits != 32 && cur_op_index_ < zext32_fused_.size() &&
                                 zext32_fused_[cur_op_index_];
                emit_byte(rex(!w32, d >= 8, false, s >= 8));
                if (bits == 32) {
                    emit_byte(0x63);                           // movsxd r64, r/m32
                } else {
                    emit_byte(0x0F); emit_byte(bits == 8 ? 0xBE : 0xBF);  // movsx r64, r/m8|16
                }
                emit_byte(modrm(3, d & 7, s & 7));
            } else {
                if (d != s) emit_mov_reg(d, s);
                if (bits < 64) {
                    int sh = 64 - bits;
                    emit_shift_imm8(d, 4, sh);
                    emit_shift_imm8(d, 7, sh);
                }
            }
            set_vreg_reg(inst.dest, d);
            return 0;
        }
        case IROp::ZEXT: {
            int bits = inst.zext_bits();
            // MOV r32 and MOVZX zero-extend without touching RFLAGS.
            if (bits < 64 && bits != 32 && bits != 16 && bits != 8) clobber_flags();
            int s = ensure_vreg(inst.src1);
            int d = result_reg(inst.src1, s);
            const bool fused = cur_op_index_ > 0 && cur_op_index_ - 1 < zext32_fused_.size() &&
                               zext32_fused_[cur_op_index_ - 1];
            if (bits == 32 && fused && d == s) {
                // The preceding ALU op wrote its 32-bit form: already clear.
            } else if (bits == 32) {
                // mov e_d, e_s zero-extends to 64 bits.
                if (d >= 8 || s >= 8) emit_byte(rex(false, s >= 8, false, d >= 8));
                emit_byte(0x89); emit_byte(modrm(3, s & 7, d & 7));
            } else if (bits == 16 || bits == 8) {
                // movzx r32, r/m16|8; a REX prefix (even 0x40) makes byte
                // sources 4-7 SPL..DIL rather than AH..BH.
                emit_byte(rex(false, d >= 8, false, s >= 8));
                emit_byte(0x0F); emit_byte(bits == 8 ? 0xB6 : 0xB7);
                emit_byte(modrm(3, d & 7, s & 7));
            } else {
                if (d != s) emit_mov_reg(d, s);
                if (bits < 64) {
                    // Other widths: AND with a mask in a scratch register.
                    int tmp = alloc_reg_excluding(-1, d);
                    emit_mov_imm64(tmp, (1ULL << bits) - 1);
                    emit_and_reg(d, tmp);
                }
            }
            set_vreg_reg(inst.dest, d);
            return 0;
        }
        case IROp::CLZ: {
            // lzcnt rax, rax overwrites RAX, destroying src1's cached value. If src1 is a scratch vreg holding a snapshot
            // of an arch reg (from LOAD_REG), later readers would reload from an uninitialized stack slot. So, as for REV64,
            // allocate a separate dest reg and copy src1 there BEFORE lzcnt: a dirty src1 must be spilled, never dropped from
            // vreg_home_/vreg_dirty_.
            clobber_flags();  // lzcnt doesn't clobber flags, but sub does (32-bit path)
            force_vreg_to_reg(inst.src1, RAX);
            int d = alloc_reg_for(inst.dest, RAX);
            if (d != RAX) {
                emit_mov_reg(d, RAX);  // copy src1 to d, preserving src1 in RAX
            }
            // CLZ Wd reads only Wn: drop bits[63:32] (mov r32, r32) so the
            // 64-bit count minus 32 below is exact even when Xn's upper
            // half is non-zero.
            if (inst.clz_params().bits == 32) {
                if (d >= 8) emit_byte(0x45);
                emit_byte(0x89); emit_byte(modrm(3, d & 7, d & 7));
            }
            emit_clz64_reg(d);
            // For 32-bit CLZ: the count covers 64 bits.
            // ARM 32-bit CLZ should only count the lower 32 bits.
            // Subtract 32 to account for the upper 32 zero bits.
            if (inst.clz_params().bits == 32) {
                // sub d, 32 (use the right encoding for d >= R8)
                if (d >= 8) emit_byte(0x49); else emit_byte(0x48);
                emit_byte(0x83); emit_byte(0xE8 | (d & 7)); emit_byte(0x20);
                // mov e_d, e_d (zero-extend to 64 bits)
                if (d >= 8) emit_byte(0x45);
                emit_byte(0x89); emit_byte(modrm(3, d&7, d&7));
            }
            // dest is already cached in d (via alloc_reg_for) and marked dirty.
            return 0;
        }
        case IROp::REV64: {
            // Force src1 into RAX (properly evicts old RAX occupant).
            force_vreg_to_reg(inst.src1, RAX);
            // bswap modifies RAX in place, which destroys v(src1)'s value. If dest != src1, src1's value must be preserved for
            // later readers: allocate a separate dest reg and copy src1 there BEFORE bswap, so src1 stays cached in RAX (or gets
            // reloaded from cpu.regs[]/stack later). Storing the bswapped RAX straight into dest would clear src1's dirty flag
            // without spilling it when src1 is a scratch vreg (v > 31), and a later force_vreg_to_reg(src1) would load an
            // uninitialized stack slot (it made jit_simd.elf's `cmp w0, w5` compute wrong flags).
            int d = alloc_reg_for(inst.dest, RAX);
            if (d != RAX) {
                // Copy src1 to d, then bswap d (preserving src1 in RAX).
                emit_mov_reg(d, RAX);
            }
            // bswap d (in-place if d == RAX, or the copy if d != RAX).
            if (inst.rev64_params().bits == 32) {
                // 32-bit bswap: 0F C8+r (no REX.W). REX.B if d >= 8.
                if (d >= 8) emit_byte(0x41);
                emit_byte(0x0F); emit_byte(0xC8 + (d & 7));
                // Zero-extend 32-bit result to 64 bits.
                emit_rex_if_needed(d>=8, false, d>=8);
                emit_byte(0x89); emit_byte(modrm(3, d&7, d&7));
            } else {
                // 64-bit bswap: REX.W 0F C8+r.
                emit_bswap_reg(d);
            }
            // dest is already cached in d (via alloc_reg_for) and marked dirty.
            return 0;
        }
        case IROp::CSEL: {
            const CselParams cp = inst.csel_params();
            // Native CSEL/CSINC/CSINV/CSNEG via CMOVcc (2026-08-21).
            //
            // Semantics:
            //   CSEL  Rd = cond ? Rn : Rm
            //   CSINC Rd = cond ? Rn : (Rm + 1)
            //   CSINV Rd = cond ? Rn : ~Rm
            //   CSNEG Rd = cond ? Rn : -Rm
            //
            // Strategy (register-resident, no full flush):
            //   1. Ensure flags in host RFLAGS (targeted FLAGS3 flush when
            //      loading from pstate — preserves vregs in every other reg,
            //      BRCOND/CCMP precedent; the old flush_all_vregs+
            //      invalidate_all_vregs evicted everything and made every
            //      CSEL in a loop body nuke the register cache).
            //   2. Ensure both operands in their own registers
            //      (ensure_two_vregs — variant-2-safe) — no RAX/RCX staging.
            //   3. d = fresh reg excluding both operands; compute the ELSE
            //      value into d (mov/lea/not/neg). CSINC uses LEA (flags-
            //      free); CSINV/CSNEG pushfq/popfq around the transform.
            //   4. cmovcc d, s1 — cond TRUE selects the then-value. CMOV
            //      reads RFLAGS without modifying them.
            //   5. HI/LS carry inversion: cmc before the cmovcc and a
            //      RESTORING cmc after (the old emitter never restored CF —
            //      a later flag consumer or the epilogue materialize would
            //      see the flipped carry when flags were already in host).
            //
            // Carry polarity: arm_cond_to_x86() assumes SUB convention
            // (ARM C = NOT x86 CF). When flags came from ADD/TST
            // (carry_is_direct), CS/CC need swapped mapping, HI/LS need cmc.
            // If we loaded flags from pstate, the flags in pstate are
            // already correct and the epilogue should NOT re-materialize.
            // If we didn't load (flags were already in host), the epilogue
            // must still materialize them.
            bool loaded_from_pstate = !flags_in_host_;
            // Direct-carry HI/LS (flags from ADD/TST still in host): the
            // resolver's cmc mapping assumes the SUB convention — cmc+JA
            // would compute the INVERTED selection. The old full-flush
            // emitter got this right for free (it always reloaded flags
            // from pstate, which normalizes CF). Round-trip via pstate
            // here: materialize the in-host flags, then the normal load
            // path below re-establishes them with SUB convention.
            if (flags_in_host_ && !flags_from_sub_ &&
                (cp.cond & 0xE) == 0x8) {
                materialize_flags_to_pstate();  // sets flags_in_host_ = false
                loaded_from_pstate = true;      // pstate is now current; the
                                                // epilogue must NOT re-materialize
            }
            if (!flags_in_host_) {
                constexpr uint16_t FLAGS3 =
                    (1u << RAX) | (1u << RCX) | (1u << RDX);
                flush_dirty_host_regs(FLAGS3);
                flush_scratch_host_regs(FLAGS3);
                emit_load_flags_from_pstate();
                invalidate_host_regs(FLAGS3);
                flags_in_host_ = true; flags_match_pstate_ = false;
                flags_from_sub_ = true;  // CF is now in SUB convention
            }
            // Resolve condition code. With flags_from_sub_=true (SUB convention,
            // whether originally from SUB or normalized after loading),
            // resolve_arm_cond_with_carry uses the default mapping.
            bool need_cmc = false;
            uint8_t cc = resolve_arm_cond_with_carry(cp.cond, need_cmc);
            // W-form fusion: the next op is a ZEXT 32 reading only this result.
            const bool w32 = cur_op_index_ < zext32_fused_.size() && zext32_fused_[cur_op_index_];
            auto finish = [&](int d) {
                // A scratch value stays in d until it is spilled or dies; an
                // architectural destination is committed eagerly.
                if (inst.dest <= 31) store_reg_to_vreg(inst.dest, d);
                set_vreg_reg(inst.dest, d);
                // If we loaded flags from pstate, clear flags_in_host_ so the
                // epilogue doesn't re-materialize. The flags in pstate are
                // already correct (CSEL doesn't modify flags). Re-materializing
                // with the loaded x86 flags would corrupt the C flag: the load
                // inverted CF based on the from_sub bit, and materialize(false)
                // would set ARM C = x86 CF (the inverted value), losing the C.
                // If flags were already in host (not loaded), keep flags_in_host_
                // so the epilogue materializes them normally.
                if (loaded_from_pstate) flags_in_host_ = false;
            };
            // CSET (cond ? 1 : 0, either way round): setcc + movzx, no operand
            // registers. The fold-lookahead pre-scan (BlockCompiler.cpp) skips
            // the IMMs feeding this form, so the test must stay exactly
            // "both operands XZR or block constants, values 0 and 1".
            uint64_t c1 = 0, c2 = 0;
            if (inst.op == IROp::CSEL && csel_const(inst.src1, c1) &&
                csel_const(inst.src2, c2) && c1 <= 1 && c2 <= 1 && c1 != c2) {
                const int d = alloc_reg();
                const uint8_t scc = c1 == 1 ? cc : static_cast<uint8_t>(cc ^ 1);
                if (need_cmc) emit_byte(0xF5);  // invert CF for HI/LS
                // setcc r8: a REX prefix (even 0x40) selects SPL..DIL, not AH..BH.
                if (d >= 4) emit_byte(rex(false, false, false, d >= 8));
                emit_byte(0x0F); emit_byte(0x90 + scc); emit_byte(modrm(3, 0, d & 7));
                if (need_cmc) emit_byte(0xF5);  // restore CF for later consumers
                // movzx r32, r8 clears bits 63:8 without touching RFLAGS.
                if (d >= 4) emit_byte(rex(false, d >= 8, false, d >= 8));
                emit_byte(0x0F); emit_byte(0xB6); emit_byte(modrm(3, d & 7, d & 7));
                finish(d);
                return 0;
            }
            // Operands in their own registers (XZR = vreg 32 → immediate 0).
            const bool z1 = (inst.src1 == 32);
            const bool z2 = (inst.src2 == 32);
            int s1 = -1, s2 = -1;
            if (!z2) s2 = ensure_vreg(inst.src2);
            if (!z1 && !z2) {
                ensure_two_vregs(inst.src1, inst.src2, &s1, &s2);
            } else if (!z1) {
                s1 = ensure_vreg(inst.src1);
            }
            // Fresh dest reg excluding both operand regs (variant-2-safe:
            // alloc after both ensures, afab35d contract).
            int d = alloc_reg_excluding(z1 ? -1 : s1, z2 ? -1 : s2);
            // XZR then-value needs a zero REGISTER (cmov has no immediate).
            // It must not take s2's register: an src2 that dies here scores
            // as the best eviction, and the else-value copy below reads s2.
            if (z1) {
                s1 = alloc_reg_excluding(d, z2 ? -1 : s2);
                emit_mov_imm32_zext(s1, 0);
            }
            // Else-value into d.
            if (z2) emit_mov_imm32_zext(d, 0);
            else if (d != s2) emit_mov_reg(d, s2);
            if (inst.op == IROp::CSINC) {
                // lea 1(d), d — flags-free increment.
                emit_byte(rex(true, d >= 8, false, d >= 8));
                emit_byte(0x8D);
                emit_modrm_disp(d, d, 1);
            } else if (inst.op == IROp::CSINV || inst.op == IROp::CSNEG) {
                emit_pushfq();
                if (inst.op == IROp::CSINV) emit_not_reg(d);
                else emit_neg_reg(d);
                emit_popfq();
            }
            if (need_cmc) emit_byte(0xF5);  // invert CF for HI/LS
            // cmovcc d, s1: [REX.W] 0F 4x /r — dest d in the REG field,
            // source s1 in r/m (REX.R=d, REX.B=s1; cc same as jcc). The 32-bit
            // form (W-form fusion) clears bits 63:32 whether or not it moves.
            if (!w32 || d >= 8 || s1 >= 8) emit_byte(rex(!w32, d >= 8, false, s1 >= 8));
            emit_byte(0x0F);
            emit_byte(0x40 + cc);
            emit_byte(modrm(3, d & 7, s1 & 7));
            if (need_cmc) emit_byte(0xF5);  // restore CF for later consumers
            finish(d);
            return 0;
        }
        // These are very common (SXTB/SXTH/SXTW/UXTB/UXTH/UXTW/LSL/LSR/
        // ASR/SBFIZ/UBFIZ/BFI/BFXIL) and falling back to CALL_INTERP
        // for each one is both slow and a source of correctness bugs
        // (the interp call's PC-change check can cause spurious block
        // exits). Implement them directly.
        //
        // ARM64 bitfield semantics (width W = 32 or 64):
        //   SBFM Rd, Rn, #immr, #imms:
        //     R = ROR(Rn, immr)  (rotate right by immr)
        //     if imms < immr:  Rd = sign_extend(R[W-1:imms], imms+1 bits)
        //     else:            Rd = sign_extend(R[imms:0], imms-immr+1 bits)
        //   UBFM Rd, Rn, #immr, #imms:
        //     R = ROR(Rn, immr)
        //     if imms < immr:  Rd = zero_extend(R[imms:0], imms+1 bits)
        //     else:            Rd = R[imms:0] zero-extended (i.e. extract)
        //   BFM Rd, Rn, #immr, #imms:
        //     inserts Rn's bits into Rd (preserve outside bits)
        //   EXTR Rd, Rn, Rm, #imms:
        //     Rd = (Rn:Rm) >> imms
        case IROp::SBFM: case IROp::UBFM: {
            const BfParams bp = inst.bf_params();
            int width = bp.sf ? 64 : 32;
            int immr = bp.immr;
            int imms = bp.imms;
            // The result stays a dirty cached dest in the register the op
            // worked in; it is spilled only if a later clobber or block exit
            // needs its memory home, as LOAD_MEM already does. Nothing else
            // is flushed, so vregs cached in other registers survive the op.
            clobber_flags();  // shifts/ands clobber RFLAGS
            // Work in the allocator's choice of register (the source's own when
            // it dies here), so no fixed register is evicted: a bitfield op
            // pinned to RAX forced a spill/reload pair of whatever lived there.
            const int s1 = ensure_vreg(inst.src1);
            int d;
            if (inst.dest == inst.src1) {
                d = s1;
            } else {
                d = result_reg(inst.src1, s1);
            }
            // A zero-extended field above bit 0 that is not a plain shift (ubfx) is `rorx d, s1, lsb` then a mask when BMI2
            // is there: the rotate writes a third register, so the source needs no copy first.
            const int field_len = imms - immr + 1;
            const bool rorx_extract = d != s1 && inst.op == IROp::UBFM && immr > 0 && imms >= immr &&
                                      imms != (width == 64 ? 63 : 31) && field_len <= 31 && has_bmi2() && !dbg().no_rorx;
            if (d != s1 && !rorx_extract) emit_mov_reg(d, s1);
            // The source is in `d` and the result stays there. 32-bit forms
            // use 32-bit instructions, which ignore the input's upper half and
            // zero the output's. Immediate shifts only: a rotate through CL
            // and a materialized mask cost five instructions for a ubfx.
            const int top = width - 1;  // sign-bit position
            auto shift_imm = [&](int kind, int n) {
                if (n <= 0) return;
                if (width == 32) {
                    if (d >= 8) emit_byte(0x41);
                    emit_byte(0xC1); emit_byte(modrm(3, kind, d & 7)); emit_byte(static_cast<uint8_t>(n));
                } else {
                    emit_shift_imm8(d, kind, static_cast<uint8_t>(n));
                }
            };
            auto shl_imm = [&](int n) { shift_imm(4, n); };
            auto shr_imm = [&](int n) { shift_imm(5, n); };
            auto sar_imm = [&](int n) { shift_imm(7, n); };
            // Keep the low `bits` bits of d and clear the rest (1 <= bits <= width).
            auto keep_low = [&](int bits) {
                if (bits >= 64) return;
                const uint8_t both = d >= 8 ? 0x05 : 0x00;  // REX.R | REX.B
                if (bits == 32) {                                   // mov r32, r32
                    if (d >= 8) emit_byte(0x45);
                    emit_byte(0x89); emit_byte(modrm(3, d & 7, d & 7));
                } else if (bits == 8 || bits == 16) {               // movzx r32, r8/r16
                    // Always a REX prefix: without one, registers 4..7 mean AH..BH.
                    emit_byte(static_cast<uint8_t>(0x40 | both));
                    emit_byte(0x0F); emit_byte(bits == 8 ? 0xB6 : 0xB7);
                    emit_byte(modrm(3, d & 7, d & 7));
                } else if (bits < 32) {                             // and r32, imm32
                    if (d >= 8) emit_byte(0x41);
                    emit_byte(0x81); emit_byte(modrm(3, 4, d & 7));
                    emit_u32(static_cast<uint32_t>((1ULL << bits) - 1));
                } else {                                            // 33..63 bits
                    emit_shift_imm8(d, 4, static_cast<uint8_t>(64 - bits));
                    emit_shift_imm8(d, 5, static_cast<uint8_t>(64 - bits));
                }
            };
            const bool sign = inst.op == IROp::SBFM;
            if (imms >= immr) {
                // Extract the field [imms:immr] and zero- or sign-extend it.
                const int flen = imms - immr + 1;
                if (!sign) {
                    if (immr == 0) keep_low(flen);          // uxtb/uxth/ubfx at bit 0 (flen == width: a move)
                    else if (imms == top) shr_imm(immr);    // lsr
                    else if (flen <= 31) {
                        if (rorx_extract) {
                            emit_rorx_imm(d, s1, width == 64, static_cast<uint8_t>(immr));
                        } else {
                            shr_imm(immr);
                        }
                        keep_low(flen);
                    }
                    else { shl_imm(top - imms); shr_imm(top - imms + immr); }
                } else if (imms == top) {
                    if (immr == 0) { if (width == 32) keep_low(32); }  // a move
                    else sar_imm(immr);                              // asr
                } else {
                    const int flen = imms + 1;
                    if (immr == 0 && (flen == 8 || flen == 16 || (flen == 32 && width == 64))) {
                        // sxtb/sxth/sxtw: one MOVSX/MOVSXD instead of the
                        // shift pair. The REX prefix is always present, so a
                        // byte source 4-7 is SPL..DIL; the r32 form clears
                        // bits 63:32 as every 32-bit result here must.
                        emit_byte(rex(width == 64, d >= 8, false, d >= 8));
                        if (flen == 32) emit_byte(0x63);
                        else { emit_byte(0x0F); emit_byte(flen == 8 ? 0xBE : 0xBF); }
                        emit_byte(modrm(3, d & 7, d & 7));
                    } else {
                        // Put the field's top bit in the sign position, then shift
                        // it back down with sign fill (sbfx).
                        shl_imm(top - imms);
                        sar_imm(top - imms + immr);
                    }
                }
            } else {
                // Insert: the low imms+1 bits move up to bit (width - immr)
                // (lsl, ubfiz, sbfiz); bits shifted past the top are dropped.
                const int sh = width - immr;
                if (!sign) {
                    // Bits above the field and below immr would land above it.
                    // For a plain lsl (imms + 1 == immr) there are none.
                    if (imms + 1 != immr) keep_low(imms + 1);
                    shl_imm(sh);
                } else {
                    // Sign-extend the field, then place it: field top to the sign
                    // bit, then back down by immr - 1 - imms (zero fill below).
                    shl_imm(top - imms);
                    sar_imm(immr - 1 - imms);
                }
            }
            if (inst.dest == inst.src1) {
                vreg_dirty_[inst.dest] = true;
                dirty_host_regs_ |= (1u << d);
                vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
            } else {
                set_vreg_reg(inst.dest, d);
            }
            return 0;
        }
        // Defensive fallback: BFM is normally decomposed to SHL+SHR+
        // OR+AND+OR in Integer.cpp. Falls back to interpreter.
        case IROp::BFM: {
            emit_call_interp(inst.arm_pc, false);
            return 0;
        }
        // Defensive fallback: EXTR is normally decomposed to SHL+SHR+OR
        // in Integer.cpp. Falls back to interpreter.
        case IROp::EXTR: {
            emit_call_interp(inst.arm_pc, false);
            return 0;
        }
        // Defensive fallback: RBIT/REV16/REV32 are decomposed to SWAR
        // shift/mask patterns in Integer.cpp, and CLS to SAR+XOR+
        // CLZ+SUB. Falls back to interpreter if re-emitted.
        case IROp::RBIT: case IROp::CLS: case IROp::REV16: case IROp::REV32:
            emit_call_interp(inst.arm_pc, false);
            kill_vreg(inst.dest);
            {
                int d = alloc_reg();
                int rd = static_cast<int>(inst.swar_rd());
                emit_load_arm(d, rd);
                set_vreg_reg(inst.dest, d);
            }
            return 0;
        case IROp::CCMP: {
            // CCMP/CCMN: if cond then NZCV = flags of rn - rm [CCMP] or rn + rm
            // [CCMN], else NZCV = the instruction's immediate. Both paths leave
            // the result in host RFLAGS (flags_in_host_) for the consumer, with
            // the operands wherever the allocator holds them: no fixed RAX/RCX
            // homes and no NZCV store. Every allocation happens before the
            // branch, so both paths end with the same register state; the
            // instructions between the condition and the jcc are flag-neutral
            // moves.
            const CcmpParams cp = inst.ccmp_params();
            const bool is_sub = cp.is_sub;
            const bool is_32 = !cp.sf;
            const bool always = (cp.cond & 0xE) == 0xE;  // AL and NV are both true
            // A single-flag condition tests its bit of cpu.nzcv_host when the
            // flags are in memory (BRCOND's form; the stored C bit is NOT ARM C).
            uint32_t direct_mask = 0;
            bool direct_true_if_set = false;
            if (!flags_in_host_) {
                switch (cp.cond & 0xF) {
                    case 0: direct_mask = kHostZ; direct_true_if_set = true;  break;  // EQ
                    case 1: direct_mask = kHostZ; direct_true_if_set = false; break;  // NE
                    case 2: direct_mask = kHostC; direct_true_if_set = false; break;  // CS
                    case 3: direct_mask = kHostC; direct_true_if_set = true;  break;  // CC
                    case 4: direct_mask = kHostN; direct_true_if_set = true;  break;  // MI
                    case 5: direct_mask = kHostN; direct_true_if_set = false; break;  // PL
                    case 6: direct_mask = kHostV; direct_true_if_set = true;  break;  // VS
                    case 7: direct_mask = kHostV; direct_true_if_set = false; break;  // VC
                    default: break;
                }
            }
            if (!flags_in_host_ && !always && !direct_mask) {
                // Two-flag conditions reload RFLAGS; the load clobbers only RAX.
                flush_dirty_host_regs(1u << RAX);
                flush_scratch_host_regs(1u << RAX);
                emit_load_flags_from_pstate();
                invalidate_host_regs(1u << RAX);
                flags_in_host_ = true;
                flags_from_sub_ = true;
            }
            bool need_cmc = false;
            const uint8_t cc = direct_mask ? (direct_true_if_set ? 5 /*JNE: set*/ : 4 /*JE: clear*/)
                             : always ? 0 : resolve_arm_cond_with_carry(cp.cond, need_cmc);
            // Operands. A constant second operand (the #imm form) folds into
            // the instruction; the fold-lookahead pre-scan (BlockCompiler.cpp)
            // skips its mov under exactly these conditions.
            bool use_imm = false;
            int32_t imm = 0;
            if (inst.src2 == 32) {
                use_imm = true;
            } else if (inst.src1 != inst.src2) {
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end() && vreg_last_use_this_op(inst.src2)) {
                    const int64_t c = static_cast<int64_t>(cit->second);
                    if (is_32 || static_cast<int64_t>(static_cast<int32_t>(c)) == c) {
                        use_imm = true;
                        imm = static_cast<int32_t>(c);
                        kill_vreg(inst.src2);
                    }
                }
            }
            int s1 = -1, s2 = -1;
            if (use_imm) {
                if (inst.src1 != 32) s1 = ensure_vreg(inst.src1);
            } else if (inst.src1 != 32) {
                ensure_two_vregs(inst.src1, inst.src2, &s1, &s2);
            } else {
                s2 = ensure_vreg(inst.src2);
            }
            if (s1 < 0) {
                // XZR first operand: a zeroed scratch (mov leaves RFLAGS alone).
                s1 = alloc_reg_excluding(s2, -1);
                emit_mov_imm32_zext(s1, 0);
            }
            // CCMN has no non-destructive x86 form: add into a scratch copy.
            int t = s1;
            if (!is_sub) t = alloc_reg_excluding(s1, s2);
            // The false path loads NZCV through AH/AL; keep RAX if it holds a value.
            const bool save_rax = reg_vreg_[RAX] >= 0 || rax_holds_next_pc_;
            auto emit_flag_op = [&]() {
                if (!is_sub) {
                    // mov t, s1 (32-bit form for W operands)
                    if (const uint8_t px = rex(!is_32, s1 >= 8, false, t >= 8); px != 0x40) emit_byte(px);
                    emit_byte(0x89); emit_byte(modrm(3, s1 & 7, t & 7));
                }
                const int kind = is_sub ? 7 : 0;  // cmp / add
                if (use_imm) {
                    if (const uint8_t px = rex(!is_32, false, false, t >= 8); px != 0x40) emit_byte(px);
                    if (imm >= -128 && imm <= 127) {
                        emit_byte(0x83); emit_byte(modrm(3, kind, t & 7)); emit_byte(static_cast<uint8_t>(imm));
                    } else {
                        emit_byte(0x81); emit_byte(modrm(3, kind, t & 7)); emit_u32(static_cast<uint32_t>(imm));
                    }
                } else {
                    if (const uint8_t px = rex(!is_32, s2 >= 8, false, t >= 8); px != 0x40) emit_byte(px);
                    emit_byte(is_sub ? 0x39 : 0x01); emit_byte(modrm(3, s2 & 7, t & 7));
                }
            };
            if (always) {
                emit_flag_op();
            } else {
                if (direct_mask) {
                    emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, NZCV_OFF);  // test dword [nzcv], mask
                    emit_u32(direct_mask);
                } else if (need_cmc) {
                    emit_byte(0xF5);  // cmc: HI/LS after ADD/TST; both paths rewrite CF
                }
                const size_t jcc_to_compare = emit_jcc_rel32_placeholder(cc);
                // Condition false: host flags = immediate NZCV in this op's carry
                // convention (the image's bit 8 is NOT ARM C, a SUB-convention CF).
                uint32_t image = host_from_arm_nzcv(static_cast<uint32_t>(cp.nzcv & 0xF) << 28);
                if (!is_sub) image ^= kHostC;
                if (save_rax) emit_push(RAX);
                emit_mov_imm32_zext(RAX, image);
                emit_byte(0x04); emit_byte(0x7F);  // add al, 0x7F: OF = V
                emit_byte(0x9E);                   // sahf: SF, ZF, CF from AH
                if (save_rax) emit_pop(RAX);
                const size_t jmp_to_end = emit_jmp_rel32_placeholder();
                patch_jcc_rel32(jcc_to_compare,
                                static_cast<int32_t>(code_buf_used_ - (jcc_to_compare + 6)));
                emit_flag_op();
                patch_jmp_rel32(jmp_to_end, static_cast<int32_t>(code_buf_used_ - (jmp_to_end + 5)));
            }
            flags_in_host_ = true;
            flags_match_pstate_ = false;
            flags_from_sub_ = is_sub;
            return 0;
        }
        // ── UDIV / SDIV — native x86 div/idiv ────────────────────────
        case IROp::UDIV:
        case IROp::SDIV: {
            const uint8_t div_bits = inst.div_bits();
            // ARM64 UDIV/SDIV by zero returns 0 (no exception).
            // x86 div/idiv by zero raises SIGFPE. We emit a test+jz
            // to skip the div and set result=0 when divisor is zero.
            //
            // ARM64 SDIV of INT_MIN / -1 returns INT_MIN (no trap); x86 idiv
            // raises #DE → SIGFPE → guest crash. We detect the (INT_MIN, -1)
            // pair and short-circuit to INT_MIN before the idiv. Same fix
            // applies to the 32-bit form (INT32_MIN / -1 → INT32_MIN).
            clobber_flags();
            // use bitmask helpers instead of open-coded loop.
            flush_invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
            load_vreg_to_reg(RAX, inst.src1);  // dividend
            load_vreg_to_reg(RCX, inst.src2);  // divisor
            // For 32-bit division, zero-extend EAX into RAX (clear upper 32).
            // The dividend must be in EAX; if we loaded a 64-bit value,
            // the upper bits would corrupt the 32-bit div.
            if (div_bits == 32) {
                // mov eax, eax (zero-extends to RAX on x86-64)
                emit_byte(0x89); emit_byte(0xC0);
                // mov ecx, ecx (zero-extends divisor)
                emit_byte(0x89); emit_byte(0xC9);
            }
            // test rcx, rcx
            emit_test_reg(RCX, RCX);
            // jz zero_div (jump to xor eax,eax if divisor == 0)
            size_t jz_patch = emit_jcc_rel32_placeholder(4);  // JE
            // --- non-zero divisor path ---
            // For SDIV, also guard the (INT_MIN, -1) case to avoid x86 #DE.
            // Layout:
            //   cmp rcx, -1           ; is divisor -1?
            //   jne skip_ovfl         ; if not, do normal idiv
            //   cmp rax, INT_MIN      ; is dividend INT_MIN?
            //   jne skip_ovfl         ; if not, do normal idiv
            //   mov rax, INT_MIN      ; short-circuit result
            //   jmp past_zero
            // skip_ovfl:
            //   <idiv>
            size_t overflow_jmp_patch = 0;
            if (inst.op == IROp::SDIV) {
                // cmp rcx, -1
                if (div_bits == 64) {
                    emit_byte(0x48); emit_byte(0x83); emit_byte(0xF9); emit_byte(0xFF);
                } else {
                    emit_byte(0x83);  emit_byte(0xF9); emit_byte(0xFF);
                }
                // jne skip_ovfl
                size_t jne1_patch = emit_jcc_rel32_placeholder(5);  // JNE
                // Compare dividend to INT_MIN. We use RDX as scratch since
                // it is already invalidated above and idiv clobbers it anyway.
                if (div_bits == 64) {
                    // mov rdx, 0x8000000000000000 (10 bytes: 48 BA <imm64>)
                    emit_byte(0x48); emit_byte(0xBA);
                    emit_u32(0x00000000); emit_u32(0x80000000);
                    // cmp rax, rdx (3 bytes: 48 39 D0)
                    emit_byte(0x48); emit_byte(0x39); emit_byte(0xD0);
                } else {
                    // 32-bit: cmp eax, 0x80000000 (5 bytes: 3D 00 00 00 80)
                    emit_byte(0x3D); emit_u32(0x80000000);
                }
                // jne skip_ovfl
                size_t jne2_patch = emit_jcc_rel32_placeholder(5);  // JNE
                // Both checks matched → result = INT_MIN, jump past div.
                if (div_bits == 64) {
                    // mov rax, 0x8000000000000000 (10 bytes)
                    emit_byte(0x48); emit_byte(0xB8);
                    emit_u32(0x00000000); emit_u32(0x80000000);
                } else {
                    // mov eax, 0x80000000 (5 bytes)
                    emit_byte(0xB8); emit_u32(0x80000000);
                }
                // jmp past_zero
                overflow_jmp_patch = emit_jmp_rel32_placeholder();
                // patch both jne to skip this overflow-short-circuit
                size_t skip_off = code_buf_used_;
                patch_jcc_rel32(jne1_patch, static_cast<int32_t>(skip_off - (jne1_patch + 6)));
                patch_jcc_rel32(jne2_patch, static_cast<int32_t>(skip_off - (jne2_patch + 6)));
                // mark RDX as invalidated (we used it as scratch)
                invalidate_host_regs(1u << RDX);
            }
            if (div_bits == 32) {
                // 32-bit division: use div/idiv on EAX.
                // xor edx, edx (clear upper for unsigned) or cdq (sign-extend)
                if (inst.op == IROp::UDIV) {
                    emit_byte(0x31); emit_byte(0xD2);  // xor edx, edx
                    emit_byte(0xF7); emit_byte(0xF1);  // div ecx
                } else {
                    emit_byte(0x99);                    // cdq
                    emit_byte(0xF7); emit_byte(0xF9);  // idiv ecx
                }
            } else {
                // 64-bit division
                if (inst.op == IROp::UDIV) {
                    emit_byte(0x48); emit_byte(0x31); emit_byte(0xD2);  // xor rdx, rdx
                    emit_byte(0x48); emit_byte(0xF7); emit_byte(0xF1);  // div rcx
                } else {
                    emit_byte(0x48); emit_byte(0x99);                    // cqo
                    emit_byte(0x48); emit_byte(0xF7); emit_byte(0xF9);  // idiv rcx
                }
            }
            // jmp past_zero
            size_t jmp_patch = emit_jmp_rel32_placeholder();
            // --- zero divisor path: result = 0 ---
            size_t zero_off = code_buf_used_;
            patch_jcc_rel32(jz_patch, static_cast<int32_t>(zero_off - (jz_patch + 6)));
            emit_byte(0x48); emit_byte(0x31); emit_byte(0xC0);  // xor rax, rax
            // --- past_zero ---
            size_t past_off = code_buf_used_;
            patch_jmp_rel32(jmp_patch, static_cast<int32_t>(past_off - (jmp_patch + 5)));
            if (inst.op == IROp::SDIV && overflow_jmp_patch != 0) {
                patch_jmp_rel32(overflow_jmp_patch,
                                static_cast<int32_t>(past_off - (overflow_jmp_patch + 5)));
            }
            // For 32-bit results, writing to EAX zero-extends to RAX.
            int d = alloc_reg_for(inst.dest, RAX);
            if (d != RAX) emit_mov_reg(d, RAX);
            set_vreg_reg(inst.dest, d);  // cache the result
            return 0;
        }
        default:
            return -1;  // not handled — caller falls through
    }
}
} // namespace arm64emu
