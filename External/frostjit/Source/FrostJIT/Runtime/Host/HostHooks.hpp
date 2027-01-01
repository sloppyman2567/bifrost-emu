// HostHooks.hpp — the functions the CPU core calls that the embedding program defines at link time.
//
// Everything else the core needs from its host goes through ExecutionContext (one object per guest). These four are free
// functions because they are process-wide or per host thread. A program defines each exactly once: Bifrost in
// System/Core (CrashReport.cpp, Signals.cpp, WaitProfile.cpp), the standalone library in Source/FrostCPU
// (FrostCrashReport.cpp, FrostFaultTrace.cpp). A new hook needs both definitions.
#pragma once
#include "System/Core/TranslationTimes.hpp"
#include <cstdint>

namespace arm64emu {
class CPU;
class Memory;

// A guest crash the core detected (a decode error, BRK #1000). Bifrost always prints one short [crash] line and prints
// regs + stack + fp chain only when a detail flag is on (crash_dump / dbg_guard / trace_crash, or BIFROST_TRACE=1); the
// standalone library prints nothing, since it returns traps to the embedding program. Never throws. Pass inst as nullptr
// when no faulting instruction word is known; mod_name / mod_offset are optional (nullptr / 0 = unknown).
void report_crash(const CPU& cpu, const Memory& mem, const char* reason,
                  uint64_t fault_addr, const uint32_t* inst,
                  const char* mod_name = nullptr, uint64_t mod_offset = 0);

// BIFROST_FAULT_TRACE: start pc of the JIT block whose memory guard is interpreting the current instruction on this thread
// (0 otherwise), so a fault line can name the block that was left mid-way. A per-host-thread slot.
uint64_t& fault_trace_block_pc();

// Adds one translation to the calling thread: the work (publishing included), what it waited for, and the kernel's share.
// Called only for a translation that wait_prof_times_translations() was true for.
void wait_prof_note_translation(const TranslationTimes& times);
// Whether the host wants translations timed now. Asked once for each; a host without a report says no.
bool wait_prof_times_translations();

}  // namespace arm64emu
