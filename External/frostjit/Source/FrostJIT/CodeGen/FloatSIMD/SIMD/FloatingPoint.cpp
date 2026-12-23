// SIMD floating-point codegen: scalar DUP, FP unary/arithmetic/FMA.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace arm64emu {
// The only admitted tail is SUBS Xn,Xn,#1; B.NE head. LOAD_REG and
// STORE_REG also represent FP traffic, so check the register bank explicitly.
static bool fma_countdown(const IRInst* tail, uint64_t pc, uint64_t head) {
    const auto& load = tail[0];
    const auto& one = tail[1];
    const auto& sub = tail[2];
    const auto& store = tail[3];
    const auto& branch = tail[4];
    return load.op == IROp::LOAD_REG && load.src1 < 31 &&
           load.arm_pc == pc && load.dest > 32 &&
           one.op == IROp::IMM && one.imm_value() == 1 && one.arm_pc == pc &&
           one.dest > 32 && one.dest != load.dest &&
           sub.op == IROp::SUBS && sub.addsub_params().is_sub && sub.addsub_params().bits == 64 &&
           sub.arm_pc == pc && sub.src1 == load.dest && sub.src2 == one.dest && sub.dest > 32 &&
           store.op == IROp::STORE_REG && store.arm_pc == pc &&
           store.dest == load.src1 && store.src1 == sub.dest &&
           branch.op == IROp::BRCOND && branch.arm_pc == pc + 4 &&
           branch.brcond_params().cond == 1 && branch.branch_target() == head;
}

// A completed guarded trip with no NaN proves every later trip safe.
// Per lane, all products are invariant. Exact finite products cannot
// turn a non-NaN accumulator into NaN, even after overflow. If a product
// is infinite, all infinite products for this accumulator have the same
// sign or the first trip would have ended in a sticky NaN. That infinity
// persists. Invalid products (0 * infinity) and NaN inputs also stick.
unsigned FrostJIT::compile_fma_loop() {
    const auto& ops = *cur_insts_;
    if (!vec_allocator_active_ || !defer_guards_ || !has_fma3() || !has_sse41() ||
        rp_entry_ || rp_mirrors_ || !skip_fixups_.empty() || code_buf_used_ != block_body_start_off_ ||
        ops.size() < 9 || ops.size() > 21) return 0;
    const size_t end = ops.size() - 5;
    if (!fma_countdown(&ops[end], current_start_pc_ + 4 * end, current_start_pc_)) return 0;
    uint32_t inputs = 0, outputs = 0;
    const auto resident = [&](unsigned v) { return vec_xmm(v) >= VEC_XMM_START && vec_valid_[v]; };
    for (size_t k = 0; k < end; ++k) {
        const auto& op = ops[k];
        if (op.op != IROp::SIMD_FP_FMA || op.arm_pc != current_start_pc_ + 4 * k ||
            !op.fp_fma_params().q || op.fp_fma_params().esize != 4 ||
            !resident(op.dest) || !resident(op.src1) || !resident(op.src2)) return 0;
        inputs |= (1u << op.src1) | (1u << op.src2);
        outputs |= 1u << op.dest;
    }
    if ((inputs & outputs) || arch_pin_[ops[end].src1] < 0) return 0;
    clobber_flags();
    // Each real entry starts with a guarded trip, never a dry run.
    // Only a deferred replay sets the latch. Reserve a private spill
    // slot like the LL/SC bucket; it survives calls, unlike XMM scratch.
    const int32_t failed = -8 * ++num_stack_slots_;
    emit_byte(0xC7); emit_modrm_disp(0, RBP, failed); emit_u32(0);
    const auto guarded_start = code_buf_used_;
    const size_t start = deferred_fp_steps_.size();
    for (size_t k = 0; k < end;) {
        cur_op_index_ = k;
        if (const unsigned n = compile_packed_fp_group()) k += n;
        else compile_simd_floating_point_(ops[k++]);
    }
    cur_op_index_ = 0;
    // MOVD zeroes the upper lanes. The ordinary integer countdown and
    // epoch/stop checks leave XMM1 intact, including on the fast path.
    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6E); emit_modrm_disp(1, RBP, failed);
    const auto normal = emit_jmp_rel32_placeholder();
    // Route each cold return through its own sticky store before
    // resuming at the original PC. A later clean pair cannot clear it.
    for (size_t i = start; i < deferred_fp_steps_.size(); ++i) {
        auto& step = deferred_fp_steps_[i];
        const auto resume = step.resume;
        step.resume = code_buf_used_;
        emit_byte(0xC6); emit_modrm_disp(0, RBP, failed); emit_byte(1);
        const auto back = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(back, static_cast<int32_t>(resume - (back + 5)));
    }
    block_body_start_off_ = code_buf_used_;
    emit_byte(0x66); emit_byte(0x0F); emit_byte(0x38); emit_byte(0x17); emit_byte(0xC9);
    const auto guarded = emit_jcc_rel32_placeholder(5);
    patch_jcc_rel32(guarded, static_cast<int32_t>(guarded_start - (guarded + 6)));
    for (size_t k = 0; k < end; ++k) {
        const auto& op = ops[k];
        const auto p = op.fp_fma_params();
        int m = vec_xmm(op.src2);
        if (p.lane >= 0) {
            emit_vex3(1, false, 0, 1, 2, m, true, 0x70);
            emit_byte(static_cast<uint8_t>(p.lane * 0x55));
            m = 2;
        }
        emit_vex_fma(vec_xmm(op.dest), vec_xmm(op.src1), m, false, p.subop == 1);
    }
    patch_jmp_rel32(normal, static_cast<int32_t>(code_buf_used_ - (normal + 5)));
    return end;
}

// Keep all original operands in their pins until the whole group passes.
// A NaN accumulator stays NaN through later fused adds/subtracts in the
// same lane. Independent destinations instead need one unordered compare
// of the two tentative results. No memory, helper or interior entry allowed.
unsigned FrostJIT::compile_packed_fp_group() {
    if (!vec_allocator_active_ || !defer_guards_ || !has_fma3() || !skip_fixups_.empty()) return 0;
    const auto& ops = *cur_insts_;
    const size_t i = cur_op_index_;
    if (i + 1 >= ops.size()) return 0;
    const IRInst& a = ops[i];
    const IRInst& b = ops[i + 1];
    const auto resident = [&](unsigned v) { return vec_xmm(v) >= VEC_XMM_START && vec_valid_[v]; };
    if (a.op == IROp::SIMD_FP_ARITH && b.op == IROp::SIMD_FP_ARITH) {
        // Same-width packed products with independent destinations use the
        // existing two-result NaN guard. Until it succeeds, both results
        // live in scratch and an exceptional result can replay either op
        // in original order with wholly original inputs.
        const auto x = a.fp_arith_params(), y = b.fp_arith_params();
        if (rp_mirrors_ || b.arm_pc != a.arm_pc + 4 || a.dest == b.dest ||
            b.src1 == a.dest || b.src2 == a.dest ||
            x.subop != 2 || y.subop != 2 || x.lane >= 0 || y.lane >= 0 ||
            !x.q || !y.q || x.esize != y.esize || (x.esize != 4 && x.esize != 8))
            return 0;
        const uint32_t operands = (1u << a.dest) | (1u << a.src1) | (1u << a.src2) |
                                  (1u << b.dest) | (1u << b.src1) | (1u << b.src2);
        unsigned demand = 0, missing = 0;
        for (uint32_t pending = operands; pending; pending &= pending - 1) {
            const int v = __builtin_ctz(pending);
            const int slot = vec_xmm(v);
            demand += slot < 0 || slot >= VEC_XMM_START + vec_fixed_count_;
            missing += !resident(v);
        }
        // At most one missing operand. Reserve both operations' sources
        // and original destinations before a reload or eviction.
        if (missing > 1 || demand > static_cast<unsigned>(VEC_XMM_END - VEC_XMM_START + 1 - vec_fixed_count_))
            return 0;
        if (missing) vec_prepare_operands(operands, 0);
        clobber_flags();
        const bool dbl = x.esize == 8;
        emit_vex_fp_binop(0, vec_xmm(a.src1), vec_xmm(a.src2), 0x59, dbl);
        emit_vex_fp_binop(2, vec_xmm(b.src1), vec_xmm(b.src2), 0x59, dbl);
        emit_vex_fp_binop(1, 0, 2, 0xC2, dbl);
        emit_byte(3); // vcmpunordps/pd
        const auto guard = emit_simd_fp_nan_guard(a, x.esize, true, true);
        deferred_fp_steps_[guard.site].replay_count = 2;
        emit_vex3(1, false, 0, 0, vec_xmm(a.dest), 0, true, 0x28);
        emit_vex3(1, false, 0, 0, vec_xmm(b.dest), 2, true, 0x28);
        vec_cache_mark_dirty(a.dest);
        vec_cache_mark_dirty(b.dest);
        finish_simd_fp_guard(guard);
        return 2;
    }
    if (a.op != IROp::SIMD_FP_FMA || b.op != IROp::SIMD_FP_FMA) return 0;
    const bool pair = a.dest != b.dest;
    const int width = a.fp_fma_params().esize;
    if (width != 4 && width != 8) return 0;
    unsigned n = 0;
    for (; n < (pair ? 2u : 4u) && i + n < ops.size(); ++n) {
        const auto& op = ops[i + n];
        if (op.op != IROp::SIMD_FP_FMA || op.arm_pc != a.arm_pc + n * 4 ||
            !resident(op.dest) || !resident(op.src1) || !resident(op.src2)) break;
        const auto p = op.fp_fma_params();
        if (!p.q || p.esize != width) break;
        if (!pair && op.dest != a.dest) break;
        if (n && (op.src1 == a.dest || op.src2 == a.dest)) break;
    }
    if (n < 2) return 0;
    // A group skips the main loop's per-op mirror release and takes
    // one GPR snapshot for every replayed FMA. Only do so when the
    // whole span leaves the same GPR ownership and recovery contract.
    if (rp_mirrors_) {
        for (size_t k = i; k < i + n; ++k)
            if (!kills_per_op_[k].empty()) return 0;
        for (const CarryWrite& w : carry_writes_)
            if (w.store < static_cast<int>(i + n) && w.through >= static_cast<int>(i)) return 0;
    }
    clobber_flags();
    const bool dbl = width == 8;
    if (!pair || a.fp_fma_params().lane < 0) emit_vex3(1, false, 0, 0, 0, vec_xmm(a.dest), true, 0x28);
    if (pair && b.fp_fma_params().lane < 0) emit_vex3(1, false, 0, 0, 2, vec_xmm(b.dest), true, 0x28);
    for (unsigned j = 0; j < n; ++j) {
        const auto& op = ops[i + j];
        const auto p = op.fp_fma_params();
        int m = vec_xmm(op.src2);
        if (p.lane >= 0) {
            const int broadcast = pair && !j ? 0 : 2;
            emit_vex3(1, false, dbl ? m : 0, 1, broadcast, m, true,
                      dbl ? (p.lane ? 0x15 : 0x14) : 0x70);
            if (!dbl) emit_byte(static_cast<uint8_t>(p.lane * 0x55));
            if (pair) {
                // VFMADD213 / VFNMADD213 overwrite the scratch broadcast
                // with (+/- lane * src1) + old_dest. Every pin survives replay.
                emit_vex3(2, dbl, vec_xmm(op.src1), 1, broadcast, vec_xmm(op.dest),
                          true, p.subop == 1 ? 0xAC : 0xA8);
                continue;
            }
            m = 2;
        }
        emit_vex_fma(pair && j ? 2 : 0, vec_xmm(op.src1), m, dbl, p.subop == 1);
    }
    emit_vex_fp_binop(1, 0, pair ? 2 : 0, 0xC2, dbl);
    emit_byte(3); // vcmpunordps/pd
    const auto guard = emit_simd_fp_nan_guard(a, width, true, true);
    deferred_fp_steps_[guard.site].replay_count = n;
    emit_vex3(1, false, 0, 0, vec_xmm(a.dest), 0, true, 0x28);
    vec_cache_mark_dirty(a.dest);
    if (pair) {
        emit_vex3(1, false, 0, 0, vec_xmm(b.dest), 2, true, 0x28);
        vec_cache_mark_dirty(b.dest);
    }
    finish_simd_fp_guard(guard);
    return n;
}

bool FrostJIT::compile_simd_floating_point_(const IRInst& inst) {
    switch (inst.op) {
        case IROp::SIMD_SCALAR_DUP: {
            const auto p = inst.scalar_dup_params();
            const int byte = p.lane * p.esize;
            if (vec_cache_active_) {
                const int xd = vec_xmm(inst.dest), xs = vec_xmm(inst.src1);
                if (xd < 0 || xs < 0 || fp_cache_active_) {
                    emit_call_interp(inst.arm_pc, false);
                    return true;
                }
                // Scalar MOV clears every other bit, even for Vd == Vn.
                if (p.esize == 4) {
                    emit_vex3(3, false, xs, 1, xd, xs, true, 0x21);  // vinsertps
                    emit_byte((p.lane << 6) | 0x0e);
                } else if (p.esize == 8 && !byte) {
                    emit_vex3(1, false, 0, 2, xd, xs, true, 0x7e);  // vmovq
                } else {
                    // Move the element to the top, then zero-fill down to lane zero.
                    const int left = 16 - byte - p.esize;
                    if (left) {
                        emit_vex3(1, false, xd, 1, 7, xs, true, 0x73);  // vpslldq
                        emit_byte(left);
                    }
                    emit_vex3(1, false, xd, 1, 3, left ? xd : xs, true, 0x73);  // vpsrldq
                    emit_byte(16 - p.esize);
                }
                vec_cache_mark_dirty(inst.dest);
                return true;
            }
            flush_invalidate_host_regs(1u << RAX);
            int off = vlo_off(inst.src1) + byte;
            switch (p.esize) {
                case 1: emit_load8(RAX, CPU_REG, off); break;
                case 2: emit_load16(RAX, CPU_REG, off); break;
                case 4: emit_load32(RAX, CPU_REG, off); break;
                default: emit_load(RAX, CPU_REG, off); break;
            }
            emit_store(CPU_REG, vlo_off(inst.dest), RAX);
            emit_mov_imm32_zext(RAX, 0);
            emit_store(CPU_REG, vhi_off(inst.dest), RAX);
            return true;
        }
        case IROp::SIMD_FP_UNARY: {
            const SimdSubopParams p = inst.fp_unary_params();
            int xd = vec_xmm(inst.dest), xs = vec_xmm(inst.src1);
            if (xd >= 0 && xs >= 0) {
                if (p.subop == 2) {
                    // NaN lanes (Arm NaN processing, +qNaN for negative
                    // inputs, FPCR.DN) take the ARM-semantic step.
                    clobber_flags();
                    emit_vex3(1, false, 0, p.esize == 8 ? 1 : 0,
                              0, xs, true, 0x51); // vsqrtps/pd xmm0 (reserved vvvv)
                    const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, p.esize, p.q);
                    emit_vex3(1, false, 0, 0, xd, 0, true, 0x28); // vmovaps
                    if (!p.q) emit_vec_zero_upper(xd);
                    vec_cache_mark_dirty(inst.dest);
                    finish_simd_fp_guard(special_done);
                    return true;
                } else {
                    emit_vec_sign_mask(p.esize, p.subop == 0);
                    emit_vex_fp_binop(xd, xs, 0, p.subop == 0 ? 0x54 : 0x57,
                                      p.esize == 8);
                }
                if (!p.q) emit_vec_zero_upper(xd);
                vec_cache_mark_dirty(inst.dest);
                return true;
            }
            clobber_flags();
            flush_invalidate_host_regs(1u << RAX);
            // Uncached fallback: load both halves before writing either,
            // preserving same-register aliasing.
            emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E);
            emit_modrm_disp(0,CPU_REG,vlo_off(inst.src1));
            if (p.q) {
                emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E);
                emit_modrm_disp(1,CPU_REG,vhi_off(inst.src1));
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6C); emit_byte(0xC1);
            }
            SimdFpGuard special_done{};
            if (p.subop == 2) {
                if (p.esize == 8) emit_byte(0x66);
                emit_byte(0x0F); emit_byte(0x51); emit_byte(0xC0); // sqrtps/pd
                special_done = emit_simd_fp_nan_guard(inst, p.esize, p.q);
            } else {
                uint64_t mask = p.esize == 8 ? 0x8000000000000000ULL : 0x8000000080000000ULL;
                if (p.subop == 0) mask = ~mask;
                emit_mov_imm64(RAX,mask);
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xC8);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6C); emit_byte(0xC9);
                emit_byte(0x0F); emit_byte(p.subop == 0 ? 0x54 : 0x57); emit_byte(0xC1);
            }
            emit_byte(0x66); emit_byte(0x0F); emit_byte(0xD6);
            emit_modrm_disp(0,CPU_REG,vlo_off(inst.dest));
            if (p.q) {
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x73); emit_byte(0xD8); emit_byte(8);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0xD6);
                emit_modrm_disp(0,CPU_REG,vhi_off(inst.dest));
            } else {
                emit_mov_imm32_zext(RAX,0); emit_store(CPU_REG,vhi_off(inst.dest),RAX);
            }
            if (p.subop == 2)
                finish_simd_fp_guard(special_done);
            return true;
        }
        case IROp::SIMD_FP_ARITH: {
            const SimdFpArithParams fp = inst.fp_arith_params();
            const int esize = fp.esize;
            const bool Q = fp.q, is_double = esize == 8;
            if (esize != 4 && esize != 8) {
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            const bool minmax = fp.subop >= 4 && fp.subop <= 7;
            const bool abd = fp.subop == 0xD;
            uint8_t opcode;
            switch (fp.subop) {
                case 0: opcode = 0x58; break;
                case 1: case 0xD: opcode = 0x5C; break;
                case 2: case 0xB: opcode = 0x59; break;
                case 3: opcode = 0x5E; break;
                case 4: case 6: opcode = 0x5F; break;
                case 5: case 7: opcode = 0x5D; break;
                default: emit_call_interp(inst.arm_pc, false); return true;
            }
            clobber_flags();
            const int xd = vec_xmm(inst.dest), xn = vec_xmm(inst.src1), xm = vec_xmm(inst.src2);
            const bool cached = xd >= 0 && xn >= 0 && xm >= 0;
            int a = xn, b = xm;
            if (!cached) {
                load_fp_vector(0, inst.src1, Q);
                load_fp_vector(2, inst.src2, fp.lane >= 0 || Q);
                a = 0; b = 2;
            }
            if (fp.lane >= 0) {
                // Broadcast BEFORE touching any destination (including aliases).
                if (cached) {
                    emit_vex3(1, false, is_double ? b : 0, 1, 2, b, true,
                              is_double ? (fp.lane ? 0x15 : 0x14) : 0x70);
                } else {
                    if (!is_double) {
                        emit_byte(0x66); emit_byte(0x0F); emit_byte(0x70); emit_byte(0xD2);
                    } else {
                        emit_byte(0x66); emit_byte(0x0F); emit_byte(fp.lane ? 0x15 : 0x14); emit_byte(0xD2);
                    }
                }
                if (!is_double) emit_byte(fp.lane * 0x55);
                b = 2;
            }
            // xmm1 = cmpps(a, b, predicate), keeping both inputs.
            auto compare_inputs = [&](uint8_t predicate) {
                if (cached) emit_vex_fp_binop(1, a, b, 0xC2, is_double);
                else {
                    emit_byte(0x0F); emit_byte(0x28); emit_byte(0xC8);
                    if (is_double) emit_byte(0x66);
                    emit_byte(0x0F); emit_byte(0xC2); emit_byte(0xCA);
                }
                emit_byte(predicate);
            };
            SimdFpGuard special_done;
            if (minmax) {
                // x86 MIN/MAX can hide a NaN by selecting its second input:
                // NaN inputs take the cold step. Equal signed zeros are fixed
                // inline below, so ordinary clamps to zero stay native.
                compare_inputs(3); // unordered
                special_done = emit_simd_fp_nan_guard(inst, esize, Q, true);
                compare_inputs(0); // equal: the only lanes where x86 and Arm differ
            }
            if (cached) emit_vex_fp_binop(0, a, b, opcode, is_double);
            else {
                if (is_double) emit_byte(0x66);
                emit_byte(0x0F); emit_byte(opcode); emit_byte(0xC2);
            }
            if (minmax) {
                // x86 returns b on equal lanes. Arm's FMAX/FMAXNM of +0 and -0
                // is +0 (a AND b) and FMIN/FMINNM is -0 (a OR b); equal
                // non-zero inputs are bit-identical. The uncached path reloads
                // a, which XMM0 no longer holds.
                const bool is_max = fp.subop == 4 || fp.subop == 6;
                if (cached) {
                    if (is_max) {
                        emit_vex_fp_binop(2, a, 1, 0x55, false); // vandnps xmm2,a,xmm1: ~a & eq
                        emit_vex_fp_binop(0, 2, 0, 0x55, false); // vandnps xmm0,xmm2,xmm0
                    } else {
                        emit_vex_fp_binop(2, a, 1, 0x54, false); // vandps xmm2,a,xmm1: a & eq
                        emit_vex_fp_binop(0, 0, 2, 0x56, false); // vorps xmm0,xmm0,xmm2
                    }
                } else {
                    load_fp_vector(2, inst.src1, Q);
                    if (is_max) {
                        emit_byte(0x0F); emit_byte(0x55); emit_byte(0xD1); // andnps xmm2,xmm1
                        emit_byte(0x0F); emit_byte(0x55); emit_byte(0xD0); // andnps xmm2,xmm0
                        emit_byte(0x0F); emit_byte(0x28); emit_byte(0xC2); // movaps xmm0,xmm2
                    } else {
                        emit_byte(0x0F); emit_byte(0x54); emit_byte(0xD1); // andps xmm2,xmm1
                        emit_byte(0x0F); emit_byte(0x56); emit_byte(0xC2); // orps xmm0,xmm2
                    }
                }
                emit_fp_minmax_flush(is_double);
            } else {
                PackedNanFix fix;
                if (cached && fp.subop <= 3) fix = {a, b, is_double, Q};
                special_done = emit_simd_fp_nan_guard(inst, esize, Q, false, fix);
            }
            if (abd) {
                // The guard sees the subtraction's NaN before clearing its sign.
                // XMM0 must retain the result while XMM2 holds the packed mask.
                emit_push(RAX);
                emit_mov_imm64(RAX, is_double ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFF7FFFFFFFULL);
                emit_byte(0x66); emit_byte(0x48); emit_byte(0x0F); emit_byte(0x6E); emit_byte(0xD0);
                emit_pop(RAX);
                emit_byte(0x66); emit_byte(0x0F); emit_byte(0x6C); emit_byte(0xD2);
                emit_byte(0x0F); emit_byte(0x54); emit_byte(0xC2);
            }
            if (cached) {
                emit_vex3(1, false, 0, 0, xd, 0, true, 0x28); // vmovaps
                if (!Q) emit_vec_zero_upper(xd);
                vec_cache_mark_dirty(inst.dest);
            } else store_fp_vector(inst.dest, Q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        case IROp::SIMD_FP_FMA: {
            const SimdFpArithParams fp = inst.fp_fma_params();
            const int esize = fp.esize;
            const bool Q = fp.q, is_double = esize == 8;
            if ((esize != 4 && esize != 8) || !has_fma3()) {
                // Multiplication followed by addition is not a fused operation.
                emit_call_interp(inst.arm_pc, false);
                return true;
            }
            // The packed FMA uses only XMM scratch. The NaN step saves and
            // restores live GPRs, so packing NZCV need not evict them.
            clobber_flags(false, /*preserve_gprs=*/true);
            const int xd = vec_xmm(inst.dest), xn = vec_xmm(inst.src1), xm = vec_xmm(inst.src2);
            const bool cached = xd >= 0 && xn >= 0 && xm >= 0;
            auto broadcast = [&](int dst, int src) {
                emit_vex3(1, false, is_double ? src : 0, 1, dst, src, true,
                          is_double ? (fp.lane ? 0x15 : 0x14) : 0x70);
                if (!is_double) emit_byte(static_cast<uint8_t>(fp.lane * 0x55));
            };
            if (cached && fp.lane >= 0) {
                // As in a grouped indexed FMA, start the scratch result
                // with the broadcast, then add the old accumulator as the
                // third operand. Every guest pin survives the NaN guard.
                broadcast(0, xm);
                emit_vex3(2, is_double, xn, 1, 0, xd, true, fp.subop == 1 ? 0xAC : 0xA8);
            } else if (cached) {
                emit_vex3(1, false, 0, 0, 0, xd, true, 0x28);
                emit_vex_fma(0, xn, xm, is_double, fp.subop == 1);
            } else {
                load_fp_vector(0, inst.dest, Q);
                load_fp_vector(1, inst.src1, Q);
                load_fp_vector(2, inst.src2, Q || fp.lane >= 0);
                if (fp.lane >= 0) broadcast(2, 2);
                emit_vex_fma(0, 1, 2, is_double, fp.subop == 1);
            }
            const SimdFpGuard special_done = emit_simd_fp_nan_guard(inst, esize, Q);
            if (cached) {
                emit_vex3(1, false, 0, 0, xd, 0, true, 0x28);
                if (!Q) emit_vec_zero_upper(xd);
                vec_cache_mark_dirty(inst.dest);
            } else store_fp_vector(inst.dest, Q);
            finish_simd_fp_guard(special_done);
            return true;
        }
        // ── SIMD CMP (integer lane-wise compare) ─────────────────────
        // imm (opc) = 0=CMEQ, 1=CMGT, 2=CMGE, 3=CMHI, 4=CMHS; width =
        // esize (1/2/4/8); flags_op = Q (threaded by the translator so the
        // Q=0 64-bit forms zero v_hi, matching the interpreter). XMM
        // scratch: XMM0 = a, XMM1 = b, XMM2 = sign-flip mask / all-ones.
        // A cached op (vec_inst_operands in VectorCache.cpp): the allocator
        // hands out XMM3-15 only, so XMM2 scratch is always safe here.
        //
        // x86 lowering per opc (dest = a op b, per lane):
        //   CMEQ (0): PCMPEQ(a,b)                   66 0F 74/75/76 (8/16/32),
        //                                              66 0F 38 29 (64, SSE4.1)
        //   CMGT (1): PCMPGT(a,b)                   66 0F 64/65/66 (8/16/32),
        //                                              66 0F 38 37 (64, SSE4.2)
        //   CMGE (2): NOT(PCMPGT(b,a))              — swap operands, then
        //              invert with pxor all-ones. (a>=b <=> !(b>a))
        //   CMHI (3): XOR(a,msk); XOR(b,msk); PCMPGT(a,b) — flipping the
        //              sign bit maps the unsigned order onto signed order.
        //              mask = 0x80.. per lane (0x8080.. / 0x8000.. /
        //              0x80000000.. / 0x80000000'00000000..).
        //   CMHS (4): XOR both with msk, PCMPGT(b,a), invert. (a>=b <=> !(b>a))
        // Each 64-bit half is processed in isolation: MOVSD loads zero the
        // upper 64 bits, so the masked compare only ever touches the half
        // being computed (the sign-flip mask's upper 64 bits are 0 and the
        // compare of zeros in the unused lane is discarded by the MOVSD
        // store). Same pattern as the existing CMEQ half-loop.
        default:
            return false;
    }
}
}  // namespace arm64emu
