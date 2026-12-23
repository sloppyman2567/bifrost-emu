// Standalone guests return traps to the embedding program. In particular,
// BRK #1000 has no special meaning and must not print a process crash.
#include "FrostJIT/Runtime/Host/HostHooks.hpp"

namespace arm64emu {
void report_crash(const CPU&, const Memory&, const char*, uint64_t, const uint32_t*, const char*, uint64_t) {}
} // namespace arm64emu
