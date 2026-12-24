// DispatchCaches.hpp — what lets a thread find a block's code without the table lock.
//
// Three caches per thread, all copies of blocks_: the last block, a two-way inline cache (run_block) and the indirect-branch table that
// generated code reads itself. A JIT revokes entries by publishing each retired pc in a ring, or everything by a new generation; a
// thread catches up at its next dispatch (sync_local_caches).
#pragma once
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
namespace arm64emu {
struct CPU;
class ExecutionContext;
struct DispatchCaches {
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
    static thread_local const DispatchCaches* tls_cache_owner_;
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
        // So does a single-thread loop, if this is a helper that it called.
        if (st_code_running_) poll_page_.arm();
    }
    PollPage poll_page_;
    // Single-thread code is on the stack. Its thread is the only one that uses this.
    bool st_code_running_ = false;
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
        IblEntry* e = table->slot(pc);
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
    // Brings this thread's caches up to date with this JIT. True when they had to be emptied.
    bool sync_local_caches() {
        drain_retired_pcs(retire_head_.load(std::memory_order_acquire));
        const uint64_t generation = cache_generation_.load(std::memory_order_acquire);
        if (tls_cache_owner_ == this && tls_cache_generation_ == generation) return false;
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
        return true;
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
    static constexpr uint8_t IBL_FOLD_SHIFT = 16;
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
        // The slot the generated probe reads (emit_indirect_branch_probe computes the same). Libraries are mapped at
        // aligned addresses, so targets in two of them often agree in every bit the mask keeps: bits 16 and up, which
        // tell the libraries apart, are folded in.
        IblEntry* slot(uint64_t pc) {
            const uint32_t low = static_cast<uint32_t>(pc);
            return &entries[((low ^ (low >> IBL_FOLD_SHIFT)) & pc_mask) >> 2];
        }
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
    // Record a dispatched block's chain-skip entry. Only this thread reads
    // the table, and only from generated code it runs itself.
    void ibl_note(uint64_t pc, uint64_t (*chain)(CPU*, ExecutionContext*)) {
        IblTable* table = tls_ibl_.get();
        if (!chain || !table) return;
        IblEntry* e = table->slot(pc);
        if (e->pc != pc && e->pc != ~0ULL && ++table->replaced > table->mask &&
            table->mask + 1 < IBL_MAX_ENTRIES) {
            table->resize(static_cast<uint32_t>(table->mask + 1) * 4);
            e = table->slot(pc);
        }
        e->entry = reinterpret_cast<uint64_t>(chain);
        e->pc = pc;
    }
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
};
} // namespace arm64emu
