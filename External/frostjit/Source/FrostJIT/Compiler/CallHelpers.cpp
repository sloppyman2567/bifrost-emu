// CallHelpers.cpp — FrostJIT codegen helpers.
//
// split out of FrostJIT.cpp. Holds:
//   - emit_fmov_helper  — GPR↔FP register move helper (used by FMOV ops)
//   - emit_call_interp  — emit a CALL_INTERP call site inside a block
//     (used when the JIT can't codegen an op and falls back to the
//     interpreter for one instruction)
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/StateRecord.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
namespace arm64emu {
// Validate native memory accesses before dereferencing the host window.
// The cold path commits the state BEFORE this instruction, steps the actual
// guest instruction (including signal delivery), then returns immediately.
// It never rejoins the block or enters a patched chain with handler state.
bool FrostJIT::struct_stores_have_sites(const IRInst& inst) const {
    return (inst.op == IROp::SIMD_STRUCT_MEM || inst.op == IROp::SIMD_STRUCT_LANE) && !inst.native_structure_params().load &&
           defer_guards_ && fault_sites_ && inst.arm_pc &&
           (vec_allocator_active_ || !vec_cache_active_);
}
void FrostJIT::note_struct_store_site() {
    append_fault_site(code_buf_used_, 0);  // flush_deferred_guards fills in the exit
    if (!code_buf_overflow_) struct_store_sites_.push_back(fault_last_site_);
}
// After the instruction, when the vectors whose XMMs it clobbered count as in memory again. A fault in a later store leaves the earlier
// ones done; the step repeats them with the same values.
void FrostJIT::defer_struct_store_exit(const IRInst& inst) {
    if (struct_store_sites_.empty()) return;
    DeferredGuard guard{inst, RAX, RCX, RDX, 16, 0, 0, code_buf_used_, 0, struct_store_sites_[0], true, false, {}, capture_guard_state()};
    guard.covered = true;
    guard.more_sites.assign(struct_store_sites_.begin() + 1, struct_store_sites_.end());
    struct_store_sites_.clear();
    deferred_guards_.push_back(std::move(guard));
}
void FrostJIT::emit_memory_guard(const IRInst& inst) {
    memory_fault_stub_ = 0;
    if (inst.op == IROp::SIMD_STRUCT_MEM && struct_guard_emitted_) {  // already emitted by compile_ir_inst
        struct_guard_emitted_ = false;
        return;
    }
    if (!guest_memory_) return;
    uint16_t address;
    uint64_t offset = 0;
    unsigned size;
    uint8_t access;
    switch (inst.op) {
        case IROp::LOAD_MEM:
        case IROp::STORE_MEM: {
            auto p = inst.op == IROp::LOAD_MEM ? inst.load_mem_params()
                                              : inst.store_mem_params();
            address = inst.src1; offset = p.offset; size = p.width;
            access = inst.op == IROp::LOAD_MEM ? Memory::GUEST_PROT_READ
                                              : Memory::GUEST_PROT_WRITE;
            break;
        }
        case IROp::SIMD_LD16: {
            auto p = inst.ld16_params();
            address = inst.src1; offset = p.offset;
            size = 16 * (p.count ? p.count : 1);
            access = Memory::GUEST_PROT_READ;
            break;
        }
        case IROp::SIMD_ST16: {
            auto p = inst.st16_params();
            address = inst.src1; offset = p.offset;
            size = 16 * (p.count ? p.count : 1);
            access = Memory::GUEST_PROT_WRITE;
            break;
        }
        case IROp::SIMD_STRUCT_MEM: {
            // The whole span is checked before any vector register changes; a failure steps the
            // guest instruction, which also performs the post-index update.
            const auto p = inst.native_structure_params();
            address = inst.src1; offset = 0;
            size = p.count * (p.q ? 16u : 8u);
            access = p.load ? Memory::GUEST_PROT_READ : Memory::GUEST_PROT_WRITE;
            break;
        }
        case IROp::SIMD_STRUCT_LANE: {
            // The elements are contiguous, so one check covers every named register. As above, the
            // step on failure is what keeps the destination's other lanes unchanged.
            const auto p = inst.native_structure_params();
            address = inst.src1; offset = 0;
            size = p.count * p.size;
            access = p.load ? Memory::GUEST_PROT_READ : Memory::GUEST_PROT_WRITE;
            break;
        }
        case IROp::ATOMIC:
            address = inst.src1; size = inst.atomic_params().width;
            access = Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE;
            break;
        case IROp::LDXR_FAST: case IROp::STXR_FAST: case IROp::STLR_FAST:
            address = inst.src1; size = inst.llsc_width();
            access = inst.op == IROp::LDXR_FAST ? Memory::GUEST_PROT_READ
                                               : Memory::GUEST_PROT_WRITE;
            break;
        default: return;
    }
    // Check a pair's entire footprint before its first load/store changes
    // any architectural register. In particular LDP may alias rt with rn.
    // SIMD_ST16 (memset's `stp q0, q0`) changes none: the step after a fault repeats the stores already done.
    bool whole_instruction = size > 16 && inst.op != IROp::SIMD_ST16;
    if (inst.arm_pc) {
        DecodedInst d;
        // A Q-register pair is two independent 16-byte accesses: a vector
        // register cannot alias the base, loads write only their own register
        // and stores only memory, so an instruction restarted after a fault on
        // either half repeats the first half harmlessly. They take the same
        // recoverable native path as a single LDR/STR Q.
        const bool q_pair_native = (inst.op == IROp::SIMD_LD16 || inst.op == IROp::SIMD_ST16) &&
            decode(d, fetch_code(inst.arm_pc)) && d.is_vec &&
            (d.cls == InstClass::LDP || d.cls == InstClass::STP) && ((d.raw >> 30) & 3) == 2;
        if (!q_pair_native && decode(d, fetch_code(inst.arm_pc)) &&
            (d.cls == InstClass::LDP || d.cls == InstClass::STP)) {
            whole_instruction = true;
            uint64_t first_offset = d.mode == 1 ? 0 : static_cast<uint64_t>(d.disp);
            if (offset == first_offset) {
                unsigned opc = (d.raw >> 30) & 3;
                unsigned element = d.is_vec ? (4u << opc) : (opc == 2 ? 8 : 4);
                size = 2 * element;
            }
        }
    }
    const bool recoverable = fault_sites_ && inst.arm_pc && !whole_instruction &&
        (inst.op == IROp::LOAD_MEM || inst.op == IROp::STORE_MEM ||
         inst.op == IROp::SIMD_LD16 || inst.op == IROp::SIMD_ST16 || inst.op == IROp::ATOMIC ||
         inst.op == IROp::LDXR_FAST || inst.op == IROp::STXR_FAST || inst.op == IROp::STLR_FAST);
    clobber_flags();
    const uint16_t scratch = (1u << RAX) | (1u << RCX) | (1u << RDX) |
        (recoverable ? ALLOC_CALLER_SAVED_MASK : 0);
    flush_invalidate_host_regs(scratch);
    load_vreg_to_reg(RAX, address);
    // The software-only path preserves the scratch registers for its emitter.
    // Recovery sites instead spill/invalidate every caller-saved vreg above:
    // their stubs can only depend on untouched architectural pins and storage.
    if (!recoverable) { emit_push(RAX); emit_push(RCX); emit_push(RDX); }
    if (offset) {
        emit_mov_imm64(RDX, offset);
        emit_add_reg(RAX, RDX);
    }
    emit_untag_data_address(RAX);
    std::vector<size_t> cold;
    emit_window_limit(RCX, size);
    emit_cmp_reg(RAX, RCX);
    cold.push_back(emit_jcc_rel32_placeholder(7)); // JA (also catches wrap/negative addresses)
    // Accesses without a recovery stub of their own touch both ends of the span first (below). That read faults on a page the
    // guest can't read, so a load needs the page flags no more than an access with a stub does. It proves nothing for a store.
    const bool probed = !recoverable && fault_sites_ && inst.arm_pc && !struct_stores_have_sites(inst);
    const bool host_faults = recoverable ? !(inst.op == IROp::ATOMIC && inst.atomic_params().atom_op == kAtomExclusiveOr)
                                         : probed && access == Memory::GUEST_PROT_READ;
    size_t bypass_pages = 0;
    if (host_faults) {
        // The bound remains mandatory: base+an arbitrary 64-bit guest address
        // could wrap into unrelated host storage without taking a host fault.
        // Cached code observes fallback activation without recompilation.
        emit_test_software_checks();
        bypass_pages = emit_jcc_rel32_placeholder(4); // JE: ordinary host-MMU permissions
    }
    emit_mov_reg(RCX, RAX);
    if (size > 1) emit_add_reg_imm(RCX, size - 1);
    emit_shift_imm8(RAX, 5, 12);
    emit_shift_imm8(RCX, 5, 12);
    const uint64_t flags = reinterpret_cast<uint64_t>(guest_memory_->direct_page_flags());
    const uint8_t required = Memory::GUEST_PAGE_MAPPED | access;
    // A userfaultfd-missing page fails the compare: the interpreter step
    // either populates it or raises SIGBUS (Memory::check_access).
    const uint8_t mask = required | Memory::GUEST_PAGE_UFFD_MISSING;
    emit_mov_imm64(RDX, flags);
    note_host_reloc(HostReloc::PageFlags);
    emit_add_reg(RDX, RAX);
    emit_load8(RDX, RDX, 0);
    emit_alu_imm(RDX, 4, mask); // AND
    emit_alu_imm(RDX, 7, required); // CMP
    cold.push_back(emit_jcc_rel32_placeholder(5)); // JNE
    // Most accesses stay on one page. Check it once, while retaining both
    // checks for a crossing access (and the UFFD-missing bit in either).
    if (size > 1) {
        emit_cmp_reg(RAX, RCX);
        size_t same_page = emit_jcc_rel32_placeholder(4); // JE
        emit_mov_imm64(RDX, flags);
        note_host_reloc(HostReloc::PageFlags);
        emit_add_reg(RDX, RCX);
        emit_load8(RAX, RDX, 0);
        emit_alu_imm(RAX, 4, mask);
        emit_alu_imm(RAX, 7, required);
        cold.push_back(emit_jcc_rel32_placeholder(5));
        patch_jcc_rel32(same_page, static_cast<int32_t>(code_buf_used_ - (same_page + 6)));
    }
    // A page that went away with the end of its file also faults here, where the cold path below still has the state before
    // the instruction.
    if (bypass_pages && probed) {
        patch_jcc_rel32(bypass_pages, static_cast<int32_t>(code_buf_used_ - (bypass_pages + 6)));
        bypass_pages = 0;
    }
    std::vector<size_t> probes;
    if (probed) {
        load_vreg_to_reg(RAX, address);
        if (offset) {
            emit_mov_imm64(RDX, offset);
            emit_add_reg(RAX, RDX);
        }
        emit_untag_data_address(RAX);
        for (unsigned at : {0u, size - 1}) {
            append_fault_site(code_buf_used_, 0);
            if (code_buf_overflow_) break;
            probes.push_back(fault_last_site_);
            emit_byte(rex(false, false, false, true));  // movzx ecx, byte [window + rax + at]
            emit_byte(0x0F); emit_byte(0xB6);
            emit_modrm_sib_win(RCX, RAX, static_cast<int32_t>(at));
            if (size == 1) break;
        }
    }
    size_t hot = emit_jmp_rel32_placeholder();
    const size_t cold_offset = code_buf_used_;
    for (size_t site : probes) {
        const uint64_t entry = fault_sites_[site].load(std::memory_order_relaxed);
        fault_sites_[site].store((entry & ~uint64_t(UINT32_MAX)) | cold_offset, std::memory_order_relaxed);
    }
    for (size_t p : cold)
        patch_jcc_rel32(p, static_cast<int32_t>(cold_offset - (p + 6)));
    if (!recoverable) { emit_pop(RDX); emit_pop(RCX); emit_pop(RAX); }
    emit_memory_fault_exit(inst, recoverable);
    patch_jmp_rel32(hot, static_cast<int32_t>(code_buf_used_ - (hot + 5)));
    if (bypass_pages)
        patch_jcc_rel32(bypass_pages, static_cast<int32_t>(code_buf_used_ - (bypass_pages + 6)));
    if (!recoverable) { emit_pop(RDX); emit_pop(RCX); emit_pop(RAX); }
}
// Only the first trip can equal the saved count: a -1 loop exits at zero
// before revisiting any value, even when entered at zero. Preserve incoming
// NZCV on first-trip faults. Later trips reconstruct all four bits, including
// overflow and borrow, from the preceding subtraction. RAX is dead here.
void FrostJIT::emit_countdown_flags(bool guard) {
    size_t first = 0;
    if (guard) {
        emit_load(RAX, RBP, countdown_slot_);
        emit_cmp_reg(RAX, countdown_pin_);
        first = emit_jcc_rel32_placeholder(4);
    }
    emit_mov_reg(RAX, countdown_pin_);
    emit_alu_imm(RAX, 0, 1);
    emit_alu_imm(RAX, 5, 1);
    emit_materialize_flags(true, false);
    if (guard) patch_jcc_rel32(first, static_cast<int32_t>(code_buf_used_ - (first + 6)));
}
// Emit only the cold exit. Keep compiler mappings intact so the hot path
// retains its registers. All mapped inputs must still hold their original
// values when entering this stub, including after a redirected host fault.
void FrostJIT::emit_memory_fault_exit(const IRInst& inst, bool recoverable) {
    if (recoverable) memory_fault_stub_ = code_buf_used_;
    // Every path below ends the frame, so scratch values need no stack store.
    // A self-loop may carry a dirty architectural pin from a write
    // later in the previous iteration, even when it is statically clean
    // at this guard. Commit all mapped architectural registers on this exit
    // (a superset of the dirty ones).
    const int moving = nzcv_lazy_.active ? nzcv_lazy_.moving : -1;
    if (moving >= 0) {  // cmp [cpu.regs + moving], its pin: equal on a loop's first pass. The stores keep RFLAGS
        const int pin = arch_pin_[moving];
        emit_byte(rex(true, pin >= 8, false, false));
        emit_byte(0x39); emit_modrm_disp(pin & 7, CPU_REG, reg_off(moving));
    }
    for (int v = 0; v < 32; ++v)
        if (vreg_home_[v] >= 0) emit_store_arm(v, vreg_home_[v]);
    // NZCV the hot path left out of memory (nzcv_lazy_): every guest register is in cpu.regs now, so recompute it from there.
    if (nzcv_lazy_.active) {
        const size_t first_pass = moving >= 0 ? emit_jcc_rel32_placeholder(4) : 0;
        emit_nzcv_recompute(true);
        if (moving >= 0) patch_jcc_rel32(first_pass, static_cast<int32_t>(code_buf_used_ - (first_pass + 6)));
    }
    if (countdown_pin_ >= 0) emit_countdown_flags(true);
    // Include loop-carried vector writes, preserving compile-time dirtiness
    // so the normal epilogue still emits its own writeback.
    vec_cache_writeback_all_pinned(false);
    if (recoverable && use_cold_stubs()) {
        emit_mov_imm_to_rax(inst.arm_pc);
        emit_stub(0xE9, fault_exit_stub_);
        return;
    }
    emit_mov_imm64(RAX, inst.arm_pc);
    if (recording_) note_host_reloc(HostReloc::GuestPc);
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    if (recoverable) {
        // The helper returns cpu.pc and reads block_pc only for fault tracing.
        // NZCV is in memory (committed before the access, or recomputed above), so the host flags are dead: one
        // push aligns the call, and the epilogue's `mov rsp, rbp` drops it.
        if (dbg().fault_trace) emit_mov_imm64(RDX, current_start_pc_);
        emit_push(RAX);
        // Recorded guards store the relocated fault PC above and always leave
        // the frame. They need no chain-entry PC stub of their own: that stub
        // would also hide the common entry from cached Carry budgeting.
        const bool calls_out_before = block_calls_out_;
        emit_call_abs(reinterpret_cast<void*>(&jit_fault_step));
        if (recording_ && chain_entry_pc_off_ == SIZE_MAX) block_calls_out_ = calls_out_before;
    } else {
        if (dbg().fault_trace) {
            emit_mov_imm64(RDX, current_start_pc_);
            emit_call_aligned(&jit_guard_step, 0);
        } else {
            emit_call_aligned(&jit_interp_step, 0);
        }
        emit_load(RAX, CPU_REG, PC_OFF);
    }
    emit_frame_return(true);
}
// XMM0 holds a tentative packed FP result; architectural inputs are intact.
// A rare ARM-semantic step preserves all live GPRs and reloads pinned vectors.
// The caller finishes the guard after committing the native result. Lean
// defers the step with its captured register layout; outside a block's
// deferred guards an inline cold step is patched. Neither path changes compiler mappings or dirty flags.
// With `fix`, both first try to correct XMM0 and then commit it like any result.
FrostJIT::SimdFpGuard FrostJIT::emit_simd_fp_nan_guard(const IRInst& inst, int esize, bool q, bool mask_ready, const PackedNanFix& fix) {
    if (!mask_ready) {
        if (has_fma3()) {
            emit_vex_fp_binop(1, 0, 0, 0xC2, esize == 8);
            emit_byte(3); // vcmpunordps/pd xmm1,xmm0,xmm0
        } else {
            emit_byte(0x0F); emit_byte(0x28); emit_byte(0xC8); // movaps xmm1,xmm0
            if (esize == 8) emit_byte(0x66);
            emit_byte(0x0F); emit_byte(0xC2); emit_byte(0xC8); emit_byte(3); // cmpunordps/pd
        }
    }
    if (has_sse41()) {
        if (!q) {
            // Inactive lanes may contain NaNs/zeros; only test the low half.
            emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x7E); emit_byte(0xC9); // movq xmm1,xmm1
        }
        emit_byte(0x66); emit_byte(0x0F); emit_byte(0x38); emit_byte(0x17); emit_byte(0xC9); // ptest xmm1,xmm1
    } else {
        emit_push(RAX);
        if (esize == 8) emit_byte(0x66);
        emit_byte(0x0F); emit_byte(0x50); emit_byte(0xC1); // movmskps/pd eax,xmm1
        emit_byte(0xA9); emit_u32(q ? (esize == 8 ? 3 : 15) : (esize == 8 ? 1 : 3));
        emit_pop(RAX); // POP leaves the TEST flags intact.
    }
    if (defer_guards_) {
        const size_t branch = emit_jcc_rel32_placeholder(5); // JNE: exceptional lanes
        const size_t index = deferred_fp_steps_.size();
        deferred_fp_steps_.push_back({inst, branch, 0, capture_guard_state()});
        deferred_fp_steps_.back().nan_fix = fix;
        return {index, true};
    }
    const size_t hot = emit_jcc_rel32_placeholder(4); // JE: no exceptional lanes
    const size_t fixed = fix.a >= 0 ? emit_packed_nan_fix(fix) : 0;
    const size_t done = emit_fp_interp_step(inst);
    patch_jcc_rel32(hot, static_cast<int32_t>(code_buf_used_ - (hot + 6)));
    if (fixed) patch_jcc_rel32(fixed, static_cast<int32_t>(code_buf_used_ - (fixed + 6)));
    return {done, false};
}
// XMM0 = a op b (FADD, FSUB, FMUL or FDIV) has NaN lanes; makes them Arm's and returns the JE to patch to the commit.
// x86 differs from FPProcessNaNs in two ways. A NaN made from two numbers gets a sign that Arm's default NaN lacks: it is
// cleared here. Of two NaNs x86 returns the first, Arm a signalling second one before a quiet first: that, and FPCR.DN,
// falls through to the interpreter step with XMM0 and every register from XMM3 on as it was. FMLA and FMLS: emit_fma_nan_fix_body.
size_t FrostJIT::emit_packed_nan_fix(const PackedNanFix& fix) {
    auto operand = [&](int dst, int src) {  // vmovaps, or vmovq: lanes that aren't used must not look like a signalling NaN
        if (fix.q) emit_vex3(1, false, 0, 0, dst, src, true, 0x28);
        else emit_vex3(1, false, 0, 2, dst, src, true, 0x7E);
    };
    if (fix.acc >= 0) {
        // Every lane is worked out again, so XMM0 can take the accumulator. FMLS negates the factor first, a NaN's sign too.
        const bool dbl = fix.is_double;
        if (fix.negate) {
            emit_vex3(1, false, 1, 1, 1, 1, true, 0x76);                  // vpcmpeqd xmm1,xmm1,xmm1
            emit_vex3(1, false, 1, 1, 6, 1, true, dbl ? 0x73 : 0x72);     // vpslld/q xmm1,xmm1: the sign bits
            emit_byte(dbl ? 63 : 31);
            emit_vex_fp_binop(1, 1, fix.a, 0x57, false);
        }
        operand(1, fix.negate ? 1 : fix.a);
        if (fix.lane >= 0) {
            emit_vex3(1, false, dbl ? fix.b : 0, 1, 2, fix.b, true, dbl ? (fix.lane ? 0x15 : 0x14) : 0x70);
            if (!dbl) emit_byte(static_cast<uint8_t>(fix.lane * 0x55));
        }
        operand(2, fix.lane >= 0 ? 2 : fix.b);
        operand(0, fix.acc);
        if (cold_stubs_ready_) emit_stub(0xE8, fma_nan_fix_stub_[dbl]);
        else emit_fma_nan_fix_body(dbl);
        return emit_jcc_rel32_placeholder(4);
    }
    operand(1, fix.a);
    operand(2, fix.b);  // can be XMM2 itself (an element of Vm); fix.a is always a cached register
    if (cold_stubs_ready_) {
        emit_stub(0xE8, nan_fix_stub_[fix.is_double]);
    } else {
        emit_packed_nan_fix_body(fix.is_double);
    }
    return emit_jcc_rel32_placeholder(4);
}
// The operands are in XMM1 and XMM2, which it uses up. ZF is set when XMM0 is repaired.
void FrostJIT::emit_packed_nan_fix_body(bool dbl) {
    auto unordered = [&](int dst, int x, int y) { emit_vex_fp_binop(dst, x, y, 0xC2, dbl); emit_byte(3); };
    auto shift_left = [&](int dst, int src, int bits) {               // vpslld/q dst,src,bits
        emit_vex3(1, false, dst, 1, 6, src, true, dbl ? 0x73 : 0x72); emit_byte(static_cast<uint8_t>(bits));
    };
    auto scratch = [&](uint8_t opcode) {                              // vmovups [rsp],xmm3 and [rsp+16],xmm4 (0x11), or back (0x10)
        for (int x : {3, 4}) {
            emit_byte(0xC5); emit_byte(0xF8); emit_byte(opcode);
            emit_modrm_disp(x, RSP, (x - 3) * 16);
        }
    };
    auto move_stack = [&](int8_t by) {                                // lea rsp,[rsp+by], which leaves the flags
        emit_byte(0x48); emit_byte(0x8D); emit_byte(0x64); emit_byte(0x24); emit_byte(static_cast<uint8_t>(by));
    };
    emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, FPCR_OFF); emit_u32(1u << 25);  // test dword [cpu.fpcr], DN
    const size_t default_nan = emit_jcc_rel32_placeholder(5);
    move_stack(-32);
    scratch(0x11);
    unordered(3, 1, 2);                                               // an operand is a NaN
    unordered(1, 1, 1);
    unordered(4, 2, 2);
    emit_vex_fp_binop(1, 1, 4, 0x54, false);                          // both are
    shift_left(2, 2, dbl ? 12 : 9);                                   // b's quiet bit is the sign now
    emit_vex_fp_binop(1, 2, 1, 0x55, false);                          // ... and b's is clear: a signalling NaN
    emit_vex3(2, false, 0, 1, 1, 1, true, dbl ? 0x0F : 0x0E);         // vtestps/pd xmm1,xmm1: the signs
    const size_t signalling = emit_jcc_rel32_placeholder(5);
    unordered(1, 0, 0);
    emit_vex_fp_binop(1, 3, 1, 0x55, false);                          // a NaN result of two numbers
    shift_left(1, 1, dbl ? 63 : 31);
    emit_vex_fp_binop(0, 1, 0, 0x55, false);                          // clear its sign
    patch_jcc_rel32(signalling, static_cast<int32_t>(code_buf_used_ - (signalling + 6)));
    scratch(0x10);
    move_stack(32);
    patch_jcc_rel32(default_nan, static_cast<int32_t>(code_buf_used_ - (default_nan + 6)));
}
// XMM0 = XMM0 + XMM1 * XMM2 in one rounding, with Arm's NaNs (FPMulAdd): of several the addend's, then XMM1's, then XMM2's; a new one is
// positive, and infinity times zero makes a new one even if the addend is a NaN. The CPU's own order isn't used. Sets ZF when done; it
// gives up for a signalling NaN, which goes first in Arm's order, and with FPCR.DN. Uses up XMM0-2.
void FrostJIT::emit_fma_nan_fix_body(bool dbl) {
    auto unordered = [&](int dst, int x, int y) { emit_vex_fp_binop(dst, x, y, 0xC2, dbl); emit_byte(3); };
    auto either = [&](int dst, int x, int y) { emit_vex_fp_binop(dst, x, y, 0x56, false); };
    auto without = [&](int dst, int x, int y) { emit_vex_fp_binop(dst, x, y, 0x55, false); };  // y & ~x
    auto shift = [&](int dst, int src, int bits, bool left) {
        emit_vex3(1, false, dst, 1, left ? 6 : 2, src, true, dbl ? 0x73 : 0x72); emit_byte(static_cast<uint8_t>(bits));
    };
    auto take = [&](int dst, int src, int where) {                    // vblendvps/pd: the lanes of `src` that `where` marks
        emit_vex3(3, false, dst, 1, dst, src, true, dbl ? 0x4B : 0x4A); emit_byte(static_cast<uint8_t>(where << 4));
    };
    constexpr int kFirst = 3, kLast = 7;
    auto scratch = [&](uint8_t opcode) {                              // vmovups [rsp+..],xmm3-7 (0x11), or back (0x10)
        for (int x = kFirst; x <= kLast; ++x) {
            emit_byte(0xC5); emit_byte(0xF8); emit_byte(opcode);
            emit_modrm_disp(x, RSP, (x - kFirst) * 16);
        }
    };
    auto move_stack = [&](int8_t by) {                                // lea rsp,[rsp+by], which leaves the flags
        emit_byte(0x48); emit_byte(0x8D); emit_byte(0x64); emit_byte(0x24); emit_byte(static_cast<uint8_t>(by));
    };
    emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, FPCR_OFF); emit_u32(1u << 25);  // test dword [cpu.fpcr], DN
    const size_t default_nan = emit_jcc_rel32_placeholder(5);
    move_stack(-16 * (kLast - kFirst + 1));
    scratch(0x11);
    unordered(4, 0, 0);                                               // XMM4-6: which operands are NaNs
    unordered(5, 1, 1);
    unordered(6, 2, 2);
    for (int v = 0; v < 3; ++v) {                                     // a signalling one has its quiet bit clear
        const int at = v ? 7 : 3;
        shift(at, v, dbl ? 12 : 9, true);
        without(at, at, 4 + v);
        if (v) either(3, 3, 7);
    }
    emit_vex3(2, false, 0, 1, 3, 3, true, dbl ? 0x0F : 0x0E);         // vtestps/pd xmm3,xmm3: the signs
    const size_t signalling = emit_jcc_rel32_placeholder(5);
    emit_vex_fp_binop(3, 1, 2, 0x59, dbl);
    unordered(3, 3, 3);
    either(7, 5, 6);
    without(3, 7, 3);                                                 // infinity times zero
    either(7, 7, 4);                                                  // an operand is a NaN
    emit_vex3(1, false, 0, 0, 6, 0, true, 0x28);                      // XMM6 = the sum
    emit_vex_fma(6, 1, 2, dbl, false);
    take(2, 1, 5);                                                    // XMM2 = the operand NaN that wins
    take(2, 0, 4);
    take(6, 2, 7);
    unordered(5, 6, 6);
    without(5, 7, 5);
    either(5, 5, 3);                                                  // a new NaN
    shift(4, 5, dbl ? 52 : 23, true);
    shift(4, 4, 1, false);
    take(6, 4, 5);
    emit_vex3(1, false, 0, 0, 0, 6, true, 0x28);
    patch_jcc_rel32(signalling, static_cast<int32_t>(code_buf_used_ - (signalling + 6)));
    scratch(0x10);
    move_stack(16 * (kLast - kFirst + 1));
    patch_jcc_rel32(default_nan, static_cast<int32_t>(code_buf_used_ - (default_nan + 6)));
}
void FrostJIT::finish_simd_fp_guard(SimdFpGuard guard) {
    if (guard.deferred) deferred_fp_steps_[guard.site].resume = code_buf_used_;
    else patch_jmp_rel32(guard.site, static_cast<int32_t>(code_buf_used_ - (guard.site + 5)));
}
void FrostJIT::flush_deferred_fp_steps() {
    for (auto& step : deferred_fp_steps_) {
        patch_jcc_rel32(step.branch, static_cast<int32_t>(code_buf_used_ - (step.branch + 6)));
        if (step.extra) patch_jcc_rel32(step.extra, static_cast<int32_t>(code_buf_used_ - (step.extra + 6)));
        const size_t first = step.state.op_index;
        swap_guard_state(step.state);
        // Restore the pre-instruction value before publishing any pins.
        if (step.restore_acc >= 0)
            emit_vex3(1, false, 0, 0, step.restore_acc, 0, true, 0x28); // vmovaps xd,xmm0
        size_t back;
        if (step.replay_count) {
            // All protected operands still hold pre-group values. Re-emit the
            // original per-op guard and commit, including its PC check, so a
            // finite neighbour never takes a spurious interpreter step.
            defer_guards_ = false;
            for (unsigned j = 0; j < step.replay_count; ++j)
                compile_simd_floating_point_((*cur_insts_)[first + j]);
            defer_guards_ = true;
            back = emit_jmp_rel32_placeholder();
        } else if (step.run) {
            defer_guards_ = false;
            const bool repeated = repeat_packed_run(step.run);
            defer_guards_ = true;
            back = repeated ? emit_jmp_rel32_placeholder() : emit_fp_run_replay(step.run);
        } else {
            if (step.nan_fix.a >= 0) {
                const size_t fixed = emit_packed_nan_fix(step.nan_fix);
                patch_jcc_rel32(fixed, static_cast<int32_t>(step.branch) - static_cast<int32_t>(fixed));
            }
            back = emit_fp_interp_step(step.inst);
        }
        patch_jmp_rel32(back, static_cast<int32_t>(step.resume - (back + 5)));
        swap_guard_state(step.state);
    }
    deferred_fp_steps_.clear();
}
// Scalar FP: each `cold_sites` JCC was taken before the result's commit,
// which the caller has just emitted. The cold sites land on the ARM-semantic
// step and rejoin after the commit. Lean emits the step after the
// block with the layout captured here, as the vector guards do, so the hot
// path falls through with no jump over it; otherwise hot code jumps past it.
void FrostJIT::emit_fp_cold_tail(const IRInst& inst, std::initializer_list<size_t> cold_sites) {
    if (defer_guards_ && cold_sites.size() >= 1 && cold_sites.size() <= 2) {
        auto site = cold_sites.begin();
        DeferredFpStep step{inst, *site, code_buf_used_, capture_guard_state()};
        if (cold_sites.size() == 2) step.extra = *(site + 1);
        deferred_fp_steps_.push_back(std::move(step));
        return;
    }
    const size_t done = emit_jmp_rel32_placeholder();
    for (size_t site : cold_sites)
        patch_jcc_rel32(site, static_cast<int32_t>(code_buf_used_ - (site + 6)));
    const size_t stepped = emit_fp_interp_step(inst);
    patch_jmp_rel32(stepped, static_cast<int32_t>(code_buf_used_ - (stepped + 5)));
    patch_jmp_rel32(done, static_cast<int32_t>(code_buf_used_ - (done + 5)));
}
// JP to the cold step when scalar XMM0 is a NaN (ucomiss/ucomisd sets PF).
size_t FrostJIT::emit_fp_nan_check(bool is_double) {
    if (is_double) emit_byte(0x66);
    emit_byte(0x0F); emit_byte(0x2E); emit_byte(0xC0);  // ucomis xmm0, xmm0
    return emit_jcc_rel32_placeholder(0xA);             // JP
}
// The live mappings at this point (StateRecord.hpp). Every mapped architectural register is in it, not only the dirty ones: a loop's pin
// can be ahead of memory although it is mapped clean. Host temporaries stay in their registers, which the stub preserves.
void FrostJIT::emit_state_record(const IRInst& inst) {
    StateRecord record;
    record.pc = inst.arm_pc;
    for (int r = 0; r < 16; ++r) {
        if (reg_vreg_[r] < 0 || reg_vreg_[r] > 31) continue;
        record.gprs |= uint16_t(1u << r);
        record.gpr_guest[r] = static_cast<uint8_t>(reg_vreg_[r]);
    }
    if (inst.op == IROp::SIMD_NATIVE_EXTRA && steps_in_helper(classify_native_simd(inst.native_simd_opcode()))) {
        record.flags |= StateRecord::Helper;
        record.opcode = inst.native_simd_opcode();
    }
    emit_vector_record(record);
}
void FrostJIT::emit_vector_record(StateRecord& record) {
    if (fp_cache_active_) record.flags |= StateRecord::LowHalves;
    for (int i = 0; vec_cache_active_ && i < vec_pinned_count_; ++i) {
        const int v = vec_pinned_[i], x = vec_cache_[v];
        record.xmms |= uint16_t(1u << x);
        record.xmm_guest[x] = static_cast<uint8_t>(v);
        // As in vec_cache_writeback_all_pinned: later writes of a loop's last trip count too.
        if (vec_valid_[v] && (vec_dirty_[v] || vec_written_this_block_[v])) record.stored |= uint16_t(1u << x);
    }
    uint8_t bytes[StateRecord::kMaxBytes];
    const size_t size = record.write(bytes);
    if (recording_) record_fields_.push_back({static_cast<uint32_t>(code_buf_used_), record.pc, HostReloc::RecordPc, 0});
    for (size_t i = 0; i < size; ++i) emit_byte(bytes[i]);
}
// Behind the frame exit in emit_cold_stubs. Pushes every GPR and stores every XMM so that jit_fp_record_step finds them by number,
// then goes on where it says; every register is as it was, but for the vectors the step reloaded. Flags are not kept: the test that
// led here has already replaced them.
void FrostJIT::emit_fp_step_stub() {
    constexpr int32_t kXmmBytes = 16 * 16, kReturn = 16 * 8;
    auto xmm_slot = [&](uint8_t opcode, int xmm) {  // movaps [rsp+16*xmm],xmm (0x29) or xmm,[...] (0x28)
        emit_rex_if_needed(xmm >= 8, false, false);
        emit_byte(0x0F); emit_byte(opcode);
        emit_modrm_disp(xmm, RSP, 16 * xmm);
    };
    fp_step_stub_ = static_cast<uint32_t>(code_buf_used_);
    for (int r = 15; r >= 0; --r) emit_push(r);
    emit_mov_reg(RDI, RSP);
    emit_mov_reg(RBP, RSP);
    emit_byte(0x48); emit_byte(0x83); emit_byte(0xE4); emit_byte(0xF0);  // and rsp,-16
    emit_byte(0x48); emit_byte(0x81); emit_byte(0xEC); emit_u32(kXmmBytes);  // sub rsp,imm32
    for (int x = 0; x < 16; ++x) xmm_slot(0x29, x);
    emit_mov_reg(RSI, RSP);
    emit_cpu_address(RDX);
    emit_call_abs(reinterpret_cast<void*>(&jit_fp_record_step));
    for (int x = 0; x < 16; ++x) xmm_slot(0x28, x);
    emit_mov_reg(RSP, RBP);
    emit_test_reg(RAX, RAX);
    const size_t leave = emit_jcc_rel32_placeholder(4);  // JE
    emit_store(RSP, kReturn, RAX);
    for (int r = 0; r < 16; ++r) {
        if (r == RSP) emit_add_rsp_imm8(8);
        else emit_pop(r);
    }
    emit_ret();
    patch_jcc_rel32(leave, static_cast<int32_t>(code_buf_used_ - (leave + 6)));
    emit_load(RBP, RSP, RBP * 8);
    emit_load(RAX, CPU_REG, PC_OFF);
    const size_t exit = emit_jmp_rel32_placeholder();
    patch_jmp_rel32(exit, static_cast<int32_t>(static_cast<int64_t>(frame_exit_stub_) - static_cast<int64_t>(exit + 5)));
}
// Commit GPRs and pinned vectors, step the interpreter over inst (or call its helper), then
// reload pinned vectors and restore the saved GPRs. Compile-time mappings
// and dirty flags are left untouched. With the shared stub that is a call and a StateRecord; a JIT without
// cold stubs carries the whole sequence.
size_t FrostJIT::emit_fp_interp_step(const IRInst& inst) {
    emit_pending_nzcv();  // the step can leave the block
    if (cold_stubs_ready_ && !(inst.arm_pc & ~StateRecord::kPcMask)) {
        emit_stub(0xE8, fp_step_stub_);
        const size_t done = emit_jmp_rel32_placeholder();  // ahead of the record: the CPU predicts a return to behind the call
        emit_state_record(inst);
        return done;
    }
    flush_all_vregs_keep();
    for (int v = 0; v < 32; ++v)
        if (vreg_home_[v] >= 0) emit_store_arm(v, vreg_home_[v]);
    // Include dirtiness carried from later writes on a previous loop trip.
    vec_cache_writeback_all_pinned(false);
    const int saved[] = {RAX, RCX, RDX, RSI, RDI, R8, R9, R10, R11};
    for (int r : saved) emit_push(r);
    if (inst.op == IROp::SIMD_NATIVE_EXTRA &&
        steps_in_helper(classify_native_simd(inst.native_simd_opcode()))) {
        emit_cpu_address(RDI);
        emit_mov_imm32_zext(RSI, inst.native_simd_opcode());
        emit_call_aligned(native_simd_helper(classify_native_simd(inst.native_simd_opcode())), 9);
    } else {
        emit_mov_imm64(RAX, inst.arm_pc);
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_load_emu(RDI);
        emit_cpu_address(RSI);
        emit_call_aligned(&jit_fp_interp_step, 9);
        emit_load(RAX, CPU_REG, PC_OFF);
        emit_mov_imm64(RCX, inst.arm_pc + 4);
        emit_cmp_reg(RAX, RCX);
        const size_t resume = emit_jcc_rel32_placeholder(4);
        // An unexpected decode/fetch fault must leave with the handler's state.
        emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp,rbp
        emit_pop(R15); emit_pop(R14); emit_pop(R13);
        emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
        emit_ret();
        patch_jcc_rel32(resume, static_cast<int32_t>(code_buf_used_ - (resume + 6)));
    }
    reload_pinned_vectors();
    for (int i = 8; i >= 0; --i) emit_pop(saved[i]);
    return emit_jmp_rel32_placeholder();
}
// Reload every slot after a step (memory is current then, including a vector guard's destination), but keep compile-time validity: the
// hot path skips this reload, so slots it left memory-authoritative after a helper clobber must stay invalid.
void FrostJIT::reload_pinned_vectors() {
    if (!vec_cache_active_) return;
    for (int i = 0; i < vec_pinned_count_; ++i) {
        const int v = vec_pinned_[i];
        const bool valid = vec_valid_[v];
        vec_emit_load_lo_hi(vec_cache_[v], v);
        vec_valid_[v] = valid;
    }
}
// ── emit_fmov_helper + emit_call_interp ─────────────────────────────────
void FrostJIT::emit_fmov_helper(int dir, int fp_field, uint16_t idx,
                                uint16_t src1, uint16_t dest) {
    int32_t fp_off = fp_field == 0 ? vlo_off(idx) : vhi_off(idx);
    if (dir == 0) {
        // GPR → FP: load src1 vreg into RAX, store to fp_off.
        // We use RAX as a scratch for the memory store. src1's cached
        // value is NOT modified by the store, so we keep src1's mapping
        // intact for later readers.
        //
        // If src1 is cached in a reg OTHER than RAX, RAX's occupant (possibly a dirty vreg) must be spilled BEFORE
        // `emit_mov_reg(RAX, s)` overwrites it: losing it printed printf("%f", 3.14) as "2.000000"
        // (the bfxil result holding x1's low 48 bits sat in RAX and was clobbered by the FMOV_G2F that copies x9 to v[0].lo).
        int s = ensure_vreg(src1, RAX);
        // ── FP-cache path (FMOV_G2F only — lo half): ────────────────
        // Store the GPR value into the pinned XMM (reg-reg) instead of
        // memory, mark it dirty, and zero v_hi in memory as usual.
        if (const int xd = vec_xmm(idx); fp_field == 1 && xd >= 0) {
            emit_vex3(3, true, xd, 1, xd, s, true, 0x22);  // vpinsrq xd, xd, s, 1: only the vector cache admits G2FHI
            emit_byte(1);
            vec_cache_mark_dirty(idx);
            return;
        }
        if (vec_cache_active_ && fp_field == 0) {
            int xd = vec_xmm(idx);
            if (xd >= 0) {
                emit_vmovq_gpr_to_xmm(xd, s);
                vec_cache_mark_dirty(idx);
                // MOVQ clears bits 127:64 of a full-width cached vector; the
                // lo-only scalar cache keeps v_hi in memory.
                if (fp_cache_active_) fp_zero_hi(idx);
                // src1 stays cached in s (value not modified).
                return;
            }
        }
        if (s != RAX) {
            clobber_host_reg(RAX);  // spill dirty vreg in RAX before reuse
            emit_mov_reg(RAX, s);
        }
        emit_store(CPU_REG, fp_off, RAX);
        // FMOV_G2F (fp_field==0) also zeros v[idx].hi per ARM semantics.
        // The zero-load clobbers RAX, so we must spill any dirty vreg
        // cached there BEFORE overwriting. Use a DIFFERENT reg (RCX) for
        // the zero to avoid clobbering src1 in RAX entirely.
        if (fp_field == 0) {
            const int32_t hi_off = vhi_off(static_cast<int>(idx));
            // Use RCX as scratch for the zero (doesn't disturb src1 in RAX).
            // clobber_host_reg(RCX) spills any dirty vreg cached in RCX.
            clobber_host_reg(RCX);
            emit_mov_imm32_zext(RCX, 0);
            emit_store(CPU_REG, hi_off, RCX);
        }
        // src1 stays cached in its reg (RAX or wherever ensure_vreg put it).
        // No mapping drop needed — the store didn't modify src1.
    } else {
        // FP → GPR: load fp_off into a fresh vreg for dest.
        int d = alloc_reg();
        if (const int xs = vec_xmm(idx); fp_field == 1 && xs >= 0) {
            emit_vex3(3, true, 0, 1, xs, d, true, 0x16);  // vpextrq d, xs, 1
            emit_byte(1);
            set_vreg_reg(dest, d);
            return;
        }
        if (vec_cache_active_ && fp_field == 0) {
            int xs = vec_xmm(idx);
            if (xs >= 0) {
                // Pinned source: reg-reg move (no memory).
                emit_vmovq_xmm_to_gpr(d, xs);
                set_vreg_reg(dest, d);
                return;
            }
        }
        emit_load(d, CPU_REG, fp_off);
        set_vreg_reg(dest, d);
    }
}
// ── emit_call_interp ───────────────────────────────────────────────────
void FrostJIT::emit_call_interp(uint64_t arm_pc, bool ends_block) {
    if (!flags_in_host_ && pending_nzcv()) {  // vector code without a native form here; the loop's branch finds the flags in memory
        emit_pending_nzcv();
        nzcv_lazy_.active = false;
    }
    // Write dirty guest registers back before handing control to the interpreter.
    flush_all_vregs();
    // Materialize host flags to pstate if valid.
    if (flags_in_host_) {
        if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
        flags_in_host_ = false;
        // Flag packing preserves RAX here. Conservatively discard all three scratch mappings;
        // their guest values were already written back.
        invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
    }
    // flush_all_vregs already called above (before
    // materialize_flags). All dirty vregs are now in cpu.regs[]/stack.
    // SP (vreg 31) may have been flushed above, but force-check here
    // in case the materialize introduced a new dirty SP (it shouldn't).
    if (vreg_home_[31] >= 0 && vreg_dirty_[31]) {
        evict_vreg(31);
    }
    // A loop's pin written after this step on the previous trip is mapped clean here but ahead of cpu.regs[]. The step may
    // leave the block (a stop request, a fault), and that exit stores no registers.
    for (int v = 0; v <= 30; ++v)
        if (arch_pin_[v] >= 0 && vreg_home_[v] == arch_pin_[v]) emit_store_arm(v, arch_pin_[v]);
    // ── Vector cache guard ──────────────────────────────────────────────
    // jit_interp_step is a real host function call; per the SysV ABI all
    // XMM0-15 are caller-saved and would clobber the guest vectors pinned
    // in XMM3-15. Write them back to cpu.v_lo/v_hi before the call and
    // reload them after. Cached vector ops can step here themselves (64-bit
    // SSHR/SSRA/SRSRA have no SSE form), so publish every pin written
    // anywhere in the block, as the BL path does: in a self-loop a value
    // written after this call is clean at this codegen point but carried
    // dirty into the next iteration, and the reload below would drop it.
    if (vec_cache_active_) {
        vec_cache_writeback_all_pinned();
    }
    emit_push(WIN_REG);  // save R10 (caller-saved)  — 1 push
    emit_push(RAX);      // save RAX                 — 2 pushes (EVEN → no align fixup needed)
    // Set cpu.pc = arm_pc.
    emit_mov_imm_to_rax(arm_pc);
    emit_store(CPU_REG, PC_OFF, RAX);
    // Set args: RDI = emu, RSI = cpu.
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_call_aligned(&jit_interp_step, /*num_pushed=*/2);
    emit_pop(RAX);       // restore RAX
    emit_pop(WIN_REG);   // restore WIN_REG
    // Reload PC into RAX.
    emit_load(RAX, CPU_REG, PC_OFF);
    // invalidate ALL cache mappings after the call.
    // We can't keep callee-saved vregs cached because the interpreter
    // may have modified cpu.regs[] for registers that the JIT has
    // cached as non-dirty. A STORE_REG earlier in the block may have
    // written to cpu.regs[R], but a vreg loaded from R before that
    // STORE_REG would still hold the OLD value. After the interpreter
    // call, we must reload everything from cpu.regs[] to be safe.
    invalidate_all_vregs();
    if (vec_cache_active_) {
        vec_emit_prologue_loads();
    }
    if (!ends_block) {
        uint64_t next_pc = arm_pc + 4;
        if (next_pc <= 0xFFFFFFFFULL) {
            emit_mov_imm32_zext(RCX, static_cast<uint32_t>(next_pc));
        } else {
            emit_mov_imm64(RCX, next_pc);
        }
        emit_cmp_reg(RCX, RAX);
        size_t jne_patch = emit_jcc_rel32_placeholder(5);
        call_interp_branch_patches_.push_back(jne_patch);
    }
}
// ── emit_native_libc_entry — host-native memcpy/memmove/memset/inflate ─────
// Emitted at the chain entry of the block that starts a registered guest routine (NativeLibc.hpp), where RBX is
// CPU_REG, nothing is cached in a host register and every guest register is in cpu.regs[]. A memory routine's call below
// kNativeLibcMinBytes skips all of it. Any other stores cpu.pc, calls the helper, and when the helper did the
// whole routine (it leaves cpu.pc at the return address instead of the routine's own entry) leaves through the dynamic
// exit that CALL_INTERP uses for a changed pc: it returns to the dispatcher, which runs the caller. When the helper
// declines, execution falls into the block's own code, which runs the guest routine as usual.
void FrostJIT::emit_native_libc_entry(uint64_t start_pc, uint32_t kind) {
    record_needs_proof_ = true;  // the shifted PC is not the registered entry
    // The inline pc store below is explicit, so this call does not also need the chain entry's.
    const bool calls_out_before = block_calls_out_;
    size_t small = 0;
    if (native_libc_takes_size(static_cast<NativeLibcKind>(kind))) {
        emit_load_arm(RAX, 2);                                  // x2: the size
        emit_alu_imm(RAX, 7, static_cast<int32_t>(kNativeLibcMinBytes));  // cmp rax, imm32 (unsigned compare below)
        small = emit_jcc_rel32_placeholder(0x2);                // jb: too small to repay the exit
    }
    emit_mov_imm_to_rax(start_pc);
    emit_store(CPU_REG, PC_OFF, RAX);                       // cpu.pc = the routine's entry
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_mov_imm32(RDX, static_cast<int32_t>(kind));
    emit_push(WIN_REG);  // R10 is the window base for the whole chain; the helper may clobber it (caller-saved)
    emit_call_aligned(reinterpret_cast<void*>(&jit_native_libc), /*num_pushed=*/1);
    emit_pop(WIN_REG);
    emit_load(RAX, CPU_REG, PC_OFF);                        // the pc the helper left
    if (start_pc <= 0xFFFFFFFFULL) emit_mov_imm32_zext(RCX, static_cast<uint32_t>(start_pc));
    else emit_mov_imm64(RCX, start_pc);
    emit_cmp_reg(RCX, RAX);
    call_interp_branch_patches_.push_back(emit_jcc_rel32_placeholder(5));  // jne: handled, leave with RAX = pc
    if (small) patch_jcc_rel32(small, static_cast<int32_t>(code_buf_used_ - (small + 6)));
    block_calls_out_ = calls_out_before;
}
void FrostJIT::emit_native_return() {
    emit_load_arm(RAX, 30);
    if (chain_skip_enabled() && !dbg().no_chain) {
        if (uses_return_ring()) emit_ring_return();
        emit_indirect_branch_probe();
    }
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(false);
}
size_t FrostJIT::emit_forget_native_fault() {
    const size_t start = code_buf_used_;
    const bool calls_out_before = block_calls_out_;  // the helper doesn't read cpu.pc
    emit_push(WIN_REG);
    emit_call_aligned(reinterpret_cast<void*>(&jit_forget_fault), 1, false);
    emit_pop(WIN_REG);
    block_calls_out_ = calls_out_before;
    return start;
}
void FrostJIT::redirect_fault_site(size_t site, size_t code_offset) {
    const uint64_t entry = fault_sites_[site].load(std::memory_order_relaxed);
    fault_sites_[site].store((entry & ~uint64_t(UINT32_MAX)) | code_offset, std::memory_order_relaxed);
}
// ── emit_call_vdso_clock — native vDSO clock fast path ─────────────────
// Like emit_call_interp, but calls jit_vdso_clock_svc(emu, cpu, svc_pc)
// instead of stepping the interpreter. Used for SVC instructions that live
// inside the vDSO mapping: the clock stubs (gettimeofday/clock_gettime/
// clock_getres) are handled by reading the host clock directly, skipping
// step()/decode/syscall-dispatch entirely. Non-clock vDSO svcs (e.g.
// __kernel_rt_sigreturn) fall back to Emulator::syscall() inside the helper.
void FrostJIT::emit_call_vdso_clock(uint64_t arm_pc) {
    flush_all_vregs();
    if (flags_in_host_) {
        if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
        flags_in_host_ = false;
        invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
    }
    if (vreg_home_[31] >= 0 && vreg_dirty_[31]) {
        evict_vreg(31);
    }
    emit_push(WIN_REG);  // save R10 (caller-saved)  — 1 push
    emit_push(RAX);      // save RAX                 — 2 pushes (EVEN → no align fixup)
    // Set cpu.pc = svc_pc (the helper advances it to svc_pc+4).
    emit_mov_imm_to_rax(arm_pc);
    emit_store(CPU_REG, PC_OFF, RAX);
    // Set args: RDI = emu, RSI = cpu, RDX = svc_pc.
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_mov_reg(RDX, RAX);
    emit_call_aligned(&jit_vdso_clock_svc, /*num_pushed=*/2);
    emit_pop(RAX);       // restore RAX
    emit_pop(WIN_REG);   // restore WIN_REG
    // Reload PC into RAX.
    emit_load(RAX, CPU_REG, PC_OFF);
    // The helper may have touched cpu.regs[]/vregs — reload everything.
    invalidate_all_vregs();
}
// ── emit_call_native_svc — syscall exit ─────────────────────────────────
// A thunk SVC (x8 == THUNK_SVC_NUMBER: the GraphicThunk/AudioThunk/DisplayThunk
// trampolines) is short and very frequent, so it keeps the inline call into
// jit_native_svc. Every other SVC can block for as long as the guest likes
// (futex, epoll, sleep), and a thread blocked inside a generated-code frame
// pins that code in memory. It records the SVC's address in cpu.jit_svc_pc and
// leaves the block instead; run_block and jit_call_helper then run the syscall
// from C++ (FrostJIT::run_pending_svc), which also advances cpu.pc, so the
// semantics match the interpreter's SVC_IMM case: the PC is already the return
// address while the syscall runs, and the syscall may change cpu.pc.
// SVC is a vector-cache boundary with unknown effects: compile_ir_inst writes
// the pinned vectors back and switches the cache off before this is emitted,
// so no writeback/reload round-trip is needed here.
void FrostJIT::emit_call_native_svc(uint64_t arm_pc) {
    flush_all_vregs();
    if (flags_in_host_) {
        if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
        flags_in_host_ = false;
        invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
    }
    if (vreg_home_[31] >= 0 && vreg_dirty_[31]) {
        evict_vreg(31);
    }
    // flush_all_vregs left cpu.regs[] current, so x8 is read from memory.
    emit_load(RCX, CPU_REG, reg_off(8));
    emit_alu_imm(RCX, 7, THUNK_SVC_NUMBER);  // CMP
    const size_t thunk = emit_jcc_rel32_placeholder(0x4);  // JE
    emit_mov_imm_to_rax(arm_pc);
    emit_store(CPU_REG, offsetof(CPU, jit_svc_pc), RAX);
    const size_t joined = emit_jmp_rel32_placeholder();
    patch_jcc_rel32(thunk, static_cast<int32_t>(code_buf_used_ - (thunk + 6)));
    emit_push(WIN_REG);  // save R10 (caller-saved)  — 1 push
    emit_push(RAX);      // save RAX                 — 2 pushes (EVEN → no align fixup)
    // Set cpu.pc = svc_pc (the helper advances it to svc_pc+4).
    emit_mov_imm_to_rax(arm_pc);
    emit_store(CPU_REG, PC_OFF, RAX);
    // Set args: RDI = emu, RSI = cpu, RDX = svc_pc.
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_mov_reg(RDX, RAX);
    emit_call_aligned(&jit_native_svc, /*num_pushed=*/2);
    emit_pop(RAX);       // restore RAX
    emit_pop(WIN_REG);   // restore WIN_REG
    // Reload PC into RAX (the syscall may have changed cpu.pc).
    emit_load(RAX, CPU_REG, PC_OFF);
    // Pending SVC: RAX is its address, which the epilogue stores as cpu.pc.
    patch_jmp_rel32(joined, static_cast<int32_t>(code_buf_used_ - (joined + 5)));
    // The helper may have touched cpu.regs[]/vregs — reload everything.
    invalidate_all_vregs();
}
} // namespace arm64emu
