// NativeMutex.cpp — pthread_mutex_lock and pthread_mutex_unlock of Android's Bionic, for a mutex nobody waits for.
//
// Taking a free mutex is one compare-and-swap, but Bionic's own code needs about 55 guest instructions for it, because every type but
// the plain one goes through its general function. The host says which guest routines these are (NativeLibc.hpp), after checking that
// the library's code is a build it knows. The block that starts there begins with this entry, which does the whole call and returns as
// the routine's RET would, or changes nothing and falls into the block's own code. That runs whenever the mutex is taken, contended,
// locked again by its owner, destroyed, of the priority-inheritance type or not accessible, so every wait, wake, error and fault stays
// the guest's.
//
// pthread_mutex_internal_t (libc/bionic/pthread_mutex.cpp, android-15.0.0_r1): a 16-bit state at 0 and the owner's tid at 4, kept only
// for the recursive and error-checking types. State: bits 0-1 free, locked or locked with waiters; 2-12 how often the owner locked it
// again; 13 shared between processes; 14-15 the type (0 plain, 1 recursive, 2 error-checking, 3 priority inheritance; a destroyed
// mutex is 0xffff). The thread's tid is at 16 in its pthread_internal_t, which TLS slot 1 points to.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/CPU.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace arm64emu {
namespace {
constexpr int32_t kOwner = 4;
constexpr uint32_t kLockBits = 0x1fff;  // the state and the count
constexpr uint32_t kType = 0xc000;
constexpr int32_t kThreadSlot = 8, kThreadTid = 16;
}  // namespace

// Emitted at the chain entry, like emit_native_libc_entry: RBX is the CPU, R10 the window, nothing is cached and the flags are free.
// R9 = the mutex, RAX = its state as read, RCX = the state to write, R8 = this thread's tid.
void FrostJIT::emit_native_mutex_entry(uint64_t start_pc, bool unlock) {
    const bool gated = !access_unguarded(start_pc);
    std::vector<size_t> decline, restore;  // rel32 jumps to the guest's code, and to it after putting the owner back
    struct Site { size_t index; bool restore; };
    std::vector<Site> sites;
    const auto decline_if = [&](uint8_t condition) { decline.push_back(emit_jcc_rel32_placeholder(condition)); };
    const auto gate = [&](int address, uint64_t span) {
        if (!gated) return;
        decline_if(static_cast<uint8_t>(emit_window_bound_cmp(address, span, R11, true)));  // closed while a page needs software checks
    };
    static_assert(kThreadTid + 4 <= Memory::JIT_WINDOW_LIMIT_MAX_WIDTH);
    // A fault anywhere below ends in the guest's code, which makes the access again and faults at its own pc.
    const auto access = [&](auto&& emit, bool put_back = false) {
        const uint64_t before = fault_sites_added_;
        memory_fault_stub_ = 1;  // patched below
        emit();
        memory_fault_stub_ = 0;
        if (fault_sites_added_ != before) sites.push_back({fault_last_site_, put_back});
    };
    const auto compare_and_swap = [&](bool put_back) {
        access([&] {
            register_memory_fault_site();
            for (uint8_t byte : {0xF0, 0x66, 0x43, 0x0F, 0xB1}) emit_byte(byte);  // lock cmpxchg word [r10+r9], cx
            emit_modrm_sib_win(RCX, R9, 0);
        }, put_back);
        (put_back ? restore : decline).push_back(emit_jcc_rel32_placeholder(5));
    };
    const auto test_state = [&](uint32_t bits) { emit_byte(0xA9); emit_u32(bits); };  // test eax, bits

    emit_load_arm(R9, 0);
    emit_untag_data_address(R9, true);
    gate(R9, 8);
    emit_byte(0x41); emit_byte(0xF6); emit_byte(0xC1); emit_byte(7);                  // test r9b, 7
    const size_t misaligned = emit_jcc_rel32_placeholder(5);
    const size_t aligned = code_buf_used_;
    access([&] { emit_load_mem(RAX, R9, 0, 2, false, true); });
    if (unlock) {
        emit_byte(0x89); emit_byte(0xC1);                                              // mov ecx, eax
        emit_byte(0x81); emit_byte(0xE1); emit_u32(kLockBits);                         // and ecx, kLockBits
        emit_byte(0x83); emit_byte(0xF9); emit_byte(1);                                // cmp ecx, 1: locked once, no waiters
        decline_if(5);
    } else {
        test_state(kLockBits);
        decline_if(5);
    }
    emit_byte(0x8D); emit_byte(0x48); emit_byte(unlock ? 0xFF : 0x01);                 // lea ecx, [rax -/+ 1]
    test_state(kType);
    const size_t plain = emit_jcc_rel32_placeholder(4);
    emit_byte(0x3D); emit_u32(kType);                                                  // cmp eax, kType
    decline_if(3);
    emit_load(R8, CPU_REG, offsetof(CPU, tpidr_el0));
    gate(R8, kThreadSlot + 8);
    access([&] { emit_load_mem(R8, R8, kThreadSlot, 8, false, true); });
    gate(R8, kThreadTid + 4);
    access([&] { emit_load_mem(R8, R8, kThreadTid, 4, false, true); });
    access([&] {
        register_memory_fault_site();
        emit_byte(0x47); emit_byte(0x3B); emit_modrm_sib_win(R8, R9, kOwner);          // cmp r8d, [r10+r9+owner]
    });
    decline_if(unlock ? 5 : 4);
    if (unlock) {
        // The owner goes first, because the next one writes itself in as soon as the state is free.
        access([&] {
            register_memory_fault_site();
            emit_byte(0x43); emit_byte(0xC7); emit_modrm_sib_win(0, R9, kOwner); emit_u32(0);
        });
        compare_and_swap(true);
    } else {
        compare_and_swap(false);
        access([&] { emit_store_mem(R9, kOwner, R8, 4, true); });
    }
    const size_t done = code_buf_used_;
    emit_store_arm_imm32(0, 0);
    emit_load_arm(RAX, 30);
    emit_store(CPU_REG, PC_OFF, RAX);
    if (chain_skip_enabled() && !dbg().no_chain) {
        if (uses_return_ring()) emit_ring_return();
        emit_indirect_branch_probe();
    }
    emit_frame_return(false);

    const auto here = [&](size_t jcc) { patch_jcc_rel32(jcc, static_cast<int32_t>(code_buf_used_ - (jcc + 6))); };
    const auto jump_back = [&](size_t to) {
        const size_t jump = emit_jmp_rel32_placeholder();
        patch_jmp_rel32(jump, static_cast<int32_t>(static_cast<int64_t>(to) - static_cast<int64_t>(jump + 5)));
    };
    here(plain);
    compare_and_swap(false);
    jump_back(done);
    // Bionic aligns a mutex to 4 bytes only. One whose state and owner lie on two pages could fault halfway.
    here(misaligned);
    emit_byte(0x41); emit_byte(0xF6); emit_byte(0xC1); emit_byte(3);                   // test r9b, 3
    decline_if(5);
    emit_byte(0x44); emit_byte(0x89); emit_byte(0xCA);                                 // mov edx, r9d
    emit_byte(0x81); emit_byte(0xE2); emit_u32(0xfff);                                 // and edx, 0xfff
    emit_byte(0x81); emit_byte(0xFA); emit_u32(0xffc);                                 // cmp edx, 0xffc
    decline_if(4);
    jump_back(aligned);
    // A waiter came between the read and the swap. The mutex is still ours, and the guest's code has to see that.
    const size_t restore_at = code_buf_used_;
    for (size_t jcc : restore) here(jcc);
    size_t restored = 0;
    if (unlock) {
        access([&] { emit_store_mem(R9, kOwner, R8, 4, true); });
        restored = emit_jmp_rel32_placeholder();
    }
    // The handler left the fault for a recovery stub to raise. The guest's code raises its own.
    const size_t faulted = code_buf_used_;
    const bool calls_out_before = block_calls_out_;  // the helper doesn't read cpu.pc
    emit_push(WIN_REG);
    emit_call_aligned(reinterpret_cast<void*>(&jit_forget_fault), 1, false);
    emit_pop(WIN_REG);
    block_calls_out_ = calls_out_before;
    for (size_t jcc : decline) here(jcc);
    if (restored) patch_jmp_rel32(restored, static_cast<int32_t>(code_buf_used_ - (restored + 5)));
    if (code_buf_overflow_) return;
    for (const Site& site : sites) {
        const uint64_t entry = fault_sites_[site.index].load(std::memory_order_relaxed);
        fault_sites_[site.index].store((entry & ~uint64_t(UINT32_MAX)) | (site.restore ? restore_at : faulted), std::memory_order_relaxed);
    }
    core_->native_mutex_entries.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace arm64emu
