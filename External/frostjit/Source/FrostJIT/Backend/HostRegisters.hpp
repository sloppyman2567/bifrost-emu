// HostRegisters.hpp — the x86 registers generated code uses, what each is for, and where guest state sits in CPU.
//
// FrostJIT inherits these names, so an emitter writes RAX or REGS_OFF as it is.
//
// ── Host registers ──────────────────────────────────────────────────────
//   RBX = CPU* + kCpuBias (CPU_REG), set by the prologue; chain entries rely on it.
//   R10 = guest window base (WIN_REG), loaded once per chain. It is
//         caller-saved, so every C call that returns into generated code
//         pushes and pops it.
//   RBP = the block's frame (stack slots of spilled vregs).
//   RAX, RCX, RDX, R8, R9, R11, R12-R15, RSI and RDI are allocatable (ALLOC_REGS; RSI and RDI
//   carry the arguments only until the prologue has stored them);
//   a self-loop pins up to four guest registers in R12-R15, and two more in RSI and RDI when
//   nothing in it can call out (PIN_REGS). Simple loops can also keep three
//   read-only values in R9, R11 and R8 (INVARIANT_PIN_REGS).
//   The ExecutionContext* is read from CPU::jit_emu (emit_load_emu), not kept in a register.
//
// ── Guest state in CPU ──────────────────────────────────────────────────
//   x0-x30, sp, pc and the NZCV image (nzcv_host) at reg_off(n), SP_OFF,
//   PC_OFF and NZCV_OFF; FrostJIT.cpp checks them against CPU with static_assert.
#pragma once
#include <cstdint>
#include "System/Core/GuestRegs.hpp"
namespace arm64emu {
struct HostRegisters {
    // Byte offsets into CPU; FrostJIT.cpp checks them with static_assert.
    static constexpr int NZCV_OFF   = 12;
    static constexpr int PC_OFF     = 16;
    static constexpr int SP_OFF     = 24;
    static constexpr int REGS_OFF   = 32;
    static constexpr int reg_off(int n) { return REGS_OFF + 8 * GuestRegs::slot(n); }  // Xn, n <= 30; not REGS_OFF + 8 * n
    static constexpr int V_OFF      = 320;  // v[0] — 32 × 16-byte VReg {lo, hi}
    // Byte offsets of Vn's halves: lo (bits 63:0) and hi (bits 127:64). A whole
    // register is one 16-byte access at vlo_off(n).
    static constexpr int vlo_off(int n) { return V_OFF + 16 * n; }
    static constexpr int vhi_off(int n) { return V_OFF + 16 * n + 8; }
    static constexpr int FPCR_OFF   = 832;
    static constexpr int FPSR_OFF   = 836;
    static constexpr int TPIDR_OFF  = 840;
    static constexpr int TPIDRRO_OFF = 848;
    // x86 reg constants.
    static constexpr int RAX=0, RCX=1, RDX=2, RBX=3, RSP=4;
    static constexpr int RBP=5, RSI=6, RDI=7;
    static constexpr int R8=8, R9=9, R10=10, R11=11;
    static constexpr int R12=12, R13=13, R14=14, R15=15;
    static constexpr int CPU_REG = RBX;
    // CPU_REG points this far into the CPU, so an 8-bit displacement reaches its first 256 bytes: the fields block
    // exits read, SP, PC, NZCV, x0-x25, x29 and x30. emit_modrm_disp subtracts it; every emitter takes plain struct offsets.
    static constexpr int kCpuBias = 128;
    static constexpr int EMU_REG = R14;
    static constexpr int WIN_REG = R10;
    // Total number of host GPRs (RAX..R15). Used by the register
    // allocator's bounds checks and the dirty_host_regs_ bitmask. One
    // constant, so a future change (e.g. adding XMM regs to the allocator)
    // needs one edit.
    static constexpr int NUM_HOST_REGS = 16;
    // Dirty-bitmask width must match NUM_HOST_REGS. uint16_t holds 16 bits.
    static_assert(NUM_HOST_REGS <= 16, "dirty_host_regs_ is uint16_t; "
                  "NUM_HOST_REGS must be <= 16");
    static constexpr int NUM_ALLOC_REGS = 12;
    // R14 is allocatable too: EMU_REG is no longer read from
    // the register — every emu-consuming codegen site loads it from
    // CPU::jit_emu (written by the prologue), so R14 is free
    // for vregs in EVERY block. Measured NEUTRAL on the deterministic
    // suite (bench_mips's "spills" are STORE_MEM slow-path pushes, not
    // register-pressure evictions, so its hot blocks never exceed 9 live
    // vregs); kept as a strict allocator capacity increase for
    // pressure-heavy blocks that DO exceed 9 live vregs.
    // RSI and RDI come last, so the allocator reaches them only when the ten before them are taken. Like R8, R9 and R11 they
    // are caller-saved: a memory access or a helper call flushes ALLOC_CALLER_SAVED_MASK before it loads them as arguments.
    // Their byte forms (SIL, DIL) need a REX prefix.
    static constexpr int ALLOC_REGS[12] = {RAX, RCX, RDX, R8, R9, R11, R12, R13, R15, R14, RSI, RDI};
    // Phase 2 (self-loop pinning): loop-carried, loop-invariant and (for
    // their stores) written-first arch GPR vregs are
    // PINNED to fixed host regs for the whole loop. The pin pool is a subset
    // of ALLOC_REGS, outside the flag-prep clobber set (RAX/RCX/RDX). The
    // first NUM_SAVED_PIN_REGS (R12-R15) are callee-saved and survive C calls.
    // RSI and RDI do not: a loop gets them only when nothing in it can call out
    // and come back (loop_allows_extra_pins). Otherwise codegen writes them
    // only as call arguments on paths that have stored every mapped register,
    // so excluding them from the pool leaves them to the pinned values.
    // The prologue loads pins that a matching chain did not supply before
    // the body, STORE_REG refreshes the pin, and the back-edge jmp to
    // body_start preserves it — eliminating the store→load round trip that
    // every loop iteration otherwise pays for its loop-carried arch values.
    static constexpr int PIN_REGS[6] = {R12, R13, R14, R15, RSI, RDI};
    static constexpr int NUM_PIN_REGS = 6;
    static constexpr int NUM_SAVED_PIN_REGS = 4;
    // Only for read-only values in loops whose emitters leave these registers alone.
    static constexpr int INVARIANT_PIN_REGS[] = {R9, R11, R8};
    // Returns true if `r` is caller-saved (clobbered by C calls).
    // R12/R13/R14/R15 are callee-saved → preserved across calls.
    static constexpr bool is_caller_saved(int r) {
        return r == RAX || r == RCX || r == RDX ||
               r == RSI || r == RDI ||
               r == R8  || r == R9  || r == R11 ||
               r == R10;  // WIN_REG is caller-saved too
    }
    // The allocatable registers a C call clobbers: what every memory access with a slow path, atomic, SIMD helper and
    // interpreter step flushes and invalidates before it sets up its arguments.
    static constexpr uint16_t ALLOC_CALLER_SAVED_MASK =
        (1u << RAX) | (1u << RCX) | (1u << RDX) | (1u << RSI) | (1u << RDI) |
        (1u << R8)  | (1u << R9)  | (1u << R11);
    // Bitmask of all caller-saved host regs (used as a fast `mask` arg).
    static constexpr uint16_t CALLER_SAVED_MASK = ALLOC_CALLER_SAVED_MASK | (1u << R10);
};
} // namespace arm64emu
