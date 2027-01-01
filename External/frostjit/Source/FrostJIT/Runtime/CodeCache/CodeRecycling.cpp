// CodeRecycling.cpp — reusing the shared instance's oldest code chunks instead of replacing the whole JIT.
//
// The core of a renewable FrostJIT leases its code in kCodeChunk pieces like every compiler, so each published block lies
// in one chunk. A chunk is open while its lessee writes in it and sealed once the lessee moves on. When the unused and
// freed chunks fall to a sixteenth of the capacity (at least one chunk), recycling selects the oldest sealed, unpinned
// chunks, up to an eighth of total capacity (at least one if available). retire_blocks_locked unlinks their blocks
// as it would for a code change, in slices for multithreaded code. Recycling then advances the generation epoch.
// A chunk's bytes are leased again only once every thread
// has passed that epoch (jit_generations::passed, see Generations.hpp): until then a thread may still be running the
// retired code or hold a function pointer into it. A compile that finds no chunk meanwhile interprets its block and
// tries again later; only when nothing can be freed does the old path run (interpreter fallback and a renewal).
//
// Generated code addresses Carry profiles, Lean budgets and the cells of its out-edges directly, so those are reused or
// freed with the chunk's bytes, not when its blocks are retired. The indexed side tables (code words, flag deps, register
// passing) are rebuilt from the live blocks when they have doubled since the last rebuild, and the per-pc tables (code index,
// retired pcs, edge records) forget the pcs whose code is gone.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/CodeCache/Generations.hpp"
#include "FrostJIT/Runtime/CodeCache/SpinWait.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <exception>
#include <new>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

namespace arm64emu {

// Called when the instance becomes renewable, before its first compile: the core takes chunk 0 as its first lease.
void FrostJIT::start_code_recycling() {
    if (core_ != this || recycles_code_ || !code_buf_ || code_buf_used_ ||
        code_next_lease_.load(std::memory_order_relaxed) || code_buf_limit_ < 2 * kCodeChunk)
        return;
    std::lock_guard<std::mutex> lease(lease_mutex_);
    code_chunks_.resize(code_buf_limit_ / kCodeChunk);
    // Never switch a live ring. Allocation failure simply keeps the embedded history.
    if (dbg().jit_large_retire_ring && !retire_head_.load(std::memory_order_relaxed))
        large_retire_ring_.reset(new (std::nothrow) std::atomic<uint64_t>[LARGE_RETIRE_RING]{});
    code_next_lease_.store(kCodeChunk, std::memory_order_relaxed);
    code_lease_end_ = kCodeChunk;
    code_chunks_[0].state = CodeChunk::Open;
    recycles_code_ = true;
}

// The cold stubs every block jumps to are never recycled.
void FrostJIT::pin_code_range(size_t start, size_t end) {
    if (!recycles_code_ || end <= start) return;
    std::lock_guard<std::mutex> lease(lease_mutex_);
    for (size_t c = start / kCodeChunk; c <= (end - 1) / kCodeChunk && c < code_chunks_.size(); ++c)
        code_chunks_[c].pinned = true;
    cold_stubs_range_ = {start, end - start};
}

void FrostJIT::seal_code_chunk_locked(size_t chunk) {
    if (chunk >= code_chunks_.size() || code_chunks_[chunk].state != CodeChunk::Open) return;
    code_chunks_[chunk].state = CodeChunk::Sealed;
    if (!code_chunks_[chunk].pinned) sealed_chunks_.push_back(static_cast<uint32_t>(chunk));
}

// A freed chunk for a lease, finishing the draining batch first if every thread has passed it.
bool FrostJIT::reuse_code_chunk_locked(size_t& start) {
    if (free_chunks_.empty() && !draining_chunks_.empty() &&
        jit_generations::passed(code_chunks_[draining_chunks_.front()].drain_epoch))
        finish_drain_locked();
    if (free_chunks_.empty()) return false;
    // Reset only the leased chunk. Poisoning the entire batch (64 MiB at the default
    // budget) here would turn the first safe lease into another multi-millisecond stall.
    // Unclaimed chunks keep all their metadata and fault sites until their own reset.
    const uint32_t c = free_chunks_.back();
    free_chunks_.pop_back();
    start = static_cast<size_t>(c) * kCodeChunk;
    CodeChunk& chunk = code_chunks_[c];
    free_carry_profiles_.insert(free_carry_profiles_.end(), chunk.profiles.begin(), chunk.profiles.end());
    free_lean_budgets_.insert(free_lean_budgets_.end(), chunk.budgets.begin(), chunk.budgets.end());
    if (!chunk.edges.empty()) has_reclaimed_edges_ = true;
    for (MtEdge* edge : chunk.edges) edge->reclaimed = true;
    chunk.pcs.clear();
    chunk.profiles.clear();
    chunk.budgets.clear();
    chunk.edges.clear();
    // Its fault sites go with its code; no thread can fault there now.
    if (fault_chunks_ && c < fault_chunk_count()) fault_chunks_[c].count.store(0, std::memory_order_release);
    // Without W^X, fill with INT3 to help catch stale jumps into bytes not yet overwritten.
    if (!wex_enabled_) std::memset(code_buf_ + start, 0xCC, kCodeChunk);
    recycle_chunks.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The epoch cleared the whole batch. Free means eligible for reset, not already reset.
void FrostJIT::finish_drain_locked() {
    for (uint32_t c : draining_chunks_) {
        code_chunks_[c].state = CodeChunk::Free;
        free_chunks_.push_back(c);
    }
    draining_chunks_.clear();
    // Discard any cached miss left by a compiler that interpreted while it waited.
    if (recycle_waited_) {
        recycle_waited_ = false;
        invalidate_dispatch_cache(5);
    }
}

// Under the table lock, as every publication is: the block's chunk learns its pc and the objects its code addresses.
void FrostJIT::note_chunk_publication(uint64_t pc, const BlockEntry& entry, FrostJIT& compiler) {
    const size_t c = entry.fn ? code_chunk_of(reinterpret_cast<const void*>(entry.fn)) : SIZE_MAX;
    if (c == SIZE_MAX) return;
    CodeChunk& chunk = code_chunks_[c];
    chunk.pcs.push_back(pc);
    // Taken from the compiler, so that a later publication without a compile (a disk-cache install) cannot record them twice.
    if (compiler.carry_profile_) chunk.profiles.push_back(compiler.carry_profile_);
    if (compiler.lean_budget_) chunk.budgets.push_back(compiler.lean_budget_);
    if (compiler.loop_ticks_) chunk.budgets.push_back(compiler.loop_ticks_);
    compiler.carry_profile_ = nullptr;
    compiler.lean_budget_ = nullptr;
    compiler.loop_ticks_ = nullptr;
}

// Under the exclusive table lock, from retire_blocks_locked: the retired block's out-edges leave their targets' lists and
// wait in its chunk until the chunk's bytes are reused (recorded code there still loads their words).
void FrostJIT::note_chunk_retirement(const BlockEntry& entry) {
    const size_t c = entry.fn && entry.edges ? code_chunk_of(reinterpret_cast<const void*>(entry.fn)) : SIZE_MAX;
    if (c == SIZE_MAX) return;
    CodeChunk& chunk = code_chunks_[c];
    for (MtEdge* edge = entry.edges; edge; edge = edge->next_out) {
        if (edge->prev_link) {
            std::lock_guard<std::mutex> lock(mt_targets_.mutex_of(edge->target_pc));
            edge->unlink_in();
        }
        chunk.edges.push_back(edge);
    }
}

CarryProfile* FrostJIT::new_carry_profile() {
    if (core_->recycles_code_) {
        const auto lease = core_->lock_leases();
        if (!core_->free_carry_profiles_.empty()) {
            CarryProfile* profile = core_->free_carry_profiles_.back();
            core_->free_carry_profiles_.pop_back();
            profile->~CarryProfile();
            return new (profile) CarryProfile();
        }
    }
    carry_profiles_.emplace_back();
    core_->carry_profiled.fetch_add(1, std::memory_order_relaxed);
    return &carry_profiles_.back();
}

int32_t* FrostJIT::new_lean_budget() {
    if (core_->recycles_code_) {
        const auto lease = core_->lock_leases();
        if (!core_->free_lean_budgets_.empty()) {
            int32_t* budget = core_->free_lean_budgets_.back();
            core_->free_lean_budgets_.pop_back();
            return budget;
        }
    }
    lean_budgets_.push_back(0);
    core_->lean_budgeted.fetch_add(1, std::memory_order_relaxed);
    return &lean_budgets_.back();
}

// Below 4 MiB of code, compilers use up the last spare chunk while a round makes way for them: there it finishes its slices.
static constexpr size_t kPatientChunks = 16;

// Whether the recycler should end its hold of the table lock early. A thread that translates takes the lock twice per block, so
// a slice's length would be added to every translation twice for as long as the round lasts.
bool FrostJIT::table_wanted() const {
    return table_waiters_.load(std::memory_order_relaxed) && code_chunks_.size() >= kPatientChunks;
}

// Unlocking alone can leave a waiter behind every hold. Let the threads that wait now go first, but not those that come after
// them, so that recycling keeps moving under continuous publication.
void FrostJIT::yield_to_table_waiters() {
    const unsigned waiting = table_waiters_.load(std::memory_order_relaxed);
    if (!waiting) return;
    if (code_chunks_.size() < kPatientChunks) {
        std::this_thread::yield();
        return;
    }
    const unsigned turns = table_turns_.load(std::memory_order_relaxed);
    auto had_their_turn = [&] {
        return !table_waiters_.load(std::memory_order_relaxed) || table_turns_.load(std::memory_order_relaxed) - turns >= waiting;
    };
    // Waking a waiting reader or compiler typically takes less than a Linux sleep quantum.
    if (spin_until(kSpinLimit, had_their_turn)) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
    do {
        std::this_thread::sleep_for(kSpinLimit);
    } while (!had_their_turn() && std::chrono::steady_clock::now() < until);
}

// The requesting thread can hold a function from this generation. Return it to the dispatcher;
// never acknowledge the fence on its behalf. A single MT worker owns the entire batch, including
// its post-fence metadata pass. ST (W^X) and a failed thread creation keep the synchronous path.
void FrostJIT::recycle_code_chunks() {
    std::unique_lock<std::mutex> lock(recycler_mutex_);
    if (recycler_stop_ || retired() || !recycler_wanted()) return;
    if (mt_active() && !recycler_started_ && !recycler_busy_) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setstacksize(&attr, 512 * 1024);
            // A process signal caught here would queue a guest signal without interrupting
            // a guest syscall. Block asynchronous signals before creation, not in run_recycler:
            // the new thread inherits this mask. Keep host fault and abort handling intact.
            sigset_t blocked, saved;
            sigfillset(&blocked);
            for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS, SIGABRT})
                sigdelset(&blocked, sig);
            if (pthread_sigmask(SIG_BLOCK, &blocked, &saved) == 0) {
                recycler_started_ = pthread_create(&recycler_thread_, &attr, [](void* p) -> void* {
                    static_cast<FrostJIT*>(p)->run_recycler();
                    return nullptr;
                }, this) == 0;
                if (pthread_sigmask(SIG_SETMASK, &saved, nullptr) != 0) std::terminate();
            }
            pthread_attr_destroy(&attr);
        }
    }
    if (recycler_started_) {
        recycler_wake_.notify_one();
        return;
    }
    code_pages_wanted_.store(false, std::memory_order_relaxed);  // without a worker the compilers meet the pages themselves
    if (recycler_busy_ || !recycle_wanted()) return;
    recycler_busy_ = true;
    lock.unlock();
    run_recycle_round();
    lock.lock();
    recycler_busy_ = false;
    recycler_wake_.notify_all();
}

// Writes to the next huge pages. Nothing is locked: a compiler may be writing there too, so the byte keeps its value, and a fork
// needs no page that is missing. Not MADV_POPULATE_WRITE, which can hold the address space's lock all that time.
void FrostJIT::prepare_code_pages() {
    const auto base = reinterpret_cast<uintptr_t>(code_buf_);
    while (!recycler_stop_) {
        const size_t used = code_next_lease_.load(std::memory_order_relaxed);
        const size_t ready = code_pages_ready_.load(std::memory_order_relaxed);
        if (ready >= std::min(code_buf_limit_, used + code_pages_ahead(used))) return;
        const size_t page = ((base + ready + kHugePage - 1) & ~(kHugePage - 1)) - base;
        if (page < code_buf_limit_) std::atomic_ref<uint8_t>(code_buf_[page]).fetch_or(0, std::memory_order_relaxed);
        code_pages_ready_.store(page + kHugePage, std::memory_order_relaxed);
    }
}

void FrostJIT::run_recycler() {
    std::unique_lock<std::mutex> lock(recycler_mutex_);
    for (;;) {
        recycler_wake_.wait(lock, [&] { return recycler_stop_ || recycler_wanted(); });
        if (recycler_stop_ || retired()) return;
        if (!recycle_wanted()) {
            code_pages_wanted_.store(false, std::memory_order_relaxed);
            lock.unlock();  // and not busy: a fork doesn't wait for it, and stop_recycler joins this thread before the buffer goes
            prepare_code_pages();
            lock.lock();
            continue;
        }
        recycler_busy_ = true;
        lock.unlock();
        run_recycle_round();
        lock.lock();
        recycler_busy_ = false;
        recycler_wake_.notify_all();
    }
}

// Never join under a compiler, table or lease lock. Only final teardown can abandon partial
// work: the reaper after quiescence, destruction, or exec after joining the other guests.
// Exec can coincide with a generation being reaped; let only one caller perform the join.
void FrostJIT::stop_recycler() {
    std::unique_lock<std::mutex> lock(recycler_mutex_);
    if (!recycler_stop_.exchange(true) && recycler_started_) {
        recycler_wake_.notify_all();
        lock.unlock();
        if (pthread_join(recycler_thread_, nullptr) != 0) std::terminate();
        lock.lock();
        recycler_started_ = false;
        recycler_wake_.notify_all();
    } else {
        recycler_wake_.wait(lock, [&] { return !recycler_started_ && !recycler_busy_; });
    }
}

// The retired blocks' predecessors no longer jump to them, but a CPU may still hold those jumps as it fetched them earlier. Only a
// serializing instruction on that CPU drops them for certain, and the epoch fence that follows runs none. Without this call (an old kernel, a
// sandbox) the fence is all there is: each thread then goes through a dispatch in C++, which is far longer than a pipeline.
static void drop_stale_instructions() {
    constexpr int kSyncCore = 1 << 5, kRegisterSyncCore = 1 << 6;
    if (::syscall(SYS_membarrier, kSyncCore, 0, 0) == 0 || errno != EPERM) return;
    if (::syscall(SYS_membarrier, kRegisterSyncCore, 0, 0) == 0) (void)::syscall(SYS_membarrier, kSyncCore, 0, 0);
}

void FrostJIT::run_recycle_round() {
    if (!recycle_wanted_.exchange(false, std::memory_order_relaxed)) return;
    // The scheduler excludes other rounds, fork and teardown. Each slice excludes a serialized
    // compiler through its staged publication; a parallel compiler needs only the table lock.
    struct Compaction {
        FrostJIT& jit;
        bool wanted = false;
        ~Compaction() { if (wanted) jit.finish_compaction(); }
    } compaction{*this};
    const size_t total = code_chunks_.size();
    std::vector<uint32_t> batch;
    std::vector<bool> in_batch;
    std::vector<uint64_t> victims;
    {
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        std::lock_guard<std::mutex> lease(lease_mutex_);
        if (retired() || released_.load(std::memory_order_relaxed) || !code_buf_) return;
        if (!draining_chunks_.empty()) {
            // The lease path asks again; one batch drains at a time.
            if (!jit_generations::passed(code_chunks_[draining_chunks_.front()].drain_epoch)) return;
            finish_drain_locked();
        }
        const size_t next = code_next_lease_.load(std::memory_order_relaxed);
        const size_t left = free_chunks_.size() + (next < code_buf_limit_ ? (code_buf_limit_ - next) / kCodeChunk : 0);
        if (left <= std::max<size_t>(1, total / 16)) {
            while (batch.size() < std::max<size_t>(1, total / 8) && !sealed_chunks_.empty()) {
                const uint32_t c = sealed_chunks_.front();
                sealed_chunks_.pop_front();
                if (code_chunks_[c].state == CodeChunk::Sealed && !code_chunks_[c].pinned) batch.push_back(c);
            }
        }
        if (batch.empty()) {
            compaction.wanted = side_tables_due_locked();
            return;
        }
        // The batch has left the sealed list and is not draining yet: a compile that finds no chunk meanwhile must wait, not renew.
        recycling_now_ = true;
    }
    // No compiler can publish into a sealed chunk or lease this batch before the fence.
    // Invalidations may add edges, but never edit these chunks' pc lists. Allocate and copy
    // the (sometimes million-byte) list without stopping table users.
    in_batch.assign(total, false);
    size_t candidates = 0;
    for (uint32_t c : batch) candidates += code_chunks_[c].pcs.size();
    victims.reserve(candidates);
    for (uint32_t c : batch) {
        in_batch[c] = true;
        victims.insert(victims.end(), code_chunks_[c].pcs.begin(), code_chunks_[c].pcs.end());
    }
    // Only the local copy is sorted. Each slice rechecks that its candidates still belong to this batch.
    std::sort(victims.begin(), victims.end());
    victims.erase(std::unique(victims.begin(), victims.end()), victims.end());
    BIFROST_INSTANT("code cache recycling: oldest chunks retired");
    BIFROST_ZONE("code cache recycling");
    // Retired under the table lock a slice at a time, less when a thread waits for it: a batch is an eighth of the cache (about
    // 250,000 blocks of a 512 MiB one, at about 0.6 us each). Single-thread code retires in one go: no other thread waits, and
    // each retire_blocks_locked call toggles W^X on the whole buffer.
    const size_t slice = mt_active() ? kRetireSlice : victims.size(), step = mt_active() ? kRetireStep : victims.size();
    size_t retired_blocks = 0;
    std::vector<uint64_t> part;
    std::vector<std::pair<uint64_t, std::vector<uint64_t>>> predecessors;
    for (size_t i = 0; i < victims.size();) {
        if (recycler_stop_) return;
        yield_to_table_waiters();
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        BIFROST_ZONE("retire slice");
        const size_t slice_end = std::min(i + slice, victims.size());
        do {
            part.clear();
            for (const size_t end = std::min(i + step, slice_end); i < end; ++i) {
                const auto it = blocks_.find(victims[i]);
                if (it == blocks_.end()) continue;
                // Checked under this hold of the lock: another thread may have retired the block since, and a new translation at
                // its pc lies in an open chunk, outside the batch. A block that a diagnostic demoted in place (BIFROST_HANG_WATCHDOG,
                // hot_interp in Dispatch.cpp) lost its fn but not its predecessors' chain slots into the batch: it goes too.
                const BlockEntry& e = it->second;
                const size_t c = e.fn ? code_chunk_of(reinterpret_cast<const void*>(e.fn)) : SIZE_MAX;
                if (e.fn ? c != SIZE_MAX && in_batch[c] : e.interp_only) part.push_back(victims[i]);
            }
            if (part.empty()) continue;
            // Single-thread chaining finds a retranslation's predecessors in back_refs_, which the retirement erases.
            predecessors.clear();
            for (uint64_t pc : part)
                if (const auto refs = back_refs_.find(pc); refs != back_refs_.end()) predecessors.emplace_back(pc, refs->second);
            retire_blocks_locked(part);
            for (auto& kept : predecessors) restore_back_refs(kept.first, std::move(kept.second));
            retired_blocks += part.size();
        } while (i < slice_end && !table_wanted());
    }
    if (recycler_stop_) return;
    drop_stale_instructions();
    yield_to_table_waiters();
    std::lock_guard<std::mutex> compiling(compile_mutex_);
    std::unique_lock<std::shared_mutex> table(blocks_mutex_);
    std::lock_guard<std::mutex> lease(lease_mutex_);
    // A direct call recorded in a retired chunk would later be patched into reused bytes. Nothing is emitted into a sealed
    // chunk, so no record there appeared between the slices.
    auto purge = [&](auto& sites, auto slot_of) {
        for (auto it = sites.begin(); it != sites.end();) {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& s) { return in_batch[slot_of(s) / kCodeChunk]; }), v.end());
            it = v.empty() ? sites.erase(it) : std::next(it);
        }
    };
    {
        BIFROST_ZONE("purge call sites");
        purge(pending_call_sites_, [](size_t s) { return s; });
        purge(direct_call_sites_, [](const std::pair<size_t, size_t>& s) { return s.first; });
    }
    const uint64_t epoch = jit_generations::fence();
    for (uint32_t c : batch) {
        code_chunks_[c].state = CodeChunk::Draining;
        code_chunks_[c].drain_epoch = epoch;
    }
    draining_chunks_ = std::move(batch);
    drain_started_ = std::chrono::steady_clock::now();
    recycling_now_ = false;
    recycle_rounds.fetch_add(1, std::memory_order_relaxed);
    recycle_blocks.fetch_add(retired_blocks, std::memory_order_relaxed);
    compaction.wanted = side_tables_due_locked();
}

bool FrostJIT::side_tables_due_locked() const {
    const size_t tables = code_words_.size() + flag_dep_table_.size() + reg_pass_.size() + reg_stubs_.size() + mt_edges_.size();
    return tables >= 2 * std::max<size_t>(side_tables_after_compaction_, size_t{1} << 16);
}

void FrostJIT::finish_compaction() {
    if (recycler_stop_) return;
    compact_side_tables();
    if (recycler_stop_) return;
    // A record the sweep erases has no edge, no block and a `touched` older than the epoch every thread has passed, so no compile
    // holds it; the sweep takes each record's own mutex and needs no more (Source/FrostJIT/AGENTS.md).
    {
        BIFROST_ZONE("compact: sweep edge targets");
        recycle_records_swept.fetch_add(sweep_edge_targets(), std::memory_order_relaxed);
    }
    // The code index lists a retired pc until its granules are visited; the index belongs to the table lock, taken for
    // kPruneSlicePages pages at most. A block published meanwhile is in blocks_ when the lock is next held, so it is kept.
    BIFROST_ZONE("compact: prune code index");
    for (uint64_t at = 0; at != UINT64_MAX;) {
        if (recycler_stop_) return;
        yield_to_table_waiters();
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        BIFROST_ZONE("prune code index slice");
        size_t pages = 0;
        do {
            at = code_index_.visit_pages(at, kPruneStepPages, [&](uint64_t pc) { return blocks_.count(pc) != 0; });
        } while (at != UINT64_MAX && (pages += kPruneStepPages) < kPruneSlicePages && !table_wanted());
    }
}

// The active recycler owns the previous bank until the last slice. All compilers may
// publish, and invalidations may erase or replace entries, between these slices.
void FrostJIT::compact_side_tables() {
    BIFROST_ZONE("compact side tables");
    auto old = std::make_unique<PreviousTables>();
    decltype(retired_pcs_) retired;
    size_t edges_to_visit = 0;
    if (recycler_stop_) return;
    yield_to_table_waiters();
    {
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        std::lock_guard<std::mutex> lease(lease_mutex_);
        code_words_.swap(old->words);
        flag_dep_table_.swap(old->deps);
        reg_pass_.swap(old->passes);
        reg_stubs_.swap(old->stubs);
        previous_tables_ = std::move(old);
        side_bank_ = !side_bank_;
        retired_pcs_.swap(retired);
        if (has_reclaimed_edges_) {
            edges_to_visit = mt_edges_.size();
            has_reclaimed_edges_ = false;
        }
    }
    // Visit bounded ranges of buckets rather than retaining a node or iterator across an unlock.
    // New publications and replacements, and entries revisited after a rehash, are already current.
    const PreviousTables& source = *previous_tables_;
    auto migrate = [&](BlockEntry& e) {
        if (e.side_bank == side_bank_) return;
        if (e.code_words_count)
            e.code_words_off = static_cast<uint32_t>(code_words_.append_run(&source.words[e.code_words_off], e.code_words_count));
        if (e.flag_deps_count) {
            const auto offset = static_cast<uint32_t>(flag_dep_table_.size());
            for (unsigned i = 0; i < e.flag_deps_count; ++i) {
                FlagDep dep = source.deps[e.flag_deps_off + i];
                if (dep.words_off != UINT32_MAX)
                    dep.words_off = static_cast<uint32_t>(code_words_.append_run(&source.words[dep.words_off], dep.count));
                flag_dep_table_.push_back(dep);
            }
            e.flag_deps_off = offset;
        }
        if (e.reg_pass) {
            RegPass pass = source.passes[e.reg_pass - 1];
            const auto offset = static_cast<uint32_t>(reg_stubs_.size());
            for (unsigned i = 0; i < pass.stub_count; ++i) reg_stubs_.push_back(source.stubs[pass.stub_first + i]);
            pass.stub_first = offset;
            e.reg_pass = add_reg_pass(pass);
        }
        e.side_bank = side_bank_;
    };
    for (size_t shard = 0; shard < decltype(blocks_)::shard_count; ++shard) {
        size_t bucket = 0, count = 0;
        bool more;
        do {
            if (recycler_stop_) return;
            yield_to_table_waiters();
            std::lock_guard<std::mutex> compiling(compile_mutex_);
            std::unique_lock<std::shared_mutex> table(blocks_mutex_);
            BIFROST_ZONE("compact side table slice");
            // Keep several independent cold hash nodes in flight while copying out their metadata.
            constexpr size_t width = 32;
            BlockEntry* pending[width];
            size_t visited = 0;
            do {
                size_t n = 0;
                more = blocks_.visit_buckets(shard, bucket, count, kMigrateStep, [&](BlockEntry& e) {
                    if (n >= width) migrate(*pending[n % width]);
                    __builtin_prefetch(&e.code_words_off);
                    __builtin_prefetch(&e.side_bank);
                    pending[n++ % width] = &e;
                });
                for (size_t i = n - std::min(n, width); i < n; ++i) migrate(*pending[i % width]);
            } while (more && (visited += kMigrateStep) < kMigrateSlice && !table_wanted());
        } while (more);
    }
    // Only reclaimed cells may be freed; generated code holds the cell, not its owning slot.
    // Walk backwards through the original prefix. A tail moved into a hole is already checked
    // or newly published. A concurrent drain sets has_reclaimed_edges_ for the next round.
    while (edges_to_visit) {
        if (recycler_stop_) return;
        yield_to_table_waiters();
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        std::lock_guard<std::mutex> lease(lease_mutex_);
        BIFROST_ZONE("compact edge slice");
        const size_t stop = edges_to_visit - std::min(edges_to_visit, kEdgeSlice);
        do {
            for (const size_t end = edges_to_visit - std::min(edges_to_visit - stop, kEdgeStep); edges_to_visit > end;) {
                auto& edge = mt_edges_[--edges_to_visit];
                if (edge && !edge->reclaimed) continue;
                const size_t last = mt_edges_.size() - 1;
                edge.swap(mt_edges_[last]);
                mt_edges_.truncate(last);
            }
        } while (edges_to_visit > stop && !table_wanted());
        mt_edges_.release_unused_segments();
    }
    if (recycler_stop_) return;
    yield_to_table_waiters();
    {
        std::lock_guard<std::mutex> compiling(compile_mutex_);
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        old = std::move(previous_tables_);
        side_tables_after_compaction_ = code_words_.size() + flag_dep_table_.size() + reg_pass_.size() + reg_stubs_.size() + mt_edges_.size();
        recycle_compactions.fetch_add(1, std::memory_order_relaxed);
    }
    // Both the old backing segments and retired-pc nodes are freed after releasing the table.
}

// A record goes when nothing needs it: no edge links to it, no block is published at it, and no compile can still hold it. A
// compile finds its records after its thread's last dispatch boundary and publishes or gives up before the next one, and a
// thread parked in a syscall is not compiling (Generations.hpp), so once every thread has passed an epoch after `touched`,
// the compiles that found the record have ended. A compile that asks for the pc later makes a new record.
size_t FrostJIT::sweep_edge_targets() {
    const uint64_t passed = jit_generations::passed_epoch();
    return mt_targets_.erase_if([&](uint64_t, const EdgeTarget& target) {
        return !target.in && !target.block && target.touched < passed;
    });
}

}  // namespace arm64emu
