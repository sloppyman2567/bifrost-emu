// The standalone library keeps the JIT fault trace per thread. It has no
// Bifrost process wait report to receive translation timings.
#include "System/Core/Signals.hpp"
#include "System/Core/WaitProfile.hpp"
#include <cstdint>

namespace arm64emu {
void wait_prof_note_translation(uint64_t, uint64_t) {}

uint64_t& fault_trace_block_pc() {
    static thread_local uint64_t block_pc = 0;
    return block_pc;
}
} // namespace arm64emu
