// Atomics.cpp — native LDXR/LDAXR/STXR/STLXR/STLR sequences, and LDXP/STXP of X registers (width 16).
//
// The exclusive monitor is a table of bucket words (System/Core/
// ExclusiveMonitor.hpp: lock bit + version). These sequences inline its
// protocol so that an LL/SC pair costs a few dozen instructions instead of
// two C calls:
//   LDXR  : read the bucket version, then the value, then tag the CPU
//           (excl_tag_*, excl_value, excl_ver). The version comes first.
//   STXR  : tag check; take the bucket with `lock cmpxchg` only if it is
//           unlocked at the LDXR's version (a bucket another CPU holds fails
//           the store at once); `lock cmpxchg` of the loaded value; unlock,
//           with a version bump (`add [bucket], 1`) when the write happened.
//   STLR  : lock the bucket (waiting for it), store, unlock with a bump by a locked instruction, which later LDARs wait for.
//   Pairs : the load reads two words (the architecture promises one 16-byte read only once the store succeeds) and the store
//           is one `lock cmpxchg16b`. That needs RBX, our CPU pointer: RSI keeps it, and the fault stub puts it back. A
//           misaligned pair would make CMPXCHG16B fault as a non-canonical address does, so it is stepped instead, as
//           is every pair store on a CPU without the instruction.
// The access sits at a registered fault site whose stub first releases the
// bucket (the lock is held there) and then continues to the generic recovery
// stub, which steps the interpreter over the instruction under the same
// protocol. A store-release that finds the bucket held calls jit_excl_lock_slow.
//   kAtomExclusive* (a whole LDXR..STXR/CBNZ loop): holds the bucket as STLR does around one `lock xadd` or `xchg`, or a
//           `lock cmpxchg` loop that sets bits. It writes and bumps even when the bits are set: after a DMB ST, a CPU that
//           then clears them must see the stores before the barrier. The locked write keeps later loads behind it, which a
//           STLXR needs. Its guard always checks the page's write permission, and a fault steps the LDXR: the rest of the
//           loop then runs as single instructions and STXR faults at its own pc.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/ExclusiveMonitor.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>

namespace arm64emu {

namespace {
constexpr int32_t kTagValid = offsetof(CPU, excl_tag_valid);
constexpr int32_t kTagAddr  = offsetof(CPU, excl_tag_addr);
constexpr int32_t kTagSize  = offsetof(CPU, excl_tag_size);
constexpr int32_t kValue    = offsetof(CPU, excl_value);
constexpr int32_t kValueHi  = offsetof(CPU, excl_value_hi);
constexpr int32_t kStoreHi  = offsetof(CPU, excl_store_hi);
constexpr int32_t kVersion  = offsetof(CPU, excl_ver);
// Only the straight-line tail can consume this spill. Both addresses must
// already be the same immutable scratch vreg after IR forwarding. An entry
// at the store itself is a separate translation and has no cached pointer.
bool paired_retry(const std::vector<IRInst>& ops, size_t i) {
    if (i + 9 != ops.size()) return false;
    const auto* p = ops.data() + i;
    const auto& ld = p[0];
    const auto& st = p[6];
    if (st.op != IROp::STXR_FAST || st.arm_pc != ld.arm_pc + 8 ||
        ld.src1 <= 32 || ld.src1 != st.src1 || st.llsc_width() != ld.llsc_width() ||
        p[1].op != IROp::STORE_REG || p[2].op != IROp::IMM || p[3].op != IROp::ADD ||
        p[4].op != IROp::ZEXT || p[5].op != IROp::STORE_REG ||
        p[7].op != IROp::STORE_REG || p[8].op != IROp::BRCOND_ZERO ||
        p[8].src1 != st.dest || p[8].branch_target() != ld.arm_pc) return false;
    for (size_t j = 0; j < 6; ++j)
        if (p[j].dest == ld.src1) return false;
    return true;
}
} // namespace

bool FrostJIT::compile_llsc_native(const IRInst& inst) {
    // Needs the recoverable guard that emit_memory_guard set up: it bounds- and
    // permission-checked the access and left the cold exit to resume at.
    if (!memory_fault_stub_ || !window_base_ || !inst.arm_pc) return false;
    const int w = inst.llsc_width();
    const bool pair = w == 16;
    if (w != 1 && w != 2 && w != 4 && w != 8 && !pair) return false;
    const bool exclusive = inst.llsc_exclusive();
    constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
    const size_t generic_stub = memory_fault_stub_;
    clobber_flags();
    flush_invalidate_host_regs(MEM_CLOBBER);
    load_vreg_to_reg(RAX, inst.src1);  // guest address
    int result = -1;                   // the register that holds inst.dest at the end

    // R9 = &bucket(RAX); clobbers RDX.
    auto bucket_address = [&] {
        emit_byte(0x89); emit_byte(modrm(3, RAX, RDX));              // mov edx, eax
        emit_shift_imm8(RDX, 5, 3);                                  // shr rdx, 3
        emit_byte(0x69); emit_byte(modrm(3, RDX, RDX));              // imul edx, edx, kHashMul
        emit_u32(ExclusiveMonitor::kHashMul);
        emit_shift_imm8(RDX, 5, 32 - ExclusiveMonitor::kBucketBits); // shr rdx, 21
        emit_shift_imm8(RDX, 4, 6);                                  // shl rdx, 6
        emit_mov_imm64(R9, reinterpret_cast<uint64_t>(&g_exclusive_monitor.buckets[0]));
        note_host_reloc(HostReloc::Image);
        emit_add_reg(R9, RDX);
    };
    auto mov_byte_cpu = [&](int32_t off, uint8_t v) {                // mov byte [rbx+off], v
        emit_byte(0xC6); emit_modrm_disp(0, CPU_REG, off); emit_byte(v);
    };
    auto unlock_keep = [&] {                                         // and qword [r9], -2
        emit_byte(0x49); emit_byte(0x83); emit_byte(0x21); emit_byte(0xFE);
    };
    auto unlock_bump = [&] {                                         // add qword [r9], 1
        emit_byte(0x49); emit_byte(0x83); emit_byte(0x01); emit_byte(1);
    };
    // Lock the bucket in R9. The uncontended path is one locked instruction.
    // Cold stubs sit ahead of the code that needs them: the fault stub (which
    // the access below registers) and the contended path.
    size_t fault_stub = 0;
    auto take_lock = [&](bool with_fault_stub) {
        const size_t over = emit_jmp_rel32_placeholder();
        if (with_fault_stub) {
            fault_stub = code_buf_used_;
            unlock_keep();
            const size_t to_generic = emit_jmp_rel32_placeholder();
            patch_jmp_rel32(to_generic, static_cast<int32_t>(generic_stub) - static_cast<int32_t>(to_generic + 5));
        }
        const size_t contended = code_buf_used_;
        emit_push(WIN_REG); emit_push(RAX); emit_push(RCX); emit_push(R9);
        emit_mov_reg(RDI, R9);
        emit_call_aligned(&jit_excl_lock_slow, 4);
        emit_pop(R9); emit_pop(RCX); emit_pop(RAX); emit_pop(WIN_REG);
        const size_t locked = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(over, static_cast<int32_t>(code_buf_used_ - (over + 5)));
        emit_byte(0xF0); emit_byte(0x49); emit_byte(0x0F); emit_byte(0xBA);  // lock bts qword [r9], 0
        emit_byte(0x29); emit_byte(0x00);
        const size_t jc = emit_jcc_rel32_placeholder(2);                       // jc contended
        patch_jcc_rel32(jc, static_cast<int32_t>(contended) - static_cast<int32_t>(jc + 6));
        patch_jmp_rel32(locked, static_cast<int32_t>(code_buf_used_ - (locked + 5)));
    };

    if (inst.op == IROp::ATOMIC) {  // kAtomExclusive*
        const uint8_t atom_op = inst.atomic_params().atom_op;
        load_vreg_to_reg(RCX, inst.src2);
        if (w == 4) { emit_byte(0x89); emit_byte(0xC9); }             // mov ecx, ecx
        bucket_address();
        take_lock(true);
        emit_mov_reg(R11, RAX);                                      // the contended path is a call
        emit_untag_data_address(R11);
        memory_fault_stub_ = fault_stub;
        if (atom_op == kAtomExclusiveOr) {
            emit_load_mem(RAX, R11, 0, w, false, true);
            const size_t retry = code_buf_used_;
            emit_mov_reg(RDX, RAX);
            emit_or_reg(RDX, RCX);
            register_memory_fault_site();
            emit_byte(0xF0); emit_byte(w == 8 ? 0x4B : 0x43);        // lock cmpxchg [r10+r11], rdx
            emit_byte(0x0F); emit_byte(0xB1); emit_byte(0x14); emit_byte(0x1A);
            const size_t lost = emit_jcc_rel32_placeholder(5);       // a plain store or LSE atomic got in
            patch_jcc_rel32(lost, static_cast<int32_t>(retry) - static_cast<int32_t>(lost + 6));
            emit_mov_reg(RDX, RAX);
        } else {
            emit_mov_reg(RDX, RCX);
            register_memory_fault_site();
            emit_byte(0xF0); emit_byte(w == 8 ? 0x4B : 0x43);        // lock xadd / xchg [r10+r11], rdx: the old value, zero-extended
            if (atom_op == kAtomExclusiveAdd) { emit_byte(0x0F); emit_byte(0xC1); } else emit_byte(0x87);
            emit_byte(0x14); emit_byte(0x1A);
        }
        memory_fault_stub_ = generic_stub;
        unlock_bump();
        mov_byte_cpu(kTagValid, 0);
        result = RDX;
    } else if (inst.op == IROp::LDXR_FAST) {
        if (exclusive) {
            bucket_address();
            // The guarded load dominates the store. No skip can jump past
            // it, and a fault exits rather than rejoining. Reserve one slot
            // in the frame's 64-byte allowance, disjoint from vreg spills.
            if (w == 4 && cur_insts_ && skip_fixups_.empty() && inlined_ranges_.empty() &&
                paired_retry(*cur_insts_, cur_op_index_)) {
                llsc_bucket_slot_ = -8 * ++num_stack_slots_;
                emit_store(RBP, llsc_bucket_slot_, R9);
            }
            emit_load(RDX, R9, 0);                                   // version first,
            emit_alu_imm(RDX, 4, -2);                                // without the lock bit
            emit_store(CPU_REG, kVersion, RDX);
        }
        emit_load_mem(RCX, RAX, 0, pair ? 8 : w, false);             // then the value (fault site)
        if (pair) {
            emit_load_mem(R8, RAX, 8, 8, false);                     // and its second word (fault site)
            emit_store(CPU_REG, kValueHi, R8);
        }
        if (exclusive) {
            mov_byte_cpu(kTagValid, 1);
            emit_store(CPU_REG, kTagAddr, RAX);
            emit_byte(0xC7); emit_modrm_disp(0, CPU_REG, kTagSize); emit_u32(w);
            emit_store(CPU_REG, kValue, RCX);
        }
        result = RCX;
    } else if (inst.op == IROp::STLR_FAST) {
        load_vreg_to_reg(RCX, inst.src2);
        bucket_address();
        take_lock(true);
        memory_fault_stub_ = fault_stub;
        emit_store_mem(RAX, 0, RCX, w);                              // fault site
        memory_fault_stub_ = generic_stub;
        // A later LDAR may not pass a store-release (Arm's RCsc), but x86 lets a load pass a store.
        // The locked unlock keeps them in order, as fetch_add in ExclusiveMonitor::Hold does.
        emit_byte(0xF0);
        unlock_bump();
    } else {  // STXR_FAST
        load_vreg_to_reg(pair ? R8 : RCX, inst.src2);
        std::vector<size_t> fail, fail_unlock;
        emit_byte(0x80); emit_modrm_disp(7, CPU_REG, kTagValid); emit_byte(0);       // cmp byte [tag_valid], 0
        fail.push_back(emit_jcc_rel32_placeholder(4));                                // je fail
        emit_byte(rex(true, false, false, false)); emit_byte(0x3B);                  // cmp rax, [tag_addr]
        emit_modrm_disp(RAX, CPU_REG, kTagAddr);
        fail.push_back(emit_jcc_rel32_placeholder(5));                                // jne fail
        emit_byte(0x83); emit_modrm_disp(7, CPU_REG, kTagSize); emit_byte(w);        // cmp dword [tag_size], w
        fail.push_back(emit_jcc_rel32_placeholder(5));
        if (pair) {
            emit_byte(0xA8); emit_byte(15);                                           // test al, 15
            const size_t misaligned = emit_jcc_rel32_placeholder(5);
            patch_jcc_rel32(misaligned, static_cast<int32_t>(generic_stub) - static_cast<int32_t>(misaligned + 6));
            if (!cpu_features_.cx16) {                                                // never returns here
                const size_t step = emit_jmp_rel32_placeholder();
                patch_jmp_rel32(step, static_cast<int32_t>(generic_stub) - static_cast<int32_t>(step + 5));
            }
        }
        // Cache only the address of the process-global bucket, never its
        // contents or a guest memory mapping. Both guards still run.
        if (llsc_bucket_slot_ && cur_insts_ && cur_op_index_ + 3 == cur_insts_->size())
            emit_load(R9, RBP, llsc_bucket_slot_);
        else
            bucket_address();
        // A version that already differs fails without taking the bucket. On a
        // contended word most stores fail, and each failure used to pay a full
        // lock cycle (two locked instructions plus the release) for a store that
        // could not land. This read is shared and invalidates nothing.
        emit_load(RDX, R9, 0);
        emit_alu_imm(RDX, 4, -2);
        emit_byte(rex(true, false, false, false)); emit_byte(0x3B);                  // cmp rdx, [excl_ver]
        emit_modrm_disp(RDX, CPU_REG, kVersion);
        std::vector<size_t> fail_before_lock;
        fail_before_lock.push_back(emit_jcc_rel32_placeholder(5));
        // Take the bucket only when it is unlocked and still at the LDXR's version: one `lock cmpxchg` checks both.
        // A bucket another CPU holds fails this store at once instead of waiting for it, a spurious failure the
        // architecture allows and every guest retry loop absorbs. The holder's store goes on, so the CPUs as a whole
        // keep making progress, as on hardware.
        emit_mov_reg(R11, RAX);
        emit_untag_data_address(R11);  // the reservation keeps the tagged address, as the interpreter does
        emit_load(RAX, CPU_REG, kVersion);                                            // expected: version, unlocked
        emit_mov_reg(RDX, RAX);
        emit_alu_imm(RDX, 0, 1);                                                      // new: the same, locked
        emit_byte(0xF0); emit_byte(0x49); emit_byte(0x0F); emit_byte(0xB1);          // lock cmpxchg [r9], rdx
        emit_byte(0x11);
        fail_before_lock.push_back(emit_jcc_rel32_placeholder(5));                    // jne fail
        // The fault stub of the access below releases the bucket, then recovers as any access does.
        const size_t over_stub = emit_jmp_rel32_placeholder();
        fault_stub = code_buf_used_;
        if (pair) emit_mov_reg(CPU_REG, RSI);
        unlock_keep();
        const size_t to_generic = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(to_generic, static_cast<int32_t>(generic_stub) - static_cast<int32_t>(to_generic + 5));
        patch_jmp_rel32(over_stub, static_cast<int32_t>(code_buf_used_ - (over_stub + 5)));
        emit_load(RAX, CPU_REG, kValue);                                              // expected = loaded value
        if (pair) {
            emit_load(RDX, CPU_REG, kValueHi);
            emit_load(RCX, CPU_REG, kStoreHi);
            emit_mov_reg(RSI, CPU_REG);
            emit_mov_reg(RBX, R8);
        }
        memory_fault_stub_ = fault_stub;
        register_memory_fault_site();
        memory_fault_stub_ = generic_stub;
        if (pair) {
            emit_byte(0xF0); emit_byte(0x4B); emit_byte(0x0F); emit_byte(0xC7);      // lock cmpxchg16b [r10+r11]
            emit_byte(0x0C); emit_byte(0x1A);
            emit_mov_reg(CPU_REG, RSI);                                               // keeps the flags
        } else {
            emit_byte(0xF0);                                                          // lock cmpxchg [r10+r11], rcx
            if (w == 2) emit_byte(0x66);
            emit_byte(w == 8 ? 0x4B : 0x43);
            emit_byte(0x0F); emit_byte(w == 1 ? 0xB0 : 0xB1);
            emit_byte(0x0C); emit_byte(0x1A);
        }
        fail_unlock.push_back(emit_jcc_rel32_placeholder(5));                         // jne fail_unlock
        unlock_bump();
        emit_mov_imm32_zext(RDX, 0);
        mov_byte_cpu(kTagValid, 0);
        const size_t done = emit_jmp_rel32_placeholder();
        const size_t unlock_at = code_buf_used_;
        for (size_t f : fail_unlock) patch_jcc_rel32(f, static_cast<int32_t>(unlock_at - (f + 6)));
        unlock_keep();
        const size_t fail_at = code_buf_used_;
        for (size_t f : fail) patch_jcc_rel32(f, static_cast<int32_t>(fail_at - (f + 6)));
        for (size_t f : fail_before_lock) patch_jcc_rel32(f, static_cast<int32_t>(fail_at - (f + 6)));
        mov_byte_cpu(kTagValid, 0);
        emit_mov_imm32_zext(RDX, 1);
        patch_jmp_rel32(done, static_cast<int32_t>(code_buf_used_ - (done + 5)));
        result = RDX;
    }
    invalidate_host_regs(MEM_CLOBBER);
    if (result >= 0) set_vreg_reg(inst.dest, result);
    return true;
}

} // namespace arm64emu
