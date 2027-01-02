// FrostJIT.hpp — IR → x86-64 JIT for bifrost-emu.
// Private to Source/FrostJIT: the rest of the emulator uses Runtime/Host/EmulatorBridge.hpp.
//
// The class is made of parts it inherits, one header each, so that a member keeps its plain name in every file:
//   Backend/HostRegisters.hpp            x86 registers, their roles, and the offsets of guest state in CPU
//   Runtime/Dispatch/DispatchCaches.hpp           each thread's way to a block without the table lock
//   RegisterAlloc/RegisterState.hpp      where the block being compiled keeps its values
//   Compiler/LeanPrescan.hpp             the per-op plan made before it compiles
//   Compiler/RegisterPassing.hpp         what its edges pass in registers
//   Compiler/DeferredExits.hpp           the cold code it still owes
//   CodeGen/FloatSIMD/VectorCache.hpp    the vectors it keeps in XMM registers
//   Runtime/DiskCache/CacheRecording.hpp           what a recording for the disk cache notes
//   Runtime/CodeCache/CodeRecycling.hpp            the code chunks and the worker that reuses them
// Runtime/CodeCache/BlockEntry.hpp and Carry/CarryProfile.hpp are the records in its tables, Compiler/BlockBuild.hpp what the stages of one
// compile share. This file keeps the tables, their locks and the declarations of the methods.
//
// ── Pipeline (Lean, Carry and regions) ──────────────────────────────────
//
//   ARM64 block → translate_to_ir() → IRBlock
//                → optimize_ir()     → smaller IRBlock
//                → pre-scans         → per-op plan (LeanPrescan.cpp)
//                → compile_ir_inst() → native x86-64 code in code_buf_
//                  (per op, driven by Compiler/BlockCompiler.cpp)
//
// New blocks that quick start covers skip this: it writes x86 straight from the decoded instructions (Compiler/QuickStart.cpp). A hot block
// of quick start, or of Lean if Carry would translate it differently, is translated again with Carry (Carry/HotSide.cpp).
// The compiled block is a function:
//
//     uint64_t block_fn(CPU* cpu /*RDI*/, ExecutionContext* emu /*RSI*/);
//
// Returns the next guest PC (also left in RAX by every exit).
//
// ── Interpreter steps inside a block ────────────────────────────────────
// An instruction the IR does not model is a CALL_INTERP op: the block
// flushes its dirty vregs and flags, writes back cached vectors, runs that
// one instruction with jit_interp_step, drops every cached mapping and
// leaves the block if the PC moved. A block made mostly of such steps runs
// in the interpreter instead.
#pragma once
#include "Interpreter/Decoder/Decoder.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/TranslationTimes.hpp"
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/Backend/CpuFeatures.hpp"
#include "FrostJIT/Backend/HostRegisters.hpp"
#include "FrostJIT/Carry/CarryProfile.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/VectorCache.hpp"
#include "FrostJIT/Compiler/DeferredExits.hpp"
#include "FrostJIT/Compiler/RegisterPassing.hpp"
#include "FrostJIT/RegisterAlloc/RegisterState.hpp"
#include "FrostJIT/Runtime/CodeCache/BlockEntry.hpp"
#include "FrostJIT/Runtime/DiskCache/CacheRecording.hpp"
#include "FrostJIT/Runtime/CodeCache/CodeInvalidation.hpp"
#include "FrostJIT/Runtime/CodeCache/CodeIndex.hpp"
#include "FrostJIT/Runtime/CodeCache/CodeRecycling.hpp"
#include "FrostJIT/Runtime/Dispatch/DispatchCaches.hpp"
#include "FrostJIT/Runtime/CodeCache/GrowingTables.hpp"
#include "FrostJIT/Runtime/CodeCache/PcFilter.hpp"
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include "FrostJIT/Compiler/LeanPrescan.hpp"
#include "FrostJIT/CodeGen/FloatSIMD/SIMD/LaneOps.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <deque>
#include <vector>
namespace arm64emu {
struct CPU;
class ExecutionContext;
class Memory;
class PersistentCache;
class CodeSnapshot;
struct BlockBuild;
struct ProfReport;
struct FrostBlock;  // Runtime/Host/EmulatorBridge.hpp
// Regalloc bloat diagnostics (BIFROST_REGALLOC_STATS=1). Counted at the
// (codegen-time) spill/reload emit sites; reset per translated block.
struct regalloc_stats_t {
    uint64_t spill_stack = 0, spill_arm = 0;    // write-backs to stack / cpu.regs[]
    uint64_t reload_stack = 0, reload_arm = 0;  // loads from stack / cpu.regs[]
    uint64_t evicts = 0;                        // evict_vreg calls (dirty or not)
    uint64_t rematerialized = 0, rematerializable_spills_avoided = 0;
};
// Interpreter step function (called inline by JIT for unsupported ops).
extern "C" void jit_interp_step(ExecutionContext* emu, CPU* cpu);
// The native FP correctness guard, separately attributed in fallback profiles.
extern "C" void jit_fp_interp_step(ExecutionContext* emu, CPU* cpu);
// The C++ part of fp_step_stub_. `gprs` and `xmms` are the block's registers by number; gprs[16] is the return address,
// where the block has a jump and then its StateRecord.
// Returns where the block goes on, or 0 when the step changed the guest's PC and the block must be left.
extern "C" void jit_fp_word_step(CPU* cpu, uint32_t word);
extern "C" uint64_t jit_fp_record_step(const uint64_t* gprs, VReg* xmms, CPU* cpu);
// BIFROST_FAULT_TRACE memory-guard exit: jit_interp_step with the block's
// start pc recorded for the [fault] line (InterpreterBridge.cpp).
extern "C" void jit_guard_step(ExecutionContext* emu, CPU* cpu, uint64_t block_pc);
// Returns cpu->pc. block_pc is read only under BIFROST_FAULT_TRACE.
extern "C" uint64_t jit_fault_step(ExecutionContext* emu, CPU* cpu, uint64_t block_pc);
// For recovery code that lets guest code repeat the access: drops the fault that native_fault_handler noted for jit_fault_step.
extern "C" void jit_forget_fault();
// BIFROST_BLOCK_TRACE prologue hook: logs one block entry (InterpreterBridge.cpp).
extern "C" void jit_trace_block_entry(CPU* cpu, uint64_t block_pc, uint64_t fwd);
extern "C" void jit_vdso_clock_svc(ExecutionContext* emu, CPU* cpu, uint64_t svc_pc);
// Host-native memcpy/memmove/memset/inflate (NativeLibc.hpp), called from the top of the block that starts a guest routine.
// Returns 1 when it did the whole routine and set cpu->pc to the return address, 0 when the guest routine must run.
extern "C" uint32_t jit_native_libc(ExecutionContext* emu, CPU* cpu, uint32_t kind);
extern "C" void jit_native_svc(ExecutionContext* emu, CPU* cpu, uint64_t svc_pc);
extern "C" uint64_t jit_ldxr(ExecutionContext* emu, CPU* cpu, uint64_t addr, int width);
extern "C" uint64_t jit_stxr(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
extern "C" void jit_stlr(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
extern "C" void jit_excl_lock_slow(std::atomic<uint64_t>* word);
void bifrost_prof_init(class FrostJIT* jit);
class FrostJIT : public HostRegisters, public DispatchCaches, private LeanPrescan, private RegisterPassingState, private VectorCacheState,
                 private DeferredExits, private RegisterState, private CacheRecordingState, private CodeRecyclingState {
public:
    FrostJIT();
    ~FrostJIT();
    // Every FrostJIT constructed from now on allocates its code buffer RWX, as
    // BIFROST_NO_WEX=1 does. Process-wide and permanent: Emulator::enable_jit()
    // calls it in shared-JIT mode, where threads run JIT code while another translates.
    static void force_rwx_code_buffers();
    FrostJIT(const FrostJIT&) = delete;
    FrostJIT& operator=(const FrostJIT&) = delete;
    // Set before translating. Standalone SVC exits have no Linux syscall or thunk ABI.
    void use_guest_svc_exits() { guest_svc_exits_ = true; }
    void set_direct_window(uint8_t* base, const Memory* mem = nullptr) {
        window_base_ = base;
        guest_memory_ = mem;
    }
    uint64_t run_block(CPU& cpu, ExecutionContext& emu);
    // Calls a block's fn. Never call one yourself: it may lack the setup its body needs (enter_).
    uint64_t call_block(uint64_t (*fn)(CPU*, ExecutionContext*), CPU* cpu, ExecutionContext* emu) const {
        return enter_ ? enter_(cpu, emu, fn) : fn(cpu, emu);
    }
    // Native entry scope, also usable by embedders running a compiled fn through call_block.
    // Nested native calls/chains share the current scope; host faults elsewhere
    // are never recovered merely because a scope is active.
    class FaultScope {
    public:
        explicit FaultScope(FrostJIT* jit);
        ~FaultScope();
    private:
        FrostJIT* saved_;
    };
    // The scope follows the instance whose code runs: a nested call loop that moves to the
    // current instance after a renewal retargets it (the enclosing FaultScope restores the old one).
    static void retarget_scope(FrostJIT* jit) { fault_jit_.store(jit, std::memory_order_relaxed); }
    static bool redirect_memory_fault(int signo, void* info, void* context);
    // Returns the block's fn pointer, translating if needed.
    // If the block is interp_only, returns nullptr (caller falls back to interpreter).
    uint64_t (*lookup_or_translate(ExecutionContext& emu, uint64_t pc))(CPU*, ExecutionContext*);
    uint64_t (*lookup_only(uint64_t pc))(CPU*, ExecutionContext*);
    // Code-generation/trace callers already hold blocks_mutex_.
    uint64_t (*lookup_only_locked(uint64_t pc))(CPU*, ExecutionContext*);
    uint64_t (*translate_and_lookup(ExecutionContext& emu, uint64_t pc))(CPU*, ExecutionContext*);
    // Cache hits are thread-local; misses copy metadata under blocks_mutex_.
    // A null fn is a cached interpreter decision, not a translation miss.
    uint64_t (*lookup_call_target(ExecutionContext& emu, uint64_t pc, int& instr_count))(CPU*, ExecutionContext*) {
        sync_dispatch_cache();
        if (pc == tls_last_block_.pc) {
            note_last_cache_hit();
            instr_count = tls_last_block_.instr_count;
            return tls_last_block_.fn;
        }
        uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
        if (inline_cache_lookup(pc, &fn, instr_count)) return fn;
        return lookup_call_target_slow(emu, pc, instr_count);
    }
    uint64_t (*lookup_call_target_slow(ExecutionContext& emu, uint64_t pc, int& instr_count))(CPU*, ExecutionContext*);
    // ── Function Multi-Versioning (FMV) ─────────────────────────────
    // The JIT queries these flags at codegen time to decide which x86
    // instruction sequence to emit for hot operations. For example,
    // FMADD/FMSUB/FNMADD/FNMSUB can use the FMA3 three-operand VEX
    // encoding (vfmadd231ss/sd) when the host CPU supports it, giving
    // both correctness (true single-rounded fused mul-add per IEEE 754)
    // and ~1 cycle/insn savings. On CPUs without FMA3, the JIT falls
    // back to the existing decomposed mulsd+addsd sequence.
    //
    // Detection runs once per FrostJIT (at construction). The result
    // is cached for the JIT's lifetime — CPU features don't change at
    // runtime. Override via BIFROST_NO_FMA3=1 to force the decomposed
    // path even on FMA3-capable CPUs (debugging).
    const CpuFeatures& cpu_features() const { return cpu_features_; }
    bool has_fma3() const { return cpu_features_.has_fma3() && !no_fma3_; }
    // AVX2 instruction gating (variable vector shifts), mirroring has_fma3().
    // Override via BIFROST_NO_AVX2=1 to keep AVX2 instructions out of the code.
    bool has_avx2() const { return cpu_features_.has_avx2() && !no_avx2_; }
    // vDSO clock fast-path range (set by Emulator::enable_jit()).
    void set_vdso_range(uint64_t base, uint64_t size) { vdso_base_ = base; vdso_size_ = size; }
    bool in_vdso(uint64_t pc) const {
        return vdso_base_ != 0 && pc >= vdso_base_ && pc < vdso_base_ + vdso_size_;
    }
    // SSE4.1 opcodes (pmulld, pminud, pmaxud, pminsb, pmaxsb, pminsd, pmaxsd, pcmpeqq, roundsd, roundss) are guarded by a
    // runtime check of CpuFeatures: they would SIGILL on pre-Westmere CPUs (2009 and earlier), so hosts without SSE4.1
    // fall back to CALL_INTERP.
    bool has_sse41() const { return cpu_features_.has_sse41(); }
    // SSSE3 gating (pshufb for the native TBL/TBX table
    // lookup). Same runtime-guard pattern as has_sse41() — pshufb would
    // SIGILL on pre-Core2 hosts without the check.
    bool has_ssse3() const { return cpu_features_.has_ssse3(); }
    // SSE4.2 gating (pcmpgtq for esize=8 CMGT). Same
    // runtime-guard pattern as has_sse41() — pcmpgtq would SIGILL on
    // pre-Westmere hosts without the check.
    bool has_sse42() const { return cpu_features_.sse42; }
    // LZCNT (native CLZ codegen): F3 0F BD runs as BSR on hosts without
    // ABM, which returns a bit index and is undefined for zero;
    // emit_clz64_reg uses BSR explicitly there.
    bool has_lzcnt() const { return cpu_features_.lzcnt; }
    // BMI2 (rorx: a rotate that writes a third register and leaves the flags alone). Not implied by FMA3: Piledriver has
    // FMA3 without BMI2, and rorx would SIGILL there.
    bool has_bmi2() const { return cpu_features_.bmi2; }
    // crypto instruction set detection.
    bool has_aesni()     const { return cpu_features_.has_aesni(); }
    bool has_pclmulqdq() const { return cpu_features_.has_pclmulqdq(); }
    bool has_sha()       const { return cpu_features_.has_sha(); }
    // shared-JIT mode they're incremented by multiple host threads
    // concurrently → data race / UB. Made them std::atomic with relaxed
    // ordering (we don't need cross-thread synchronization, just atomic
    // increments to avoid torn writes).
    std::atomic<uint64_t> blocks_translated{0};
    // Debug: when set to a guest PC, the next translate_block at this pc dumps its IR
    // + emitted x86 regardless of BIFROST_JIT_DUMP/BIFROST_DUMP_PC (used by
    // the verify divergence handler — dlopen'd-library block pcs shift with
    // the env/binary, so a fixed BIFROST_DUMP_PC can't target them).
    std::atomic<uint64_t> force_dump_pc_{UINT64_MAX};
    std::atomic<uint64_t> blocks_executed{0};
    std::atomic<uint64_t> instructions_executed{0};
    std::atomic<uint64_t> cache_hits{0};
    std::atomic<uint64_t> cache_misses{0};
    std::atomic<uint64_t> interpreter_fallbacks{0};
    std::atomic<uint64_t> block_chains_patched{0};
    // Compile cost and churn of all tiers (BIFROST_STATS_PERIOD). The max is an
    // interval value that the periodic reporter resets. Lock waits count
    // only contended table/compiler lock acquisitions on dispatch paths.
    std::atomic<uint64_t> lean_compile_ns{0}, lean_compile_max_ns{0}, lean_recompiles{0};
    std::atomic<uint64_t> lean_shared_compiles{0}, lean_compile_retries{0};
    std::atomic<uint64_t> table_lock_wait_ns{0};
    struct InvalidationStats {
        std::atomic<uint64_t> calls{0}, retired{0}, kept{0};
    };
    InvalidationStats invalidation_stats[static_cast<size_t>(CodeInvalidation::Count)];

    // Block-end reason profile (BIFROST_BLOCK_PROF=1): why translated
    // blocks stop early. avg instructions/block is the JIT's #1 dispatch
    // overhead lever, and these counters reveal whether blocks split at
    // natural branches (guest code structure) or because of JIT caps
    // (entry-point hits, CALL_INTERP/BL_CALL limits, the 32-instr
    // register-pressure cap).
    struct BlockProfile {
        std::atomic<uint64_t> natural_branch{0};
        std::atomic<uint64_t> entry_point{0};
        std::atomic<uint64_t> call_interp_cap{0};
        std::atomic<uint64_t> bl_call_cap{0};
        std::atomic<uint64_t> max_size{0};
        std::atomic<uint64_t> decode_fail{0};
        std::atomic<uint64_t> interp_only{0};
        std::atomic<uint64_t> leaf_inlined{0};
    } block_profile;
    // Loop watchdog state — thread-local so multiple threads sharing a
    // single FrostJIT instance (shared-JIT mode) don't corrupt each
    // other's counters. Resets on any different PC; if the same PC runs
    // > WATCHDOG_LIMIT times in a row, fall back to the interpreter to
    // break the loop.
    // Raised from 100K to 500M: pure JIT blocks (no CALL_INTERPs) are no
    // longer demoted to interp_only, so tight loops legitimately run
    // 100M+ iterations through the dispatcher before self-loop chaining
    // kicks in.
    static constexpr uint32_t WATCHDOG_LIMIT = 500000000;
    // Per-thread watchdog state (thread_local because spawned threads
    // share the main's FrostJIT in shared-JIT mode).
    static thread_local uint64_t tls_watchdog_last_pc_;
    static thread_local uint32_t tls_watchdog_count_;
    // Syncs this thread's dispatch caches (DispatchCaches.hpp) with this JIT.
    void sync_dispatch_cache() {
        if (sync_local_caches()) bifrost_prof_init(this);
    }
    // Allocate this thread's IBL table (synced to this JIT) and bind it to cpu.
    void bind_ibl(CPU& cpu);  // Dispatch.cpp
    // Stats TLS shared by run_block AND jit_call_helper (2026-08-21):
    // hot-path block/instruction counts, batch-flushed into the shared
    // atomics every 64K dispatches so BIFROST_STATS_PERIOD / the exit
    // dump never read stale zeros from a fast-path-parked guest.
    static thread_local uint64_t tls_stat_exec_;
    static thread_local uint64_t tls_stat_instr_;
    // -v / BIFROST_STATS_PERIOD: the translator emits a guest-instruction and block counter in every block entry and
    // self-loop back edge (emit_guest_stat), because chained edges never return to the dispatcher that used to count.
    // Decided at translation time, so a run that prints no counts (BIFROST_PROF alone included) pays nothing.
    bool block_stats_ = false;
    int current_block_instr_count_ = 0;  // guest instructions of the block being emitted
    // Whether the run will print the counts (-v or BIFROST_STATS_PERIOD). Set before any translation; every JIT
    // constructed afterwards (renewed, per-thread) reads it.
    static void request_block_stats(bool on);
    void emit_guest_stat(uint32_t instructions);
    // Folds this thread's batched interpreter steps, and (with `cpu`) the counts generated code left on the CPU, into the
    // JIT's totals. Called at dispatch boundaries; a guest parked in chained blocks reaches none, so the reporters also
    // add whatever is still on a CPU (print_jit_stats, dump_periodic_stats).
    void flush_stat_tls(CPU* cpu = nullptr);
    // Per-PC hotness counter. Tracks how many times each
    // PC has been dispatched (total, not consecutive). When a PC exceeds
    // HOT_PC_THRESHOLD, it's marked interp_only — the interpreter is
    // faster for tiny blocks because it skips the C dispatcher overhead
    // (~1us per block). This catches tight multi-block cycles (e.g.,
    // __multf3's ~10-block cycle) that the consecutive-PC watchdog can't
    // detect. The counter map is bounded by HOT_PC_MAP_MAX to prevent
    // unbounded memory growth; eviction is LRU-ish (clear on overflow).
    // Thread-local for the same reason as the watchdog.
    //
    // runtime promotion is DISABLED by default (BIFROST_HOT_INTERP
    // opts back in). The translator already marks CALL_INTERP-heavy blocks
    // interp_only, and demoting hot mixed blocks (1-2 fallbacks + natives)
    // measured slower on the real game (~8-10%) because it drags native
    // ops down to interpreter speed.
    static constexpr uint32_t HOT_PC_THRESHOLD = 5000;
    static constexpr size_t   HOT_PC_MAP_MAX   = 65536;
    static thread_local std::unordered_map<uint64_t, uint32_t> tls_hot_pc_counts_;
    // Global progress watchdog: if total block executions exceed this
    // limit, the JIT switches to interpreter-only mode permanently.
    // This is a safety valve for JIT codegen bugs that cause infinite
    // loops across multiple PCs. Set high enough that real workloads
    // (toybox, musl libc loops) never trip it — 10000 was way too low
    // and disabled the JIT mid-run on any non-trivial program.
    // bumped from 50M to 1B. Soft-float-heavy programs
    // (long double multiply, printf %Lf) can legitimately dispatch
    // 100M+ tiny interp_only blocks; 50M was too aggressive.
    static constexpr uint64_t GLOBAL_BLOCK_LIMIT = 1000000000000;
    std::atomic<uint64_t> total_blocks_executed_{0};
    std::atomic<bool>     jit_disabled_{false};  // set by global watchdog
    // Multithread-safe mode: set by enter_multithreaded() before a second
    // vCPU's host thread starts. When true, NO runtime code-buffer write may
    // modify published instructions (patch_chain / chain_back_references /
    // patch_pending_calls bail). MT chaining and promotion use atomic data
    // cells; only single-thread mode retains legacy instruction patches.
    // New code is appended in the compiler's own lease. Published instructions
    // remain immutable without cross-core serialization. Sticky for the JIT's
    // lifetime (re-enabling would reopen a spawn-vs-patch race).
    std::atomic<bool>     mt_active_{false};
    void retire_blocks_locked(const std::vector<uint64_t>& victims);
    SlabPages mt_slab_pages_;  // on the core; outlives the edges and its compilers
    MtEdges::Source mt_edge_source_;
    MtCell::Words::Source mt_word_source_;
    uint64_t edge_word(MtEdge& edge);  // gives the edge a data word; its address
    SegmentedArray<MtEdgePtr> mt_edges_;
    LockedMap<EdgeTarget> mt_targets_;
    EdgeTarget& edge_target(uint64_t pc);  // the record of pc, made if missing; call it on the core
    void reset_edge_targets();             // empties every record, which keeps its address
    size_t sweep_edge_targets();  // needs no table lock: each record's own mutex and the epoch rule decide
    size_t compile_edge_mark_ = 0;  // mt_edges_ size when this compile began
    void collect_edges(BlockEntry& entry);
    void link_mt_edge(MtEdge& edge, const BlockEntry* target);
    void link_mt_block(uint64_t pc, EdgeTarget& self, const BlockEntry& entry);
    std::atomic<uint64_t> mt_edges_published_{0};
    MtEdge* create_chain_edge(uint64_t target_pc, bool cold_entry, size_t off);
    // cpu_reg reaches the CPU at the slot: CPU_REG, or RDI (the plain CPU*)
    // after an exit that restored the caller's callee-saved registers, where
    // RBX is no longer ours.
    size_t emit_mt_chain_slot(uint64_t target_pc, bool cold_entry = false, int cpu_reg = RBX, uint64_t return_pc = 0);
    void emit_edge_jump(MtEdge& edge, bool call);
    void emit_rel32_padding();
    // Guest calls and returns through the host's return predictor (CodeGen/Integer/ReturnRing.cpp). The ring belongs to the shared entry's
    // frame; single-thread code sets it up and leaves it empty.
    static bool return_ring_allowed();
    bool uses_return_ring() const { return mt_active() && shared_entry() && return_ring_allowed(); }
    void emit_return_ring_setup(uint32_t stop_return);
    void emit_return_push(uint64_t pc, bool in_state);
    bool x30_stored_as(uint64_t pc) const;
    void emit_return_landing(uint64_t pc);
    void emit_ring_return();
    void emit_followed_call(uint64_t return_pc);
    // This compile's followed calls, in order: whether its RET is left to another block. They are compiled in the same order.
    std::vector<bool> followed_calls_open_;
    size_t followed_call_next_ = 0;
    bool take_open_call() {
        const size_t i = followed_call_next_++;
        return i < followed_calls_open_.size() && followed_calls_open_[i] && uses_return_ring();
    }
    void emit_ring_drop(int target);
    // MT preemption poll (loads only); returns the jne-to-cold patch offset.
    size_t emit_preempt_poll(int cpu_reg, int scratch);
    void emit_preempt_compare(int cpu_reg, int scratch);  // leaves the flags for a JNE on expiry
    // ST slot of a backward edge: the same poll in front of the slot. Returns the jne to patch past the
    // slot (chain-skip), or SIZE_MAX (forward edge, or the original layout, which returns by its own ret).
    size_t emit_st_slot_poll(uint64_t target_pc, int cpu_reg, bool ret_layout);
    // The poll page (Runtime/Dispatch/PollPage.hpp): the load of a backward edge, whose own exit starts kPollExit bytes after it, past the
    // edge's jump or slot. A recording can't name this process's page, and without a fault handler nothing would catch the read.
    static constexpr size_t kPollExit = 12;
    bool can_read_poll_page() const { return poll_page_.address() && fault_sites_ && !recording_ && !mt_active(); }
    void emit_poll_page_read(int reg);
    // Chain-skip BR/BLR/RET exit: jump through the IBL table on a hit.
    void emit_indirect_branch_probe(uint64_t return_pc = 0) { emit_indirect_branch_probe(return_pc, mt_active()); }
    void emit_indirect_branch_probe(uint64_t return_pc, bool mt);  // `mt`: for multithreaded code
    bool emit_selfloop_backedge(uint64_t target_pc, bool compact_epoch = false);
    void emit_selfloop_stop_entry_check(uint64_t start_pc);
    void emit_selfloop_exit(uint64_t target_pc);
    size_t emit_selfloop_stop_compare(uint64_t target_pc, uint8_t condition);
    void emit_selfloop_reconcile_stub();
    void refresh_mt_edges(EdgeTarget& target);  // the caller holds both locks
    static void retire_mt_source(const BlockEntry& entry);

    // ── Shared-JIT mode (default) ───────────────────────────────────
    // Spawned threads share the main thread's FrostJIT instance, saving
    // 64 MiB of code-cache per thread. blocks_mutex_ protects the block
    // table and, in single-thread code, code-buffer writes. It is held ONLY for table mutations
    // (translate, chain, hotness, watchdog) and RELEASED before block
    // execution (entry.fn) so threads can block in syscalls without
    // deadlocking. Per-thread state (watchdog, hotness) is thread-local.
    std::shared_mutex blocks_mutex_;  // protects blocks_, the edges and the tables beside them (ST: also code_buf_ writes)
    void flush_cache();
    std::atomic<uint64_t> code_cache_growths{0};
    std::atomic<uint64_t> code_cache_overflows{0};
    // Chunk recycling (Runtime/CodeCache/CodeRecycling.cpp): batches retired, chunks reused, blocks retired, side-table compactions.
    std::atomic<uint64_t> recycle_rounds{0}, recycle_chunks{0}, recycle_blocks{0}, recycle_compactions{0}, recycle_waits{0};
    std::atomic<uint64_t> recycle_records_swept{0};  // mt_targets_ records erased by compactions
    std::atomic<uint64_t> code_cache_budget_fallbacks{0};
    void dump_code_cache_stats();
    // Host heap held by per-block bookkeeping (Runtime/Profiling/MemoryStats.cpp).
    void dump_memory_stats();
    // BIFROST_PROF with BIFROST_PC_HIST: the cycles among the hottest blocks (Carry/LoopReport.cpp). Prints; changes no code.
    void dump_carry_candidates(const ProfReport& report);
    // Interval compile time/stalls of all tiers and invalidations by reason.
    void dump_compile_stats();
    // ── SMC / mapping invalidation ──────────────────────────────────
    // Erase every cached block whose guest range [pc, pc+instr_count*4)
    // overlaps [addr, addr+size), and unpatch any predecessor chain slot
    // (fall-through or taken) that targeted an erased block back to its
    // unpatched ret/NOP pattern in ST mode, or atomically clear MT edge
    // targets. Code bytes and edge data are retained, never reused, so a stale
    // fn pointer can at worst run old code, never crash on recycled bytes.
    // Also drops matching entries from this thread's last-block/inline
    // caches. A generation change revokes other threads' TLS entries at
    // their next dispatch; already executing code remains allocated.
    // Guests must synchronize SMC with IC maintenance and barriers.
    // Ranges with no indexed code page return under the shared lock;
    // otherwise takes blocks_mutex_ exclusive. Called for DC/IC cache
    // maintenance (interp MSR_SYS CRn==7) and guest mapping changes.
    // Raw guest stores without IC maintenance are NOT hooked (the JIT
    // fast path bypasses Memory::write) — on real ARM their visibility
    // is UNPREDICTABLE without IC+ISB, so stale execution there matches
    // the architecture instead of diverging from it.
    // CacheMaintenance overlaps exact lines; other reasons cover whole pages.
    // The page index only finds candidates. CacheMaintenance/Protect keep
    // blocks whose recorded words still match executable guest memory. The
    // default retires every overlap.
    void invalidate_range(uint64_t addr, uint64_t size,
                          CodeInvalidation reason = CodeInvalidation::Unmap);
    // The access at pc faulted unguarded on a tagged address. A fault each time costs far more than the gate, so its blocks
    // are compiled again with one.
    void keep_access_gate(uint64_t pc);
    // Erase the whole block cache (IC IALLU, Xt==XZR form). Same
    // slot-unpatch/TLS-drop discipline as invalidate_range, applied to
    // every block. Rare — full O(N) scan.
    void invalidate_all();
    // ── Generations (Runtime/CodeCache/Generations.{hpp,cpp}) ─────────────────
    // A full code cache that cannot recycle its chunks (Runtime/CodeCache/CodeRecycling.cpp) is replaced
    // as a whole: Emulator::renew_jit publishes a fresh FrostJIT and calls retire() on this one. Its code stays valid until the reaper finds
    // every thread past it; release_resources() then frees the code mapping and the
    // per-block metadata and leaves the object (generated code addresses its members).
    // Only the emulator's shared instance is renewable.
    void set_renewable(bool on) {
        renewable_ = on;
        if (on) start_code_recycling();
    }
    uint64_t lazy_tag_access_count() const { return lazy_tag_accesses.load(std::memory_order_relaxed); }
    uint64_t unguarded_access_count() const { return unguarded_accesses.load(std::memory_order_relaxed); }
    bool renewable() const { return renewable_; }
    bool retired() const { return retired_.load(std::memory_order_acquire); }
    bool released() const { return released_.load(std::memory_order_acquire); }
    uint64_t retired_epoch() const { return retired_epoch_; }
    void set_retired_epoch(uint64_t epoch) { retired_epoch_ = epoch; }
    // True once the code budget ran out and a successor should replace this instance.
    bool renewal_wanted() const {
        return renewable_ && renewal_wanted_.load(std::memory_order_relaxed) && !retired();
    }
    void retire();
    void release_resources();
    // The instance whose generated code the calling thread is executing (the innermost
    // run_block scope), or the emulator's current one. Helpers that generated code calls
    // must use it, not emu.current_jit(): after a renewal the two differ until the thread
    // returns to its dispatcher. Per-thread instances keep the legacy lookup.
    static FrostJIT* running(ExecutionContext& emu);
    // Multithread-safe transition (see mt_active_): retire legacy slots and
    // permanently disable rewrites of published instructions. Called from the thread
    // spawn paths BEFORE the second vCPU's host thread starts. No-op after
    // the first call (sticky) and in per-thread-JIT mode.
    void enter_multithreaded();
    bool mt_active() const { return mt_active_.load(std::memory_order_relaxed); }
    struct StCodeScope {  // around a call into generated code
        FrostJIT& jit;
        const bool st, outer;
        explicit StCodeScope(FrostJIT& j) : jit(j), st(!j.mt_active()), outer(st && j.st_code_running_) { if (st) jit.st_code_running_ = true; }
        ~StCodeScope() { if (st) jit.st_code_running_ = outer; }
    };
    // Emulator::fork_guest and frost::CPU keep the JIT in a fork child (it starts with its parent's translations):
    // it takes every lock a translation, publication or invalidation holds, all or none, and forks only with
    // them held; the child re-creates them, since their owner's peers do not exist there, and restarts the
    // preemption ticker MT code relies on. The code buffer is private, so each process changes only its copy.
    bool try_lock_for_fork();
    void unlock_after_fork();
    void reset_after_fork_child();
    size_t code_buf_used()  const { const size_t leased = code_next_lease_.load(std::memory_order_relaxed); return leased ? leased : code_buf_used_; }
    size_t code_buf_size()  const { return code_buf_limit_; }
    size_t cache_entries()  const { return blocks_.size(); }
    const uint8_t* code_buf() const { return code_buf_; }
    // Published code as {offset in code_buf(), bytes}; the rest of the used part is leased to compilers and not written yet.
    std::vector<std::pair<size_t, size_t>> published_code();
    std::vector<FrostBlock> block_list();  // frost_blocks (EmulatorBridge.hpp)
    // x8 value of the host-call trampolines (GraphicThunk/AudioThunk/DisplayThunk
    // SYSCALL_NUMBER; InterpreterBridge.cpp asserts they agree). Such SVCs stay
    // inline in generated code; every other SVC leaves it first (see
    // emit_call_native_svc).
    static constexpr uint32_t THUNK_SVC_NUMBER = 0x1000;
    // Runs the SVC a block left pending in cpu.jit_svc_pc. Returns false when
    // cpu.pc moved first (signal delivery, debugger): the instruction then runs
    // wherever the guest resumes it.
    bool run_pending_svc(CPU& cpu, ExecutionContext& emu);
    // Chain-skip (default ON; BIFROST_NO_CHAIN_SKIP=1 opts out): chain edges jump
    // directly to the successor's body start, skipping the predecessor's
    // frame teardown and the successor's push/frame/reg-setup prologue.
    // The chain root allocates ONE unified frame that every block in the
    // chain reuses, so the per-edge savings are ~17 instructions (6
    // pushes + 6 pops + mov rbp,rsp + sub rsp + lea rbx + mov r14,rsi
    // + mov rsp,rbp). Correctness rests on: cpu.regs[] being current at
    // every guest-instruction boundary (STORE_REG writes it directly), and
    // the frame holding only block-local scratch vregs (def-before-use per block,
    // so cross-block home overlap is harmless). The chain slot moves BEFORE
    // the callee-saved restore; the cold exit (mov rsp,rbp; pop×6; ret) is
    // only reached when the slot is unpatched.
    //
    // The unified frame is 32 KB = the vreg-space ceiling (4095 vregs × 8
    // bytes). Only one frame is active per chain (successors don't
    // re-allocate), and chains are sequential not nested, so stack usage
    // is 32 KB per chain, up to 12 KB for the return ring and its alignment
    // (ReturnRing.cpp) + C-call slack — reentrant JIT entry (GLFW cb
    // runner, dlopen) gets its own frame naturally.
    static constexpr uint32_t kChainSkipFrameBytes = 0x8000;  // 32 KiB
    // Read once. True unless BIFROST_NO_CHAIN_SKIP=1.
    static bool chain_skip_enabled();
    // Unpatched single-thread chain slot under chain-skip: one five-byte NOP
    // (0F 1F 44 00 00). Its first byte marks the slot unpatched; patching
    // writes the rel32 bytes, then 0xE9. The default layout keeps ret + NOPs.
    static constexpr uint8_t kSlotNop5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
    static uint8_t unpatched_slot_opcode() { return chain_skip_enabled() ? kSlotNop5[0] : 0xC3; }
    // Restore a patched ST slot: under chain-skip the bytes after the opcode
    // execute, so they are rewritten first; the opcode byte is written last.
    void write_unpatched_slot(size_t off);
    // Direct BL call gate (default ON). BL_CALL sites emit a patchable
    // `call rel32` to the target block fn directly instead of going
    // through jit_call_helper → lookup_call_target. Disable with
    // BIFROST_NO_DIRECT_CALL=1 (bisection / debugging).
    static bool direct_call_enabled();
private:
    // Reserve stable addresses; physical pages are allocated only on writes.
    static constexpr size_t CODE_BUF_SIZE = 1024ull * 1024 * 1024;
    size_t code_buf_limit_ = CODE_BUF_SIZE;
    size_t code_capacity_ = 64 * 1024 * 1024;
    bool ensure_code_space(size_t bytes);
    uint8_t* code_buf_ = nullptr;
    size_t   code_buf_used_ = 0;                // where this compiler emits next
    size_t   code_lease_end_ = CODE_BUF_SIZE;   // and where it must stop: the buffer's end, or its lease's
    bool     code_buf_overflow_ = false;
    std::atomic<bool> code_budget_exhausted_{false};
    // Several compilers emit into one buffer: each leases a chunk at a time (Runtime/CodeCache/Compilers.cpp). 0 until the first lease.
    static constexpr size_t kCodeChunk = 256 * 1024;
    std::atomic<size_t> code_next_lease_{0};
    std::mutex lease_mutex_;
    // On the core. previous_end is zero for a first request. A failure returns its own
    // wait decision so another compiler cannot overwrite it while draining a batch.
    bool lease_code_chunk(size_t& start, size_t previous_end, bool* waiting = nullptr);
    bool take_code_lease();                 // this compiler's next chunk
    bool renewable_ = false;
    std::atomic<bool> renewal_wanted_{false}, retired_{false}, released_{false};
    uint64_t retired_epoch_ = 0;
    uint8_t* window_base_ = nullptr;
    const Memory* guest_memory_ = nullptr;
    // Fault sites, packed as {code offset, recovery offset}: one address-sorted run per code chunk, at the chunk's own
    // place in the reservation, so a chunk's one writer appends in code order and the handler searches one run. mmap
    // reserves a worst-case bound (a site per two bytes of code); only appended records acquire backing.
    struct FaultChunk { std::atomic<uint32_t> count; uint32_t constructed; };
    static constexpr size_t kFaultSitesPerChunk = kCodeChunk / 2;
    std::atomic<uint64_t>* fault_sites_ = nullptr;
    FaultChunk* fault_chunks_ = nullptr;
    size_t fault_chunk_count() const { return (code_buf_limit_ + kCodeChunk - 1) / kCodeChunk; }
    size_t fault_table_bytes() const {
        return fault_chunk_count() * (kFaultSitesPerChunk * sizeof(*fault_sites_) + sizeof(FaultChunk));
    }
    uint64_t fault_sites_added_ = 0;  // by this compiler: did the last access register one?
    size_t fault_last_site_ = 0;      // its index
    size_t memory_fault_stub_ = 0; // current IR op, zero when software-only
    bool struct_guard_emitted_ = false; // SIMD_STRUCT_MEM's guard was emitted ahead of the cache switch-off
    bool compile_guarded_mem(const IRInst& inst, int fp_store_xmm = -1);
    bool compile_guarded_vector(const IRInst& inst);  // single Q or lane transfers and LD1/ST1 lists of Q registers
    void emit_memory_fault_exit(const IRInst& inst, bool recoverable);
    std::atomic<uint64_t> nzcv_recompute_exits{0};  // fault exits emitted with the recompute (-v), on the core
    bool nzcv_flags_dead_ahead();  // clobber_flags: the pack can be skipped (may set nzcv_lazy_)
    bool nzcv_recipe(const std::vector<IRInst>& insts, size_t at, NzcvRecompute& r) const;
    static int nzcv_image_if(const std::vector<IRInst>& insts, size_t setter, bool zero);
    static int known_nzcv(const std::vector<IRInst>& insts, size_t at, int zero = -1);
    void emit_store_nzcv_image(int image);       // keeps every register and RFLAGS
    static bool nzcv_lazy_safe_op(const IRInst& inst);
    bool flag_neutral_vector_access(const IRInst& inst) const;                        // CodeGen/Integer/Memory.cpp, as the next
    bool flags_wanted_after_access(const IRInst& inst, NzcvRecompute& fault) const;
    bool nzcv_window_vector(const IRInst& inst) const;  // vector code that leaves NZCV alone and may run while it is out of memory
    const NzcvRecompute* pending_nzcv() const;   // how to get NZCV at the op being compiled, or null if memory has it
    void emit_pending_nzcv();                    // stores it in front of a call that can leave; keeps every register, not RFLAGS
    void emit_late_flags(uint8_t cond);          // for the loop's branch
    void emit_nzcv_compare(bool from_memory);    // emit_nzcv_recompute without the pack
    void emit_nzcv_recompute(bool from_memory);  // flags from the recipe into RFLAGS, then the pack; RAX, RCX, RDX clobbered
    void resolve_nzcv_lazy();                    // store NZCV now and forget the recipe
    // One copy per JIT of what each block's cold tail would otherwise repeat:
    // the software page checks (per address register, width and direction),
    // the recoverable fault exit, the FP step and the packed NaN repair. A persistent-cache recording names the stub it
    // calls by number (stub_id), and install_cached points the call at this JIT's copy.
    bool cold_stubs_ready_ = false;
    bool pair_stubs_ready_ = false;  // width-16 scalar pair gates on tagged cores
    uint32_t guard_stub_[16][5][2] = {};
    uint32_t fault_exit_stub_ = 0;
    uint32_t frame_exit_stub_ = 0;
    uint32_t fp_step_stub_ = 0;        // see emit_fp_interp_step
    uint32_t nan_fix_stub_[2] = {};    // see emit_packed_nan_fix; [1] for doubles
    uint32_t fma_nan_fix_stub_[2] = {};
    static constexpr uint32_t kStubs = 16 * 5 * 2 + 7;
    uint32_t stub_offset(uint32_t id) const;
    bool has_stub(uint32_t id) const;
    uint32_t stub_id(uint32_t offset) const;           // kStubs: none starts there
    void emit_stub(uint8_t opcode, uint32_t stub);     // call (E8) or jmp (E9) rel32 to a stub's offset
    void emit_fp_step_stub();
    // The way into generated code from C++ under chain-skip, one copy per JIT (the core's, written before its first block): emit_entry_setup,
    // then a jump to the block. Blocks chain past their entry, so a setup of their own would only fill the cache line their body starts in.
    // Null: every block carries the setup. A JIT never mixes the two kinds; a recording carries it and install_cached leaves it out.
    using EnterFn = uint64_t (*)(CPU*, ExecutionContext*, uint64_t (*)(CPU*, ExecutionContext*));
    EnterFn enter_ = nullptr;
    bool shared_entry() const { return core_->enter_ && !recording_; }
    void emit_entry_setup(uint32_t frame_bytes);
    void emit_cold_stubs();
    bool use_cold_stubs() const { return cold_stubs_ready_ && defer_guards_; }
    static constexpr bool cold_stub_register(int r);
    // ── Compilers (Runtime/CodeCache/Compilers.cpp) ───────────────────────────
    // The core is the JIT everything else knows: it owns the code buffer and the tables. A compiler is another object of this
    // class that borrows them, so several threads translate at once: what a compile scribbles on and what it creates stay in
    // the compiler until the core adopts the result under the exclusive table lock. The core is its own compiler for
    // single-thread code and wherever compiles are serialized.
    FrostJIT* core_ = this;
    bool guest_svc_exits_ = false;
    class TranslationClock;    // Runtime/Profiling/TranslationClock.hpp
    static constexpr size_t kMaxCompilers = 16;
    explicit FrostJIT(FrostJIT& core);        // a compiler of `core`
    // The persistent cache's recorder (Runtime/DiskCache/CacheRecorder.cpp): a core of its own with a small buffer that nothing
    // runs, set up like `core`. It publishes nothing.
    struct RecorderTag {};
    FrostJIT(const FrostJIT& core, RecorderTag);
    friend struct CacheRecorderThread;
    void init_compiler_state();
    std::mutex pool_mutex_;                   // the members below; never held while compiling or waiting for a lock
    std::condition_variable pool_free_, pool_done_;
    std::unique_ptr<FrostJIT> compilers_[kMaxCompilers];
    std::atomic<size_t> compilers_count_{0};  // compilers_ only grows, until release_resources
    std::shared_mutex compilers_release_mu_;  // held to walk compilers_ without blocks_mutex_; the last lock but each compiler's own
    std::vector<FrostJIT*> free_compilers_;
    static thread_local const FrostJIT* tls_last_compiler_;  // only compared: the one this thread used last has its state in this CPU's cache
    std::vector<uint64_t> compiling_pcs_;     // what the busy ones are translating
    size_t pool_waiters_ = 0, done_waiters_ = 0;
    std::atomic<int> parallel_compiles_{-1};  // decided at the first multithreaded compile: 0 serialized, else how many compilers
    std::chrono::steady_clock::time_point compiles_paused_until_{};  // a fork is waiting for the compilers to drain
    bool parallel_compiles(ExecutionContext& emu);
    int set_up_compilers(ExecutionContext& emu);
    bool compile_entry_parallel(ExecutionContext& emu, uint64_t pc, BlockEntry& out, TranslationClock& clock);
    FrostJIT* claim_compiler(uint64_t pc);    // null: another thread translated pc meanwhile
    void release_compiler(FrostJIT* compiler, uint64_t pc);
    void adopt_staged(FrostJIT& compiler, uint64_t pc, BlockEntry& out);  // on the core, under the exclusive table lock
    void discard_staged();                    // what an unpublished compile created
    size_t staged_start_ = 0;                 // the cursor when this compile began
    bool table_held_ = false;  // this compiler runs under the exclusive table lock (a retry)
    // Reads the core's tables from a compile. A compiler holds no lock while it works, so it takes the lock for the read and
    // keeps nothing that points into a table; the core's callers hold the lock already.
    template <class Read> auto with_table(Read&& read) const {
        if (core_ == this || table_held_) return read(static_cast<const FrostJIT&>(*core_));
        core_->lock_table_shared();
        std::shared_lock<std::shared_mutex> lock(core_->blocks_mutex_, std::adopt_lock);
        return read(static_cast<const FrostJIT&>(*core_));
    }
    std::unordered_map<uint64_t, std::vector<SideExitSlot>> side_exit_table_;  // block pc -> its exits, until published
    std::unordered_map<uint64_t, std::vector<uint64_t>> side_stubs_;      // block pc -> the stub keys in blocks_
    bool block_has_side_exit_ = false;
    bool carry_loop_side_reg_pass_ = false;  // expose only canonical copies at a promoted MT region's normal side edges
    // ── Following the hot side of a mid-block exit (BIFROST_CARRY; Carry/HotSide.cpp) ──────────────────────────
    // A block with exits Carry formed starts with a profile: a budget of passes (entries, and back edges of a block that loops to itself) and
    // a count of taken exits per exit. When the budget runs out the block leaves for the dispatcher before running (carry_trip), the branch
    // of the first exit taken more than half of the time is set to be followed the other way round from this translation (the block goes on
    // along the exit's side, and the exit leaves on the other), and the block is retired so the next dispatch translates it again. The
    // decision is stored by branch pc (carry_follow_taken_), shared by every block that holds the branch, so a trip sets it and never
    // toggles it; a block that had its rounds is translated without profile code (carry_done_).
    std::vector<CarryExit> carry_exits_;  // this compile, in the order the exits were formed
    const CarryExit* carry_exit_at(uint64_t pc) const {
        for (const CarryExit& e : carry_exits_) if (e.pc == pc) return &e;
        return nullptr;
    }
    // The position in carry_exits_ of the exit being compiled: they are compiled in the order they were formed, and a region can hold
    // a branch twice.
    size_t carry_exit_next_ = 0;
    int take_carry_exit(uint64_t pc) {
        for (size_t i = carry_exit_next_; i < carry_exits_.size(); ++i)
            if (carry_exits_[i].pc == pc) { carry_exit_next_ = i + 1; return static_cast<int>(i); }
        return -1;
    }
    uint64_t carry_continuation(uint64_t pc) const {
        const CarryExit* e = carry_exit_at(pc);
        return e ? e->cont : pc + 4;
    }
public:
    // Called from a block's trip stub (jit_carry_trip): decides, then retires the block.
    void carry_trip(CarryProfile* profile);
    void decide_loop_copy(const CarryProfile& profile);
    // Called from a short loop's exit (jit_count_loop) once enough ticks found it running: its next translation counts passes.
    void count_loop(int32_t* ticks, uint64_t pc);
    std::atomic<uint64_t> carry_trips{0}, carry_flips{0};
    // ── Lean first, Carry when hot (BIFROST_CARRY_AFTER; Carry/HotSide.cpp) ──────────────────────────────────────
    // With Carry on, a new block gets an entry budget: a quick start block always (in quick_budgets_), a Lean block when Carry would
    // translate it differently (beside quick start's, or one int32 in lean_budgets_ without it). When the budget runs out the block leaves for the dispatcher before
    // running, carry_promote adds its pc to carry_hot_ and retires it, and the next translation is a Carry one (which may then profile its exits as above).
    // Called from a Lean block's trip stub or a quick start block's tail (jit_carry_promote).
    void carry_promote(int32_t* budget, uint64_t pc);
    // Called from a loop's stub when a float register it adds up in still holds a vector: retires the block, and the next
    // translation copies (VectorCache.cpp).
    void unclean_accumulator(uint64_t pc);
    std::atomic<uint64_t> carry_promotions{0};
    std::atomic<uint64_t> carry_foreseen{0};  // blocks with exits that needed no profile
private:
    void learn_quick_branches_locked(uint64_t pc);
    bool exits_known(float& arrive) const;
    bool exits_foreseen(BlockBuild& b);
    bool region_foreseen(const BlockBuild& b) const;
    uint64_t region_now_ = 0;  // this block is translated once more right away, as a region
    std::deque<CarryProfile> carry_profiles_;  // addressed by generated code: never freed before the JIT
    CarryProfile* carry_profile_ = nullptr;    // this compile
    std::atomic<uint64_t> carry_profiled{0};   // profiles made, on the core
    size_t carry_trip_jcc_ = SIZE_MAX;
    std::unordered_set<uint64_t> carry_follow_taken_, carry_done_;  // under blocks_mutex_
    std::unordered_map<uint64_t, uint8_t> carry_toggles_, carry_rounds_;
    // Under blocks_mutex_: the usual target of a BR, BLR or RET by its pc, once a profile knew (else kNoUsualTarget).
    std::unordered_map<uint64_t, uint64_t> carry_targets_;
    std::unordered_set<uint64_t> code_stops_;     // under blocks_mutex_: stop pcs a host put into real code (keep_stop_apart)
    std::atomic<bool> has_code_stops_{false};
    void keep_stop_apart(uint64_t pc);
    std::unordered_set<uint64_t> carry_regions_;  // under blocks_mutex_: promoted blocks that kept running and are regions from now on
    // Under blocks_mutex_: how often a conditional branch was taken, in 1/255, by its pc: as quick start counted it, or a profile for regions.
    std::unordered_map<uint64_t, uint8_t> carry_bias_;
    std::unordered_map<uint64_t, uint8_t> loop_lengths_;  // a short loop's pc -> what its profiles found (Carry/HotLoop.hpp)
    // The blocks in carry_rounds_ (and so carry_done_), loop_lengths_ and carry_regions_, and the branches in carry_follow_taken_,
    // carry_targets_ and carry_bias_.
    PcFilter<11> carry_tripped_;
    std::deque<int32_t> lean_budgets_;         // addressed by generated code: never freed before the JIT
    int32_t* lean_budget_ = nullptr;           // this compile's, if it takes one of those
    bool lean_counts_ = false;                 // this compile: the block counts its entries, and leaves after lean_entries_
    int32_t lean_entries_ = 0;
    size_t near_budget_at_ = SIZE_MAX;         // this compile: where its check is, if that counts in quick_budgets_
    int32_t* loop_ticks_ = nullptr;            // this compile: ticks left until a short loop's passes are counted (emit_selfloop_exit), in lean_budgets_ too
    CarryProfile* new_carry_profile();         // reused from a recycled chunk when one is free
    int32_t* new_lean_budget();
    // ── Quick start (Compiler/QuickStart.cpp). Read these through core_; 0 while it is off ──
    class QuickCompiler;
    // Bytes of code to one entry of quick_budgets_. No block that counts there is shorter, from its check to its end, so none shares one.
    static constexpr size_t kQuickGranule = 64;
    bool emit_near_trip(uint64_t start_pc);      // false: too far from the check
    int32_t* quick_budgets_ = nullptr;           // behind the code buffer and the poll page, in reach of RIP
    int32_t* quick_taken_ = nullptr;             // behind quick_budgets_: how often the forward branch that ends the block was taken (with regions a backward one too)
    // With regions: behind quick_taken_, the usual target of the indirect branch that ends the block, by majority vote (quick_vote_).
    struct QuickVote { uint64_t target; int32_t lead; uint32_t unused; };
    QuickVote* quick_votes_ = nullptr;
    uint32_t quick_vote_ = 0;  // the shared stub: RAX = a target, RDX = the block's vote
    uint32_t quick_leave_ = 0, quick_tail_ = 0, quick_probe_[2] = {};  // quick_probe_[mt]
    std::atomic<uint64_t> quick_blocks{0}, quick_insts{0}, quick_bytes{0};
    bool compile_quick(BlockBuild& b);
    void emit_quick_stubs();
    size_t quick_budget_bytes() const;  // 0 while it is off
    size_t code_mapping_bytes() const { return code_buf_limit_ + (is_recorder_ ? 0 : PollPage::kBytes + quick_budget_bytes()); }
    // ── Code chunk recycling (Runtime/CodeCache/CodeRecycling.cpp; state in CodeRecycling.hpp) ──
    void run_recycler();
    void run_recycle_round();
    void prepare_code_pages();
    // A quarter of what is in use, so a small program takes little memory for nothing.
    static size_t code_pages_ahead(size_t used) { return std::clamp(used / 4, kHugePage, 8 * kHugePage); }
    void yield_to_table_waiters();
    bool table_wanted() const;
    template <class Lock> void wait_for_table(Lock&& lock) {
        const TranslationWait wait(TranslationPart::Table);
        table_waiters_.fetch_add(1, std::memory_order_relaxed);
        lock();
        table_waiters_.fetch_sub(1, std::memory_order_relaxed);
        table_turns_.fetch_add(1, std::memory_order_relaxed);
    }
    // For compilers. The recycler holds lease_mutex_ inside the table lock while it frees edges, and makes way for this wait too.
    std::unique_lock<std::mutex> lock_leases() {
        std::unique_lock<std::mutex> lock(lease_mutex_, std::try_to_lock);
        if (!lock) wait_for_table([&] { lock.lock(); });
        return lock;
    }
    void start_code_recycling();
    // The chunk generated code at `code` lies in, or SIZE_MAX outside the buffer.
    size_t code_chunk_of(const void* code) const {
        const auto* at = static_cast<const uint8_t*>(code);
        if (!code_buf_ || at < code_buf_ || at >= code_buf_ + code_chunks_.size() * kCodeChunk) return SIZE_MAX;
        return static_cast<size_t>(at - code_buf_) / kCodeChunk;
    }
    void seal_code_chunk_locked(size_t chunk);
    bool reuse_code_chunk_locked(size_t& start);
    void finish_drain_locked();
    void pin_code_range(size_t start, size_t end);
    void note_chunk_publication(uint64_t pc, const BlockEntry& entry, FrostJIT& compiler);
    void note_chunk_retirement(const BlockEntry& entry);
    void compact_side_tables();
    bool side_tables_due_locked() const;
    // A single recycler owns the two banks; each slice excludes a serialized compiler and table writers.
    void finish_compaction();
public:
    // After a compile, with no table or compiler lock held. MT hands off to a worker.
    void recycle_code_chunks();
    void stop_recycler();  // reaping, destruction or exec; never an unquiesced fork child
    bool recycle_wanted() const { return recycles_code_ && recycle_wanted_.load(std::memory_order_relaxed); }
    bool recycler_wanted() const { return recycle_wanted() || code_pages_wanted_.load(std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> lean_budgeted{0};    // budgets made, on the core
    std::atomic<uint64_t> lean_near{0};        // blocks compiled or loaded that count in quick_budgets_ instead, on the core
    std::unordered_set<uint64_t> carry_hot_;   // under blocks_mutex_: block pcs translated with Carry from now on
    PcFilter<14> carry_hot_starts_;            // the pcs in carry_hot_
    PcFilter<16> tagged_accesses_;             // pcs of accesses that keep their gate (keep_access_gate), on the core
    void emit_carry_budget_check();
    void emit_carry_trip_stub(uint64_t start_pc);
    void emit_carry_target_sample();
    // Retires the block at pc so the next dispatch translates it again, keeping the predecessors it is chained from (under the table lock).
    void retire_for_retranslation_locked(uint64_t pc);
    std::atomic<uint64_t> side_exit_blocks{0};  // blocks translated with a mid-block exit (-v)
    std::atomic<uint64_t> carry_calls_followed{0}, carry_returns_followed{0};
    static bool carry_preserves_lr(const IRInst& op);
    std::atomic<uint64_t> regions_formed{0}, region_instrs{0}, region_expects{0};  // blocks that follow an indirect branch or two calls (-v)
    std::atomic<uint64_t> carry_jumps_followed{0};  // unconditional jumps a Carry translation went on through (-v)
    static constexpr uint64_t kSideExitKeyBit = 1ull << 63;
    static uint64_t side_exit_key(uint64_t pc, size_t index) { return kSideExitKeyBit | (pc << 8) | index; }
    // Scan from the block start for a loop whose only inner branches are CBZ/CBNZ exits (BlockFormation.cpp).
    int side_exit_loop_extent(uint64_t start_pc, int limit, std::vector<uint64_t>& exits);
    void flush_deferred_side_exits();
    int compile_expected_branch(const IRInst& inst);
    int compile_cbz_side_exit(const IRInst& inst);
    int compile_bit_side_exit(const IRInst& inst);
    int compile_cond_side_exit(const IRInst& inst);
    void register_side_exit_stubs(uint64_t start_pc);
    GuardState capture_guard_state() const;
    void swap_guard_state(GuardState& state);  // exchange with the live state
    void flush_deferred_guards();
    // The checked path of a guarded scalar access: the real window bound (when
    // `bound`), then the page flags of the first and, for an access crossing a
    // page, the last page must equal `required` under `mask`. Passing jumps
    // (rel32, returned for the caller to patch) go to the access; a failure falls
    // through to the end of the sequence, where the fault exit must follow.
    struct GuardJump { size_t offset; bool jmp; };  // jmp rel32 or jcc rel32
    std::vector<GuardJump> emit_guard_page_checks(int effective, int temp, int page, int width,
                                                  uint8_t required, uint8_t mask, bool bound);
    void patch_guard_jumps(const std::vector<GuardJump>& jumps, size_t target);
    void flush_deferred_fp_steps();
    void flush_deferred_f2i();
    static thread_local std::atomic<FrostJIT*> fault_jit_;
    uint64_t run_generated(uint64_t (*fn)(CPU*, ExecutionContext*), CPU& cpu, ExecutionContext& emu);
    void init_fault_recovery();
    void destroy_fault_recovery();
    void register_memory_fault_site();
    void rewind_codegen(size_t offset);
    // ── CPU features (FMV) ──────────────────────────────────────────
    // Detected once at construction via CPUID + XGETBV. Cached for the
    // JIT's lifetime. Polled by compile_ir_inst() when emitting code
    // for hot operations that have multiple x86 codegen variants.
    CpuFeatures cpu_features_{};
    bool no_fma3_ = false;  // true if BIFROST_NO_FMA3=1 (force decomposed path)
    bool no_avx2_ = false;  // true if BIFROST_NO_AVX2=1 (force 128-bit SIMD path)
    // ── vDSO range (fast path) ──────────────────────────
    // Cached at enable_jit() time so the SVC codegen can recognize SVC
    // instructions translated from the vDSO clock stubs and emit a native
    // fast path (jit_vdso_clock_svc) that skips the interpreter entirely.
    // Members are private; the setter/query below are public (they are
    // used by Emulator::enable_jit() and by SVC codegen).
    uint64_t vdso_base_ = 0;
    uint64_t vdso_size_ = 0;
    // ── W^X (Write XOR Execute) protection ──────────────────────────
    // The code buffer is mapped PROT_READ|PROT_EXEC by default (no WRITE).
    // Before any codegen or patching operation, call make_writable() to
    // toggle the buffer to PROT_READ|PROT_WRITE. After the write, call
    // make_executable() to restore PROT_READ|PROT_EXEC.
    //
    // This prevents code-injection attacks where a buffer overflow in the
    // JIT (or a bug in the decoder/codegen) could write malicious x86
    // instructions into the executable buffer and have them run. With W^X,
    // the buffer is never simultaneously writable and executable.
    //
    // Reference counting: make_writable() increments wex_write_depth_;
    // make_executable() decrements it. The buffer only becomes executable
    // when wex_write_depth_ reaches 0. This allows patch_chain to be called
    // from within translate_block without prematurely toggling the buffer
    // to RX while translate_block is still emitting code.
    //
    // Disabled by BIFROST_NO_WEX=1 (for performance-sensitive builds where
    // the security tradeoff is acceptable) or force_rwx_code_buffers(). On
    // systems where mprotect fails (e.g., some hardened kernels), W^X is
    // automatically disabled and the buffer falls back to RWX.
    bool     wex_enabled_ = false;
    int      wex_write_depth_ = 0;  // >0 means buffer is currently writable
    void make_writable();   // mprotect(code_buf_, RW) — call before writes
    void make_executable(); // mprotect(code_buf_, RX) — call before execution
    static_assert(CODE_BUF_SIZE <= UINT32_MAX, "BlockEntry code offsets are 32-bit");
    Sharded<PackedMap<BlockEntry>> blocks_;
    // Lock-free "no" for blocks_ lookups: most of what a compile asks about, and every first run of a block, is not there.
    PcFilter<14> block_starts_;
    // Which blocks depend on which guest code (own range, inlined ranges, flag dependencies), under blocks_mutex_. Range
    // invalidation checks each candidate exactly. Whole-cache clears reset it.
    CodeIndex code_index_;
    void remember_code_granules(uint64_t pc, const BlockEntry& entry);
    void note_published(uint64_t pc, const BlockEntry& entry);  // what every publication records beside blocks_
    void publish_block(uint64_t pc, const BlockEntry& entry);
    void write_perf_map(uint64_t pc, const BlockEntry& entry);  // BIFROST_PERF_MAP
    // A fork child gets its own perf-<pid>.map, starting with the parent's lines from the fork (its inherited blocks).
    static void perf_map_before_fork();      // with the fork's JIT locks held
    static void perf_map_after_fork_child();
    // Back-reference index: maps target_pc → list of source_pcs whose
    // chain_target_pc equals target_pc. Maintained incrementally at
    // translate-time (each block adds itself to its target's back-ref
    // list). Lets chain_back_references run in O(k) where k is the
    // number of back-refs (typically 1-3), instead of O(N) scanning
    // all blocks. This makes it cheap enough to call on every cache
    // hit, not just at translate-time.
    // Kept exact: a block leaves its targets' lists when it is retired or
    // replaced (drop_back_refs), so the index never needs a rebuild.
    std::unordered_map<uint64_t, std::vector<uint64_t>> back_refs_;
    // Direct BL call sites (see emit_call_rel32_placeholder): code offsets
    // of the patchable `call rel32` slot, keyed by BL target pc, recorded
    // at BL_CALL codegen time. When the target block finally translates,
    // its fn patches every recorded caller (end of translate_block, under
    // blocks_mutex_). Grows only for BL targets not yet translated at
    // caller-codegen time.
    std::unordered_map<uint64_t, std::vector<size_t>> pending_call_sites_;
    // Every ST direct-BL call slot per target, with its slow-path offset.
    // Retiring a target points its slots back at the slow path and queues
    // them in pending_call_sites_, so callers that survive an invalidation
    // never call a stale translation.
    std::unordered_map<uint64_t, std::vector<std::pair<size_t, size_t>>> direct_call_sites_;
    void unpatch_direct_calls(uint64_t target_pc);
    // Instruction words recorded per translation (BlockEntry::code_words_off).
    // Append-only like code_buf_. The compiler writes and invalidation reads
    // it under the table lock; block_words_ collects the current compile.
    SegmentedArray<uint32_t, 16384> code_words_;
    std::vector<uint32_t> block_words_;
    // Append-only like code_words_ (BlockEntry::flag_deps_off).
    struct FlagDep { uint64_t pc; uint32_t count; uint32_t words_off; };
    SegmentedArray<FlagDep> flag_dep_table_;
    // Dead-NZCV successor scans of the current compile (see exit_flags_dead).
    struct FlagDepScratch { uint64_t pc; std::vector<uint32_t> words; };
    std::vector<FlagDepScratch> flag_deps_scratch_;
    bool flag_scan_active_ = false;   // only while translate_block runs
    // Host flags and cpu.pstate agree. A branch can load these flags from
    // memory, or a flag-neutral native load can keep them after publishing.
    // Every flag setter clears this.
    bool flags_match_pstate_ = false;
    bool host_flags_match_pstate() const {
        return flags_in_host_ && flags_match_pstate_ && flag_scan_active_;
    }
    bool flag_store_skipped_ = false;
    bool block_code_unchanged(const BlockEntry& entry, uint64_t pc) const;
    void attach_code_words(BlockEntry& entry, bool contiguous);
    // One past the highest recorded call slot; rewind_codegen purges records
    // in a discarded tail only when this lies beyond the rewind point.
    size_t call_site_end_ = 0;
    // Retired PCs, so a later publication counts as a recompile. Recycling empties it at each compaction, so the count
    // misses a pc retired before the last one.
    Sharded<std::unordered_set<uint64_t>> retired_pcs_;
    // MT compiles publish under the exclusive lock. Where they are
    // serialized (compile_mutex_) they run under the shared one, otherwise
    // under none. Invalidations meanwhile are logged and checked before
    // publication.
    std::mutex compile_mutex_;
    std::atomic<bool> shared_compile_active_{false};
    std::mutex compile_invalidations_mu_;
    std::vector<std::pair<uint64_t, uint64_t>> compile_invalidations_;
    bool compile_invalidations_overflow_ = false;
    void log_invalidation_for_compiles(uint64_t lo, uint64_t hi);
    // Staged compilation: translate_block records its publication instead
    // of applying it. staged_linked_ selects publish_translation (native
    // code) over a plain publish_block (interpreter decisions).
    bool staging_ = false, staged_ = false, staged_linked_ = false;
    BlockEntry staged_entry_;
    EdgeTarget* staged_self_ = nullptr;
    void prepare_publication(uint64_t pc);
    void publish_translation(uint64_t start_pc, const BlockEntry& entry);
    void publish_or_stage(uint64_t pc, const BlockEntry& entry);
    bool staged_entry_invalidated(uint64_t pc);
    // Finds or compiles pc and copies its published entry. Returns false when
    // translation produced no entry. Never returns holding blocks_mutex_.
    // MT compiles run under the shared lock; ST keeps the exclusive path.
    bool translate_entry(ExecutionContext& emu, uint64_t pc, BlockEntry& out);
    // translate_entry without the renewal check that follows it.
    bool compile_entry(ExecutionContext& emu, uint64_t pc, BlockEntry& out);
    // Contended acquisitions add their wait to table_lock_wait_ns.
    void lock_table_shared();
    void lock_table();
    // Patch a block's chain slot to jump directly to `target_fn`.
    // Returns true if the patch was applied.
    // Single-thread code only: multithreaded edges rewrite their own rel32 (link_mt_block).
    bool patch_chain(size_t chain_patch_off, const uint8_t* target_fn);
    // Patch every recorded direct BL call slot targeting `target_pc` so the
    // `call rel32` lands on `target_fn`. Mirrors patch_chain's W^X pattern.
    void patch_pending_calls(uint64_t target_pc, const uint8_t* target_fn);
    // Try to chain `entry` to its already-translated target (if any),
    // and try to chain any existing blocks whose target is `pc`.
    void try_chain_block(BlockEntry& entry);
    // Chain every cached block whose chain slot targets `target_pc`,
    // found through back_refs_ in O(k). No entry means no block targets it.
    void chain_back_references(uint64_t target_pc);
    // Record that `src_pc`'s chain slot targets `target_pc`.
    void add_back_ref(uint64_t target_pc, uint64_t src_pc);
    // Remove the sorted `srcs` from `target_pc`'s list; an emptied list goes.
    void drop_back_refs(uint64_t target_pc, const uint64_t* srcs, size_t count);
    // Remove the references a table entry added for its own slots, before it
    // is replaced (publish_block, stub registration). Single-thread only.
    void drop_out_back_refs(uint64_t src_pc, const BlockEntry& entry);
    // Put back the predecessors saved before a retirement, minus any it retired.
    void restore_back_refs(uint64_t target_pc, std::vector<uint64_t> predecessors);
    // ── Persistent-cache recording (Runtime/DiskCache/CacheRecording.cpp) ─────
    // Only the recorder's instance does this. A recording compile logs every 64-bit immediate it emits; the sites
    // that embed host addresses name what they point at (note_host_reloc),
    // and constants a 32-bit form could hold take imm64 (wide_guest_pc), so the
    // bytes can be relocated in a later process. Outside typed_shape, a second compile of the
    // block at guest PCs shifted by compile_pc_bias_ proves which fields
    // depend on the guest address. It publishes nothing. Other compiles emit
    // the same bytes with the cache as without it.
    void note_host_reloc(HostReloc kind, uint32_t edge = 0);
    bool wide_guest_pc(uint64_t value) const;
    // Every compile-time read of guest code goes through these two, at the address the words really are at.
    uint64_t fetch_address(uint64_t guest_pc) const { return guest_pc - compile_pc_bias_; }
    // The caller checked the page flags. False: the words are gone, because a file got shorter or, while recording, was unmapped.
    bool read_code(uint64_t at, void* out, size_t bytes) const {
        if (__builtin_expect(code_snapshot_ != nullptr, 0)) return read_code_snapshot(at, out, bytes);
        return guest_memory_->read_mapped_code(at, out, bytes);
    }
    bool read_code_snapshot(uint64_t at, void* out, size_t bytes) const;
    uint32_t fetch_code(uint64_t guest_pc) const;  // one instruction word; throws UnmappedMemory
    bool disk_cache_ready(ExecutionContext& emu);
    void start_record_compile();
    void capture_compile(CompileCapture& c, uint64_t start_pc, size_t block_start,
                         const BlockEntry& entry, bool inlined_leaf);
    bool typed_shape(const CompileCapture& a) const;
    int build_record(const CompileCapture& a, const CompileCapture* proof, std::vector<uint8_t>& out);
    // Compiles the block at start_pc in recordable form. True: `out` is the record to store, and the block's last
    // instruction is `span` bytes past the first.
    bool record_block(ExecutionContext& emu, PersistentCache& cache, CodeSnapshot& code, uint64_t start_pc,
                      uint64_t file_key, uint64_t file_offset, bool mt, std::vector<uint8_t>& out, uint64_t& span);
    int record_compiles(ExecutionContext& emu, uint64_t start_pc, std::vector<uint8_t>& out, uint64_t& span);
    bool verify_against_store(uint64_t start_pc, const std::vector<uint8_t>& fresh);
    uint64_t (*install_cached(ExecutionContext& emu, uint64_t start_pc))(CPU*, ExecutionContext*);
    enum class CachedBlock { Installed, Unusable, NotHere };  // Unusable: damaged, or made from other code
    CachedBlock install_record(const CacheRecordHeader* h, uint64_t start_pc, uint64_t (*&fn)(CPU*, ExecutionContext*));
    static constexpr int kMaxAhead = 32;
    static constexpr size_t kAheadRoom = 8192;  // left in the code chunk, for any ordinary block
    template <class Publish> void load_ahead(Publish&& publish);
    void load_ahead_locked();                              // one thread: the caller holds the table
    void load_ahead_shared(FrostJIT& compiler);            // the core, for a compiler that has published its block
    static bool make_direct_jump(MtEdge& edge, uint8_t* imm, size_t room);
    void append_fault_site(size_t site, size_t stub);
    // ── x86 emitters ────────────────────────────────────────────────
    void emit_byte(uint8_t b);
    void emit_u32(uint32_t v);
    void emit_u64(uint64_t v);
    static uint8_t rex(bool w, bool r, bool x, bool b);
    // REX for an operation with no 64-bit or byte-register operand: omitted
    // when bare. Byte registers keep it (0x40 selects SIL/DIL instead of DH/BH).
    void emit_rex_if_needed(bool r, bool x, bool b);
    static uint8_t modrm(uint8_t mod, uint8_t reg, uint8_t rm);
    static uint8_t sib(uint8_t scale, uint8_t index, uint8_t base);
    void emit_mov_imm64(int dst, uint64_t imm);
    void emit_mov_imm32(int dst, uint32_t imm);
    void emit_mov_imm32_zext(int dst, uint32_t imm);
    // Shortest flag-neutral load of a constant: imm32 zero- or sign-extended,
    // else imm64. Not for values a recording must relocate (wide_guest_pc).
    void emit_mov_const(int dst, uint64_t imm);
    // dst = the highest guest address an access of `width` bytes may start
    // at (window_size - width). An access is inline when addr <= dst; the
    // reservation can exceed 4 GiB, so this may be a 64-bit immediate (and
    // the compare must then stay register-register: imm32 sign-extends).
    void emit_window_limit(int dst, uint64_t width);
    // cmp idx, [WIN_REG + window limit for width]; false when the width has no
    // header-page entry (the caller then uses emit_window_limit + cmp).
    // Compare idx with the window bound of a `width`-byte access and return the
    // jcc condition under which it must not be accessed natively: kJccAE against
    // the header-page table (`gate`: the table that reads 0 while software checks
    // are on, so every address diverts; else the real bound), or kJccA against
    // the limit loaded into `scratch` for a width without an entry (never gated).
    static constexpr int kJccA = 7, kJccAE = 3;
    int emit_window_bound_cmp(int idx, uint64_t width, int scratch, bool gate);
    // Guest data TBI (Memory::data_address; Android, or a Linux guest that
    // enabled prctl(PR_SET_TAGGED_ADDR_CTRL)): clear bits 63:56 of the final
    // data address in `reg` before its bound check and access, or in the cold
    // tail of a failed one (lazy_tags). `reg` must be a
    // scratch copy; the guest register keeps its tag. Emits nothing without
    // TBI, and clobbers host flags otherwise. With `window_valid` (WIN_REG holds
    // the window base here) it is one `and reg, [WIN_REG + JIT_UNTAG_MASK_OFF]`;
    // without it, `shl reg, 8; shr reg, 8`, which needs no register.
    bool data_tbi() const { return guest_memory_ && guest_memory_->data_top_byte_ignore(); }
    // Plain loads and stores without the gate compare (compile_guarded_mem), in the shared JIT. Guest pages fault through host
    // protection as always, and a registered missing page through the host's userfaultfd (Memory::host_covers_missing); without
    // that every access keeps its gate once the guest opens one (Emulator::require_jit_guards). An address past the window
    // reaches the host's memory beyond it: a wild pointer faults only if nothing is mapped there (redirect_memory_fault takes
    // any SIGSEGV at a registered site). An address within Memory::WINDOW_GUARD_GAP below 2^64 wraps into the PROT_NONE gap
    // below the base and always faults. A tagged address faults too, so under data TBI this needs lazy_tags (few tags), and an
    // access that met one keeps its gate (keep_access_gate).
    bool access_unguarded(uint64_t pc) const;  // CodeGen/Integer/Memory.cpp
    // Data TBI applies to every access, but a tagged address is always past the window bound. With Memory::late_tag_strip the
    // hot path compares the address as it is and the cold tail strips the tag (flush_deferred_guards). A tagged address takes
    // that detour each time, so the host asks for this only where few are.
    bool lazy_tags() const;
    bool lazy_tag_strip(uint64_t width) const;  // for one gated access or pair of `width` bytes in this block
    std::atomic<uint64_t> lazy_tag_accesses{0};  // accesses compiled that way (-v), on the core
    std::atomic<uint64_t> unguarded_accesses{0};  // accesses compiled without the gate compare (-v), on the core
    std::atomic<uint64_t> native_mutex_entries{0};  // blocks that begin with emit_native_mutex_entry (-v), on the core
    std::atomic<uint64_t> native_sincosf_entries{0};  // and with emit_native_sincosf_entry
    void emit_untag_data_address(int reg, bool window_valid = false);
    bool untag_with_bzhi() const;  // compile_guarded_mem clears the tag with BZHI (CodeGen/Integer/Memory.cpp)
    void emit_mov_reg(int dst, int src);
    void emit_load(int dst, int base, int32_t off);
    void emit_store(int base, int32_t off, int src);
    // ExecutionContext* of the running CPU (CPU::jit_emu, stored by every prologue).
    void emit_load_emu(int dst);
    void emit_store_emu(int src);
    void emit_load32(int dst, int base, int32_t off);
    void emit_store32(int base, int32_t off, int src);
    void emit_load16(int dst, int base, int32_t off);
    void emit_load8(int dst, int base, int32_t off);
    void emit_test_software_checks();
    void emit_load32_sx(int dst, int base, int32_t off);
    void emit_load16_sx(int dst, int base, int32_t off);
    void emit_load8_sx(int dst, int base, int32_t off);
    void emit_store16(int base, int32_t off, int src);
    void emit_store8(int base, int32_t off, int src);
    void emit_modrm_disp(int reg, int base, int32_t off);
    void emit_cpu_address(int dst);
    // ModRM+SIB+disp for [WIN_REG + index*1 + disp] (direct-window fast
    // paths — the guest address register rides the SIB index field).
    void emit_modrm_sib_win(int reg, int index, int32_t off);
    void emit_add_reg(int dst, int src);
    void emit_add_reg_imm(int dst, int32_t imm);
    void emit_alu_imm(int dst, int kind, int32_t imm);
    void emit_sub_reg(int dst, int src);
    void emit_adc_reg(int dst, int src);   // adc r64, r64 (with CF)
    void emit_sbb_reg(int dst, int src);   // sbb r64, r64 (with CF)
    void emit_and_reg(int dst, int src);
    void emit_or_reg(int dst, int src);
    void emit_xor_reg(int dst, int src);
    void emit_imul_reg(int dst, int src);
    // ADD/SUB/AND/OR/XOR/IMUL/NOT reg and emit_alu_imm use REX.W unless
    // alu_w32_ is set (W-form op fused with its ZEXT 32; see zext32_fused_).
    void emit_alu_rex(bool r, bool x, bool b);
    bool alu_w32_ = false;
    void emit_test_reg(int a, int b);
    void emit_cmp_reg(int a, int b);
    void emit_shift_cl(int dst, int kind);
    void emit_shift_imm8(int dst, int kind, uint8_t cnt);
    void emit_not_reg(int dst);
    void emit_neg_reg(int dst);
    void emit_lzcnt_reg(int dst, int src);
    void emit_clz64_reg(int reg);
    void emit_bswap_reg(int dst);
    void emit_call_abs(void* target);
    // `mov rsp, rbp; pop x6; ret`. Block exits (`cold == false`) keep their own:
    // they return to the dispatcher whenever their slot is unpatched, and a jump
    // there cost dispatch-heavy code 10%. A fault exit jumps to one already
    // emitted in its compile unit (inside the block, so cached code stays
    // relocatable).
    void emit_frame_return(bool cold);
    size_t frame_return_off_ = SIZE_MAX;
    void emit_ret();
    void emit_nop();
    void emit_slot_nop5();  // kSlotNop5
    void emit_push(int reg);
    void emit_pop(int reg);
    // Emit the conditional-branch TAKEN-path epilogue: store RAX to cpu.pc,
    // set RDI/RSI for the next block's prologue, restore callee-saved regs,
    // then `ret` + 4 NOPs as a SECOND chain slot (taken-path chaining).
    // Records the slot offset in taken_chain_patch_off_ and sets
    // has_taken_chain_slot_. The caller sets taken_chain_target_pc_ first.
    void emit_taken_path_epilogue(uint64_t canonical_layout = 0);
    void emit_call_stop_guard();
    void emit_call_depth_guard();
    void emit_call_depth_leave();
    // pushfq / popfq — save/restore x86 RFLAGS to/from stack.
    // Replaces the magic byte sequences `emit_byte(0x9C)` / `emit_byte(0x9D)`
    // that were scattered across ~20 call sites.
    void emit_pushfq();
    void emit_popfq();
    // emit_call_aligned: emit a properly RSP-16-aligned call sequence.
    //
    // Background: the SysV AMD64 ABI requires RSP%16==0 at the point of
    // the CALL instruction (so that inside the callee, after the return
    // address is pushed, RSP%16==8 — and the callee's prologue typically
    // pushes RBP to restore alignment). At JIT body entry RSP%16==8
    // (prologue does 6 pushes + aligned sub). After the caller pushes
    // `num_pushed` additional regs to save them across the call, RSP%16
    // = (8 + 8*num_pushed) % 16. Adding `pushfq` (+1 push) makes the
    // total even iff `num_pushed` is even, yielding RSP%16==0.
    //
    // Rule:
    //   num_pushed EVEN → pushfq alone aligns (no sub rsp needed)
    //   num_pushed ODD  → pad RSP by 8 first, then pushfq aligns
    //
    // The helper emits (in order):
    //   [lea rsp, [rsp-8]]  (only if num_pushed is odd; lea leaves RFLAGS alone)
    //   pushfq
    //   call <target>
    //   popfq
    //   [lea rsp, [rsp+8]]  (only if num_pushed is odd)
    //
    // Caller pattern:
    //   emit_push(R10);                // save caller-saved
    //   emit_push(RAX);
    //   // ... set up RDI/RSI/RDX/RCX call args ...
    //   emit_call_aligned(&jit_foo, /*num_pushed=*/2);
    //   emit_pop(RAX);                 // restore in reverse order
    //   emit_pop(R10);
    //
    // The caller owns the push/pop of saved regs; the helper owns the
    // alignment fixup + flag save + the call itself.
    // preserve_flags=false is only for callers with NZCV already published
    // to CPU state and no live host condition flags. Alignment still holds.
    void emit_call_aligned(void* target, int num_pushed, bool preserve_flags = true);
    // Function-pointer overload — see emit_call_abs template above.
    template <typename R, typename... Args>
    void emit_call_aligned(R (*fn)(Args...), int num_pushed, bool preserve_flags = true) {
        emit_call_aligned(reinterpret_cast<void*>(fn), num_pushed, preserve_flags);
    }
    size_t emit_jmp_rel32_placeholder();
    void patch_jmp_rel32(size_t off, int32_t rel);
    // Direct BL call slot: `E8 <disp32>` (5 bytes). Patchable in place to
    // point the call at any block fn — unlike emit_call_abs (movabs+call),
    // the rel32 form needs no register for the target. The slot initially
    // targets a slow-path dispatcher; when the target block translates, the
    // disp32 is rewritten (patch_pending_calls / patch_call_rel32).
    size_t emit_call_rel32_placeholder();
    void patch_call_rel32(size_t off, const uint8_t* target);
    size_t emit_jcc_rel32_placeholder(uint8_t cc);
    void patch_jcc_rel32(size_t off, int32_t rel);
    // rel8 jumps (short, ±127 bytes). Return offset of placeholder; patch later.
    size_t emit_jcc_rel8_placeholder(uint8_t cc);
    void patch_jcc_rel8(size_t off, int8_t rel);
    // Stack pointer adjustment (sub/add rsp, imm8).
    void emit_sub_rsp_imm8(uint8_t n);
    void emit_add_rsp_imm8(uint8_t n);
    // ARM64 reg access.
    void emit_load_arm(int xr, int ar);
    void emit_store_arm(int ar, int xr);
    void emit_store_arm_imm32(int ar, int32_t imm);  // mov qword [cpu.regs[ar]], imm32 (sign-extended)
    // Flag materialization.
    void emit_materialize_flags(bool from_sub = false, bool keep_rax = true);
    void emit_load_flags_from_pstate();
    uint32_t stored_flag_mask(uint8_t cond, bool& true_if_set) const;
    // After emit_load_flags_from_pstate, x86 CF = ARM C XOR from_sub.
    // This helper emits runtime code to normalize CF to SUB convention
    // (x86 CF = NOT ARM C) by inverting CF when from_sub=0. After this,
    // the default arm_cond_to_x86() mapping (which assumes SUB convention)
    // is correct for all conditions.
    // Uses RAX and RCX as scratch (caller must ensure they're free).
    // Direct-window access. With a prepared address the caller has handled
    // checks and tags. Any remaining offset is an x86 displacement.
    // Otherwise form addr_reg + off before untagging and checking it.
    void emit_load_mem(int dst, int addr_reg, int32_t off, int w, bool sign_ext,
                       bool prepared = false);
    void emit_store_mem(int addr_reg, int32_t off, int src_reg, int w, bool prepared = false);
    // Move a 64-bit immediate into RAX, using the 32-bit zero-extend form
    // when the value fits in 32 bits (smaller code).
    void emit_mov_imm_to_rax(uint64_t val);
    // Resolve an ARM condition code to an x86 Jcc condition code, handling
    // the carry-polarity difference between ADD/TST (direct CF) and SUB
    // (inverted CF). Sets need_cmc=true if the caller must emit a `cmc`
    // before the JCC (needed for HI/LS after ADD/TST).
    uint8_t resolve_arm_cond_with_carry(uint8_t arm_cond, bool& need_cmc);
    // Condition code mapping.
    uint8_t arm_cond_to_x86(uint8_t arm_cond) const;
    // ── Register allocator ─────────────────────────────────────────
    // Maps vregs to x86 registers. Each vreg has a "home" x86 reg (or -1
    // if spilled to stack). The allocator tracks which vreg owns each x86
    // reg. When a vreg is needed, its home reg is used directly (no
    // load/store). When a reg is needed for a new vreg, the old owner is
    // spilled if dirty.
    //
    // Scratch x86 regs available for allocation:
    //   Caller-saved (clobbered by C calls): RAX, RCX, RDX, R8, R9, R11, RSI, RDI
    //   Callee-saved (preserved by C calls): R12, R13, R14, R15
    // Persistent: RBX=CPU+kCpuBias, R10=window, RBP=frame. R14 is allocatable
    // (emu lives in CPU::jit_emu, see emit_load_emu).
    //
    // The pool includes callee-saved registers: vregs cached in them
    // survive CALL_INTERP without spilling — the C calling convention
    // preserves them across calls. This dramatically reduces eviction
    // traffic in SIMD-heavy blocks that fall back to the interpreter
    // frequently.
    // Translation complexity budgets.
    // These bound scratch/frame growth, not the precise peak live set.
    // Retain the original 32-instruction allowance for dense instructions.
    static bool block_translation_budget_reached(const IRBlock& ir, int count,
                                                 uint16_t next_vreg) {
        return count >= 32 && (next_vreg >= 256 || ir.insts.size() >= 512);
    }
    // ── Register passing (RegisterPassing.cpp; state and layouts in RegisterPassing.hpp) ──
    void plan_carry_writes(const std::vector<IRInst>& ops);
    void emit_carry_writes(size_t at);
    void rp_prepare_hints(const IRBlock& block, uint64_t start_pc);
    int rp_take_hint(int excl1, int excl2);
    int rp_pred_hosts(uint64_t pc, int8_t host_of[31]);
    void rp_clear_hints();
    void rp_select_entry(const IRBlock& block, uint64_t start_pc);
    void rp_emit_entry_loads();
    void rp_bind(int guest, int temp);
    void rp_unbind(int guest);
    void rp_unbind_temp(int temp);
    void rp_unbind_all();
    void rp_release(int temp);
    uint64_t rp_capture_layout(bool canonical_side_exit = false) const;
    uint64_t rp_carry_side_layout(uint64_t target_pc);
    // The entry a chain slot of `source` at code offset `slot` should jump to in `target`.
    const uint8_t* chain_target_for(const BlockEntry& source, size_t slot, const BlockEntry& target) const;
    const uint8_t* chain_target_for(uint64_t layout, const BlockEntry& target) const;  // `layout`: what the slot leaves
    SegmentedArray<RegStub> reg_stubs_;
    void rp_emit_stubs(size_t target_off);
    uint64_t rp_fixup_exit(uint64_t target_pc);
    int rp_pred_layouts(uint64_t pc, std::vector<uint64_t>& layouts);
    SegmentedArray<RegPass> reg_pass_;
    // Only while compacting. New publications append to the current bank. Until a block is migrated,
    // readers under blocks_mutex_ resolve all its offsets in the old bank, never a mixture of the two.
    struct PreviousTables {
        decltype(code_words_) words;
        decltype(flag_dep_table_) deps;
        decltype(reg_pass_) passes;
        decltype(reg_stubs_) stubs;
    };
    std::unique_ptr<PreviousTables> previous_tables_;
    bool side_bank_ = false;
    const PreviousTables* previous_of(const BlockEntry& entry) const {
        return entry.side_bank == side_bank_ ? nullptr : previous_tables_.get();
    }
    const FlagDep& flag_dep_of(const BlockEntry& entry, unsigned index) const {
        const auto* old = previous_of(entry);
        return (old ? old->deps : flag_dep_table_)[entry.flag_deps_off + index];
    }
    const RegPass* reg_pass_of(const BlockEntry& e) const {
        if (!e.reg_pass) return nullptr;
        const auto* old = previous_of(e);
        return &(old ? old->passes : reg_pass_)[e.reg_pass - 1];
    }
    uint32_t add_reg_pass(const RegPass& info) {
        reg_pass_.push_back(info);
        return static_cast<uint32_t>(reg_pass_.size());
    }
    mutable std::atomic<uint64_t> rp_edges_passed_{0}, rp_edges_partial_{0}, rp_edges_plain_{0};  // chain edges patched to the register entry, and to the plain one while the target had one
    void select_arch_pins(const std::vector<IRInst>& instructions);
    // Whether a self-loop of these ops may pin registers that a C call clobbers.
    bool loop_allows_extra_pins(const std::vector<IRInst>& instructions) const;
    bool rematerialize_vreg(int v, int reg);
    regalloc_stats_t regalloc_stats_;
    void regalloc_stats_reset() { regalloc_stats_ = {}; }
    const regalloc_stats_t& regalloc_stats_get() const { return regalloc_stats_; }
    struct AllocationEvent {
        uint64_t pc;
        size_t begin, end;
        unsigned op;
        regalloc_stats_t scalar;
        uint64_t vector_spills, vector_reloads, vector_evictions;
        bool boundary, grouped;
    };
    template<class Emit> auto profile_ir(const IRInst& inst, bool grouped, Emit emit);
    unsigned compile_fp_group(const IRInst& inst);
    std::vector<AllocationEvent> allocation_events_;
    bool allocation_profile_active_ = false;
    void write_allocation_profile(size_t begin, size_t hot_end, size_t cold_begin);
    // BIFROST_PROF: registers where the parts of the block just emitted are, for the sample report (SampleProfile.cpp).
    // The body starts at the first IR instruction; everything before it is the entry that loads the register layout.
    bool profile_sections_active_ = false;
    // The guest registers a block reads before writing and the ones it writes, bit n = xn (31 = sp), recorded only when the loop report
    // will print (BIFROST_PROF with BIFROST_PC_HIST). Written under the compile lock, read under it by dump_carry_candidates.
    struct CarryBlockInfo { uint32_t reads = 0, writes = 0; };
    std::unordered_map<uint64_t, CarryBlockInfo> carry_info_;
    void note_carry_block(uint64_t pc, const IRBlock& block);
    size_t profile_body_begin_ = SIZE_MAX;
    struct ProfileRange { size_t begin, end; uint8_t op; bool spill; };
    std::vector<ProfileRange> profile_ranges_;  // the IR operations of the block being emitted
    static uint8_t profile_op_kind(IROp op);
    void note_profile_sections(size_t begin, size_t hot_end, size_t cold_begin);
    // Compile-time borrowing only. A held input keeps its mapping. Scratch
    // has no owner until an emitter explicitly binds a result to it.
    class GprScope {
        FrostJIT& jit;
        const uint16_t saved;
    public:
        explicit GprScope(FrostJIT& j) : jit(j), saved(j.reserved_gprs_) {}
        GprScope(const GprScope&) = delete;
        ~GprScope() { jit.reserved_gprs_ = saved; }
        void hold(int reg) { jit.reserved_gprs_ |= 1u << reg; }
        int scratch(int result = -1) {
            // Preserve the guard's existing register-passing preferences.
            const int reg = jit.alloc_reg(-1, result);
            hold(reg);
            return reg;
        }
    };
    // ── FP register index validation ───────────────────────────────
    // FP ops (FP_BINOP, FP_UNOP, FP_F2I, FP_I2F, FP_CMP, FP_MOVI, FMADD,
    // SIMD_*) use inst.dest/src1/src2 as FP register indices (0-31).
    // A decoder or IR-translator bug could produce indices > 31, causing
    // out-of-bounds writes to the CPU struct. This check catches it.
    // Active in debug builds or with BIFROST_REGALLOC_CHECK=1.
    void check_fp_reg_index(int idx, const char* context) const;
    // Pass a result only for an actual definition. Scratch and reload
    // allocations have no right to redirect an existing value.
    int  alloc_reg(int preferred = -1, int result = -1);
    // Allocate a host reg, but never return `excl1` or `excl2`.
    // Used by the ALU codegen to ensure dest doesn't collide with src1/src2's
    // host regs. Scans for a free reg (skipping the excluded ones); if all are
    // occupied, evicts a non-excluded reg.
    int  alloc_reg_excluding(int excl1, int excl2, int result = -1);
    void evict_vreg(int v);
    void drop_vreg(int v);  // safe drop — evicts if dirty (use instead of raw clear)
    // Evict the occupant of `host_reg` if it's dirty, then clear the mapping.
    // Use this BEFORE clobbering `host_reg` with a computation that doesn't
    // care about the old value (e.g. emit_mov_imm64(RAX, ...) in FP_MOVI).
    // Without this, a dirty vreg cached in `host_reg` is silently lost.
    void clobber_host_reg(int host_reg);
    void flush_all_vregs();
    // Write back all dirty vregs WITHOUT clearing mappings/dirty state.
    // For the taken-path epilogue: the fall-through (main) epilogue is
    // emitted LATER in codegen and must see the same dirty state to emit
    // its own writeback. A plain flush_all_vregs() here consumes the
    // codegen-time state (evict clears home/dirty bits), so the
    // fall-through epilogue finds nothing dirty and silently drops the
    // stores — stale regs on fall-through exit (zlib inflate's umov-fed
    // x22/x19 read pre-branch values and died in a null call). Same
    // hazard class as vec_cache_writeback_all(false) above it.
    void flush_all_vregs_keep();
    // Block-exit epilogues: write back architectural registers only (see
    // RegisterAllocator.cpp); scratch stack slots are never read afterwards.
    void flush_all_vregs_exit();
    void flush_arch_vregs_keep();
    void store_dirty_unpinned_arch_regs();  // self-loop back-edge writeback
    bool selfloop_pins_in_place() const;    // false: the body cannot be re-entered from here
    void flush_all_vregs_but_pins();        // before a two-path conditional branch
    void invalidate_all_vregs();
    static uint16_t scalar_fp_scratch(const IRInst& inst) {
        // Rounding away from zero uses the same pair as FP-to-integer.
        if (inst.op == IROp::FRINT && (inst.fp_frint_params().mode & 7) != 6) return 0;
        return (1u << RAX) | (1u << RCX);
    }
    static constexpr uint16_t integer_scratch(IROp op) {
        switch (op) {
            case IROp::ADCS: case IROp::SBCS: return (1u << RAX) | (1u << RCX);
            case IROp::SMULH: case IROp::UMULH: return (1u << RAX) | (1u << RDX);
            case IROp::SDIV: case IROp::UDIV: return (1u << RAX) | (1u << RCX) | (1u << RDX);
            default: return 0;
        }
    }
    int prefer_result_home(int v, int candidate, int excl1 = -1, int excl2 = -1) {
        if (next_clobber_ == gpr_clobbers_.size()) return candidate;
        return avoid_gpr_clobbers(v, candidate, excl1, excl2);
    }
    int avoid_gpr_clobbers(int v, int candidate, int excl1, int excl2);
    // Move eligible dirty temporaries before a SIMD immediate borrows GPRs.
    void relocate_simd_temps(uint16_t clobbers);
    // ── Targeted flush/invalidate ───────────────────
    // Walk only the host regs whose bits are set in `mask`, spilling any
    // dirty vreg cached there. O(popcount(mask)) instead of O(max_vreg_).
    // Used by FP JIT codegen — FP ops only clobber XMM0/XMM1 plus a small
    // fixed set of GPRs (RAX/RCX/RDX), so flushing just those is enough.
    void flush_dirty_host_regs(uint16_t mask);
    // Store dirty scratch without dropping its mapping. Clean scratch
    // already has a backing slot or can be rematerialized.
    void flush_scratch_host_regs(uint16_t mask);
    // Drop cache mappings for host regs in `mask` (no spill — caller must
    // have already flushed if any were dirty). Companion to above.
    void invalidate_host_regs(uint16_t mask);
    // Convenience: flush + invalidate in one call (the common pattern).
    // Evict dirty values before dropping the remaining clean mappings.
    inline void flush_invalidate_host_regs(uint16_t mask) {
        flush_dirty_host_regs(mask);
        flush_scratch_host_regs(mask);
        invalidate_host_regs(mask);
    }
    // Debug-only: verify the dirty_host_regs_ invariant. Returns true if OK.
    bool verify_dirty_host_regs_() const;
    int  ensure_vreg(int v, int preferred = -1);
    // Variant-2-safe ensure for TWO operands: re-reads both homes after
    // the last evicting call so the caller can never observe a stale
    // register number (see RegisterAllocator.cpp for the full contract).
    void ensure_two_vregs(uint16_t v1, uint16_t v2, int* r1, int* r2);
    void set_vreg_reg(int v, int r);
    void kill_vreg(int v);
    int32_t vreg_stack_slot(int v);
    int  alloc_reg_for(int v, int preferred = -1);  // alloc + evict old occupant BEFORE computation
    // ── Codegen helpers (reduce boilerplate in compile_ir_inst) ──────
    // Load vreg `v` into host reg `dst`, handling both arch vregs (0-31,
    // loaded from cpu.regs[]) and scratch vregs (33+, loaded from stack).
    // Does NOT participate in the cache — use ensure_vreg for that.
    void load_vreg_to_reg(int dst, int v);
    // Store host reg `src` to arch reg `v` (0-31 = cpu.regs[], 31 = sp).
    void store_reg_to_vreg(int v, int src);
    // Force a vreg into a specific host register (MOVE semantics).
    // Evicts the current occupant of `host_reg` if any, then either
    // moves `v` from its current home (clearing the old mapping) or
    // loads it from memory. After this call:
    //   vreg_home_[v] == host_reg, reg_vreg_[host_reg] == v.
    // Use this when the caller needs `v` in a specific reg AND doesn't
    // need `v` to remain in its old location.
    void force_vreg_to_reg(int v, int host_reg);
    // Force two vregs into two specific host registers in one call.
    // After this call:
    //   vreg_home_[src1] == host_reg1, reg_vreg_[host_reg1] == src1.
    //   vreg_home_[src2] == host_reg2, reg_vreg_[host_reg2] == src2.
    // Exception: when src1 == src2 the vreg stays homed in host_reg1 and
    // host_reg2 holds an unmapped copy (a vreg has exactly one home).
    // Use this for binary ops like SHL/ADDS that need src1 in one
    // fixed reg and src2 in another (e.g. RAX and RCX).
    void force_two_vregs_to(int src1, int host_reg1,
                            int src2, int host_reg2);
    // ── FMOV helper ───────────────────────────────────────────────────
    // Moves a 64-bit value between a GPR vreg and an FP register slot
    // (cpu.v[].lo or cpu.v[].hi) via RAX (G→F) or a fresh reg (F→G).
    //
    //   dir = 0: GPR → FP,  fp_field = 0 (v_lo) or 1 (v_hi)
    //            Stores src1 vreg into the FP slot. If fp_field == 0
    //            (FMOV_G2F), also zeros v[dest].hi — ARM semantics.
    //            Uses RCX as scratch for the zero store so src1 stays
    //            cached in RAX for later readers.
    //   dir = 1: FP → GPR, fp_field = 0 (v_lo) or 1 (v_hi)
    //            Loads the FP slot into a fresh vreg for dest.
    //
    // `idx` is the FP register index (0-31) — comes from inst.dest for
    // G→F or inst.src1 for F→G.
    void emit_fmov_helper(int dir, int fp_field, uint16_t idx,
                          uint16_t src1, uint16_t dest);
    // ── Typed emit_call_abs overload ──────────────────────────────────
    // The void* overload (declared above) is the low-level primitive.
    // This function-pointer overload lets call sites write:
    //     emit_call_abs(&jit_interp_step);
    //     emit_call_abs(jit_load_mem_slow);
    // instead of:
    //     emit_call_abs((void*)&jit_interp_step);
    //     emit_call_abs((void*)&jit_load_mem_slow);
    // C++ overload resolution picks this template when the argument is
    // a function pointer; the void* overload is picked for void*.
    template <typename R, typename... Args>
    void emit_call_abs(R (*fn)(Args...)) {
        emit_call_abs(reinterpret_cast<void*>(fn));
    }
    // IR compiler helpers.
    struct BranchPatch { size_t patch_off; int target_kind; };
    // BRCOND_SKIP (leaf inlining) forward-jump fixup. When the compile loop
    // reaches IR op index `target_op`, it patches the rel32 jcc at
    // `jcc_offset` to skip the region emitted between the jcc and that op.
    struct SkipFixup { size_t jcc_offset; int target_op; };
    void emit_call_interp(uint64_t arm_pc, bool ends_block);
    void emit_call_vdso_clock(uint64_t arm_pc);
    // The top of a block that starts a guest memcpy/memmove/memset (after a size check) or inflate: jit_native_libc, then a dynamic
    // exit when it handled the call. Emitted at the chain entry, where nothing is cached (CallHelpers.cpp).
    void emit_native_libc_entry(uint64_t start_pc, uint32_t kind);
    // The same place in a block that starts Bionic's pthread_mutex_lock or _unlock: the call on a free mutex (CodeGen/Native/NativeMutex.cpp).
    void emit_native_mutex_entry(uint64_t start_pc, bool unlock);
    // And in one that starts Bionic's sincosf: the call for an ordinary angle (CodeGen/Native/NativeSinCos.cpp).
    void emit_native_sincosf_entry(uint64_t start_pc);
    // The ends of those two entries. Returning as the routine's RET would, and what a fault inside the entry leads to: it drops the fault that
    // the handler left for a recovery stub to raise, and goes on into the guest's code, which raises its own. Its offset; point a fault site at it.
    void emit_native_return();
    size_t emit_forget_native_fault();
    void redirect_fault_site(size_t site, size_t code_offset);
    void emit_call_native_svc(uint64_t arm_pc);
    // compile_ir_inst — the main IR-op→x86 switch.
    // The dispatch is in Compiler/FrostJIT.cpp; FP/SIMD cases are delegated
    // to compile_ir_inst_fp_() (CodeGen/FloatSIMD/Dispatch.cpp) and
    // memory/ALU/branch cases to compile_ir_{mem,alu,branch}()
    // (CodeGen/Integer/); the residual integer switch stays in FrostJIT.cpp.
    //
    // Returns true if the block should end after this op (branch/call),
    // false otherwise.
    bool compile_ir_inst(const IRInst& inst);
    bool compile_ir_inst_body(const IRInst& inst);
    void emit_memory_guard(const IRInst& inst);
    // ST2-ST4, whole registers or one lane, store with fault sites of their own. The guard's other way, reading both ends of the span first, is slow where the
    // destination is write-combined memory, as a game's vertex and index buffers are: the CPU does not cache such a read.
    bool struct_stores_have_sites(const IRInst& inst) const;
    void note_struct_store_site();  // at the store about to be emitted
    void defer_struct_store_exit(const IRInst& inst);
    // Native LDXR/STXR/STLR (CodeGen/Integer/Atomics.cpp); false = use the helper.
    bool compile_llsc_native(const IRInst& inst);
    // FP/SIMD IR-op codegen. Called from compile_ir_inst() for the
    // FP_* and SIMD_* opcodes. Sets fp_handled_ to true if the op was
    // an FP/SIMD op (regardless of whether it ends the block), and
    // returns the "ends_block" bool. If fp_handled_ is false after
    // the call, the caller falls through to the integer switch.
    // Defined in Dispatch.cpp.
    void emit_fp_round_away(bool is_double); // XMM0 in/out; scratch XMM1/2, RAX/RCX
    void emit_f2i_saturated(const FpF2IParams& fp);  // XMM0 to RAX; scratch XMM1, RCX
    // Both GPRs are scratch. The input arrives in value, the result leaves in XMM0.
    void emit_u64_to_fp_xmm0(bool is_double, int value, int low);
    void emit_flag_op(SystemOp op);  // CFINV/AXFLAG/XAFLAG on cpu.nzcv_host; scratch RAX/RCX and the host flags
    void emit_fp_minmax_flush(bool is_double); // XMM0 in/out; scratch XMM2; clobbers the host flags
    bool compile_ir_inst_fp_(const IRInst& inst);
    bool fp_handled_ = false;  // reset before each compile_ir_inst_fp_ call
    // ── FP-arithmetic / SIMD sub-dispatchers (split out of
    //    compile_ir_inst_fp_() for readability). Each returns:
    //      true  → op handled here (caller returns false; FP ops never
    //              end a block)
    //      false → op not handled here (caller falls through to the
    //              next dispatcher or the residual switch in
    //              compile_ir_inst_fp_())
    //
    // Defined in:
    //   FloatArithmetic.cpp — FMOV_*, FP_BINOP, FP_UNOP, FP_CMP,
    //                             FP_MOVI, FP_F2I, FP_I2F, FP_F2I_FIXED,
    //                             FP_I2F_FIXED, FCVT_S2D, FCVT_D2S
    //   SIMD.cpp    — SIMD_LOGICAL, SIMD_ARITH, SIMD_CMP,
    //                             SIMD_DUP, SIMD_LDST, SIMD_SHL,
    //                             SIMD_USHR, SIMD_SSHR
    bool compile_ir_fparith(const IRInst& inst);
    bool compile_ir_simd(const IRInst& inst);
    // SIMD op families (CodeGen/FloatSIMD/SIMD/*.cpp); each returns false for ops it does not own.
    bool compile_simd_arithmetic_(const IRInst& inst);
    unsigned compile_fma_loop();
    unsigned compile_packed_fp_group();
    bool compile_simd_floating_point_(const IRInst& inst);
    bool compile_simd_moves_(const IRInst& inst);
    bool compile_simd_memory_(const IRInst& inst);
    bool compile_simd_structure_(const IRInst& inst);  // SIMD_STRUCT_MEM: LD2-LD4 / ST2-ST4
    bool compile_simd_lane_(const IRInst& inst);       // SIMD_STRUCT_LANE: single-lane LD1/ST1
    bool compile_simd_shifts_(const IRInst& inst);
    bool compile_simd_elements_(const IRInst& inst);
    // ZIP/UZP/TRN between pinned XMMs (vector cache); xd may alias xa or xb.
    void emit_permute_cached(uint8_t opc6, int esize, bool q, int xd, int xa, int xb,
                             const uint8_t maskA[16], const uint8_t maskB[16]);
    void emit_simd_pairs(const IRInst& inst, LaneOp op, int esize, bool q);  // ADDP, SMAXP, UMINP, ...
    bool compile_simd_widening_(const IRInst& inst);
    // Inline SSE/AVX2 bodies for SIMD_NATIVE_EXTRA kinds (CodeGen/Native/
    // NativeSIMDInline.cpp). The predicate is exact: the emitter succeeds
    // for every word it accepts.
    bool native_simd_inlinable(uint32_t w) const;
    bool native_simd_cache_compatible(uint32_t w) const;
    // SIMD_XTN forms the emitter encodes inline (the others call the interpreter, which the cache treats as a boundary).
    bool simd_xtn_inline(unsigned subop, unsigned esize) const;
    bool simd_shrn_sat_inline(const SimdShrnSatParams& p) const;
    bool simd_mul_elem_inline(const SimdMulElemParams& p) const;
    bool aes_inline(unsigned subop) const;
    bool emit_native_simd_inline(const IRInst& inst);
    bool emit_half_inline(const IRInst& inst);  // kinds HalfSimd and HalfScalar (CodeGen/Native/HalfSIMDInline.cpp)
    // SSE/VEX encoding helpers shared by the SIMD families (SIMD/Encoders.cpp).
    void load_fp_vector(int xmm, int v, bool q);
    void store_fp_vector(int v, bool q);
    void emit_xmm_rex(int dst, int src);
    void modrm3(int dst, int src);
    void sse2_op(int op, int dst, int src);
    void sse2_38(int op, int dst, int src);
    void sse_fp(int op, int dst, int src);
    void sse2_f3(int op, int dst, int src);
    void sse_f2(int op, int dst, int src);
    void sse2_imm(int op, int dst, int digit, uint8_t cnt);
    void movdqa(int dst, int src);
    void load_lo(int xmm, int off);
    void load_hi(int xmm, int off);
    void load_v16(int xmm, int vreg);   // movups xmm, [Vn] (all 16 bytes)
    void store_v16(int xmm, int vreg);  // movups [Vn], xmm
    void store_lo(int xmm, int off);
    void store_hi(int xmm, int off);
    void load_vec(int xmm, int vreg);
    void store_vec(int xmm, int vreg, bool q);
    void emit_mask(int xmm, uint64_t c);
    void emit_mask16(int xmm, const uint8_t m[16]);
    // One integer vector instruction on the registers the vector cache holds, or on scratch when nothing is cached: VEX where the
    // host has AVX, else a copy and the two-operand form.
    void vec_op(LaneOp op, int dst, int a, int b);
    void vec_shift(uint8_t group, int digit, int dst, int src, int count);  // LaneOps.hpp names both numbers
    void vec_shuffle(int dst, int src, uint8_t order);                      // pshufd
    int vec_source(int scratch, int vreg);        // the XMM with Vn: its own, or `scratch` after loading it
    int vec_target(int scratch, int vreg) const;  // where an instruction may leave Vd before vec_commit
    void vec_commit(int xmm, int vreg, bool q);   // the result is in `xmm`; Q=0 clears the upper half
    void vec_commit_narrow(int xmm, int vreg, bool q);  // eight result bytes: Q=0 as above, Q=1 into Vd's upper half
    void emit_simd_qc_unless_equal(int xa, int xb, bool q);
    void emit_simd_qc_if_nonzero(int xmm, bool ymm = false);
    // ── ALU / memory / branch codegen ────────
    // Three sub-dispatchers split out of compile_ir_inst() for
    // readability. Each is a member function so it has full access to
    // the JIT's emit_*, alloc_*, flush_*, etc. helpers.
    //
    // Return value (int, NOT bool):
    //   -1  → op not handled by this dispatcher (caller falls through
    //          to the next dispatcher or the residual switch)
    //    0  → op handled, does NOT end the block
    //         (caller returns false from compile_ir_inst)
    //    1  → op handled AND ends the block
    //         (caller returns true from compile_ir_inst)
    //
    // Defined in:
    //   Arithmetic.cpp    — ADD/SUB/MUL/AND/OR/XOR/SHL/SHR/SAR/ROR/
    //                            NOT/NEG/SEXT/ZEXT/CLZ/REV64/CSEL/SBFM/
    //                            UBFM/CCMP/UDIV/SDIV/CRC32/
    //                            MOV/IMM/GUEST_PC_IMM
    //   Memory.cpp    — LOAD_MEM/STORE_MEM/LOAD_REG/STORE_REG
    //   Branch.cpp — BRCOND_ZERO/BRCOND_BIT/BRCOND/
    //                            BRCOND_FALLTHRU/CALL_INTERP/SVC
    const IRInst* fold_ands_imm(size_t imm_op) const;
    int compile_ir_alu(const IRInst& inst);
    int compile_ir_mem(const IRInst& inst);
    int compile_ir_branch(const IRInst& inst);
    // Per-block state (reset_block_state).
    std::vector<size_t> call_interp_branch_patches_;
    std::vector<BranchPatch> branch_target_patches_;
    // Pending BRCOND_SKIP forward-jump fixups (patched by
    // compile_block_ops when the op AFTER the skip region is reached).
    std::vector<SkipFixup> skip_fixups_;
    bool rax_holds_next_pc_ = false;
    bool flags_in_host_ = false;
    bool flags_from_sub_ = false;
    // A scalar FP_CMP followed directly by a BRCOND leaves its raw ucomis flags in the host (no SUB-convention
    // build-up). fp_raw_flags_op_ is the IR index of that BRCOND; the flags are raw only while the op being
    // compiled has that index (fp_raw_flags_live()), so a stale value can never match a later op.
    // fp_raw_swapped_: the compare was emitted as ucomis b, a. fp_raw_flags_cc() maps the condition to its jcc.
    static constexpr size_t kNoFpRawFlags = SIZE_MAX;
    size_t fp_raw_flags_op_ = kNoFpRawFlags;
    bool fp_raw_swapped_ = false;
    bool fp_raw_flags_live() const { return flags_in_host_ && fp_raw_flags_op_ == cur_op_index_; }
    // Maps an ARM condition to the x86 jcc on raw ucomis flags (EQ/NE: the ZF jump, which BRCOND precedes with a jp); false for AL/NV.
    static bool fp_raw_flags_cc(uint8_t arm_cond, bool& swapped, uint8_t& cc);
    // A window from a scalar FP_CMP to its last select, in which the raw ucomis flags stay in the host (CompareSelect.cpp).
    // fp_select_end_ is the op index of that select, 0 when no window is open.
    size_t fp_select_end_ = 0, fp_select_compare_ = 0;
    bool fp_select_flags_ = false;  // ucomis is emitted: a CSEL reads its flags, or NZCV is stored from them
    bool fp_select_live_ = false;   // something behind the window can see NZCV
    bool fp_select_open() const { return fp_select_end_ != 0 && cur_op_index_ > fp_select_compare_ && cur_op_index_ <= fp_select_end_; }
    bool plan_fp_select(const IRInst& compare);
    void open_fp_select(const IRInst& compare);
    bool emit_fp_select(const IRInst& select);  // false: not in a window
    void close_fp_select();
    bool nzcv_dead_after(const std::vector<IRInst>& insts, size_t at);
    void emit_fp_raw_flags_store(bool swapped);
    // Builds SUB-convention host flags (SF=N, ZF=Z, CF=!C, OF=V) from raw ucomis flags; clobbers RAX, RCX, RDX.
    void emit_fp_raw_flags_to_sub(bool swapped);
    // A BRCOND exit's NZCV store from raw ucomis flags (the counterpart of materialize_flags_to_pstate).
    void materialize_fp_raw_flags_to_pstate(bool dead);
    // True if the block reads guest NZCV before a flag-setting op runs
    // (scan_loop_carried_flags). A self-loop block with
    // this false can skip the taken-path pstate materialization on its
    // loop-back edge: no op in the body reads loop-carried flags, so the
    // stale pstate is never consumed before the next flag-setter
    // re-establishes host flags. (Branch.cpp BRCOND case.)
    bool flags_loop_carried_ = false;
    // The flags a pass leaves for faults in the next one, if they can stay out of memory (plan_loop_nzcv), and the loop's first setter.
    NzcvRecompute loop_nzcv_;
    size_t loop_nzcv_head_ = 0;
    void plan_loop_nzcv(const BlockBuild& b);
    // The flags at the loop's end, where its branch can compare again (emit_late_flags) instead of reading what was saved.
    NzcvRecompute late_nzcv_;
    size_t late_from_ = 0;  // the loop's last setter
    int loop_moving_pin(const std::vector<IRInst>& insts, size_t last_head_access) const;
    int countdown_pin_ = -1;
    int32_t countdown_slot_ = 0;
    void schedule_countdown(std::vector<IRInst>& ops);
    void emit_countdown_flags(bool guard);
    // ── Liveness-based register freeing ─────────────────────────────
    // Index of the IR op currently being compiled (set in
    // compile_block_ops). Lets codegen query the last-use table to
    // decide whether a source vreg is dead AFTER this op (no later reader),
    // which permits skipping the flush→reload sandwich for scratch vregs
    // already cached in the target host reg.
    size_t cur_op_index_ = 0;
    // The IR block being compiled (null elsewhere, and in quick start), for emitters that look at the next op.
    const std::vector<IRInst>* cur_insts_ = nullptr;
    std::vector<IRInst> ir_insts_scratch_;
    void reset_vreg_uses();
    // Lean pre-scans (plan_block_ops runs them) and the helpers around their tables; the tables and what each entry means are in
    // LeanPrescan.hpp.
    void share_tagged_base(std::vector<IRInst>& ops);
    void scan_liveness(const std::vector<IRInst>& insts, bool has_brcond_skip);
    void note_mirror_uses(const std::vector<IRInst>& insts);
    void scan_deferred_loads(const std::vector<IRInst>& insts);
    bool scan_loop_carried_flags(const std::vector<IRInst>& insts);
    // Fills GPR conflicts, zext32_fused_ and sext_load_ after the last-use scan.
    void scan_result_constraints(const std::vector<IRInst>& insts);
    bool sext_load_requested(const IRInst& inst) const {
        return inst.op == IROp::LOAD_MEM && cur_op_index_ < sext_load_.size() && sext_load_[cur_op_index_];
    }
    void scan_covered_guards(const std::vector<IRInst>& insts);
    void materialize_lazy_load();
    void scan_pin_inplace(const std::vector<IRInst>& insts);
    void scan_pin_dests(const std::vector<IRInst>& insts);
    void finish_pin_dest(int a);
    // The pin to compute a pin_dest_ op's result in, or -1 (not such an op, or the pin is an operand that must survive).
    int pin_for_dest(int dest, int excl1 = -1, int excl2 = -1) const {
        if (dest > 30 || !pin_dest_active_) return -1;
        const int pin = arch_pin_[dest];
        return pin == excl1 || pin == excl2 ? -1 : pin;
    }
    void scan_pin_reads(const std::vector<IRInst>& insts, bool allow_handoff);
    static bool pin_readable(const IRInst& inst, uint16_t v);
    void materialize_scaled();
    // A CSEL operand's constant value: XZR, or a block constant above.
    bool csel_const(uint16_t v, uint64_t& out) const {
        if (v == 32) { out = 0; return true; }
        const auto it = jit_consts_.find(v);
        if (it == jit_consts_.end()) return false;
        out = it->second;
        return true;
    }
    // Returns true if scratch vreg `v` has its LAST use at the current op
    // (including in-place sources; only release excludes the destination).
    // Used by the flush-skip fast paths in UBFM/SBFM/
    // LOAD_MEM/STORE_MEM: a dead scratch vreg already in the destination
    // host reg needs neither a spill (no later reader) nor a reload.
    bool vreg_last_use_this_op(int v) const;
    // Index of the first IR op that reads vreg `v` strictly after op `cur`
    // (the current compile position, cur_op_index_), or -1 if `v` has no
    // remaining read (dead). Used by Belady's-optimal eviction in
    // alloc_reg/alloc_reg_excluding: the candidate with the furthest next
    // use (or none at all) is evicted first. Exact for straight-line basic
    // blocks — vreg_uses_ is built by the same block use-scan as
    // vreg_last_use_op_, so the "future" is fully known at codegen time.
    int next_use_after(int v, size_t cur);
    // Optimized variant of load_vreg_to_reg for ops that clobber a set of
    // host regs. Avoids the flush→reload sandwich (`mov dst,slot; mov
    // slot,dst`) when the previous op left `v` cached in `dst`:
    //   Tier 1: v cached in dst — flush+invalidate still happen (the value
    //     is preserved in memory for later readers), but the reload is
    //     skipped because the flush never modifies the register.
    //   Tier 2: additionally when v is a DEAD scratch vreg (v > 32, last
    //     use is the current op), the flush of dst is skipped entirely and
    //     v stays mapped dirty in dst for the op to consume; the caller's
    //     trailing set_vreg_reg(dest, dst) or kill_vreg drops the mapping.
    // `dest_vreg` is the current op's dest (pass -1 if the op has none);
    // a vreg equal to dest must NOT take Tier 2 (it is redefined live).
    // Returns the subset of `clobber_mask` whose regs were kept live by
    // Tier 2 (bit set); pass `clobber_mask & ~kept` to a second call for
    // two-operand ops (STORE_MEM) so the first kept reg isn't flushed.
    uint16_t load_vreg_to_reg_fast(int dst, int v, int dest_vreg,
                                   uint16_t clobber_mask);
    // Predicate form of the fast path: true if scratch vreg `v` is
    // already cached in host reg `reg`, its last use is the current op, and
    // it is not the op's dest. Used by two-operand ops (STORE_MEM) that must
    // decide BOTH operands' fast paths before flushing anything.
    bool vreg_fast_keep_candidate(int v, int reg, int dest_vreg) const;
    // Block-chaining state (reset_block_state).
    // chain_target_pc_ > 0 means the block's statically-known next PC
    // (suitable for chaining). unchainable_end_ = true means the block
    // ended with an op whose next PC is runtime-dependent (BR/BRCOND/SVC),
    // so it cannot be chained even at fall-through.
    uint64_t chain_target_pc_ = 0;
    bool unchainable_end_ = false;
    // Block ends in a register branch (BR/BLR/RET) with RAX = target: the
    // chain-skip epilogue emits the IBL probe before its cold exit.
    bool indirect_exit_ = false;
    // Self-loop chaining state (reset_block_state).
    // When a BRCOND's taken target == block start PC, a read of the poll page (or an epoch poll) and a
    // `jmp rel32` (or `je rel32`) slot are emitted on the taken path (ST). make_block_entry patches it to jump directly
    // to the block body start (block_body_start_off_), creating a tight loop
    // that skips the epilogue/dispatcher/prologue.
    bool    has_selfloop_slot_ = false;
    // The callback-sentinel compare of a published MT self-loop runs once on entry, not on every iteration
    // (emit_selfloop_stop_entry_check); the back edge then emits no compare of its own.
    bool    selfloop_stop_hoisted_ = false;
    bool    loop_takes_time_ = false;  // ticks found this short loop running: its body starts on a cache line of its own
    int     loop_copied_ = 0;  // instructions of the short loop body the block holds twice (BlockFormer::copy_loop_body; it checks for a stop only after the second), or 0
    size_t  selfloop_patch_off_ = 0;     // ST: offset of the back edge's 6-byte `jmp` or `je rel32` slot
    size_t  selfloop_target_off_ = 0;    // where the patched slot jumps: the body, or the reconcile stub
    bool    selfloop_reconcile_after_ = false;  // an ST back-edge still owes its reconcile stub
    size_t  block_body_start_off_ = 0;   // offset of block body (after prologue)
    // Chain-skip entry (BIFROST_CHAIN_SKIP=1): offset right after the
    // window/vec-cache prologue setup but PAST the push/frame/reg-setup,
    // i.e. the earliest point a chain successor may jump to. Chain slots
    // patch to here (recorded in BlockEntry.chain_entry); the successor
    // reuses the chain root's unified 32 KB frame. For blocks with no vec
    // cache this equals block_body_start_off_.
    size_t  chain_entry_off_ = 0;        // offset of chain-skip entry point
    // Deferred PC store (defer_pc_store): a static chain-skip exit stores
    // cpu.pc after its slot and an indirect one after its lookup, so a patched
    // edge or a hit skips it and cpu.pc is stale
    // inside the successor. A block with a call that needs the entry PC
    // (unlike a recorded fault exit that writes its own instruction PC)
    // publishes chain_entry_pc_off_ instead, which stores its own start pc
    // first; the others publish chain_entry_off_. The store is inline before
    // chain_entry_off_ when the block's ops predict a call, else in a stub
    // after the block that jumps to chain_entry_off_ (SIZE_MAX: not emitted).
    size_t  chain_entry_pc_off_ = 0;
    bool    block_calls_out_ = false;    // set by every call emitter
    bool    defer_pc_store() const { return chain_skip_enabled(); }
    // Fall-through pc a conditional branch left for the shared epilogue to
    // load (0: RAX already holds the next pc). The epilogue loads it after its
    // slot too, unless the slot reads RAX (an MT backward edge).
    uint64_t late_fall_pc_ = 0;
    // Taken-path chain state (reset_block_state).
    // Conditional branches (BRCOND/CBZ/CBNZ/TBZ/TBNZ) emit a SECOND 5-byte
    // chain slot at the end of their taken-path epilogue (ret + 4 NOPs).
    // The dispatcher only chains the fall-through edge; the taken edge
    // (typically the loop-back of a hot conditional loop) returned to the
    // dispatcher on every iteration. Chaining it skips the C++ round-trip
    // for the loop-back edge. Skipped when the taken target == block start
    // (self-loop chaining already handles that case better — it skips the
    // epilogue entirely).
    bool    has_taken_chain_slot_ = false;
    size_t  taken_chain_patch_off_ = 0;  // offset of the 5-byte taken-path slot
    uint64_t taken_chain_target_pc_ = 0; // taken-path target (inst.imm)
    // Inlined BL-leaf callee ranges built per-block, moved into the
    // BlockEntry by make_block_entry. Cleared by reset_block_state.
    std::vector<std::pair<uint64_t, int>> inlined_ranges_;
    uint64_t current_start_pc_ = 0;      // start PC of the block being translated
    // ── XMM register cache (CodeGen/FloatSIMD/VectorCache.cpp; state in VectorCache.hpp) ──
    // Shared vector operand/effect scan admits synchronization boundaries
    // and pressure for Lean blocks.
    // Both paths retain the existing FMA3/AVX host feature requirement.
    bool vec_cache_may_enable(const IRBlock& block);
    bool vec_inst_operands(const IRInst& inst, uint32_t& reads, uint32_t& writes) const;
    // Defined only in the checked runner. The result register is separate
    // from scratch, since allocation may place it in any free GPR.
    enum class BodyFlow { Straight, U64Conversion };
    void check_body(uint64_t pc, size_t begin, const InstructionEffects& effects, int result = -1,
                    BodyFlow flow = BodyFlow::Straight);
    static InstructionEffects conversion_effects(const IRInst& inst, FpFixedParams& fp);
    bool fixed_effects(const IRInst& inst, InstructionEffects& effects, bool emitting) const;
    bool instruction_effects(const IRInst& inst, InstructionEffects& effects) const;
    std::vector<uint32_t> vec_operand_sets_;         // vec_cache_may_enable's
    std::vector<InstructionEffects> effects_by_op_;
    void vec_prepare_operands(uint32_t reads, uint32_t writes);
    void vec_drop_dynamic();
    // BIFROST_PROF: an op with unknown vector effects was emitted in a block that
    // keeps vectors in registers (counted per translation, not per execution).
    static void vec_note_boundary(IROp op);
    void vec_writeback_one(int vreg);
    void vec_writeback_dynamic();
    // Pre-scan `block` for the scalar-FP cache. Runs only when the vec
    // cache is NOT active for this block (the two are exclusive). Every
    // op must be GPR-only, an FP op with a cache-aware fast path, or a
    // call with a writeback+reload guard. Pins up to 13 most-used FP regs
    // into XMM3-15 (partial pinning — the least-used regs stay in memory).
    bool fp_cache_may_enable(const IRBlock& block);
    void vec_cache_reset();
    void vec_emit_prologue_loads();      // one 16-byte load per pinned register before body start
    // A loop's float accumulators, updated in place (VectorCache.cpp): the test at the entry, its cold half, which leaves for
    // unclean_accumulator, and an update. accumulator_xmm: the register `inst` may update in place, or -1.
    void emit_accumulator_check();
    void emit_accumulator_stub(uint64_t start_pc);
    size_t accumulator_jcc_ = SIZE_MAX;
    int accumulator_xmm(const IRInst& inst) const {
        return defer_guards_ && vec_allocator_active_ && effects_by_op_[cur_op_index_].forward_acc ? vec_xmm(inst.dest) : -1;
    }
    void finish_accumulator(const IRInst& inst, int xmm, bool is_double);
    PcFilter<14> unclean_accumulators_;            // loops that keep a copy per update, on the core
    std::atomic<uint64_t> accumulator_loops{0};    // loops compiled with the test (-v), on the core
    std::atomic<uint64_t> accumulator_retries{0};  // tests that failed (-v), on the core
    void vec_cache_writeback_all(bool clear_flags = true);  // dirty XMM → cpu.v_lo/v_hi (epilogue)
    // Flush every pinned XMM that is written ANYWHERE in the block (not
    // just the statically-dirty-at-call set). The static set is computed at
    // codegen time and misses loop-carried dirtiness: in a self-loop block,
    // a pinned FP reg written AFTER a BL_CALL in the IR (e.g. an accumulator
    // in `fadd s8,s8,s0` following `bl grad3`) is clean at the pre-call
    // writeback's codegen point but DIRTY at runtime on the next iteration
    // (the self-loop back-edge keeps it cached). Skipping its flush makes
    // the post-call reload read a stale cpu.v_lo entry. vec_written_this_block_
    // (filled by the fp-cache pre-scan) is the exact minimal superset:
    // `dirty-at-call ∪ loop-carried` = `written anywhere in the block`.
    void vec_cache_writeback_all_pinned(bool clear_flags = true);
    void vec_cache_mark_dirty(int vreg);
    void vec_emit_load_lo_hi(int xmm, int vreg);
    void emit_vec_sign_mask(int esize, bool clear_sign);
    void emit_vec_zero_upper(int xmm);
    SimdFpGuard emit_simd_fp_nan_guard(const IRInst& inst, int esize, bool q, bool mask_ready = false, const PackedNanFix& fix = {});
    size_t emit_packed_nan_fix(const PackedNanFix& fix);
    void emit_packed_nan_fix_body(bool dbl);
    void emit_fma_nan_fix_body(bool dbl);
    void finish_simd_fp_guard(SimdFpGuard guard);
    // Scalar FP exceptional results: JCC sites (emit_fp_nan_check or other
    // tests, taken before the commit) reach an interpreter step that
    // emit_fp_cold_tail places after the commit.
    size_t emit_fp_nan_check(bool is_double);
    void emit_fp_cold_tail(const IRInst& inst, std::initializer_list<size_t> cold_sites);
    size_t emit_fp_interp_step(const IRInst& inst);  // returns the jump behind the step, for the caller to patch
    void emit_state_record(const IRInst& inst);
    void emit_vector_record(struct StateRecord& record);    // adds where the vectors are to `record` and writes it out
    void reload_pinned_vectors();
    // Runs of float operations that share a NaN test (FloatRuns.cpp).
    static bool fp_run_eligible(const IRInst& inst);
    bool stays_in_fp_run(const IRInst& inst, uint32_t used, uint32_t written) const;
    bool guards_scalar_access(const IRInst& inst) const;
    bool guards_vector_access(const IRInst& inst) const;
    static int scalar_write_bytes(const std::vector<IRInst>& insts, size_t at);
    void plan_fp_runs(const std::vector<IRInst>& insts);
    bool emit_fp_run_op(const IRInst& inst);  // false: not part of a run
    void finish_fp_run(const IRInst& inst, uint32_t untested, bool is_double);
    FpRunPart open_fp_run() const;            // what a fault here has to repeat
    size_t emit_fp_run_replay(const FpRunPart& run);
    bool repeat_packed_run(const FpRunPart& run);
    // FP-cache-aware operand load/store helpers. When the fp cache is
    // active and the FP reg is pinned, they use reg-reg moves (no memory);
    // otherwise they load/store cpu.v[vreg].lo exactly as the non-cached
    // codegen does. `is_double` selects MOVSD/MOVSS width.
    void fp_load_operand(int xmm, int vreg, bool is_double);
    // Element `lane` of FP register `vreg` into scratch `xmm`'s low element
    // (by-element operands); lane 0 is fp_load_operand.
    void fp_load_lane(int xmm, int vreg, int lane, bool is_double);
    void fp_store_operand(int xmm, int vreg, bool is_double);
    // Resolve FP operand `vreg` to the XMM that holds its value: the pinned
    // XMM if cached (no code emitted), else `scratch` after loading
    // v[vreg].lo into it. For ops whose arithmetic can take any XMM
    // (scalar arithmetic, compares, conversions, FMA factors) this avoids
    // the copy fp_load_operand emits for pinned operands.
    int  fp_resolve_operand(int vreg, int scratch, bool is_double);
    // Scalar op `opcode` (0F map, F3 or F2 by width) as XMM `dest` = x OP y, with x and y from fp_resolve_operand or
    // fp_load_lane. Cached operands are read where they are (VEX three-operand).
    void emit_fp_scalar(uint8_t opcode, bool is_double, int dest, int x, int y);
    // UCOMISS/UCOMISD x, y for any pair of XMM registers.
    void emit_fp_ucomis(bool is_double, int x, int y);
    // Zero v[vreg].hi (pxor xmm0, xmm0 + movsd [hi], xmm0). No GPR touched.
    // v_hi is never cached in fp-cache blocks, so this is always a memory
    // store. MUST be called after the lo result is stored.
    void fp_zero_hi(int vreg);
    // movq xmm, gpr / movq gpr, xmm (66 REX.W 0F 6E/7E), handling XMM8-15
    // via REX.R and extended GPRs via REX.B.
    void emit_vmovq_gpr_to_xmm(int xmm, int gpr);
    void emit_vmovq_xmm_to_gpr(int gpr, int xmm);
    // VEX 3-byte emission for the cached SIMD paths (map: 1=0F, 2=0F38,
    // 3=0F3A; vvvv = NDS source reg (0 for reserved); pp: 0=none, 1=66,
    // 2=F3, 3=F2; W selects the instruction's 64-bit form where applicable;
    // l256 the YMM form, after which the emitter owes a VZEROUPPER).
    void emit_vex3(int map, bool w, int vvvv, int pp, int reg_field,
                   int rm_field, bool rm_is_reg, uint8_t opcode, bool l256 = false);
    void emit_vex_fma(int dest, int src1, int src2, bool is_double, bool is_sub);
    void emit_vex_fp_binop(int dest, int src1, int src2,
                           uint8_t op_byte, bool is_double);
    // Materialize pending host flags to pstate if any flag-clobbering
    // instruction is about to execute. Called by ADD/SUB/AND/OR/XOR/
    // SHL/SHR/SAR/ROR/NOT/NEG/IMUL to preserve flag correctness.
    // `dead`: the flags are provably overwritten before any observer, so the
    // register state is updated exactly as for a store but none is emitted.
    // `preserve_gprs`: the caller uses no untracked fixed scratch. Packing
    // NZCV needs only RAX, saved if mapped or holding the next PC.
    void clobber_flags(bool dead = false, bool preserve_gprs = false);
    // True when NZCV is dead on entry to guest `pc` (a statically known exit
    // target): the first instructions at `pc` overwrite all four flags before
    // anything that could read them, fault or branch. Records the words the
    // verdict relies on as a dependency of the block being compiled. Only
    // while translate_block runs; false otherwise.
    bool exit_flags_dead(uint64_t pc);
    // A loop body just past the block cap would split every iteration in two,
    // reloading the vector cache at the seam. Returns the block length that
    // ends with a branch back to start_pc when the first control transfer at
    // or after `pc` is one within `limit` instructions of the start, else 0.
    int selfloop_extent(uint64_t start_pc, uint64_t pc, int count, int limit);
    std::vector<uint32_t> scan_words_;  // what the loop scan running now has read
    // A formation hint, like selfloop_extent: how many instructions the path a Carry translation would take from `from` runs
    // before it ends (a return, call, indirect branch, trap, backward conditional branch or code that can't be read), or -1 if
    // `from` can't be read, the path holds a forward conditional branch, branches back to `from` (a loop head) or to `start`
    // (the block's own start), or doesn't end within `limit`.
    int jump_tail_length(uint64_t from, uint64_t start, int limit);
    // Materialize host flags (NZCV) to cpu.pstate, preserving the current
    // RFLAGS around the materialization (which clobbers RAX/RCX/RDX).
    // Used at block exits (BRCOND fall-through and taken paths) where the
    // next block may read pstate. No-op if flags_in_host_ is false.
    // Does NOT clear flags_in_host_ — the caller manages that.
    void materialize_flags_to_pstate(bool preserve_flags = true, bool dead = false, int known = -1);
    // Translation entry point.
    uint64_t (*translate_block(ExecutionContext& emu, uint64_t start_pc))(CPU*, ExecutionContext*);
private:
    // The stages of translate_block in the order they run (Compiler/BlockCompiler.cpp has the map).
    void reset_block_state();
    class BlockFormer;                       // BlockFormation.cpp
    void form_block(BlockBuild& b);
    bool runs_interpreted(BlockBuild& b) const;
    void publish_interpreted(const BlockBuild& b);
    void classify_block(BlockBuild& b);
    void optimize_block(BlockBuild& b);
    uint32_t prepare_block_frame(const IRBlock& ir_block);  // BlockFrame.cpp
    void plan_carry_profile(BlockBuild& b);
    void emit_block_prologue(BlockBuild& b);  // BlockPrologue.cpp, with the next four
    int choose_copy_pin(const std::vector<IRInst>& insts) const;
    void plan_register_entry(BlockBuild& b);
    void pin_guest_registers(BlockBuild& b);
    void emit_loop_entry(BlockBuild& b);
    void plan_block_ops(BlockBuild& b);      // LeanPrescan.cpp
    void compile_block_ops(const BlockBuild& b);
    void emit_block_epilogue(BlockBuild& b);  // BlockEpilogue.cpp, with the next three
    void emit_block_cold_code(BlockBuild& b);
    void print_regalloc_stats(const BlockBuild& b) const;
    BlockEntry make_block_entry(const BlockBuild& b);
    bool recover_from_overflow(const BlockBuild& b);
    void print_block_code(const BlockBuild& b) const;
    void record_verification_stores(const IRBlock& ir_block, uint64_t start_pc, BlockEntry& entry);
};
} // namespace arm64emu
