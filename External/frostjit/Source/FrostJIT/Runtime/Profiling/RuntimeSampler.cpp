// RuntimeSampler.cpp — BIFROST_PROF=1 sampling profiler for FrostJIT.
//
// SIGPROF/ITIMER_PROF sampler that buckets the interrupted host RIP:
//   jit        — inside a translated block's x86 code (executing guest code)
//   dispatch   — inside run_block (lookup, chaining, watchdog)
//   translate  — inside translate_block (decoding + IR + x86 codegen)
//   interp     — inside ExecutionContext::step (interpreter)
//   other      — syscalls handlers, memcpy, host libs, anything else
// Thread-local flags are toggled by RAII guards in run_block /
// translate_block / step; the handler only does atomic increments.
#include "FrostJIT/Runtime/Profiling/RuntimeSampler.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Profiling/SampleProfile.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <atomic>
#include <csignal>
#include <mutex>
#include <sys/time.h>
#include <ucontext.h>
namespace arm64emu {
namespace {
std::atomic<uint64_t> prof_jit{0};
std::atomic<uint64_t> prof_dispatch{0};
std::atomic<uint64_t> prof_translate{0};
std::atomic<uint64_t> prof_interp{0};
std::atomic<uint64_t> prof_other{0};
std::atomic<bool>     prof_enabled{false};
thread_local const uint8_t* tls_prof_codebuf = nullptr;
thread_local size_t         tls_prof_codebuf_size = 0;
}
// Thread-local "currently inside" flags, toggled by RAII guards in
// run_block / translate_block / step (declared extern in those TUs).
// The handler reads them; the guards set them.
thread_local bool prof_in_run_block = false;
thread_local bool prof_in_translate = false;
thread_local bool prof_in_interp = false;
// Internal diagnostic query, also used by the deterministic thread-registration
// regression. It reads exactly the range used by the signal sampler.
bool bifrost_prof_contains_ip(uint64_t rip) {
    return tls_prof_codebuf && rip >= reinterpret_cast<uint64_t>(tls_prof_codebuf) &&
        rip - reinterpret_cast<uint64_t>(tls_prof_codebuf) < tls_prof_codebuf_size;
}
namespace {
void prof_signal_handler(int, siginfo_t*, void* ctx) {
    auto* uc = static_cast<ucontext_t*>(ctx);
    uint64_t rip = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
    if (bifrost_prof_contains_ip(rip)) {
        prof_jit.fetch_add(1, std::memory_order_relaxed);
        prof_record_sample(rip);
    } else if (prof_in_translate) {
        prof_translate.fetch_add(1, std::memory_order_relaxed);
    } else if (prof_in_interp) {
        prof_interp.fetch_add(1, std::memory_order_relaxed);
    } else if (prof_in_run_block) {
        prof_dispatch.fetch_add(1, std::memory_order_relaxed);
    } else {
        prof_other.fetch_add(1, std::memory_order_relaxed);
    }
}
void prof_install() {
    struct sigaction sa = {};
    sa.sa_sigaction = prof_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    prof_enabled.store(true, std::memory_order_release);
    struct itimerval it = {};
    it.it_interval.tv_usec = 10000;  // 100 Hz
    it.it_value.tv_usec = 10000;
    setitimer(ITIMER_PROF, &it, nullptr);
}
}
// Called lazily from run_block's first dispatch (after any host-signal
// forwarding handlers are installed) so our SIGPROF handler isn't
// overwritten by install_host_signal_handlers.
void bifrost_prof_init(FrostJIT* jit) {
    if (!dbg().cpu_profile) return;
    // Registration is per host thread/JIT owner, even though the process
    // timer is installed once. The reserved range remains stable on growth.
    tls_prof_codebuf = jit->code_buf();
    tls_prof_codebuf_size = jit->code_buf_size();
    prof_claim_thread();
    static std::once_flag installed;
    std::call_once(installed, prof_install);
}
bool bifrost_prof_active() {
    return prof_enabled.load(std::memory_order_relaxed);
}
bool bifrost_prof_enabled() {
    return prof_enabled.load(std::memory_order_relaxed);
}
ProfBuckets bifrost_prof_buckets() {
    return {prof_jit.load(std::memory_order_relaxed), prof_dispatch.load(std::memory_order_relaxed),
            prof_translate.load(std::memory_order_relaxed), prof_interp.load(std::memory_order_relaxed),
            prof_other.load(std::memory_order_relaxed)};
}
} // namespace arm64emu
