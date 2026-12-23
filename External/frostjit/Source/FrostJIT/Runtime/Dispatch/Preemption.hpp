// Preemption.hpp — bounded native execution for FrostJIT code.
//
// Generated MT code never decrements a shared counter. Backward edges and
// indirect-branch probes only compare the CPU's observed epoch with the global
// one (two loads, no store); a mismatch returns to the dispatcher, which
// grants a fresh lease. A ticker thread advances the epoch every millisecond
// once the process runs a second vCPU, so signals, group exits and other
// dispatcher work are never starved by a native loop.
//
// ST code leaves its backward chain edges and self-loop back edges through a
// protected page (PollPage.hpp), or polls the same epoch where it has none
// (indirect-branch probes keep a 256-edge budget). Without a ticker the
// epoch moves, and the page is protected, when code is retired or replaced
// and on jit_request_preemption (a queued host signal, frost::CPU::stop). A request also bumps its own
// counter. run_block checks it after taking its lease, so a request that lands
// outside generated code is not absorbed by that lease; jit_call_helper checks
// it before re-entering a callee and unwinds the generated frames above it, so
// the depth-0 dispatcher handles the request.
#pragma once
#include "FrostJIT/Runtime/Dispatch/PollPage.hpp"
#include "System/Core/CPU.hpp"
#include <atomic>
#include <cstdint>
namespace arm64emu {
// Read by generated code through its absolute address; written by the ticker,
// by code retirement (FrostJIT::invalidate_dispatch_cache), by requests and by
// tests forcing an expiry.
inline std::atomic<uint32_t> g_jit_preempt_epoch{0};
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) &&
              std::atomic<uint32_t>::is_always_lock_free);
// Preemption requests so far (jit_request_preemption only).
inline std::atomic<uint32_t> g_jit_preempt_requests{0};
// Host-side tick delay between epoch advances.
constexpr unsigned JIT_PREEMPT_TICK_US = 1000;
// Dispatcher entry: restore the ST edge budget and adopt the current epoch.
// The epoch is read before the code runs, so a tick landing afterwards is
// seen by the next poll. Acquire: a request counted before this epoch is
// visible to the jit_take_request that follows.
inline void jit_grant_lease(CPU& cpu) {
    cpu.jit_chain_budget = 256;
    cpu.jit_epoch_seen = g_jit_preempt_epoch.load(std::memory_order_acquire);
}
// Start the process-wide ticker (idempotent).
void jit_start_preempt_ticker();
// Make every vCPU's generated code return to its dispatcher at its next poll.
// Async-signal-safe (lock-free atomics and mprotect). Callers publish what they want
// handled (a queued signal or an atomic stop request) before calling it.
inline void jit_request_preemption() {
    g_jit_preempt_requests.fetch_add(1, std::memory_order_relaxed);
    g_jit_preempt_epoch.fetch_add(1, std::memory_order_release);
    PollPage::arm_all();
}
// After jit_grant_lease: true once for each new request since this CPU last
// looked, so the dispatcher hands it to its caller before running code.
inline bool jit_take_request(CPU& cpu) {
    const uint32_t now = g_jit_preempt_requests.load(std::memory_order_relaxed);
    if (now == cpu.jit_requests_seen) return false;
    cpu.jit_requests_seen = now;
    return true;
}
// Last epoch a dispatch loop acted on; a loop drains signals and similar
// host work whenever the tick moved on. Cheap enough for every dispatch.
inline bool jit_preempt_tick(uint32_t& last) {
    const uint32_t now = g_jit_preempt_epoch.load(std::memory_order_relaxed);
    if (now == last) return false;
    last = now;
    return true;
}
} // namespace arm64emu
