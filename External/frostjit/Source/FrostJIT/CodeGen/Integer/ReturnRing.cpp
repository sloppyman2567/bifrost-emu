// ReturnRing.cpp — guest calls and returns as host calls and returns, so that the CPU's return predictor follows the guest.
//
// A generated frame keeps a ring of {guest return pc, host return address} pairs below its slots. A block that ends in a guest call
// pushes the return pc and enters the callee with a host `call`. A RET compares its target with the newest pair and leaves through a host
// `ret`, which lands behind that call and goes on to the return block (emit_return_landing). Any other target takes the indirect-branch
// table and leaves the ring alone, so longjmp, coroutines, tail calls and a changed LR cost no more than the lookup.
//
// A is an 8 KiB boundary and the ring is the 4 KiB below it, where bit 12 of RSP is set. RSP starts at A - 8, with the frame's exit there
// and -1 at A: only a RET to pc -1 matches that, and it leaves the frame. A pair is 16 bytes, so RSP keeps the alignment that calls out of a
// block expect. `or rsp, 4096` in front of a push wraps a full ring; the oldest pairs are lost and their RETs look their target up.
//
// Every exit takes RSP back from RBP, which drops the ring. No host return address outlives its frame, so the rule that frees code
// chunks (no thread has a generated frame) covers them too, and a landing leaves through an edge that a retirement revokes.
// A matched RET needs no poll: it goes on behind the call it returns from, so a cycle still crosses a backward edge or a lookup.
// Recorded blocks (the disk cache) neither push nor compare: they stand in until the block is hot, and a missing pair only costs lookups.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <climits>
#include <cstdint>
#include <sys/syscall.h>
#include <unistd.h>
namespace arm64emu {
static constexpr uint32_t kRingBytes = 4096;
// A host process with user shadow stacks faults on a frame exit that skips return addresses.
static bool host_has_shadow_stack() {
    constexpr int kArchShstkStatus = 0x5005;
    unsigned long features = 0;
    return ::syscall(SYS_arch_prctl, kArchShstkStatus, &features) == 0 && (features & 1);
}
bool FrostJIT::return_ring_allowed() {
    static const bool allowed = !dbg().no_return_ring && !host_has_shadow_stack();
    return allowed;
}
// Behind the entry setup of the shared entry (emit_cold_stubs); RAX is free there. `stop_return` stores the pc and leaves the frame.
void FrostJIT::emit_return_ring_setup(uint32_t stop_return) {
    if (!return_ring_allowed()) return;
    emit_byte(0x48); emit_byte(0x81); emit_byte(0xE4); emit_u32(~(2 * kRingBytes - 1));    // and rsp, -8192
    emit_byte(0x48); emit_byte(0xC7); emit_byte(0x04); emit_byte(0x24); emit_u32(~0u);     // mov qword [rsp], -1
    emit_byte(0x48); emit_byte(0x8D); emit_byte(0x05);                                     // lea rax, [rip + stop_return]
    emit_u32(stop_return - static_cast<uint32_t>(code_buf_used_ + 4));
    emit_push(RAX);
}
// The guest call being compiled has set x30 to `pc` with a store of its own, and memory holds the value already, as does x30's register if it
// still has one. Not when only the exits write it (plan_carry_writes).
bool FrostJIT::x30_stored_as(uint64_t pc) const {
    for (size_t i = cur_op_index_; i-- > 0;) {
        const IRInst& op = (*cur_insts_)[i];
        if (op.op == IROp::STORE_REG && op.dest == 30) {
            for (const CarryWrite& w : carry_writes_)
                if (w.store == static_cast<int>(i) && w.through > w.store) return false;  // left to the exits
            const auto value = jit_consts_.find(op.src1);
            return value != jit_consts_.end() && value->second == pc;
        }
        if (op.op != IROp::IMM && op.op != IROp::STORE_REG) return false;
    }
    return false;
}
// `in_state`: x30 is already stored, as at every block exit. The host call must follow. A RET reads the pc back as one 8-byte value,
// possibly soon: writing it in two halves would keep the CPU from forwarding it.
void FrostJIT::emit_return_push(uint64_t pc, bool in_state) {
    emit_byte(0x48); emit_byte(0x81); emit_byte(0xCC); emit_u32(kRingBytes);               // or rsp, 4096
    if (!in_state && pc > INT32_MAX && cur_insts_ && x30_stored_as(pc)) {
        if (vreg_home_[30] >= 0) { emit_push(vreg_home_[30]); return; }
        in_state = true;
    }
    if (pc <= INT32_MAX || !in_state) {
        emit_byte(0x68); emit_u32(static_cast<uint32_t>(pc));                              // push imm32 (sign-extended)
        if (pc > INT32_MAX) {
            emit_byte(0xC7); emit_byte(0x44); emit_byte(0x24); emit_byte(0x04);            // mov dword [rsp+4], high half
            emit_u32(static_cast<uint32_t>(pc >> 32));
        }
    } else {
        emit_byte(0xFF); emit_modrm_disp(6, CPU_REG, reg_off(30));                         // push qword [x30]
    }
}
// Where the host `ret` of a matched RET arrives, right behind the host call: RAX = pc, which the RET's block left out of cpu.pc.
void FrostJIT::emit_return_landing(uint64_t pc) {
    emit_pop(R11);  // the pair's pc
    size_t stop = SIZE_MAX;
    if (pc > current_start_pc_) {  // a backward slot has the compare
        emit_byte(0x48); emit_byte(0x3B); emit_modrm_disp(RAX, CPU_REG, offsetof(CPU, jit_stop_pc));
        stop = emit_jcc_rel8_placeholder(0x4);
    }
    emit_mt_chain_slot(pc);
    if (stop != SIZE_MAX) patch_jcc_rel8(stop, static_cast<int8_t>(code_buf_used_ - (stop + 2)));
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(false);
}
// A RET's exit, in front of its table lookup: RAX = target. The pc is stored behind both, where they miss.
void FrostJIT::emit_ring_return() {
    emit_byte(0x48); emit_byte(0x39); emit_byte(0x44); emit_byte(0x24); emit_byte(0x08);   // cmp [rsp+8], rax
    emit_byte(0x75); emit_byte(0x01);                                                      // jne past the ret
    emit_ret();
}
// A followed RET to the caller of this block: it goes on at `target` (a host register) without a host `ret`, so the pair comes off here.
// The CPU's return predictor keeps its entry, so this is only for code whose caller hardly ever returns (returns_into_loop).
void FrostJIT::emit_ring_drop(int target) {
    emit_byte(static_cast<uint8_t>(0x48 | (target >= 8 ? 4 : 0)));                         // cmp [rsp+8], target
    emit_byte(0x39); emit_byte(modrm(1, target & 7, 4)); emit_byte(0x24); emit_byte(0x08);
    emit_byte(0x75); emit_byte(0x05);                                                      // jne past the lea
    emit_byte(0x48); emit_byte(0x8D); emit_byte(0x64); emit_byte(0x24); emit_byte(0x10);   // lea rsp, [rsp+16]
}
// A call that Carry follows while its RET is left to another block: the callee's code goes on behind the landing.
void FrostJIT::emit_followed_call(uint64_t return_pc) {
    emit_return_push(return_pc, false);
    const size_t call = code_buf_used_;
    emit_byte(0xE8); emit_u32(0);
    emit_return_landing(return_pc);
    patch_call_rel32(call, code_buf_ + code_buf_used_);
}
} // namespace arm64emu
