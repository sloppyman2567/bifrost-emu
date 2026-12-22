// FrostJIT.hpp — IR → x86-64 JIT for bifrost-emu.
// Private to Source/FrostJIT: the rest of the emulator uses Runtime/EmulatorBridge.hpp. Lean's per-block
// pre-scan tables are in LeanPrescan.hpp.
//
// ── Pipeline (Lean) ─────────────────────────────────────────────────────
//
//   ARM64 block → translate_to_ir() → IRBlock
//                → optimize_ir()     → smaller IRBlock
//                → pre-scans         → per-op plan (LeanPrescan.cpp)
//                → compile_ir_inst() → native x86-64 code in code_buf_
//                  (per op, driven by Compiler/BlockCompiler.cpp)
//
// A hot block that Carry would translate differently is translated again (Carry/HotSide.cpp).
// The compiled block is a function:
//
//     uint64_t block_fn(CPU* cpu /*RDI*/, ExecutionContext* emu /*RSI*/);
//
// Returns the next guest PC (also left in RAX by every exit).
//
// ── Host registers ──────────────────────────────────────────────────────
//   RBX = CPU* + kCpuBias (CPU_REG), set by the prologue; chain entries rely on it.
//   R10 = guest window base (WIN_REG), loaded once per chain. It is
//         caller-saved, so every C call that returns into generated code
//         pushes and pops it.
//   RBP = the block's frame (stack slots of spilled vregs).
//   RAX, RCX, RDX, R8, R9, R11, R12-R15, RSI and RDI are allocatable (ALLOC_REGS; RSI and RDI
//   carry the arguments only until the prologue has stored them);
//   a self-loop pins up to four guest registers in R12-R15, and two more in RSI and RDI when
//   nothing in it can call out (PIN_REGS). Simple loops can also keep three
//   read-only values in R9, R11 and R8 (INVARIANT_PIN_REGS).
//   The ExecutionContext* is read from CPU::jit_emu (emit_load_emu), not kept in a register.
//
// ── Guest state in CPU ──────────────────────────────────────────────────
//   regs[0..30], sp, pc and the NZCV image (nzcv_host) at REGS_OFF, SP_OFF,
//   PC_OFF and NZCV_OFF; FrostJIT.cpp checks them against CPU with static_assert.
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
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/Backend/CpuFeatures.hpp"
#include "FrostJIT/Runtime/CodeInvalidation.hpp"
#include "FrostJIT/Runtime/CodeIndex.hpp"
#include "FrostJIT/Runtime/GrowingTables.hpp"
#include "FrostJIT/Runtime/PcFilter.hpp"
#include "FrostJIT/Runtime/Preemption.hpp"
#include "FrostJIT/Compiler/LeanPrescan.hpp"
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
#include <pthread.h>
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
// BIFROST_FAULT_TRACE memory-guard exit: jit_interp_step with the block's
// start pc recorded for the [fault] line (InterpreterBridge.cpp).
extern "C" void jit_guard_step(ExecutionContext* emu, CPU* cpu, uint64_t block_pc);
// Returns cpu->pc. block_pc is read only under BIFROST_FAULT_TRACE.
extern "C" uint64_t jit_fault_step(ExecutionContext* emu, CPU* cpu, uint64_t block_pc);
// BIFROST_BLOCK_TRACE prologue hook: logs one block entry (InterpreterBridge.cpp).
extern "C" void jit_trace_block_entry(CPU* cpu, uint64_t block_pc, uint64_t fwd);
extern "C" void jit_vdso_clock_svc(ExecutionContext* emu, CPU* cpu, uint64_t svc_pc);
// Host-native memcpy/memmove/memset (NativeLibc.hpp), called from the top of the block that starts a guest routine.
// Returns 1 when it did the whole routine and set cpu->pc to the return address, 0 when the guest routine must run.
extern "C" uint32_t jit_native_libc(ExecutionContext* emu, CPU* cpu, uint32_t kind);
extern "C" void jit_native_svc(ExecutionContext* emu, CPU* cpu, uint64_t svc_pc);
extern "C" uint64_t jit_ldxr(ExecutionContext* emu, CPU* cpu, uint64_t addr, int width);
extern "C" uint64_t jit_stxr(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
extern "C" void jit_stlr(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
extern "C" void jit_excl_lock_slow(std::atomic<uint64_t>* word);
void bifrost_prof_init(class FrostJIT* jit);
class FrostJIT : private LeanPrescan {
    struct BlockEntry;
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
    // Native entry scope, also usable by embedders calling a compiled fn directly.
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
    // Lean compile cost and churn (BIFROST_STATS_PERIOD). The max is an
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
    // Per-thread single-entry "last block" fast cache.
    // Bypasses the shared_mutex lookup for tight loops where the same
    // PC is dispatched repeatedly. Stores just the (pc, fn, instr_count)
    // tuple — the minimum needed to call the block. The fn pointer is
    // stable across translate_block() calls (it points into code_buf_,
    // which is allocated once and never resized), so a stale cache entry
    // is revoked before reuse when its owner's invalidation generation changes.
    //
    // The fast path skips:
    //   1. shared_mutex::lock_shared()  (~25ns on Linux)
    //   2. unordered_map::find()         (~40ns)
    //   3. BlockEntry copy               (~5ns)
    //   4. shared_mutex::unlock_shared() (~10ns)
    // Net savings: ~80ns per dispatch on tight loops. At 100M dispatches
    // (typical for a 1-second compute workload), that's 8 seconds saved.
    //
    // Safety:
    //   - The fn pointer is stable (code_buf_ never moves).
    //   - The instr_count is immutable after translate_block().
    // Invalidation generations revoke stale entries on every CPU's next
    // dispatch. An empty entry has the non-canonical ~0ULL PC sentinel;
    // a real PC with a null fn is a cached interpreter fallback.
    struct LastBlockCache {
        uint64_t pc = ~0ULL;
        uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
        int instr_count = 0;
        uint64_t (*chain)(CPU*, ExecutionContext*) = nullptr;  // chain-skip entry, if any
    };
    static thread_local LastBlockCache tls_last_block_;
    static thread_local const FrostJIT* tls_cache_owner_;
    static thread_local uint64_t tls_cache_generation_;
    static std::atomic<uint64_t> next_cache_generation_;
    std::atomic<uint64_t> cache_generation_{next_cache_generation_.fetch_add(1, std::memory_order_relaxed)};
    // ── Targeted dispatch-cache invalidation ───────────────────────
    // Retiring a block used to advance cache_generation_, and every thread answered that by
    // std::fill_n-ing its whole inline cache (8192 sets, 256 KiB) and its IBL on its next dispatch.
    // A game retires blocks continuously (carry-follow flips and recompiles: ~600/s measured on
    // Solar Smash), so with ~7 dispatching threads the caches were emptied ~4,000 times a second and
    // 89% of the resulting misses found an empty set. Retirements now publish their pcs here and each
    // thread erases exactly those entries when it next syncs. The preemption epoch still advances on
    // every retirement, so running MT code leaves the retired translation at its next back-edge or
    // probe. A thread that falls a full ring behind, even while draining it, drops its local caches.
    static constexpr size_t RETIRE_RING = 4096;
    static constexpr size_t LARGE_RETIRE_RING = 4 * RETIRE_RING;
    static_assert((RETIRE_RING & (RETIRE_RING - 1)) == 0);
    std::atomic<uint64_t> retire_ring_[RETIRE_RING]{};
    std::atomic<uint64_t> retire_head_{0};
    // Only the shared core can select the larger ring. Its storage stays fixed from
    // start_code_recycling until the reaper has excluded both dispatch and publication.
    std::unique_ptr<std::atomic<uint64_t>[]> large_retire_ring_;
    struct RetireHistory {
        std::atomic<uint64_t>* slots;
        size_t capacity;
    };
    RetireHistory retire_history() {
        if (large_retire_ring_) return {large_retire_ring_.get(), LARGE_RETIRE_RING};
        return {retire_ring_, RETIRE_RING};
    }
    // Constant initialization is visible at every dispatch site: no out-of-line TLS init check.
    inline static thread_local uint64_t tls_retire_seen_ = 0;
    void invalidate_dispatch_cache(int reason) {
        cache_bumps_[reason].fetch_add(1, std::memory_order_relaxed);
        // Reason 0 records retired PCs in retire_history() without bumping the full-cache
        // generation. Readers that can replay the history keep their other entries.
        if (reason != 0) {
            cache_generation_.store(next_cache_generation_.fetch_add(1, std::memory_order_relaxed),
                                    std::memory_order_release);
        }
        // Running MT loops and probes poll this epoch: they leave the retired
        // translation at their next back-edge rather than at the next tick.
        g_jit_preempt_epoch.fetch_add(1, std::memory_order_release);
    }
    // Every retired pc, with the table lock held, so one producer at a time.
    void note_retired_pc(uint64_t pc) {
        const uint64_t head = retire_head_.load(std::memory_order_relaxed);
        // A reader that sees this PC must also see at least the preceding head update.
        const auto history = retire_history();
        history.slots[head & (history.capacity - 1)].store(pc, std::memory_order_release);
        retire_head_.store(head + 1, std::memory_order_release);
    }
    void ibl_erase(uint64_t pc) {
        IblTable* table = tls_ibl_.get();
        if (!table) return;
        IblEntry* e = &table->entries[(pc >> 2) & table->mask];
        if (e->pc == pc) e->pc = ~0ULL;
    }
    void drain_retired_pcs(uint64_t head) {
        const uint64_t first = tls_retire_seen_;
        if (__builtin_expect(first == head, 1)) return;
        if (__builtin_expect(!tls_inline_cache_, 0)) { tls_retire_seen_ = head; return; }
        const auto history = retire_history();
        if (head - first < history.capacity) {
            for (uint64_t i = first; i != head; ++i) {
                const uint64_t pc = history.slots[i & (history.capacity - 1)].load(std::memory_order_acquire);
                if (tls_last_block_.pc == pc) tls_last_block_ = LastBlockCache{};
                inline_cache_erase(pc);
                ibl_erase(pc);
            }
            // A writer can overwrite our first slot before it publishes the new head. If any
            // load saw a replacement, its acquire pairs with the slot's release, so the head
            // is already at least first + capacity. Equality is enough to lose a PC.
            const uint64_t latest = retire_head_.load(std::memory_order_relaxed);
            if (latest - first < history.capacity) {
                tls_retire_seen_ = head;
                return;
            }
            head = latest;
        }
        wipe_local_dispatch_caches(tls_cache_generation_);
        tls_retire_seen_ = head;
    }
    void sync_dispatch_cache() {
        drain_retired_pcs(retire_head_.load(std::memory_order_acquire));
        const uint64_t generation = cache_generation_.load(std::memory_order_acquire);
        if (tls_cache_owner_ == this && tls_cache_generation_ == generation) return;
        // Never attribute another JIT owner's pending diagnostic counts here.
        const bool owner_changed = tls_cache_owner_ != this;
        if (owner_changed) tls_dispatch_stats_ = DispatchStats{};
        if (__builtin_expect(dispatch_stats_enabled_, 0)) {
            if (owner_changed) dispatch_wipes_owner_.fetch_add(1, std::memory_order_relaxed);
            else dispatch_wipes_gen_.fetch_add(1, std::memory_order_relaxed);
        }
        wipe_local_dispatch_caches(generation);
        tls_cache_owner_ = this;
        tls_cache_generation_ = generation;
        bifrost_prof_init(this);
    }
    void wipe_local_dispatch_caches(uint64_t generation) {
        tls_last_block_ = LastBlockCache{};
        ensure_inline_cache();
        clear_inline_cache();
        if (tls_ibl_) reset_ibl(generation);
    }
    // ── Indirect-branch target table (IBL) ──────────────────────────
    // Chain-skip BR/BLR/RET exits look their dynamic guest target up here
    // and jump straight to its chain-skip entry instead of returning to the
    // dispatcher (every guest return used to cost a full dispatcher round
    // trip). One table per host thread: generated code reads it without
    // locks, so cpu.jit_ibl_table is rebound at every native entry
    // (run_block, jit_call_helper); nested calls and differential replay bind
    // no_targets_ instead. Its generation is this JIT's dispatch generation,
    // so every invalidation revokes all entries. bind_ibl erases jit_stop_pc
    // and no dispatcher runs that pc, so the probe needs no test for it.
    // See emit_indirect_branch_probe.
    //
    // A thread starts with IBL_MIN_ENTRIES and quadruples once it has replaced
    // one target per entry since its last resize. A miss costs a full dispatch,
    // and Unity's main thread dispatches far more targets than 4096 slots hold,
    // but most of an Android app's hundreds of threads never need more than the
    // minimum. The header stays put: only `entries` moves, so a table pointer
    // saved across a nested run stays valid.
    static constexpr uint32_t IBL_MIN_ENTRIES = 1024;   // power of two
    static constexpr uint32_t IBL_MAX_ENTRIES = 65536;  // power of two
    struct IblEntry {
        uint64_t pc;     // guest target; ~0ULL = empty
        uint64_t entry;  // chain-skip entry address
    };
    struct IblTable {
        uint64_t generation = 0;
        uint64_t mask = 0;            // entry count - 1
        uint64_t pc_mask = 0;         // mask << 2: keep the index in guest PC bits for x86 scale 4
        const void* epoch = nullptr;  // &g_jit_preempt_epoch, nearer than a 10-byte constant in every probe
        IblEntry* entries = nullptr;
        uint32_t replaced = 0;        // targets replaced since the last resize
        IblTable() { resize(IBL_MIN_ENTRIES); }
        explicit IblTable(IblEntry* only) : entries(only) {}  // no_targets_
        ~IblTable();
        IblTable(const IblTable&) = delete;
        IblTable& operator=(const IblTable&) = delete;
        void resize(uint32_t count);  // replaces the entries with an empty table
    };
    static_assert(sizeof(IblEntry) == 16 && offsetof(IblEntry, pc) == 0);
    static_assert(IBL_MAX_ENTRIES <= (1u << 30) && offsetof(IblTable, pc_mask) < 128);
    static_assert(offsetof(IblTable, entries) < 128 && offsetof(IblTable, epoch) < 128);
    static thread_local std::unique_ptr<IblTable> tls_ibl_;
    // One entry that never matches. A CPU is bound to it whenever its probes must all miss: inside a nested
    // jit_call_helper or a native BL callee, whose return pc has to reach that caller, and during differential replay.
    // The probe itself then has nothing to test.
    static IblEntry no_target_;
    static IblTable no_targets_;
    void reset_ibl(uint64_t generation) {
        std::fill_n(tls_ibl_->entries, tls_ibl_->mask + 1, IblEntry{~0ULL, 0});
        tls_ibl_->replaced = 0;
        tls_ibl_->generation = generation;
    }
    // Allocate this thread's table (synced to this JIT) and bind it to cpu.
    void bind_ibl(CPU& cpu);  // Dispatch.cpp
    // Record a dispatched block's chain-skip entry. Only this thread reads
    // the table, and only from generated code it runs itself.
    void ibl_note(uint64_t pc, uint64_t (*chain)(CPU*, ExecutionContext*)) {
        IblTable* table = tls_ibl_.get();
        if (!chain || !table) return;
        IblEntry* e = &table->entries[(pc >> 2) & table->mask];
        if (e->pc != pc && e->pc != ~0ULL && ++table->replaced > table->mask &&
            table->mask + 1 < IBL_MAX_ENTRIES) {
            table->resize(static_cast<uint32_t>(table->mask + 1) * 4);
            e = &table->entries[(pc >> 2) & table->mask];
        }
        e->entry = reinterpret_cast<uint64_t>(chain);
        e->pc = pc;
    }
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
    // Per-thread inline cache for block transitions.
    // This is the FEX-Emu pattern: cache the last N (PC→fn) mappings so
    // that multi-block cycles (A→B→A→B), virtual dispatch, switch tables,
    // and computed gotos don't pay the shared_mutex + unordered_map cost
    // on every dispatch.
    //
    // Up to 8192 two-way sets (16,384 targets). Aligned functions and library
    // offsets can hash to the same set; retain both hot targets instead of
    // paying the shared table lock on every alternating call. Way 0 is MRU.
    // With 1024 sets SpongeBob missed 32% of dispatches, nearly all by
    // eviction, into a 900k-block table. The array is allocated on a
    // thread's first dispatch (sync_dispatch_cache) and freed at thread
    // exit, so threads that never run guest code do not carry it.
    // Owner/generation checks revoke both ways before dispatch.
    // A thread starts with INLINE_CACHE_MIN_SETS and quadruples once it has
    // evicted one target per set since its last resize: an Android app's
    // ~190 threads are mostly idle pools, and 512 KiB each was ~100 MiB.
    static constexpr int INLINE_CACHE_SETS = 8192;
    static constexpr int INLINE_CACHE_MIN_SETS = 256;
    struct InlineCacheEntry {
        uint64_t pc = ~0ULL;
        uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
        int instr_count = 0;
        uint64_t (*chain)(CPU*, ExecutionContext*) = nullptr;  // chain-skip entry, if any
    };
    struct InlineCacheSet {
        InlineCacheEntry ways[2];
    };
    static thread_local InlineCacheSet* tls_inline_cache_;  // null until first dispatch
    static thread_local uint32_t tls_inline_cache_mask_;    // set count - 1
    static thread_local uint32_t tls_inline_cache_evictions_;  // since the last resize
    static std::atomic<size_t> inline_cache_bytes_;  // every thread's sets (memory stats)
    static void ensure_inline_cache();  // allocates this thread's sets
    static void grow_inline_cache();    // replaces them with an empty table 4x larger
    static void clear_inline_cache() {
        if (tls_inline_cache_) std::fill_n(tls_inline_cache_, tls_inline_cache_mask_ + 1, InlineCacheSet{});
    }
    struct DispatchStats {
        // `table` counts run_block's own slow path (last-block and inline-cache misses); `indirect`
        // counts lookup_call_target_slow (an indirect branch that missed the IBL). They are separate
        // paths with separate costs, so they must not share one counter.
        // miss_empty/half/full classify an inline-cache miss by what its set held: nothing (this thread
        // has not run that code), one other pc, or both ways taken (conflict or eviction).
        uint64_t last = 0, way0 = 0, way1 = 0, table = 0, evictions = 0, indirect = 0;
        uint64_t miss_empty = 0, miss_half = 0, miss_full = 0;
    };
    static thread_local DispatchStats tls_dispatch_stats_;
    bool dispatch_stats_enabled_ = false;
    std::atomic<uint64_t> dispatch_last_hits_{0}, dispatch_way0_hits_{0}, dispatch_way1_hits_{0};
    std::atomic<uint64_t> dispatch_table_lookups_{0}, dispatch_evictions_{0};
    std::atomic<uint64_t> dispatch_indirect_lookups_{0};
    std::atomic<uint64_t> dispatch_miss_empty_{0}, dispatch_miss_half_{0}, dispatch_miss_full_{0};
    // Wipes and per-thread cache allocations: an empty set means "never seen" only if the cache was
    // not wiped underneath it. Counted into atomics because a wipe can reset the TLS counters.
    // Split by cause: a generation change is a real invalidation; an owner change means the thread
    // dispatched through a different FrostJIT instance and threw its whole cache away.
    std::atomic<uint64_t> dispatch_wipes_gen_{0}, dispatch_wipes_owner_{0};
    // Which call site bumped the dispatch-cache generation: retire, invalidate_all, the MT clear,
    // flush_cache, watchdog, a freed chunk after compiles waited for one. Reported on the dispatch-cache line.
    static std::atomic<uint64_t> cache_bumps_[6];
    static std::atomic<uint64_t> dispatch_caches_;  // ensure_inline_cache is static
    static size_t inline_cache_set(uint64_t pc) {
        return ((pc >> 2) ^ (pc >> 17)) & tls_inline_cache_mask_;
    }
    void note_last_cache_hit() {
        if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.last;
    }
    void note_table_lookup() {
        if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.table;
    }
    void note_indirect_lookup() {
        if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.indirect;
    }
    void inline_cache_insert(uint64_t pc, uint64_t (*fn)(CPU*, ExecutionContext*), int count,
                             uint64_t (*chain)(CPU*, ExecutionContext*) = nullptr) {
        if (!tls_inline_cache_) return;
        auto* set = &tls_inline_cache_[inline_cache_set(pc)];
        if (set->ways[0].pc != pc) {
            if (set->ways[1].pc != ~0ULL && set->ways[1].pc != pc) {
                if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.evictions;
                if (__builtin_expect(++tls_inline_cache_evictions_ > tls_inline_cache_mask_, 0) &&
                    tls_inline_cache_mask_ + 1 < static_cast<uint32_t>(INLINE_CACHE_SETS)) {
                    grow_inline_cache();
                    set = &tls_inline_cache_[inline_cache_set(pc)];
                }
            }
            set->ways[1] = set->ways[0];
        }
        set->ways[0] = InlineCacheEntry{pc, fn, count, chain};
    }
    void inline_cache_erase(uint64_t pc) {
        if (!tls_inline_cache_) return;
        auto& set = tls_inline_cache_[inline_cache_set(pc)];
        if (set.ways[0].pc == pc) {
            set.ways[0] = set.ways[1];
            set.ways[1] = InlineCacheEntry{};
        } else if (set.ways[1].pc == pc) {
            set.ways[1] = InlineCacheEntry{};
        }
    }
    // Inlined into run_block's hot path — a separate out-of-line call
    // (~5ns) would be most of the lookup's own cost. Entries are always
    // written pc+fn together (slow path), so `e.pc == pc` alone identifies
    // a valid entry (empty = ~0ULL sentinel, never a real guest PC) —
    // Null fn entries cache interpreter fallback decisions.
    inline bool inline_cache_lookup(uint64_t pc, uint64_t (**fn)(CPU*, ExecutionContext*),
                                    int& instr_count,
                                    uint64_t (**chain)(CPU*, ExecutionContext*) = nullptr) {
        InlineCacheSet* sets = tls_inline_cache_;
        if (__builtin_expect(!sets, 0)) return false;
        auto& set = sets[inline_cache_set(pc)];
        if (set.ways[0].pc == pc) {
            if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.way0;
            *fn = set.ways[0].fn;
            instr_count = set.ways[0].instr_count;
            if (chain) *chain = set.ways[0].chain;
            return true;
        }
        if (set.ways[1].pc == pc) {
            if (__builtin_expect(dispatch_stats_enabled_, 0)) ++tls_dispatch_stats_.way1;
            std::swap(set.ways[0], set.ways[1]); // retain the most recently used target
            *fn = set.ways[0].fn;
            instr_count = set.ways[0].instr_count;
            if (chain) *chain = set.ways[0].chain;
            return true;
        }
        if (__builtin_expect(dispatch_stats_enabled_, 0)) {
            if (set.ways[0].pc == ~0ULL) ++tls_dispatch_stats_.miss_empty;
            else if (set.ways[1].pc == ~0ULL) ++tls_dispatch_stats_.miss_half;
            else ++tls_dispatch_stats_.miss_full;
        }
        return false;
    }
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
    // Stable data cells: generated MT instructions never change after publication.
    // An edge's jump cell. An empty cell reads as 0. An edge that sets `cold` keeps that address in an
    // empty cell instead, so its generated code can `jmp [cell]` with no emptiness test (the cold exit
    // follows the jump); every writer and reader still sees 0 for "empty".
    struct MtCell {
        using Word = std::atomic<uint64_t>;
        std::shared_ptr<Word> word;  // aliases a slot retained by this edge
        uint64_t cold = 0;  // set while the edge is emitted, before it is published
        void store(uint64_t v, std::memory_order order = std::memory_order_seq_cst) { word->store(v ? v : cold, order); }
        uint64_t exchange(uint64_t v, std::memory_order order = std::memory_order_seq_cst) {
            const uint64_t old = word->exchange(v ? v : cold, order);
            return old == cold ? 0 : old;
        }
        uint64_t load(std::memory_order order = std::memory_order_seq_cst) const {
            const uint64_t v = word->load(order);
            return v == cold ? 0 : v;
        }
    };
    static_assert(MtCell::Word::is_always_lock_free && sizeof(MtCell::Word) == sizeof(uint64_t));
    struct EdgeTarget;
    struct MtEdge {
        MtCell target;
        uint64_t source_pc = 0, target_pc = 0;
        uint64_t layout = 0;         // RegLayout its slot leaves (register passing)
        MtEdge* next_out = nullptr;  // the source's next edge (BlockEntry::edges)
        // Publication consumes the compiler's target pointer and starts the incoming list link in its place.
        union {
            EdgeTarget* pending_target = nullptr;
            MtEdge* next_in;
        };
        MtEdge** prev_link = nullptr;  // points to EdgeTarget::in or the preceding edge's next_in
        // Both list operations require the table lock and the target's shard lock.
        void link_in(MtEdge*& head) {
            next_in = head;
            if (head) head->prev_link = &next_in;
            prev_link = &head;
            head = this;
        }
        void unlink_in() {
            *prev_link = next_in;
            if (next_in) next_in->prev_link = prev_link;
            prev_link = nullptr;
            next_in = nullptr;
        }
        uint32_t slot = 0;  // code offset the edge was emitted for
        std::atomic<bool> live{true};  // written under the table lock
        bool cold_entry = false;
        bool reclaimed = false;  // its source's chunk was reused: the next compaction frees it (under lease_mutex_)
    };
    void retire_blocks_locked(const std::vector<uint64_t>& victims);
    // A branch reads just one word. Group these on their own cache lines rather
    // than fetching the incoming/outgoing links and the rest of the edge too.
    // Only the compiler writing this code lease allocates from its slab. Copies
    // of the aliasing owner follow the usual staged -> published -> reclaimed
    // lifetime; moving entries or sealing a chunk cannot move a live word.
    // A slow-to-drain edge keeps only the words, never other edge records.
    struct MtEdgeSlab {
        static constexpr size_t kSize = 16;
        alignas(64) MtCell::Word words[kSize]{};
        std::atomic<size_t>& count;
        explicit MtEdgeSlab(std::atomic<size_t>& n) : count(n) { count.fetch_add(1, std::memory_order_relaxed); }
        ~MtEdgeSlab() { count.fetch_sub(1, std::memory_order_relaxed); }
    };
    std::atomic<size_t> mt_edge_slabs_{0};  // on the core; outlives the slabs and its compilers
    std::shared_ptr<MtEdgeSlab> mt_edge_slab_;
    size_t mt_edge_next_ = 0;
    std::unique_ptr<MtEdge> new_mt_edge();
    SegmentedArray<std::unique_ptr<MtEdge>> mt_edges_;
    // A guest pc as a target of multithreaded edges: the edges of published blocks to it, and its translation in blocks_. A
    // compile finds the records it needs (or makes them) before it locks the table, so that publication follows pointers.
    // Written under the table lock and the record's own (mt_targets_.mutex_of): either is enough to read. Whatever removes an
    // entry from blocks_ clears `block`. A compile holds the records it found until it publishes or gives up, so a record
    // goes (sweep_edge_targets) only when nothing links to it and every thread has passed an epoch after `touched`.
    struct EdgeTarget {
        MtEdge* in = nullptr;
        const BlockEntry* block = nullptr;
        uint64_t touched = 0;  // jit_generations::g_epoch when edge_target last returned it
    };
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
    size_t emit_mt_chain_slot(uint64_t target_pc, bool cold_entry = false, int cpu_reg = RBX);
    // MT preemption poll (loads only); returns the jne-to-cold patch offset.
    size_t emit_preempt_poll(int cpu_reg, int scratch);
    void emit_preempt_compare(int cpu_reg, int scratch);  // leaves the flags for a JNE on expiry
    // ST slot of a backward edge: the same poll in front of the slot. Returns the jne to patch past the
    // slot (chain-skip), or SIZE_MAX (forward edge, or the original layout, which returns by its own ret).
    size_t emit_st_slot_poll(uint64_t target_pc, int cpu_reg, bool ret_layout);
    // Chain-skip BR/BLR/RET exit: jump through the IBL table on a hit.
    void emit_indirect_branch_probe();
    bool emit_selfloop_backedge(uint64_t target_pc, bool compact_epoch = false);
    void emit_selfloop_stop_entry_check(uint64_t start_pc);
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
    // Chunk recycling (Runtime/CodeRecycling.cpp): batches retired, chunks reused, blocks retired, side-table compactions.
    std::atomic<uint64_t> recycle_rounds{0}, recycle_chunks{0}, recycle_blocks{0}, recycle_compactions{0}, recycle_waits{0};
    std::atomic<uint64_t> recycle_records_swept{0};  // mt_targets_ records erased by compactions
    std::atomic<uint64_t> code_cache_budget_fallbacks{0};
    void dump_code_cache_stats();
    // Host heap held by per-block bookkeeping (Runtime/MemoryStats.cpp).
    void dump_memory_stats();
    // BIFROST_PROF with BIFROST_PC_HIST: the cycles among the hottest blocks (Carry/LoopReport.cpp). Prints; changes no code.
    void dump_carry_candidates(const ProfReport& report);
    // Interval Lean compile time/stalls and invalidations by reason.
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
    // ── Generations (Runtime/Generations.{hpp,cpp}) ─────────────────
    // A full code cache that cannot recycle its chunks (Runtime/CodeRecycling.cpp) is replaced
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
    // Emulator::fork_guest keeps the JIT in a fork child (a Zygote child starts with its parent's translations):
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
    // x8 value of the host-call trampolines (GraphicThunk/AudioThunk/DisplayThunk
    // SYSCALL_NUMBER; InterpreterBridge.cpp asserts they agree). Such SVCs stay
    // inline in generated code; every other SVC leaves it first (see
    // emit_call_native_svc).
    static constexpr uint32_t THUNK_SVC_NUMBER = 0x1000;
    // Runs the SVC a block left pending in cpu.jit_svc_pc. Returns false when
    // cpu.pc moved first (signal delivery, debugger): the instruction then runs
    // wherever the guest resumes it.
    bool run_pending_svc(CPU& cpu, ExecutionContext& emu);
    static constexpr int NZCV_OFF   = 28;
    static constexpr int PC_OFF     = 32;
    static constexpr int SP_OFF     = 40;
    static constexpr int REGS_OFF   = 48;
    static constexpr int V_OFF      = 320;  // v[0] — 32 × 16-byte VReg {lo, hi}
    // Byte offsets of Vn's halves: lo (bits 63:0) and hi (bits 127:64). A whole
    // register is one 16-byte access at vlo_off(n).
    static constexpr int vlo_off(int n) { return V_OFF + 16 * n; }
    static constexpr int vhi_off(int n) { return V_OFF + 16 * n + 8; }
    static constexpr int FPCR_OFF   = 832;
    static constexpr int FPSR_OFF   = 836;
    static constexpr int TPIDR_OFF  = 840;
    static constexpr int TPIDRRO_OFF = 848;
    // x86 reg constants.
    static constexpr int RAX=0, RCX=1, RDX=2, RBX=3, RSP=4;
    static constexpr int RBP=5, RSI=6, RDI=7;
    static constexpr int R8=8, R9=9, R10=10, R11=11;
    static constexpr int R12=12, R13=13, R14=14, R15=15;
    static constexpr int CPU_REG = RBX;
    // CPU_REG points this far into the CPU, so an 8-bit displacement reaches its first 256 bytes: the fields every block
    // exit reads, SP, PC, NZCV and x0-x25. emit_modrm_disp subtracts it; every emitter takes plain struct offsets.
    static constexpr int kCpuBias = 128;
    static constexpr int EMU_REG = R14;
    static constexpr int WIN_REG = R10;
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
    // is 32 KB per chain + C-call slack — reentrant JIT entry (GLFW cb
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
    // Total number of host GPRs (RAX..R15). Used by the register
    // allocator's bounds checks and the dirty_host_regs_ bitmask. One
    // constant, so a future change (e.g. adding XMM regs to the allocator)
    // needs one edit.
    static constexpr int NUM_HOST_REGS = 16;
    // Dirty-bitmask width must match NUM_HOST_REGS. uint16_t holds 16 bits.
    static_assert(NUM_HOST_REGS <= 16, "dirty_host_regs_ is uint16_t; "
                  "NUM_HOST_REGS must be <= 16");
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
    // Several compilers emit into one buffer: each leases a chunk at a time (Runtime/Compilers.cpp). 0 until the first lease.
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
    // Recoverable Lean accesses keep only the bounds and sticky software-check
    // tests inline. The software page checks and the recoverable fault exit
    // are emitted after the block (flush_deferred_guards) from the GPR/vector
    // cache state captured where the access diverts, so the fast path takes
    // no branch.
    // NZCV left out of memory (Compiler/Flags.cpp): when clobber_flags finds that the next full flag setter of the block comes before
    // anything but guarded accesses can see NZCV, it skips the pack and records how to recompute the flags from guest registers that
    // nothing writes before the last of those accesses. Their fault exits recompute and store NZCV; anything else resolves it first.
    struct NzcvRecompute {
        bool active = false;
        uint8_t kind = 0;      // 0: cmp (SUBS), 1: add (ADDS), 2: test (TST)
        bool w64 = false;
        int8_t a = -1, b = -1;  // guest registers (0-30), or -1 for the constant in a_imm / b_imm
        int64_t a_imm = 0, b_imm = 0;
    };
    NzcvRecompute nzcv_lazy_;
    size_t nzcv_lazy_until_ = 0;   // the last op whose fault exit needs the recompute
    std::atomic<uint64_t> nzcv_recompute_exits{0};  // fault exits emitted with the recompute (-v), on the core
    bool nzcv_scan_ok_ = false;    // an IR op of cur_insts_ is being compiled (the look-ahead may run)
    bool nzcv_flags_dead_ahead();  // clobber_flags: the pack can be skipped (may set nzcv_lazy_)
    bool nzcv_recipe(const std::vector<IRInst>& insts, size_t at, NzcvRecompute& r) const;
    static bool nzcv_lazy_safe_op(const IRInst& inst);
    void emit_nzcv_recompute(bool from_memory);  // flags from the recipe into RFLAGS, then the pack; RAX, RCX, RDX clobbered
    void resolve_nzcv_lazy();                    // store NZCV now and forget the recipe
    struct GuardState {
        size_t op_index;  // which Carry writes are visible on this exit
        int reg_vreg[16];
        uint16_t dirty_mask;
        NzcvRecompute nzcv;
        bool vec_dirty[32];
        bool vec_valid[32];
        int vec_cache[32], vec_owner[16], vec_pinned[32];
        int vec_count;
        bool vec_active;
    };
    struct DeferredGuard {
        IRInst inst;
        int effective, temp, page;
        uint8_t width, required, mask;
        size_t access, sw_jump, site_index;
        bool has_site;
        bool gated;  // sw_jump is the gate: the tail first checks the real bound
        std::vector<size_t> cold;  // jcc placeholders targeting the fault exit
        GuardState state;
        bool lazy_tag = false;  // `effective` may hold a tag at the gate: the tail strips it there and tests the gate again
        bool covered = false;  // no gate compare of its own: the tail is the fault exit alone
        size_t pair_end = 0;   // pair or adjacent Q access: normalized scratch is live only here
        // Scalar access: the code offset after it, 0 if it wrote `effective`. While nothing is emitted past it,
        // effective + disp is still its untagged address (compile_guarded_mem reuses it for a covered access).
        size_t end = 0;
        int32_t disp = 0;
    };
    bool defer_guards_ = false;
    std::vector<DeferredGuard> deferred_guards_;
    // One copy per JIT of what each Lean cold tail would otherwise repeat:
    // the software page checks (per address register, width and direction) and
    // the recoverable fault exit. A persistent-cache recording keeps the full
    // tails, since a call out of the block has no meaning in another process.
    bool cold_stubs_ready_ = false;
    bool pair_stubs_ready_ = false;  // width-16 scalar pair gates on tagged cores
    uint32_t guard_stub_[16][5][2] = {};
    uint32_t fault_exit_stub_ = 0;
    uint32_t frame_exit_stub_ = 0;
    void emit_cold_stubs();
    bool use_cold_stubs() const { return cold_stubs_ready_ && defer_guards_ && !recording_; }
    static constexpr bool cold_stub_register(int r);
    // ── Compilers (Runtime/Compilers.cpp) ───────────────────────────
    // The core is the JIT everything else knows: it owns the code buffer and the tables. A compiler is another object of this
    // class that borrows them, so several threads translate at once: what a compile scribbles on and what it creates stay in
    // the compiler until the core adopts the result under the exclusive table lock. The core is its own compiler for
    // single-thread code and wherever compiles are serialized.
    FrostJIT* core_ = this;
    bool guest_svc_exits_ = false;
    class TranslationClock;    // Runtime/TranslationClock.hpp
    static constexpr size_t kMaxCompilers = 16;
    explicit FrostJIT(FrostJIT& core);        // a compiler of `core`
    // The persistent cache's recorder (Runtime/CacheRecorder.cpp): a core of its own with a small buffer that nothing
    // runs, set up like `core`. It publishes nothing.
    struct RecorderTag {};
    FrostJIT(const FrostJIT& core, RecorderTag);
    friend struct CacheRecorderThread;
    void init_compiler_state();
    std::mutex pool_mutex_;                   // the members below; never held while compiling or waiting for a lock
    std::condition_variable pool_free_, pool_done_;
    std::unique_ptr<FrostJIT> compilers_[kMaxCompilers];
    std::atomic<size_t> compilers_count_{0};  // compilers_ only grows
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
    struct SimdFpGuard {
        size_t site = 0;
        bool deferred = false;
    };
    struct DeferredFpStep {
        IRInst inst;
        size_t branch, resume;
        GuardState state;
        size_t extra = 0;  // a second branch to the same step (scalar min/max), 0 when unused
        int restore_acc = -1; // in-place scalar FMA saved the old pin in XMM0
        unsigned replay_count = 0; // replay the original guarded sequence on an exceptional result
    };
    std::vector<DeferredFpStep> deferred_fp_steps_;
    // A conditional exit out of the middle of a block (CBZ/CBNZ whose IR `aux` is 1): the test and a jcc stay in the hot path, and the
    // exit (commit every mapped guest register, then a chain slot to `target`) is emitted after the block from the captured layout.
    // Each exit's slot is recorded in side_exit_table_ and published as a stub entry of its own (publish_translation), so chaining,
    // unpatching and invalidation treat it like any block that has one successor.
    // The host-flag state at the jcc, for a b.cond exit: the tail commits NZCV from it (after undoing a CF inversion the test applied).
    struct DeferredSideExit {
        size_t branch; uint64_t target; GuardState state;
        bool flags_in_host = false, flags_from_sub = false, flags_match_pstate = false, need_cmc = false;
        uint64_t branch_pc = 0;  // the guest branch (CarryExit lookup)
        bool dispatch_only = false;  // callback stop at a followed call or return
        size_t depth_branch = SIZE_MAX;
    };
    struct SideExitSlot { uint64_t target; size_t slot; uint64_t layout; };  // layout: RegLayout the exit passes (register passing)
    std::vector<DeferredSideExit> deferred_side_exits_;
    std::vector<SideExitSlot> compiled_side_exits_;                       // this compile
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
    struct CarryExit {
        uint64_t pc;      // the guest branch
        uint64_t cont;    // where the code goes on after the exit (pc + 4, or the branch target when the exit was flipped)
        bool eligible;    // formed by BIFROST_CARRY (a loop's own exits are not profiled or flipped)
        bool flipped;
    };
    std::vector<CarryExit> carry_exits_;  // this compile, in the order the exits were formed
    const CarryExit* carry_exit_at(uint64_t pc) const {
        for (const CarryExit& e : carry_exits_) if (e.pc == pc) return &e;
        return nullptr;
    }
    uint64_t carry_continuation(uint64_t pc) const {
        const CarryExit* e = carry_exit_at(pc);
        return e ? e->cont : pc + 4;
    }
public:
    static constexpr int kCarryMaxExits = 6;
    static constexpr int32_t kCarryProfileBudget = 1024;  // passes a profiled block runs before its decision (entries and back edges)
    static constexpr int kCarryJumpTail = 16;             // longest tail a Carry block copies in through an unconditional jump
    struct CarryProfile {
        int32_t budget = 0;                   // passes left: each entry, and each back edge of a block that loops to itself
        uint32_t taken[kCarryMaxExits] = {};  // times each exit was taken
        int32_t branch_off[kCarryMaxExits] = {};   // each exit's branch pc minus the block's (negative past a call after a backward jump)
        uint64_t block_pc = 0;
        uint8_t exits = 0;
        uint8_t flipped = 0;                  // bit i: exit i is already a flipped one
        std::atomic<bool> tripped{false};
    };
    // Called from a block's trip stub (jit_carry_trip): decides, then retires the block.
    void carry_trip(CarryProfile* profile);
    std::atomic<uint64_t> carry_trips{0}, carry_flips{0};
    // ── Lean first, Carry when hot (BIFROST_CARRY_AFTER; Carry/HotSide.cpp) ──────────────────────────────────────
    // With Carry on, a new block is translated the Lean way with an entry budget (one int32 in lean_budgets_) when Carry would translate it
    // differently. When the budget runs out the block leaves for the dispatcher before running, carry_promote adds its pc to carry_hot_ and
    // retires it, and the next translation is a Carry one (which may then profile its exits as above).
    // Called from a Lean block's trip stub (jit_carry_promote).
    void carry_promote(int32_t* budget, uint64_t pc);
    std::atomic<uint64_t> carry_promotions{0};
private:
    std::deque<CarryProfile> carry_profiles_;  // addressed by generated code: never freed before the JIT
    CarryProfile* carry_profile_ = nullptr;    // this compile
    std::atomic<uint64_t> carry_profiled{0};   // profiles made, on the core
    size_t carry_trip_jcc_ = SIZE_MAX;
    std::unordered_set<uint64_t> carry_follow_taken_, carry_done_;  // under blocks_mutex_
    std::unordered_map<uint64_t, uint8_t> carry_toggles_, carry_rounds_;
    PcFilter<11> carry_tripped_;  // the blocks in carry_rounds_ (and so carry_done_) and the branches in carry_follow_taken_
    std::deque<int32_t> lean_budgets_;         // addressed by generated code: never freed before the JIT
    int32_t* lean_budget_ = nullptr;           // this compile
    CarryProfile* new_carry_profile();         // reused from a recycled chunk when one is free
    int32_t* new_lean_budget();
    // ── Code chunk recycling (Runtime/CodeRecycling.cpp) ─────────────────────────────────────────────────────────────────
    // The shared instance reuses its oldest chunks instead of being replaced when its budget runs out. A batch of sealed chunks
    // has its blocks retired (retire_blocks_locked) and its bytes are leased again once every thread has passed the epoch of
    // that retirement (jit_generations::fence). The core leases chunks like any compiler, so no block spans two of them.
    // What generated code in a chunk addresses (Carry profiles, Lean budgets, the out-edges of its blocks) is reused or freed
    // with its bytes; the indexed side tables are rebuilt from the live blocks when they have doubled.
    struct CodeChunk {
        enum State : uint8_t { Unused, Open, Sealed, Draining, Free };
        State state = Unused;
        bool pinned = false;                  // holds the cold stubs every block shares: never recycled
        uint64_t drain_epoch = 0;
        // Publication under the table lock adds pcs to open chunks only. After sealing the
        // pc list is immutable until reset under lease_mutex_. Retirement may still add edges.
        std::vector<uint64_t> pcs;            // blocks published here, some since replaced or retired
        std::vector<CarryProfile*> profiles;  // what those blocks' code addresses
        std::vector<int32_t*> budgets;
        std::vector<MtEdge*> edges;           // out-edges of its retired blocks, unlinked from their targets
    };
    bool recycles_code_ = false;              // the core of the renewable instance
    std::vector<CodeChunk> code_chunks_;      // one per chunk of the budget; states under lease_mutex_
    std::deque<uint32_t> sealed_chunks_;      // oldest first
    std::vector<uint32_t> free_chunks_, draining_chunks_;
    std::vector<CarryProfile*> free_carry_profiles_;  // under lease_mutex_, as the two below
    std::vector<int32_t*> free_lean_budgets_;
    std::atomic<bool> recycle_wanted_{false};
    // A lease failed while a batch can be retired or has been draining for less than kDrainPatience: a compile interprets
    // for now instead of asking for a renewal. A thread that stays in generated frames blocks a drain for as long as it
    // does, and then the old path (interpreter fallback, renewal) is cheaper than failing compile after compile.
    static constexpr std::chrono::milliseconds kDrainPatience{100};
    bool lease_waiting_ = false;  // this compiler's last lease failed temporarily, not a shared snapshot
    // One lazily created worker per shared MT instance. It never runs generated code or registers
    // as a guest. Idle workers wait for a low-water request; no polling or work at ordinary dispatch.
    std::mutex recycler_mutex_;
    std::condition_variable recycler_wake_;
    pthread_t recycler_thread_{};
    bool recycler_started_ = false, recycler_busy_ = false;
    std::atomic<bool> recycler_stop_{false};  // also checked between slices on final teardown
    void run_recycler();
    void run_recycle_round();
    bool recycle_waited_ = false;  // under lease_mutex_, as the start below: such a compile happened since the last drain
    bool recycling_now_ = false;   // under lease_mutex_: a round is retiring its batch (neither sealed nor draining)
    // Block candidates a round checks per hold of the table lock in multithreaded code.
    static constexpr size_t kRetireSlice = 512;
    std::chrono::steady_clock::time_point drain_started_{};
    size_t side_tables_after_compaction_ = 0;
    bool has_reclaimed_edges_ = false;  // under lease_mutex_, set only once a chunk has drained
    std::atomic<unsigned> table_waiters_{0};  // contended table readers and writers, for the gaps between slices
    void yield_to_table_waiters();
    std::pair<size_t, size_t> cold_stubs_range_{0, 0};  // {offset, bytes}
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
    static constexpr size_t kPruneSlicePages = 48;  // code index pages pruned per hold of the table lock
public:
    // After a compile, with no table or compiler lock held. MT hands off to a worker.
    void recycle_code_chunks();
    void stop_recycler();  // reaping, destruction or exec; never an unquiesced fork child
    bool recycle_wanted() const { return recycles_code_ && recycle_wanted_.load(std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> lean_budgeted{0};    // budgets made, on the core
    std::unordered_set<uint64_t> carry_hot_;   // under blocks_mutex_: block pcs translated with Carry from now on
    PcFilter<14> carry_hot_starts_;            // the pcs in carry_hot_
    PcFilter<16> tagged_accesses_;             // pcs of accesses that keep their gate (keep_access_gate), on the core
    void emit_carry_budget_check();
    void emit_carry_trip_stub(uint64_t start_pc);
    // Retires the block at pc so the next dispatch translates it again, keeping the predecessors it is chained from (under the table lock).
    void retire_for_retranslation_locked(uint64_t pc);
    std::atomic<uint64_t> side_exit_blocks{0};  // blocks translated with a mid-block exit (-v)
    std::atomic<uint64_t> carry_calls_followed{0}, carry_returns_followed{0};
    static bool carry_preserves_lr(const IRInst& op);
    std::atomic<uint64_t> carry_jumps_followed{0};  // unconditional jumps a Carry translation went on through (-v)
    static constexpr uint64_t kSideExitKeyBit = 1ull << 63;
    static uint64_t side_exit_key(uint64_t pc, size_t index) { return kSideExitKeyBit | (pc << 8) | index; }
    // Scan from the block start for a loop whose only inner branches are CBZ/CBNZ exits (BlockFormation.cpp).
    int side_exit_loop_extent(uint64_t start_pc, int limit, std::vector<uint64_t>& exits);
    void flush_deferred_side_exits();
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
    static thread_local std::atomic<FrostJIT*> fault_jit_;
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
    // ── Block chaining ──────────────────────────────────────────────
    // Each block ends with a 5-byte "chain slot" that is initially
    // `ret` + 4 NOPs. When the block's statically-known next PC (its
    // "chain target") has been translated, the slot is patched in
    // place to `jmp rel32` → next block's entry. This lets straight-
    // line code skip the C dispatcher entirely between linked blocks.
    //
    // chain_target_pc_ == 0 means "not chainable" (indirect branch,
    // SVC, conditional branch — runtime-dependent next PC).
    struct BlockEntry {
        // Fields are grouped by size so that the entry, and its node in
        // blocks_ (one per translation, ~700k in an Android game), carry no
        // padding. Code-buffer offsets fit 32 bits (CODE_BUF_SIZE).
        uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
        // Chain-skip entry point (BIFROST_CHAIN_SKIP=1): a second entry into
        // the block PAST the prologue (push/frame/reg-setup), at the block
        // body (vec-cache prologue loads included). Chain slots patch to
        // here instead of `fn`, so a chain edge skips the predecessor's
        // frame teardown AND the successor's prologue — the chain root's
        // 32 KB unified frame is reused by every block in the chain. NULL
        // when chain-skip is disabled (chain slots then target `fn`).
        uint64_t (*chain_entry)(CPU*, ExecutionContext*) = nullptr;
        uint64_t chain_target_pc = 0;  // statically-known next PC, or 0
        uint64_t taken_chain_target_pc = 0;  // taken-path target, or 0
        uint64_t verify_count = 0;
        // Verify-mode memory save/restore: list of (arm_reg, offset, width)
        // for every STORE_MEM in this block whose address can be statically
        // resolved to (saved_arm_reg + offset). At verify time, we snapshot
        // the original memory values at these addresses before the JIT runs,
        // then restore them before the interpreter re-runs the block. This
        // eliminates the false-positive divergences caused by the JIT's
        // STORE_MEM being visible to the interpreter's LOAD_MEM (read-then-
        // write-same-address pattern, e.g. the 0x44d65c block in toybox
        // md5sum where LDP x21,x0,[x19,#0x18] is followed by STR x0,[x19,#0x18]
        // — the JIT writes the new x0, then the interpreter's LDP reads that
        // new value instead of the original, making x21 look "stale by 0x28").
        // Stores whose base ARM reg is modified within the block (so the
        // saved pre-JIT value would be wrong) are excluded — we accept the
        // false positive for those rare cases.
        struct StoreInfo {
            uint8_t  arm_reg;   // 0..31 (or 32 for XZR — never stored, so N/A)
            int64_t  offset;    // signed displacement
            uint8_t  width;     // 1, 2, 4, 8, or 16 (SIMD_ST16 16-byte chunk)
            // Set when the base ARM reg was modified to a known IMM within the block.
            bool     use_absolute = false;
            uint64_t absolute_addr = 0;
        };
        // shared_ptr so the hot-path `entry = it->second` copy is cheap
        // (atomic refcount increment) instead of deep-copying the vector.
        // Null by default; only populated in BIFROST_JIT_VERIFY mode.
        std::shared_ptr<std::vector<StoreInfo>> store_infos;
        // Inlined BL-leaf callee ranges: (callee_pc, instr_count) pairs for
        // every leaf inlined into this block (ir counts them in instr_count
        // but they live at the callee address, not contiguous with the
        // caller). invalidate_range checks these too — an SMC on an
        // inlined leaf must drop its inliner.
        std::vector<std::pair<uint64_t, int>> inlined_ranges_;
        MtEdge* edges = nullptr;        // the multithreaded edges it leaves through, linked by next_out
        uint32_t reg_pass = 0;          // 1 + index into reg_pass_ (register passing, RegisterPassing.cpp); 0: none
        uint32_t chain_patch_off = 0;   // offset of the 5-byte chain slot in code_buf_
        uint32_t taken_chain_patch_off = 0;   // offset of the taken-path slot
        uint32_t selfloop_patch_off = 0;  // ST `je rel32` slot or MT guarded body edge
        uint32_t emitted_bytes = 0;    // actual host code size
        int     instr_count = 0;      // number of ARM64 instructions in this block
        int     interp_only_count = 0; // number of ARM instructions to step for interp_only blocks
        int     call_interp_count = 0; // post-optimization IR CALL_INTERP count
        // The instruction words this translation fetched, as a span of
        // code_words_. Recorded only for contiguous Lean blocks (no
        // inlined leaf). Cache maintenance and mprotect keep a
        // block whose words still match and remain executable; a zero
        // count always retires it.
        uint32_t code_words_off = 0;
        uint32_t code_words_count = 0;
        // Successor instruction streams this translation relied on to omit a
        // dead NZCV store at an exit (exit_flags_dead): flag_deps_count records
        // at flag_dep_table_[flag_deps_off]. Like inlined_ranges_ they are
        // invalidation dependencies; unlike them they do not make the block's
        // own instruction range non-contiguous, and their words (when
        // recorded) let cache maintenance keep the block. Only dead verdicts
        // are recorded. Kept out of line so the entry stays small: it is read
        // on every dispatch lookup.
        uint32_t flag_deps_off = 0;
        uint16_t flag_deps_count = 0;
        bool ends_with_branch = false;
        bool    chained = false;       // true once the slot has been patched to a jmp
        bool    taken_chained = false;       // true once patched to a jmp
        bool    interp_only = false;  // true if block is too CALL_INTERP-heavy to JIT — run via interpreter
        // True if the block contains an SVC (syscall / thunk) instruction.
        // The verify re-run must NOT re-execute such blocks (the syscall has
        // host side effects), so the full-memory verifier (MEMFULL) skips them.
        bool    has_svc = false;
        // True if the block calls out mid-block (BL/BLR callee or CALL_INTERP
        // fallback). The fixed-step interp re-run steps INTO the callee while
        // the JIT ran it as a call-and-continue, so end PCs never match and
        // the callee's stores escape the snapshot — quarantined like SVC.
        bool    has_call = false;
        // Conditional back-edge into this block's body, retaining its frame
        // and cached registers. ST uses a patched rel32 jump; MT uses an
        // immutable guard and revocable body-target cell with a bounded lease.
        // has_selfloop_slot = false means no slot was emitted (block is not
        // a self-loop, or self-loop chaining is disabled via BIFROST_NO_SELFLOOP).
        bool    has_selfloop_slot = false;
        // Taken-path chaining: a second 5-byte chain slot at
        // the end of the conditional-branch TAKEN path (ret + 4 NOPs). When
        // the taken target is translated, it's patched to `jmp rel32` so the
        // loop-back edge of a hot conditional loop skips the dispatcher.
        // has_taken_chain_slot = false when no slot was emitted (block has no
        // conditional branch, or the taken target is its own start — that case
        // uses self-loop chaining instead).
        bool    has_taken_chain_slot = false;
        // Verify-mode: set true after the first BIFROST_JIT_VERIFY dispatch
        // of this block. Subsequent dispatches skip the per-block divergence
        // check (which is expensive due to mprotect toggling + interpreter
        // replay). This is essential for self-loop blocks, where verify mode
        // must un-patch the self-loop slot to run one iteration at a time —
        // without this flag, every loop iteration would pay the verify
        // overhead (~30s for a 3652-instruction test instead of <1s).
        // First-dispatch verify still catches real codegen bugs because
        // divergences almost always manifest on the first execution with
        // any input values. The flag is only consulted when verify mode
        // is active.
        bool    verified_once = false;
        // True if this block contains a STORE_MEM whose address base could
        // NOT be statically resolved to an ARM reg (e.g. the base is loaded
        // from memory). Such stores are invisible to the store_infos-based
        // memory verifier. Set at translate time; used by the MEMFULL
        // (BIFROST_JIT_VERIFY_MEMFULL) full-memory diff.
        bool has_unresolved_store = false;
        // Local flag-input analysis for differential verification only.
        // A false value does not mean incoming NZCV is dead: this block
        // may pass it through to a later consumer or back to its caller.
        bool reads_pstate_before_set = true;
        // Differential verification compares NZCV after a block; an exit that
        // legitimately left stale flags in pstate must not be compared.
        bool skips_dead_flag_store = false;
        bool side_bank = false;  // which set of recorded words, flag dependencies and register layouts owns these offsets
    };
    static_assert(CODE_BUF_SIZE <= UINT32_MAX, "BlockEntry code offsets are 32-bit");
    using BlockMap = std::unordered_map<uint64_t, BlockEntry>;
    Sharded<BlockMap> blocks_;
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
    bool flag_scan_active_ = false;   // public Lean compiles only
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
    // Retired Lean PCs, so a later publication counts as a recompile. Recycling empties it at each compaction, so the count
    // misses a pc retired before the last one.
    Sharded<std::unordered_set<uint64_t>> retired_pcs_;
    // MT Lean compiles publish under the exclusive lock. Where they are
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
    // A copy of it as a node of blocks_, made before the table is locked.
    BlockMap staged_nodes_;         // empty between compiles; keeps its bucket array
    BlockMap::node_type staged_node_;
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
    // Single-thread code only: multithreaded edges are data cells (link_mt_block).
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
    // ── Persistent-cache recording (Runtime/CacheRecording.cpp) ─────
    // Only the recorder's instance does this. A recording compile logs every 64-bit immediate it emits; the sites
    // that embed host addresses name what they point at (note_host_reloc),
    // and constants a 32-bit form could hold take imm64 (wide_guest_pc), so the
    // bytes can be relocated in a later process. Outside typed_shape, a second compile of the
    // block at guest PCs shifted by compile_pc_bias_ proves which fields
    // depend on the guest address. It publishes nothing. Other compiles emit
    // the same bytes with the cache as without it.
    enum class HostReloc : uint8_t { None, Image, JitObject, Window, PageFlags, Edge, GuestPc };
    struct Imm64Field {
        uint32_t offset;   // code-buffer offset of the immediate
        uint64_t value;
        HostReloc kind;
        uint32_t edge;     // index among this compile's edges (HostReloc::Edge)
    };
    bool recording_ = false;
    bool is_recorder_ = false;
    uint64_t compile_pc_bias_ = 0;   // guest PCs = fetch address + bias
    uint64_t record_bias_ = 0;       // the recorded block's proof-compile bias
    CodeSnapshot* code_snapshot_ = nullptr;  // where a recording compile reads guest code
    size_t record_edge_mark_ = 0;    // mt_edges_ size when the compile began
    std::vector<Imm64Field> imm64_fields_;
    void note_host_reloc(HostReloc kind, uint32_t edge = 0);
    bool wide_guest_pc(uint64_t value) const;
    // Every compile-time read of guest code goes through these two, at the address the words really are at.
    uint64_t fetch_address(uint64_t guest_pc) const { return guest_pc - compile_pc_bias_; }
    // The caller checked the pages. False: gone meanwhile (recording only).
    bool read_code(uint64_t at, void* out, size_t bytes) const {
        if (__builtin_expect(code_snapshot_ != nullptr, 0)) return read_code_snapshot(at, out, bytes);
        std::memcpy(out, window_base_ + at, bytes);
        return true;
    }
    bool read_code_snapshot(uint64_t at, void* out, size_t bytes) const;
    uint32_t fetch_code(uint64_t guest_pc) const;  // one instruction word; throws UnmappedMemory
    // What one recording compile produced, relative to its block start.
    struct CompileCapture {
        struct Edge { uint32_t slot_off, cold_off; uint64_t target_pc; bool cold_entry; };
        bool ok = false;
        uint64_t start_pc = 0;
        size_t block_start = 0;
        std::vector<uint8_t> code;
        std::vector<Imm64Field> fields;
        std::vector<Edge> edges;
        std::vector<std::pair<uint32_t, uint32_t>> faults;  // site, recovery stub
        std::vector<uint32_t> words;
        std::vector<std::pair<uint64_t, std::vector<uint32_t>>> deps;  // dead-NZCV successor streams
        BlockEntry entry;
    };
    PersistentCache* disk_cache_ = nullptr;
    bool disk_cache_checked_ = false;
    bool disk_cache_tbi_ = false;  // data_tbi() in the opened cache's fingerprint
    struct { uint64_t file_key = 0, file_offset = 0; } record_origin_;
    size_t record_call_end_ = 0;
    bool record_needs_proof_ = false;  // a PC whose emitter is not eligible for typed recording
    bool record_unrecordable_ = false;
    CompileCapture* record_out_ = nullptr;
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
    static constexpr int NUM_ALLOC_REGS = 12;
    // Translation complexity budgets.
    // These bound scratch/frame growth, not the precise peak live set.
    // Retain the original 32-instruction allowance for dense instructions.
    static bool block_translation_budget_reached(const IRBlock& ir, int count,
                                                 uint16_t next_vreg) {
        return count >= 32 && (next_vreg >= 256 || ir.insts.size() >= 512);
    }
    // R14 is allocatable too: EMU_REG is no longer read from
    // the register — every emu-consuming codegen site loads it from
    // CPU::jit_emu (written by the prologue), so R14 is free
    // for vregs in EVERY block. Measured NEUTRAL on the deterministic
    // suite (bench_mips's "spills" are STORE_MEM slow-path pushes, not
    // register-pressure evictions, so its hot blocks never exceed 9 live
    // vregs); kept as a strict allocator capacity increase for
    // pressure-heavy blocks that DO exceed 9 live vregs.
    // RSI and RDI come last, so the allocator reaches them only when the ten before them are taken. Like R8, R9 and R11 they
    // are caller-saved: a memory access or a helper call flushes ALLOC_CALLER_SAVED_MASK before it loads them as arguments.
    // Their byte forms (SIL, DIL) need a REX prefix.
    static constexpr int ALLOC_REGS[12] = {RAX, RCX, RDX, R8, R9, R11, R12, R13, R15, R14, RSI, RDI};
    // Phase 2 (self-loop pinning): loop-carried, loop-invariant and (for
    // their stores) written-first arch GPR vregs are
    // PINNED to fixed host regs for the whole loop. The pin pool is a subset
    // of ALLOC_REGS, outside the flag-prep clobber set (RAX/RCX/RDX). The
    // first NUM_SAVED_PIN_REGS (R12-R15) are callee-saved and survive C calls.
    // RSI and RDI do not: a loop gets them only when nothing in it can call out
    // and come back (loop_allows_extra_pins). Otherwise codegen writes them
    // only as call arguments on paths that have stored every mapped register,
    // so excluding them from the pool leaves them to the pinned values.
    // The prologue loads pins that a matching chain did not supply before
    // the body, STORE_REG refreshes the pin, and the back-edge jmp to
    // body_start preserves it — eliminating the store→load round trip that
    // every loop iteration otherwise pays for its loop-carried arch values.
    static constexpr int PIN_REGS[6] = {R12, R13, R14, R15, RSI, RDI};
    static constexpr int NUM_PIN_REGS = 6;
    static constexpr int NUM_SAVED_PIN_REGS = 4;
    // Only for read-only values in loops whose emitters leave these registers alone.
    static constexpr int INVARIANT_PIN_REGS[] = {R9, R11, R8};
    // ── Register passing (BIFROST_CARRY; RegisterPassing.cpp) ────────────────────────────────
    // A chain edge may pass guest registers in host registers: the predecessor leaves clean copies at its slot, and a successor
    // whose entry loads are all covered by them is entered past those loads. A guest register has one canonical host register
    // (rp_host_for), so layouts agree without negotiation. The host registers are the allocatable ones the chain slot code leaves
    // alone (RAX holds the next pc, R11 is the MT cell jump's scratch), the callee-saved ones first because flag and call
    // sequences clobber the others.
    static constexpr int RP_HOSTS[8] = {R12, R13, R14, R15, R9, R8, RDX, RCX};
    static constexpr int RP_MAX_ENTRIES = 4;  // registers a block reads first that its entry loads
    static constexpr int RP_MAX_PASS = 2;     // registers it neither reads nor writes that its entry loads to hand on
    static constexpr int RP_MAX_TOTAL = RP_MAX_ENTRIES + RP_MAX_PASS;
    static constexpr int RP_MAX_STUBS = 4;
    static int rp_host_index(int host) {
        for (int i = 0; i < 8; i++) if (RP_HOSTS[i] == host) return i;
        return -1;
    }
    static int rp_host_for(int guest) { return RP_HOSTS[guest & 7]; }
    // A layout is a count byte, then one byte per guest register: (guest << 3) | host index.
    static uint64_t rp_layout_add(uint64_t layout, int guest, int host) {
        const int n = static_cast<int>(layout & 0xFF);
        if (n >= 7) return layout;
        return ((layout & ~uint64_t(0xFF)) | (uint64_t((guest << 3) | rp_host_index(host)) << (8 * (n + 1)))) | uint64_t(n + 1);
    }
    // True when every register of `entry` is in `exit` at the same host register.
    static bool rp_layout_covers(uint64_t exit, uint64_t entry) {
        for (int i = 1; i <= static_cast<int>(entry & 0xFF); i++) {
            const uint8_t want = static_cast<uint8_t>(entry >> (8 * i));
            bool found = false;
            for (int j = 1; j <= static_cast<int>(exit & 0xFF) && !found; j++)
                found = static_cast<uint8_t>(exit >> (8 * j)) == want;
            if (!found) return false;
        }
        return true;
    }
    bool rp_mirrors_ = false;   // this compile leaves clean copies of guest registers at its exits
    bool rp_entry_ = false;     // ordinary register entry, separate from loop pin loads
    bool rp_pc_store_ = false;  // the register entry stores the block's pc itself (the block calls out)
    uint64_t rp_entry_layout_ = 0;
    int rp_entry_n_ = 0;
    int rp_entry_guest_[RP_MAX_TOTAL] = {}, rp_entry_host_[RP_MAX_TOTAL] = {};
    bool rp_entry_pass_[RP_MAX_TOTAL] = {};  // loaded only to be handed on: the block does not touch it
    uint8_t rp_stub_loaded_[RP_MAX_STUBS] = {};  // for each partial-entry stub, the entry registers (bit i = entry i) it loads
    int rp_stub_n_ = 0;
    // The host register each guest register should be left in or loaded to: where the translated successors of this block expect it,
    // else its canonical register (rp_host_for).
    int8_t rp_want_host_[31];
    size_t regs_entry_off_ = 0;
    size_t regs_entry_pc_off_ = SIZE_MAX;
    // The temporary that currently holds guest register a's value (-1: none), and the guest register a temporary was loaded from
    // or stored to (-1: none). A temporary that dies while it still holds the value becomes the clean copy of the register.
    int16_t rp_binding_[32] = {};
    uint8_t rp_arch_of_[4096] = {};  // guest register + 1
    std::vector<uint16_t> rp_bound_temps_;
    uint64_t rp_taken_layout_ = 0;
    // The host register a temporary should be defined in, +1 (0: none): the canonical one of the guest register it is finally stored to,
    // so that it can stay there as that register's copy. rp_dest_hint_ is the hint of the op being compiled.
    uint8_t rp_pref_[4096] = {};
    std::vector<uint16_t> rp_pref_set_;
    int rp_dest_hint_ = -1;
    // An overwritten GPR write can be needed only at an intervening
    // side exit or fault. Its source stays live through the last such site.
    struct CarryWrite {
        int store, through;
        uint16_t guest, source;
    };
    std::vector<CarryWrite> carry_writes_;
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
    // What a block (or a side-exit stub) passes: its register entry, and the layouts its chain slots leave. Append-only like
    // flag_dep_table_, indexed by BlockEntry::reg_pass; BlockEntry is read on every dispatch lookup and stays small.
    struct RegPass {
        uint64_t entry_layout = 0, exit_layout = 0, taken_layout = 0;
        uint32_t regs_entry_off = 0;  // code offset of the register entry, 0 when the block has none
        uint32_t stub_first = 0;      // reg_stubs_ index of the partial-entry stubs
        uint8_t stub_count = 0;
    };
    // A partial-entry stub of a block: loads the entry registers in `loaded` (bit i = entry i of the entry layout) from cpu.regs[], then jumps
    // into the register entry. An edge whose slot holds the other entry registers is patched to the stub that loads the fewest that covers
    // what it lacks.
    struct RegStub { uint32_t off; uint8_t loaded; };
    SegmentedArray<RegStub> reg_stubs_;
    void rp_emit_stubs(size_t target_off);
    std::vector<uint64_t> rp_pred_scratch_;
    uint32_t rp_succ_want_ = 0;  // guest registers a translated successor of the block reads first
    // The entry layouts of the block's static successors that are translated with a register entry (rp_prepare_hints; 0 for none),
    // for rp_fixup_exit: a slot to one of them moves or loads what that entry lacks, so the edge takes the register entry.
    uint64_t rp_target_pc_[2] = {}, rp_target_entry_[2] = {};
    uint64_t rp_fixup_exit(uint64_t target_pc);
    uint32_t rp_stub_first_ = 0;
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
    unsigned compile_fp_group(const IRInst& inst, bool try_loop);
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
    // Returns true if `r` is caller-saved (clobbered by C calls).
    // R12/R13/R14/R15 are callee-saved → preserved across calls.
    static constexpr bool is_caller_saved(int r) {
        return r == RAX || r == RCX || r == RDX ||
               r == RSI || r == RDI ||
               r == R8  || r == R9  || r == R11 ||
               r == R10;  // WIN_REG is caller-saved too
    }
    // The allocatable registers a C call clobbers: what every memory access with a slow path, atomic, SIMD helper and
    // interpreter step flushes and invalidates before it sets up its arguments.
    static constexpr uint16_t ALLOC_CALLER_SAVED_MASK =
        (1u << RAX) | (1u << RCX) | (1u << RDX) | (1u << RSI) | (1u << RDI) |
        (1u << R8)  | (1u << R9)  | (1u << R11);
    // Bitmask of all caller-saved host regs (used as a fast `mask` arg).
    static constexpr uint16_t CALLER_SAVED_MASK = ALLOC_CALLER_SAVED_MASK | (1u << R10);
    // vreg → x86 reg (or -1 if spilled to stack).
    int vreg_home_[4096];
    // x86 reg → vreg currently in it (or -1).
    int reg_vreg_[16];
    // vreg → dirty (needs writeback to cpu.regs[]/stack on spill/flush).
    bool vreg_dirty_[4096];
    // vreg → monotonic timestamp of last access (for LRU eviction).
    // Updated on every ensure_vreg / set_vreg_reg / alloc_reg_for /
    // force_vreg_to_reg / force_two_vregs_to call. When all alloc regs are
    // occupied, alloc_reg picks the vreg with the smallest timestamp to
    // evict — true LRU instead of the old FIFO (always evict ALLOC_REGS[0]).
    uint32_t vreg_last_use_[4096];
    // Global LRU counter — incremented on each vreg access. Wraps at 2^32
    // (takes ~4 billion accesses per block — effectively never wraps).
    uint32_t regalloc_lru_counter_ = 0;
    // Fixed RBP offsets for scratch v33+; XZR (v32) keeps the per-block lazy sentinel.
    int32_t vreg_slot_[4096];
    // Number of stack slots used.
    int num_stack_slots_ = 0;
    int32_t llsc_bucket_slot_ = 0;  // nonzero only for the paired STXR at the retry tail
    // Phase 2 loop-carried pinning (per-compile, reset at block start):
    //   arch_pin_[a]   — host reg pinned to arch GPR vreg a (0-30), -1 if not
    //                    pinned. The pinned vreg's value lives in that reg for
    //                    the WHOLE loop; STORE_REG refreshes it, the back-edge
    //                    preserves it, and body_start reuses it (no reload).
    //   pinned_host_regs_ — bitmask of host registers reserved this
    //                    compile; the allocator skips them, so they can never
    //                    be claimed by scratch vregs.
    //   keep_store_dest_  — when true, STORE_REG keeps `dest` cached after the
    //                    store (transferring the stored scratch's reg, or
    //                    refreshing the pin) so later reads of `dest` reuse the
    //                    cached value instead of reloading cpu.regs[dest].
    //                    Enabled for self-loop blocks only.
    //   tag_count_reg_ — a callee-saved pin register holding BZHI's bit count
    //                    (56) for the whole loop, or -1 (select_arch_pins).
    //                    Loaded once before the body, never stored or passed.
    int8_t   arch_pin_[32];
    uint16_t pinned_host_regs_ = 0;
    uint16_t reserved_gprs_ = 0;
    uint16_t unavailable_gprs() const { return pinned_host_regs_ | reserved_gprs_; }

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
    int8_t   tag_count_reg_ = -1;
    bool     keep_store_dest_ = false;
    // Max vreg used in this block.
    int max_vreg_ = 0;
    // Max vreg from the previous block — used to bound the array-clearing
    // in reset_block_state() so we don't zero all 4096 entries every time.
    int prev_max_vreg_ = 0;
    // ── FP register index validation ───────────────────────────────
    // FP ops (FP_BINOP, FP_UNOP, FP_F2I, FP_I2F, FP_CMP, FP_MOVI, FMADD,
    // SIMD_*) use inst.dest/src1/src2 as FP register indices (0-31).
    // A decoder or IR-translator bug could produce indices > 31, causing
    // out-of-bounds writes to the CPU struct. This check catches it.
    // Active in debug builds or with BIFROST_REGALLOC_CHECK=1.
    void check_fp_reg_index(int idx, const char* context) const;
    // ── Dirty host-reg bitmask (unique flush-reduction scheme) ───────
    // Bit `r` is set iff reg_vreg_[r] holds a dirty vreg (i.e.
    // vreg_dirty_[reg_vreg_[r]] == true). Maintained in lockstep with
    // set_vreg_reg / alloc_reg_for / evict_vreg / kill_vreg / drop_vreg /
    // clobber_host_reg / invalidate_all_vregs. Lets us do O(popcount(mask))
    // targeted flushes instead of O(max_vreg_) scans — critical for FP
    // heavy blocks where max_vreg_ can be 256+.
    //
    // Invariant:
    //   dirty_host_regs_ & (1u << r)  ⇔  reg_vreg_[r] >= 0 &&
    //                                     vreg_dirty_[reg_vreg_[r]]
    uint16_t dirty_host_regs_ = 0;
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
    // The top of a block that starts a guest memcpy/memmove/memset: a size check, then jit_native_libc, then a dynamic
    // exit when it handled the call. Emitted at the chain entry, where nothing is cached (CallHelpers.cpp).
    void emit_native_libc_entry(uint64_t start_pc, uint32_t kind);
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
    // Native LDXR/STXR/STLR (CodeGen/Integer/Atomics.cpp); false = use the helper.
    bool compile_llsc_native(const IRInst& inst);
    // FP/SIMD IR-op codegen. Called from compile_ir_inst() for the
    // FP_* and SIMD_* opcodes. Sets fp_handled_ to true if the op was
    // an FP/SIMD op (regardless of whether it ends the block), and
    // returns the "ends_block" bool. If fp_handled_ is false after
    // the call, the caller falls through to the integer switch.
    // Defined in Dispatch.cpp.
    void emit_fp_round_away(bool is_double); // XMM0 in/out; scratch XMM1/2, RAX/RCX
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
    bool compile_simd_widening_(const IRInst& inst);
    // Inline SSE/AVX2 bodies for SIMD_NATIVE_EXTRA kinds (CodeGen/Native/
    // NativeSIMDInline.cpp). The predicate is exact: the emitter succeeds
    // for every word it accepts.
    bool native_simd_inlinable(uint32_t w) const;
    bool native_simd_cache_compatible(uint32_t w) const;
    // SIMD_XTN forms the emitter encodes inline (the others call the interpreter, which the cache treats as a boundary).
    bool simd_xtn_inline(unsigned subop, unsigned esize) const;
    bool emit_native_simd_inline(const IRInst& inst);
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
    int countdown_pin_ = -1;
    int32_t countdown_slot_ = 0;
    void schedule_countdown(std::vector<IRInst>& ops);
    void emit_countdown_flags(bool guard);
    // ── Liveness-based register freeing ─────────────────────────────
    // Register mirrors need an ordered list of values to release at each
    // op. A side-exit observer can extend liveness beyond the last named
    // input, and release can rebind a value to an architectural register.
    // Without mirrors, use the original explicit inputs and last-use table.
    // Both paths exclude the destination at release, not during lookup.
    // kill_ops_ counts active IR ops in either case (zero outside emission).
    // Only the mirror path builds and reads these lists.
    std::vector<std::vector<uint16_t>> kills_per_op_;
    size_t kill_ops_ = 0;
    // Index of the IR op currently being compiled (set in
    // compile_block_ops). Lets codegen query the last-use table to
    // decide whether a source vreg is dead AFTER this op (no later reader),
    // which permits skipping the flush→reload sandwich for scratch vregs
    // already cached in the target host reg.
    size_t cur_op_index_ = 0;
    // The IR block being compiled by Lean (null elsewhere), for emitters that look at the next op.
    const std::vector<IRInst>* cur_insts_ = nullptr;
    std::vector<IRInst> ir_insts_scratch_;
    // vreg_last_use_op_[v] = index of the IR op that LAST reads scratch
    // vreg `v` as a source (src1/src2), or -1 if `v` is never read as
    // a source in this block. Carry can extend it to a side-exit observer.
    // The compile loop also uses it for the dead-scratch-dest
    // drop: a dest whose last use is at-or-before its own defining op is
    // dead immediately, so its host mapping can be dropped without a spill.
    // Exact because IR scratch vregs are block-local with unique-per-
    // definition numbers (VregAlloc monotonic).
    std::vector<int> vreg_last_use_op_ = std::vector<int>(4096, -1);
    int vreg_last_use_high_ = -1;  // the highest entry a block wrote
    // Read scratch operands from the original IR, before emitter rewrites.
    // LOAD_REG names an architectural register, not a scratch value.
    template<class Visit>
    static void visit_scratch_reads(const std::vector<IRInst>& insts, Visit visit) {
        for (size_t i = 0; i < insts.size(); ++i) {
            const IRInst& inst = insts[i];
            if (inst.op != IROp::LOAD_REG) {
                if (inst.src1 > 31 && inst.src1 < 4096) visit(inst.src1, i);
                if (inst.src2 > 31 && inst.src2 < 4096) visit(inst.src2, i);
            }
        }
    }
    // Pins and mirrors need their use lists during planning. Other blocks
    // build them only at the first eviction query. Powers Belady's-optimal
    // eviction (alloc_reg/alloc_reg_excluding): when a host reg is needed,
    // evict the cached vreg whose NEXT use is furthest in the future — dead
    // vregs (no remaining read) are evicted first since a dead eviction
    // costs at most a spill store and never a reload. For straight-line
    // basic blocks this provably minimizes reloads, unlike the old LRU
    // timestamps which can evict a hot vreg needed on the very next op.
    // Indexed by any vreg in [0, 4096). Each compile's use-scan starts with
    // reset_vreg_uses(), which empties only the lists the previous scan
    // filled (vreg_uses_touched_) and keeps their capacity; rebuilding all
    // 4096 lists per block was a measurable share of Lean compile time.
    std::vector<std::vector<uint16_t>> vreg_uses_;
    std::vector<uint16_t> vreg_uses_touched_;
    void reset_vreg_uses();
    void note_vreg_use(uint16_t v, uint16_t op_index) {
        std::vector<uint16_t>& uses = vreg_uses_[v];
        if (uses.empty()) vreg_uses_touched_.push_back(v);
        uses.push_back(op_index);
    }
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
    // ── Block-local constant tracking ────────────────────────────────
    // jit_consts_[v] = constant value of scratch vreg `v`, populated when
    // the IMM op that defines it is compiled. The IMM itself emits nothing:
    // the op that reads the constant takes it as an x86 immediate when it
    // can and the vreg is dead after it, and any other reader gets it into a
    // register from ensure_vreg, load_vreg_to_reg or the force_ pair (rematerialize_vreg).
    // Read a scratch operand only through those. Safe because IR scratch vregs are
    // allocated monotonically (VregAlloc::next++) and defined exactly once
    // per block, so a vreg keyed here is always an IMM result. Defensively
    // erased when any non-IMM op writes the same dest vreg.
    // Cleared per block in O(1) and without a hash node per constant.
    class VregConstants {
        struct Entry { uint64_t second; uint32_t block; };
        std::vector<Entry> entries_ = std::vector<Entry>(4096, Entry{0, 0});
        uint32_t block_ = 1;
    public:
        static constexpr const Entry* end() { return nullptr; }
        const Entry* find(size_t v) const { return v < entries_.size() && entries_[v].block == block_ ? &entries_[v] : nullptr; }
        size_t count(size_t v) const { return find(v) != nullptr; }
        uint64_t at(size_t v) const { return entries_.at(v).second; }
        void set(size_t v, uint64_t value) { if (v < entries_.size()) entries_[v] = {value, block_}; }
        void erase(size_t v) { if (v < entries_.size()) entries_[v].block = 0; }
        void clear() {
            if (++block_ != 0) return;
            for (Entry& e : entries_) e.block = 0;
            block_ = 1;
        }
    };
    VregConstants jit_consts_;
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
    // When a BRCOND's taken target == block start PC, an epoch poll and a
    // `je rel32` slot are emitted on the taken path (ST). make_block_entry patches it to jump directly
    // to the block body start (block_body_start_off_), creating a tight loop
    // that skips the epilogue/dispatcher/prologue.
    bool    has_selfloop_slot_ = false;
    // The callback-sentinel compare of a published MT self-loop runs once on entry, not on every iteration
    // (emit_selfloop_stop_entry_check); the back edge then emits no compare of its own.
    bool    selfloop_stop_hoisted_ = false;
    size_t  selfloop_patch_off_ = 0;     // ST: offset of the epoch poll's 6-byte `je rel32` slot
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
    // cpu.pc after its slot, so a patched edge skips it and cpu.pc is stale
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
    // ── XMM vector register cache ───────────────────
    // Lean assigns a fixed hot loop core and, under pressure, a
    // demand-allocated tail in XMM3-15. Unsupported instructions synchronize
    // locally.
    // XMM0-2 remain instruction scratch. Deferred fault guards snapshot the
    // live vector mapping; exits commit all architectural dirty values.
    static constexpr int VEC_XMM_START = 3;
    static constexpr int VEC_XMM_END   = 15;
    int  vec_cache_[32];      // vector reg → host XMM index, or -1
    int  vec_xmm_owner_[16];  // host XMM index → vector reg, or -1
    bool vec_dirty_[32];      // XMM holds newer value than cpu.v_lo/v_hi
    bool vec_valid_[32];      // reserved destinations need not contain a value yet
    bool vec_written_this_block_[32];  // pinned reg written by ANY op in this block (fp-cache pre-scan)
    bool vec_cache_active_ = false;
    bool vec_packed_fp_ = false;  // block mixes in packed FP arithmetic
    int  vec_pinned_count_ = 0;
    int  vec_pinned_[32];     // pinned vector regs, in assignment order
    // Lean keeps a stable loop core and uses the remaining XMMs on
    // demand. Loop edges reconcile the initial demand layout explicitly.
    bool vec_allocator_active_ = false;
    int vec_fixed_count_ = 0;
    int vec_entry_cache_[32]; // canonical loop-head layout, including demand values
    std::vector<uint16_t> vec_uses_[32];
    uint64_t vec_evictions_ = 0;
    uint64_t vec_reloads_ = 0;
    uint64_t vec_spills_ = 0;
    // Scalar-FP cache: the same XMM3-15 pinning machinery
    // reused for scalar FP regs (s0-s31 / d0-d31), which share cpu.v[0..31].lo
    // with NEON vectors. A block is EITHER a vec-cache block OR an fp-cache
    // block (never both — the gates are exclusive), so the pinned XMMs and
    // dirty tracking are shared. The fp cache is LO-ONLY:
    //   - prologue loads only v[vreg].lo (movsd)
    //   - v[vreg].hi is NEVER pinned; hi writes go straight to memory
    //     (every scalar FP write zeroes it except FP_MOV double which
    //     copies it, both done inline in the op codegen)
    //   - writeback stores only v[vreg].lo
    // Scalar FP regs also overlap the GPR vreg space in the allocator:
    // vregs 0-31 are guest GPRs, so the FP operands use the raw ARM reg
    // indices (0-31) directly, never allocator vregs.
    bool fp_cache_active_ = false;
    // fp_store_operand zeroed this pinned register's bits 127:64 in the current op (vector
    // cache only), so the op's fp_zero_hi emits nothing. Reset at every op.
    int fp_hi_zeroed_vreg_ = -1;
    // Returns the host XMM reg pinning guest vector `vreg`, or -1.
    int  vec_xmm(int vreg) const {
        return (vec_cache_active_ && vreg >= 0 && vreg < 32)
                   ? vec_cache_[vreg] : -1;
    }
    // Shared vector operand/effect scan admits synchronization boundaries
    // and pressure for Lean blocks.
    // Both paths retain the existing FMA3/AVX host feature requirement.
    bool vec_cache_may_enable(const IRBlock& block);
    bool vec_inst_operands(const IRInst& inst, uint32_t& reads, uint32_t& writes) const;
    struct InstructionEffects {
        uint32_t reads = 0, writes = 0;
        // Old destinations remain observable on a scalar FP cold exit even
        // when the arithmetic itself does not read them.
        uint32_t recovery_reads = 0;
        bool forward_acc = false; // scalar FMA preserves known-zero upper lanes
        bool memory_operands = false;
        uint16_t xmm_clobbers = 0;
        // Fixed host scratch belongs to the selected inline body only. A
        // guard, helper or unconverted emitter manages its own clobbers.
        uint16_t gpr_clobbers = 0;
        bool clobbers_flags = false;
    };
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
    SimdFpGuard emit_simd_fp_nan_guard(const IRInst& inst, int esize, bool q, bool mask_ready = false);
    void finish_simd_fp_guard(SimdFpGuard guard);
    // Scalar FP exceptional results: JCC sites (emit_fp_nan_check or other
    // tests, taken before the commit) reach an interpreter step that
    // emit_fp_cold_tail places after the commit.
    size_t emit_fp_nan_check(bool is_double);
    void emit_fp_cold_tail(const IRInst& inst, std::initializer_list<size_t> cold_sites);
    void emit_fp_interp_step(const IRInst& inst);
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
    // verdict relies on as a dependency of the block being compiled. Public
    // Lean compiles only; false otherwise.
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
    void materialize_flags_to_pstate(bool preserve_flags = true, bool dead = false);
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
