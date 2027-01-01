// EmulatorBridge.hpp — what code outside Source/FrostJIT may use of a FrostJIT.
//
// FrostJIT.hpp is private to the JIT: including it outside Source/FrostJIT
// rebuilds the emulator on every JIT change. The emulator holds instances by
// pointer (Emulator.hpp forward-declares the class) and drives them through
// these functions. Context-only functions live in FrostRuntime.cpp,
// jit_call_helper in CallHelper.cpp, and Emulator-specific methods in
// Bifrost's System/Core/Emulator/JitBridge.cpp.
#pragma once
#include "FrostJIT/Runtime/CodeCache/CodeInvalidation.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
namespace arm64emu {
class FrostJIT;
class Memory;
class Emulator;
class CPU;

// Owns an instance without needing its definition where the owner is destroyed.
struct FrostJITDelete { void operator()(FrostJIT* jit) const; };
using FrostJITPtr = std::unique_ptr<FrostJIT, FrostJITDelete>;
FrostJITPtr make_frost_jit();
FrostJITPtr make_standalone_jit(Memory& memory);

class ExecutionContext;
uint64_t frost_run_block(FrostJIT& jit, CPU& cpu, ExecutionContext& emu);
void frost_invalidate_range(FrostJIT& jit, uint64_t addr, uint64_t size, CodeInvalidation reason);
void frost_invalidate_all(FrostJIT& jit);
void frost_set_direct_window(FrostJIT& jit, uint8_t* base, const Memory* mem);
void frost_enter_multithreaded(FrostJIT& jit);
// Stop translating; code already published keeps running (execve, see sys_execve).
void frost_stop_translating(FrostJIT& jit);
// fork_guest and frost::CPU::before_fork: hold every lock, then unlock in the parent or reset in the child.
bool frost_try_lock_for_fork(FrostJIT& jit);
void frost_unlock_after_fork(FrostJIT& jit);
void frost_reset_after_fork_child(FrostJIT& jit);
// FrostJIT::request_block_stats: guest-instruction counters in new code.
void frost_request_block_stats(bool on);

// The code buffer's host address range (empty when none is mapped).
struct FrostCodeRange { const uint8_t* base; size_t size; };
FrostCodeRange frost_code_range(const FrostJIT& jit);
// The translated blocks there are now: where a block's code is and the guest pc it begins at, for a profile. Translations
// wait while the list is made (a game has a million blocks), so not for use while something is being timed.
struct FrostBlock { const uint8_t* code; size_t size; uint64_t guest_pc; };
std::vector<FrostBlock> frost_blocks(FrostJIT& jit);
struct FrostCounters {
    uint64_t blocks_translated, blocks_executed, cache_hits, cache_misses;
    uint64_t interpreter_fallbacks, block_chains_patched;
    size_t code_cache_used, code_cache_size, cache_entries;
};
FrostCounters frost_counters(const FrostJIT& jit);
} // namespace arm64emu
