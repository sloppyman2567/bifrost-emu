// Profiler.cpp — FrostJIT lifecycle + statistics + watchdog.
//
// Holds construction/destruction (mmap of the code buffer), cache flush,
// and the per-instance watchdog state (reset on construction; checked
// in run_block). Statistics counters (blocks_translated, blocks_executed,
// cache_hits, cache_misses, interpreter_fallbacks, block_chains_patched)
// are public fields on FrostJIT; this file owns their initialization.
//
// Watchdog:
//   - Per-instance loop watchdog: if the same PC runs > WATCHDOG_LIMIT
//     times consecutively, fall back to the interpreter for that block
//     (and mark it interp_only permanently).
//   - Global progress watchdog: if total block executions exceed
//     GLOBAL_BLOCK_LIMIT, the JIT switches to interpreter-only mode
//     permanently (safety valve for codegen-bug-induced infinite loops).
//
// Verify mode (BIFROST_JIT_VERIFY env var) is implemented inline in
// run_block (FrostJIT.cpp) because it needs tight coupling with the
// block dispatch path.
#include "FrostJIT/Runtime/CacheRecorder.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/Runtime/SampleProfile.hpp"
#include <sys/mman.h>
#include <cerrno>
#include <atomic>
#include <cstring>   // memcpy
#include <cstdlib>   // getenv
#include <algorithm> // sort
#include <cstdio>    // fprintf
#include <map>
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
    void* p = mmap(nullptr, code_buf_limit_, initial_prot,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[frostjit] mmap code buffer failed (%zu bytes): %s\n",
                code_buf_limit_, strerror(errno));
        code_buf_ = nullptr;
    } else {
        code_buf_ = static_cast<uint8_t*>(p);
    }
    // Dense generated code keeps the host's THP setting: huge pages cut iTLB misses. Only the
    // sparse host tables opt out (HostPagePolicy.hpp).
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
}
FrostJIT::~FrostJIT() {
    if (core_ != this) return;  // a compiler borrows everything below
    if (!is_recorder_) CacheRecorder::detach(guest_memory_);
    stop_recycler();
    destroy_fault_recovery();
    if (code_buf_ && dbg().cpu_profile) prof_release_code(code_buf_, code_buf_limit_);
    if (code_buf_) munmap(code_buf_, code_buf_limit_);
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
// -v / BIFROST_STATS_PERIOD: add one execution of the block to the CPU's counters. RBX holds the CPU at both
// call sites and no GPR is needed, so only RFLAGS is clobbered: block entry has not loaded guest flags yet, and a self-loop back edge either carries no flags or has committed them.
void FrostJIT::emit_guest_stat(uint32_t instructions) {
    if (!block_stats_ || instructions == 0) return;
    const size_t slot = (current_start_pc_ >> 2) & (CPU::JIT_STAT_SLOTS - 1);
    emit_byte(0x48); emit_byte(0x81); emit_byte(0x83);  // add qword [rbx+disp32], imm32
    emit_u32(static_cast<uint32_t>(offsetof(CPU, jit_stat_instr) + slot * sizeof(uint64_t)));
    emit_u32(instructions);
    emit_byte(0x48); emit_byte(0xFF); emit_byte(0x83);  // inc qword [rbx+disp32]
    emit_u32(static_cast<uint32_t>(offsetof(CPU, jit_stat_blocks) + slot * sizeof(uint64_t)));
}

void FrostJIT::flush_stat_tls(CPU* cpu) {
    // Only a block prologue's emit_guest_stat() writes the CPU's slot arrays, and only when block_stats_
    // is on. With it off (the default) they are always zero: skip the 64 loads and the clear, which is
    // otherwise paid on every slow-path dispatch.
    if (block_stats_ && cpu) {
        const uint64_t live_instr = cpu->jit_stat_instr_total();
        const uint64_t live_blocks = cpu->jit_stat_blocks_total();
        if (live_instr | live_blocks) {
            blocks_executed.fetch_add(live_blocks, std::memory_order_relaxed);
            instructions_executed.fetch_add(live_instr, std::memory_order_relaxed);
            for (size_t i = 0; i < CPU::JIT_STAT_SLOTS; ++i) cpu->jit_stat_blocks[i] = cpu->jit_stat_instr[i] = 0;
        }
    }
    if (tls_stat_instr_) {
        instructions_executed.fetch_add(tls_stat_instr_, std::memory_order_relaxed);
        tls_stat_instr_ = 0;
    }
    tls_stat_exec_ = 0;
    if (dispatch_stats_enabled_ && (tls_dispatch_stats_.last | tls_dispatch_stats_.way0 |
        tls_dispatch_stats_.way1 | tls_dispatch_stats_.table | tls_dispatch_stats_.evictions |
        tls_dispatch_stats_.indirect | tls_dispatch_stats_.miss_empty | tls_dispatch_stats_.miss_half |
        tls_dispatch_stats_.miss_full)) {
        dispatch_last_hits_.fetch_add(tls_dispatch_stats_.last, std::memory_order_relaxed);
        dispatch_way0_hits_.fetch_add(tls_dispatch_stats_.way0, std::memory_order_relaxed);
        dispatch_way1_hits_.fetch_add(tls_dispatch_stats_.way1, std::memory_order_relaxed);
        dispatch_table_lookups_.fetch_add(tls_dispatch_stats_.table, std::memory_order_relaxed);
        dispatch_evictions_.fetch_add(tls_dispatch_stats_.evictions, std::memory_order_relaxed);
        dispatch_indirect_lookups_.fetch_add(tls_dispatch_stats_.indirect, std::memory_order_relaxed);
        dispatch_miss_empty_.fetch_add(tls_dispatch_stats_.miss_empty, std::memory_order_relaxed);
        dispatch_miss_half_.fetch_add(tls_dispatch_stats_.miss_half, std::memory_order_relaxed);
        dispatch_miss_full_.fetch_add(tls_dispatch_stats_.miss_full, std::memory_order_relaxed);
        tls_dispatch_stats_ = DispatchStats{};
    }
}

uint8_t FrostJIT::profile_op_kind(IROp op) {
    switch (op) {
    case IROp::LOAD_REG: case IROp::STORE_REG:
        return PROF_STATE;
    case IROp::LOAD_MEM: case IROp::STORE_MEM: case IROp::SIMD_LDST: case IROp::SIMD_LD16: case IROp::SIMD_ST16:
    case IROp::SIMD_STRUCT_MEM: case IROp::SIMD_STRUCT_LANE:
    case IROp::MEMORY_BARRIER: case IROp::CLEAR_EXCLUSIVE: case IROp::ATOMIC: case IROp::LDXR_FAST: case IROp::STXR_FAST:
    case IROp::STLR_FAST:
        return PROF_MEMORY;
    case IROp::ADDS: case IROp::SUBS: case IROp::ADCS: case IROp::SBCS: case IROp::TST: case IROp::TST_ZERO: case IROp::CCMP:
        return PROF_FLAGS;
    case IROp::BR: case IROp::BRCOND: case IROp::BRCOND_FALLTHRU: case IROp::BRCOND_SKIP: case IROp::BRCOND_ZERO:
    case IROp::BRCOND_BIT:
        return PROF_BRANCH;
    case IROp::BL_CALL: case IROp::BLR_CALL: case IROp::CALL_INTERP: case IROp::SVC:
        return PROF_CALL;
    case IROp::FMOV_G2F: case IROp::FMOV_F2G: case IROp::FMOV_G2FHI: case IROp::FMOV_FHI2G: case IROp::FP_BINOP:
    case IROp::FP_UNOP: case IROp::FP_MOV: case IROp::SIMD_LOGICAL: case IROp::SIMD_NATIVE_STRUCT: case IROp::SIMD_NATIVE_EXTRA:
    case IROp::SIMD_SCALAR_DUP: case IROp::SIMD_DUP: case IROp::SIMD_UMOV: case IROp::SIMD_SMOV: case IROp::SIMD_SATADDSUB:
    case IROp::SIMD_MOVI: case IROp::SIMD_ORRIMM: case IROp::SIMD_ARITH: case IROp::SIMD_CMP: case IROp::SIMD_SHL:
    case IROp::SIMD_USHR: case IROp::SIMD_SSHR: case IROp::SIMD_USRA: case IROp::SIMD_SSRA: case IROp::SIMD_URSRA:
    case IROp::SIMD_SRSRA: case IROp::SIMD_SLI: case IROp::SIMD_SRI: case IROp::SIMD_FP_ARITH: case IROp::SIMD_FP_UNARY:
    case IROp::SIMD_FP_FMA: case IROp::SIMD_2REG: case IROp::SIMD_CVTF: case IROp::SIMD_ADDP: case IROp::SIMD_XTN:
    case IROp::SIMD_TBL: case IROp::SIMD_INS: case IROp::SIMD_PERMUTE: case IROp::SIMD_PAIRMIN: case IROp::SIMD_ABDL:
    case IROp::SIMD_ABD: case IROp::SIMD_ADDW: case IROp::SIMD_ADDHN: case IROp::SIMD_SHRN_SAT: case IROp::SIMD_MUL_ELEM:
    case IROp::FP_F2I: case IROp::FP_I2F: case IROp::FP_F2I_FIXED: case IROp::FP_I2F_FIXED: case IROp::FP_CMP:
    case IROp::FP_MOVI: case IROp::FCVT_S2D: case IROp::FCVT_D2S: case IROp::FRINT: case IROp::FMADD: case IROp::FMSUB:
    case IROp::FNMADD: case IROp::FNMSUB: case IROp::AES_CRYPTO: case IROp::FP_CSEL:
        return PROF_FPSIMD;
    case IROp::NOP: case IROp::MRS: case IROp::MSR:
        return PROF_OTHER;
    default:
        return PROF_ALU;  // integer arithmetic, logic, shifts, moves, constants, conditional selects, division
    }
}

void FrostJIT::note_profile_sections(size_t begin, size_t hot_end, size_t cold_begin) {
    if (!profile_sections_active_ || code_buf_overflow_) return;
    const size_t body = std::min(profile_body_begin_ == SIZE_MAX ? hot_end : profile_body_begin_, hot_end);
    const uint64_t base = reinterpret_cast<uint64_t>(code_buf_);
    prof_note_block({base + begin, base + body, base + hot_end, base + cold_begin, base + code_buf_used_, current_start_pc_});
    std::vector<ProfRange> ranges;
    ranges.reserve(profile_ranges_.size());
    for (const ProfileRange& r : profile_ranges_) ranges.push_back({base + r.begin, base + r.end, r.op, r.spill});
    prof_note_ranges(ranges.data(), ranges.size());
}

void FrostJIT::flush_cache() {
    // Clear block metadata. No writable access is needed: blocks_/back_refs_/hot_pc_counts_ are STL containers, not the code
    // buffer. wex_write_depth_ is left alone here: translate_block calls make_writable() at entry and make_executable() at
    // exit, keeping the buffer RX whenever JIT code might run (an unbalanced make_writable() here would leave it RW through
    // the next translation: W^X violated during execution).
    std::unique_lock<std::shared_mutex> lock(blocks_mutex_);
    blocks_.clear();
    reset_edge_targets();
    reg_pass_.clear();
    reg_stubs_.clear();
    side_stubs_.clear();
    side_exit_table_.clear();
    code_index_.clear();
    back_refs_.clear();
    invalidate_dispatch_cache(3);
    tls_hot_pc_counts_.clear();  // clear hotness tracker (thread-local)
    // Retain code bytes; live function pointers must remain valid.
}
} // namespace arm64emu
