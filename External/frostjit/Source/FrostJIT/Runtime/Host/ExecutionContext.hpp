// ExecutionContext.hpp — the host services FrostJIT needs.
//
// FrostJIT and its C helpers call the host only through this interface:
// guest memory, one interpreter step, syscalls, signals, native helpers and
// JIT lifetime. Bifrost's Emulator implements it with Linux and Android
// behaviour. A standalone CPU library implements it with its own memory and
// exit reasons.
#pragma once
#include "System/Core/CPU.hpp"
#include "System/Core/NativeLibc.hpp"
#include "System/Memory/Memory.hpp"
#include <cstdint>
#include <string>
namespace arm64emu {
class FrostJIT;

class ExecutionContext {
public:
    virtual ~ExecutionContext() = default;

    // Guest memory: translations fetch instructions, slow paths access data.
    virtual Memory& mem() = 0;

    // Reference execution: one instruction, and one supervisor call (x8 = number).
    virtual void step(CPU& cpu) = 0;
    virtual void syscall(CPU& cpu) = 0;
    // SVC with the host-thunk number (x8 = 0x1000); `sym_id` is x9.
    virtual void thunk_syscall(CPU& cpu, uint32_t sym_id) = 0;
    // Deliver a guest signal (fault or exception) to cpu. Returns true when a
    // guest handler was entered (cpu.pc changed); false when none is installed.
    virtual bool raise_signal(CPU& cpu, int signo, int si_code, uint64_t fault_addr) = 0;
    // BRK #imm crash/diagnostic printing (Bifrost's default; a CPU library may leave it off).
    virtual bool brk_verbose() const { return true; }
    // HLT #imm: the guest halted. The interpreter has already set cpu.running
    // false and cpu.exit_code = imm; an embedder records its own exit reason.
    virtual void halt(CPU& cpu, uint16_t code) { (void)cpu; (void)code; }
    // Guest cache maintenance (IC/DC): drop translations for the 64-byte line,
    // or all translations when `all` (no address operand).
    virtual void invalidate_code(uint64_t addr, uint64_t size, bool all) = 0;

    // vDSO clock stubs.
    virtual bool in_vdso_range(uint64_t pc) const = 0;
    virtual bool vdso_clock(CPU& cpu, uint64_t num) = 0;

    // Host-native memcpy/memmove/memset and inflate, and the mutex functions FrostJIT emits itself (native_libc_kind only).
    virtual NativeLibcKind native_libc_kind(uint64_t pc) = 0;
    virtual bool run_native_libc(CPU& cpu, NativeLibcKind kind) = 0;

    // File offset of the libc object holding pc, or ~uint64_t(0) when unknown.
    virtual uint64_t libc_object_relative_offset(uint64_t pc) = 0;

    // Execution control and services.
    virtual bool debugger_poll(CPU& cpu) = 0;
    virtual uint32_t guest_umask() const = 0;
    virtual void set_guest_umask(uint32_t umask) = 0;
    virtual const std::string& elf_path() const = 0;
    virtual FrostJIT* current_jit() = 0;
    // The code cache ran out: replace `full` with a fresh instance.
    virtual bool renew_jit(FrostJIT* full, const char* reason) = 0;
};
} // namespace arm64emu
