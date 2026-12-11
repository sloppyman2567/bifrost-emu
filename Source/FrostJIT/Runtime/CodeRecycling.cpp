// CodeRecycling.cpp — reusing the shared instance's oldest code chunks instead of replacing the whole JIT.
//
// The core of a renewable FrostJIT leases its code in kCodeChunk pieces like every compiler, so each published block lies
// in one chunk. A chunk is open while its lessee writes in it and sealed once the lessee moves on. When the unused and
// freed chunks fall to a sixteenth of the budget, recycle_code_chunks retires the blocks of the oldest eighth of the sealed
// chunks with retire_blocks_locked (the same unlinking a code change gets: chain slots, edges, direct calls and every
// thread's dispatch caches), a slice at a time in multithreaded code, and advances the generation epoch. A chunk's bytes are leased again only once every thread
// has passed that epoch (jit_generations::passed, see Generations.hpp): until then a thread may still be running the
// retired code or hold a function pointer into it. A compile that finds no chunk meanwhile interprets its block and
// tries again later; only when nothing can be freed does the old path run (interpreter fallback and a renewal).
//
// Generated code addresses Carry profiles, Lean budgets and the cells of its out-edges directly, so those are reused or
// freed with the chunk's bytes, not when its blocks are retired. The indexed side tables (code words, flag deps, register
// passing) are rebuilt from the live blocks when they have doubled since the last rebuild, and the per-pc tables (code index,
// retired pcs, edge records) forget the pcs whose code is gone.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Generations.hpp"
#include "FrostJIT/Runtime/SpinWait.hpp"
#include "System/Core/TracyProfile.hpp"
#include <algorithm>
#include <cstring>
#include <new>
#include <thread>

namespace arm64emu {

// Called when the instance becomes renewable, before its first compile: the core takes chunk 0 as its first lease.
void FrostJIT::start_code_recycling() {
    if (core_ != this || recycles_code_ || !code_buf_ || code_buf_used_ ||
        code_next_lease_.load(std::memory_order_relaxed) || code_buf_limit_ < 2 * kCodeChunk)
        return;
    std::lock_guard<std::mutex> lease(lease_mutex_);
    code_chunks_.resize(code_buf_limit_ / kCodeChunk);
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
    start = static_cast<size_t>(free_chunks_.back()) * kCodeChunk;
    free_chunks_.pop_back();
    return true;
}

// No thread can run the draining batch's code any more: its bytes and what that code addressed can be reused.
void FrostJIT::finish_drain_locked() {
    for (uint32_t c : draining_chunks_) {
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
        // A jump that was missed by the unlinking traps here instead of running whatever is emitted next.
        if (!wex_enabled_) std::memset(code_buf_ + static_cast<size_t>(c) * kCodeChunk, 0xCC, kCodeChunk);
        chunk.state = CodeChunk::Free;
        free_chunks_.push_back(c);
    }
    recycle_chunks.fetch_add(draining_chunks_.size(), std::memory_order_relaxed);
    draining_chunks_.clear();
    recycle_pending_.store(false, std::memory_order_relaxed);
    // A compile that waited left a null translation in its thread's dispatch caches: drop them.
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
    compiler.carry_profile_ = nullptr;
    compiler.lean_budget_ = nullptr;
}

// Under the exclusive table lock, from retire_blocks_locked: the retired block's out-edges leave their targets' lists and
// wait in its chunk until the chunk's bytes are reused (generated code there still loads their cells).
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

FrostJIT::CarryProfile* FrostJIT::new_carry_profile() {
    if (core_->recycles_code_) {
        std::lock_guard<std::mutex> lease(core_->lease_mutex_);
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
        std::lock_guard<std::mutex> lease(core_->lease_mutex_);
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

// Unlocking alone can leave a sleeping writer behind every slice: the recycler is
// already running and takes the lock again before the writer wakes. Give those
// writers a turn, but keep recycling moving even under continuous publication.
void FrostJIT::yield_to_table_writers() {
    if (!waiting_writers_.load(std::memory_order_relaxed)) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
    do {
        // Allow a woken compiler to finish publishing and look up its successor.
        std::this_thread::sleep_for(kSpinLimit);
    } while (waiting_writers_.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < until);
}

void FrostJIT::recycle_code_chunks() {
    // A compiler can request another round while one is in progress. Don't queue
    // behind the entire round. Leave the request set for the next translation.
    if (!recycle_wanted()) return;
    std::unique_lock<std::mutex> compiling(compile_mutex_, std::try_to_lock);
    if (!compiling || !recycle_wanted_.exchange(false, std::memory_order_relaxed)) return;
    // Held for the whole round: no compile runs on the core, rounds do not overlap, and the reaper cannot release the
    // instance between slices (release_resources takes this lock first). Parallel compilers need only the table lock.
    // After the rebuild's exclusive hold is over (declared after `compiling`, before the table and lease locks, so it runs
    // between them): the steps of a compaction that need no lock held for the whole cache.
    struct AfterCompaction {
        FrostJIT& jit;
        bool rebuilt = false;
        ~AfterCompaction() { if (rebuilt) jit.finish_compaction(); }
    } after_compaction{*this};
    const size_t total = code_chunks_.size();
    std::vector<uint32_t> batch;
    std::vector<bool> in_batch;
    std::vector<uint64_t> victims;
    {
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
            after_compaction.rebuilt = compact_side_tables_if_grown_locked();
            return;
        }
        in_batch.assign(total, false);
        for (uint32_t c : batch) {
            in_batch[c] = true;
            victims.insert(victims.end(), code_chunks_[c].pcs.begin(), code_chunks_[c].pcs.end());
        }
        // The batch has left the sealed list and is not draining yet: a compile that finds no chunk meanwhile must wait, not renew.
        recycling_now_ = true;
    }
    // Only the local copy is sorted. Each slice rechecks that its candidates still belong to this batch.
    std::sort(victims.begin(), victims.end());
    victims.erase(std::unique(victims.begin(), victims.end()), victims.end());
    BIFROST_INSTANT("code cache recycling: oldest chunks retired");
    BIFROST_ZONE("code cache recycling");
    // Retired under the table lock a slice at a time: a batch is an eighth of the cache (about 250,000 blocks of a 512 MiB
    // one, at about 0.6 us each), and every thread that publishes waits while the lock is held. Single-thread code retires
    // in one go: no other thread waits, and each retire_blocks_locked call toggles W^X on the whole buffer.
    const size_t slice = mt_active() ? kRetireSlice : victims.size();
    size_t retired_blocks = 0;
    std::vector<uint64_t> part;
    std::vector<std::pair<uint64_t, std::vector<uint64_t>>> predecessors;
    for (size_t i = 0; i < victims.size();) {
        yield_to_table_writers();
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        BIFROST_ZONE("retire slice");
        part.clear();
        const size_t end = std::min(i + slice, victims.size());
        for (; i < end; ++i) {
            const auto it = blocks_.find(victims[i]);
            if (it == blocks_.end()) continue;
            // Checked under this slice's lock: another thread may have retired the block since, and a new translation at its
            // pc lies in an open chunk, outside the batch. A block that a diagnostic demoted in place (BIFROST_HANG_WATCHDOG,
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
    }
    yield_to_table_writers();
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
    after_compaction.rebuilt = compact_side_tables_if_grown_locked();
}

bool FrostJIT::compact_side_tables_if_grown_locked() {
    const size_t tables = code_words_.size() + flag_dep_table_.size() + reg_pass_.size() + reg_stubs_.size() + mt_edges_.size();
    if (tables < 2 * std::max<size_t>(side_tables_after_compaction_, size_t{1} << 16)) return false;
    compact_side_tables_locked();
    return true;
}

// The rest of a compaction, after its exclusive hold. Neither step uses the tables the rebuild rebased, and each is proportional
// to the whole cache: at 262,000 live blocks the rebuild took 126 ms under the exclusive table lock, 23 ms of that pruning the
// code index and 44 ms sweeping edge records, which stalled every thread that publishes or looks a block up.
void FrostJIT::finish_compaction() {
    // A record the sweep erases has no edge, no block and a `touched` older than the epoch every thread has passed, so no compile
    // holds it; the sweep takes each record's own mutex and needs no more (Source/FrostJIT/AGENTS.md).
    {
        BIFROST_ZONE("compact: sweep edge targets");
        recycle_records_swept.fetch_add(sweep_edge_targets(), std::memory_order_relaxed);
    }
    // The code index lists a retired pc until its granules are visited; the index belongs to the table lock, taken for
    // kPruneSlicePages pages at a time. A block published meanwhile is in blocks_ when the lock is next held, so it is kept.
    BIFROST_ZONE("compact: prune code index");
    for (uint64_t at = 0; at != UINT64_MAX;) {
        yield_to_table_writers();
        std::unique_lock<std::shared_mutex> table(blocks_mutex_);
        BIFROST_ZONE("prune code index slice");
        at = code_index_.visit_pages(at, kPruneSlicePages, [&](uint64_t pc) { return blocks_.count(pc) != 0; });
    }
}

// Rebuilds the indexed side tables from the live blocks, drops the edges of reused chunks and prunes the per-pc tables. Under
// the compile lock, the exclusive table lock and lease_mutex_: nothing else holds an index into the core's tables then.
void FrostJIT::compact_side_tables_locked() {
    BIFROST_ZONE("compact side tables");
    decltype(code_words_) words;
    decltype(flag_dep_table_) deps;
    decltype(reg_pass_) passes;
    decltype(reg_stubs_) stubs;
    blocks_.visit_interleaved([&](auto& kv) {
        BlockEntry& entry = kv.second;
        if (entry.code_words_count)
            entry.code_words_off = static_cast<uint32_t>(words.append_run(&code_words_[entry.code_words_off], entry.code_words_count));
        if (entry.flag_deps_count) {
            const uint32_t first = static_cast<uint32_t>(deps.size());
            for (unsigned i = 0; i < entry.flag_deps_count; ++i) {
                FlagDep dep = flag_dep_table_[entry.flag_deps_off + i];
                if (dep.words_off != UINT32_MAX)
                    dep.words_off = static_cast<uint32_t>(words.append_run(&code_words_[dep.words_off], dep.count));
                deps.push_back(dep);
            }
            entry.flag_deps_off = first;
        }
        if (entry.reg_pass) {
            RegPass pass = reg_pass_[entry.reg_pass - 1];
            const uint32_t first = static_cast<uint32_t>(stubs.size());
            for (unsigned k = 0; k < pass.stub_count; ++k) stubs.push_back(reg_stubs_[pass.stub_first + k]);
            pass.stub_first = first;
            passes.push_back(pass);
            entry.reg_pass = static_cast<decltype(entry.reg_pass)>(passes.size());
        }
    });
    // Edges in the batch we just retired are still in use until its epoch passes.
    // Only a previous drain can have left anything to remove.
    decltype(mt_edges_) edges;
    if (has_reclaimed_edges_) {
        for (auto& edge : mt_edges_)
            if (edge && !edge->reclaimed) edges.push_back(std::move(edge));
        mt_edges_.swap(edges);  // the old array frees the reclaimed edges
        has_reclaimed_edges_ = false;
    }
    code_words_.swap(words);
    flag_dep_table_.swap(deps);
    reg_pass_.swap(passes);
    reg_stubs_.swap(stubs);
    // Per-pc tables that would otherwise keep every pc ever translated: the recompile count remembers each retired pc (emptied
    // here), the code index lists a retired pc until its granules are visited, and an edge record stays after its last edge
    // goes (both pruned by finish_compaction, which does not run under this hold).
    {
        decltype(retired_pcs_) empty;
        retired_pcs_.swap(empty);
    }
    side_tables_after_compaction_ = code_words_.size() + flag_dep_table_.size() + reg_pass_.size() + reg_stubs_.size() + mt_edges_.size();
    recycle_compactions.fetch_add(1, std::memory_order_relaxed);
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
