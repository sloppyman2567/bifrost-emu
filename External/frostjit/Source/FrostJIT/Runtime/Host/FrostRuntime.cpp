// FrostRuntime.cpp — FrostJIT bridge functions that need only the ExecutionContext.
//
// Bifrost's Emulator and the standalone frost::CPU both use these; the
// Emulator-specific ones are Bifrost's (System/Core/Emulator/JitBridge.cpp).
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include <cstdint>
namespace arm64emu {
void FrostJITDelete::operator()(FrostJIT* jit) const { delete jit; }
FrostJITPtr make_frost_jit() { return FrostJITPtr(new FrostJIT()); }
FrostJITPtr make_standalone_jit(Memory& memory) {
    auto jit = make_frost_jit();
    jit->set_direct_window(memory.direct_window(), &memory);
    jit->use_guest_svc_exits();
    return jit;
}
uint64_t frost_run_block(FrostJIT& jit, CPU& cpu, ExecutionContext& emu) { return jit.run_block(cpu, emu); }
void frost_invalidate_range(FrostJIT& jit, uint64_t addr, uint64_t size, CodeInvalidation reason) {
    jit.invalidate_range(addr, size, reason);
}
void frost_invalidate_all(FrostJIT& jit) { jit.invalidate_all(); }
void frost_set_direct_window(FrostJIT& jit, uint8_t* base, const Memory* mem) { jit.set_direct_window(base, mem); }
void frost_enter_multithreaded(FrostJIT& jit) { jit.enter_multithreaded(); }
void frost_stop_translating(FrostJIT& jit) { jit.jit_disabled_.store(true, std::memory_order_relaxed); }
bool frost_try_lock_for_fork(FrostJIT& jit) { return jit.try_lock_for_fork(); }
void frost_unlock_after_fork(FrostJIT& jit) { jit.unlock_after_fork(); }
void frost_reset_after_fork_child(FrostJIT& jit) { jit.reset_after_fork_child(); }
void frost_request_block_stats(bool on) { FrostJIT::request_block_stats(on); }
FrostCodeRange frost_code_range(const FrostJIT& jit) {
    return jit.code_buf() ? FrostCodeRange{jit.code_buf(), jit.code_buf_size()} : FrostCodeRange{nullptr, 0};
}
std::vector<FrostBlock> frost_blocks(FrostJIT& jit) { return jit.block_list(); }
FrostCounters frost_counters(const FrostJIT& jit) {
    return {jit.blocks_translated, jit.blocks_executed, jit.cache_hits, jit.cache_misses,
            jit.interpreter_fallbacks, jit.block_chains_patched,
            jit.code_buf_used(), jit.code_buf_size(), jit.cache_entries()};
}
} // namespace arm64emu
