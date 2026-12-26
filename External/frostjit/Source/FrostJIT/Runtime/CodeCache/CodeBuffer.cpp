// CodeBuffer.cpp — creating and destroying a FrostJIT with its code buffer, and the buffer's W^X protection.
//
// The constructor maps the buffer, reads the switches and CPU features a JIT keeps for its lifetime and attaches fault
// recovery and the poll page. The two process-wide settings it reads are set here as well.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/DiskCache/CacheRecorder.hpp"
#include "FrostJIT/Runtime/Profiling/SampleProfile.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/HostPagePolicy.hpp"
#include <sys/mman.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
namespace arm64emu {
// Process-wide: set once by enable_jit() in shared-JIT mode, and every JIT built afterwards
// (renewed and per-thread ones included) takes the writable+executable buffer.
static std::atomic<bool> g_force_rwx_code{false};
void FrostJIT::force_rwx_code_buffers() { g_force_rwx_code.store(true, std::memory_order_relaxed); }
// Process-wide: set before the first translation when the run will print the counts (-v or BIFROST_STATS_PERIOD),
// so a BIFROST_PROF-only run does not emit (and pay for) them.
static std::atomic<bool> g_block_stats_requested{false};
void FrostJIT::request_block_stats(bool on) { g_block_stats_requested.store(on, std::memory_order_relaxed); }
// ── Construction ────────────────────────────────────────────────────────
FrostJIT::FrostJIT() {
    dispatch_stats_enabled_ = dbg().jit_dispatch_stats;
    block_stats_ = g_block_stats_requested.load(std::memory_order_relaxed) || dbg().stats_period > 0.0;
    code_buf_limit_ = dbg().jit_cache_mb * 1024 * 1024;
    code_lease_end_ = code_buf_limit_;
    code_capacity_ = std::min<size_t>(dbg().jit_cache_initial_mb * 1024 * 1024, code_buf_limit_);
    // W^X (Write XOR Execute) protection: allocate the code buffer as
    // PROT_READ|PROT_WRITE first (for codegen), then toggle to
    // PROT_READ|PROT_EXEC before execution. This prevents the buffer
    // from being simultaneously writable and executable, mitigating
    // code-injection attacks via JIT bugs.
    //
    // BIFROST_NO_WEX=1 disables it (for perf-sensitive builds), and so does
    // force_rwx_code_buffers() (shared-JIT mode, below).
    // If the initial mprotect to RX fails (some hardened kernels reject
    // PROT_EXEC on anonymous mappings), we fall back to RWX.
    bool disable_wex = dbg().no_wex || g_force_rwx_code.load(std::memory_order_relaxed);
    int initial_prot = disable_wex
        ? (PROT_READ | PROT_WRITE | PROT_EXEC)
        : (PROT_READ | PROT_WRITE);
    void* p = mmap(nullptr, code_mapping_bytes(), initial_prot,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[frostjit] mmap code buffer failed (%zu bytes): %s\n",
                code_buf_limit_, strerror(errno));
        code_buf_ = nullptr;
    } else {
        code_buf_ = static_cast<uint8_t*>(p);
        host_pages_huge(code_buf_, code_buf_limit_);
        if (uint8_t* const budgets = code_buf_ + code_buf_limit_ + PollPage::kBytes;
            quick_budget_bytes() && mprotect(budgets, quick_budget_bytes(), PROT_READ | PROT_WRITE) == 0) {
            quick_budgets_ = reinterpret_cast<int32_t*>(budgets);
            quick_taken_ = quick_budgets_ + code_buf_limit_ / kQuickGranule;
            if (dbg().regions) quick_votes_ = reinterpret_cast<QuickVote*>(quick_taken_ + code_buf_limit_ / kQuickGranule);
        }
    }
    // Initialize W^X state. If we started RW (no EXEC), enable W^X and
    // mark the buffer as currently writable (since we just allocated it
    // RW and will write to it during the first translate_block).
    if (code_buf_ && !disable_wex) {
        wex_enabled_ = true;
        wex_write_depth_ = 0;  // buffer is RX (not writable) by default
    }
    // Counters start at zero (declared in the public header).
    blocks_translated = 0;
    blocks_executed   = 0;
    cache_hits        = 0;
    cache_misses      = 0;
    interpreter_fallbacks = 0;
    block_chains_patched = 0;
    // Watchdog state (thread-local — reset for this thread).
    tls_watchdog_last_pc_ = UINT64_MAX;
    tls_watchdog_count_   = 0;
    total_blocks_executed_.store(0, std::memory_order_relaxed);
    jit_disabled_.store(false, std::memory_order_relaxed);
    // Initialize vreg arrays — prev_max_vreg_ must be large enough that
    // the first translate_block() clears all 4096 entries. Without this,
    // uninitialized vreg_home_[] garbage causes load_vreg_to_reg to think
    // vregs are cached in random host regs, producing mov-from-garbage.
    init_compiler_state();
    block_starts_.reserve();
    carry_tripped_.reserve();
    carry_hot_starts_.reserve();
    tagged_accesses_.reserve();
    unclean_accumulators_.reserve();
    // ── FMV: detect CPU features once at construction ──────────────
    // The result is cached for the JIT's lifetime — CPU features don't
    // change at runtime. Polled by compile_ir_inst() when emitting code
    // for hot operations with multiple x86 codegen variants (currently
    // only FMADD/FMSUB/FNMADD/FNMSUB → FMA3 vs. decomposed mul+add/sub).
    //
    // BIFROST_NO_FMA3=1 forces the decomposed path even on FMA3 CPUs.
    // This is a debugging aid: it lets us A/B-test the FMA3 codegen
    // against the decomposed codegen on the same machine, and it gives
    // users a workaround if FMA3 codegen has a bug we haven't found yet.
    cpu_features_ = detect_cpu_features();
    no_fma3_ = dbg().no_fma3;
    no_avx2_ = dbg().no_avx2;
    init_fault_recovery();
    if (fault_sites_ && !dbg().no_poll_page) poll_page_.attach(code_buf_ + code_buf_limit_);
}
FrostJIT::~FrostJIT() {
    if (core_ != this) return;  // a compiler borrows everything below
    if (!is_recorder_) CacheRecorder::detach(guest_memory_);
    stop_recycler();
    poll_page_.detach();
    destroy_fault_recovery();
    if (code_buf_ && dbg().cpu_profile) prof_release_code(code_buf_, code_buf_limit_);
    if (code_buf_) munmap(code_buf_, code_mapping_bytes());
}
// ── W^X protection toggle (reference-counted) ──────────────────────────
// make_writable: increment the write depth. If this is the first writer
// (depth was 0), mprotect the buffer to RW. Subsequent calls are no-ops
// (the buffer is already writable). This allows nested calls like
// translate_block → patch_chain without premature make_executable.
void FrostJIT::make_writable() {
    if (!wex_enabled_) return;
    if (wex_write_depth_ == 0) {
        // First writer: toggle buffer from RX to RW.
        if (mprotect(code_buf_, code_buf_limit_, PROT_READ | PROT_WRITE) != 0) {
            // Try RWX at the same address; moving code is unsafe.
            wex_enabled_ = false;
            // Keep the address stable: published code contains relative
            // calls and is retained by TLS caches and live call frames.
            if (mprotect(code_buf_, code_buf_limit_,
                         PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
                jit_disabled_.store(true, std::memory_order_relaxed);
                fprintf(stderr, "[frostjit] cannot make stable code buffer writable: %s\n",
                        strerror(errno));
                throw std::runtime_error("JIT code buffer protection failed");
            }
            return;
        }
    }
    wex_write_depth_++;
}
// make_executable: decrement the write depth. If this is the last writer
// (depth reaches 0), mprotect the buffer to RX. No-op if other writers
// are still active (nested calls).
void FrostJIT::make_executable() {
    if (!wex_enabled_) return;
    if (wex_write_depth_ <= 0) return;  // defensive: never go negative
    wex_write_depth_--;
    if (wex_write_depth_ == 0) {
        // Last writer done: toggle buffer from RW to RX.
        mprotect(code_buf_, code_buf_limit_, PROT_READ | PROT_EXEC);
        // If mprotect fails, leave the buffer writable (better than crashing).
    }
}
} // namespace arm64emu
