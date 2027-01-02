// CodeCache.cpp — block cache + chain patching.
//
// The block cache maps guest PC → BlockEntry (compiled native code +
// metadata). Block chaining patches a 5-byte "chain slot" at the end
// of each block (initially `ret` + 4 NOPs) to `jmp rel32` → next
// block's entry, so straight-line code skips the C dispatcher.
//
// chain_target_pc_ == 0 means "no fall-through chain" (indirect branch,
// SVC, unresolved). Conditional branches chain via their taken-path slot
// (taken_chain_target_pc_/taken_chain_patch_off_).
//
// Back-reference index: maps target_pc → list of source_pcs whose
// chain_target_pc equals target_pc. Maintained incrementally at
// translate-time. Lets chain_back_references run in O(k) where k is
// the number of back-refs (typically 1-3), instead of O(N) scanning
// all blocks.
//
// Methods implemented here:
//   patch_chain           — patch a block's chain slot to jmp to target_fn
//   try_chain_block       — try to chain `entry` to its translated target
//   chain_back_references — patch all blocks whose target is `target_pc`
//   flush_cache           — forget every translation, keeping its code bytes
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/CodeCache/Generations.hpp"
#include "FrostJIT/Runtime/CodeCache/SpinWait.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "FrostJIT/Runtime/Profiling/TranslationClock.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
namespace arm64emu {
uint64_t (*FrostJIT::lookup_or_translate(ExecutionContext& emu, uint64_t pc))(CPU*, ExecutionContext*) {
    {
        std::shared_lock<std::shared_mutex> lock(blocks_mutex_);
        auto it = blocks_.find(pc);
        if (it != blocks_.end()) return it->second.fn;
    }
    return translate_and_lookup(emu, pc);
}
uint64_t (*FrostJIT::lookup_only(uint64_t pc))(CPU*, ExecutionContext*) {
    std::shared_lock<std::shared_mutex> lock(blocks_mutex_);
    return lookup_only_locked(pc);
}
uint64_t (*FrostJIT::lookup_only_locked(uint64_t pc))(CPU*, ExecutionContext*) {
    auto it = blocks_.find(pc);
    return it == blocks_.end() ? nullptr : it->second.fn;
}
uint64_t (*FrostJIT::translate_and_lookup(ExecutionContext& emu, uint64_t pc))(CPU*, ExecutionContext*) {
    BlockEntry entry;
    return translate_entry(emu, pc, entry) ? entry.fn : nullptr;
}
// Another thread holds the table for a microsecond or two: spin before sleeping.
void FrostJIT::lock_table_shared() {
    if (blocks_mutex_.try_lock_shared()) return;
    BIFROST_ZONE("table lock wait");
    const auto start = std::chrono::steady_clock::now();
    wait_for_table([&] {
        if (!spin_until(kSpinLimit, [&] { return blocks_mutex_.try_lock_shared(); })) blocks_mutex_.lock_shared();
    });
    table_lock_wait_ns.fetch_add(TranslationClock::elapsed_ns(start), std::memory_order_relaxed);
}
void FrostJIT::lock_table() {
    if (blocks_mutex_.try_lock()) return;
    BIFROST_ZONE("table lock wait");
    const auto start = std::chrono::steady_clock::now();
    wait_for_table([&] {
        if (!spin_until(kSpinLimit, [&] { return blocks_mutex_.try_lock(); })) blocks_mutex_.lock();
    });
    table_lock_wait_ns.fetch_add(TranslationClock::elapsed_ns(start), std::memory_order_relaxed);
}
// Caller holds blocks_mutex_ exclusively after a shared-lock compile.
bool FrostJIT::staged_entry_invalidated(uint64_t pc) {
    std::lock_guard<std::mutex> g(compile_invalidations_mu_);
    if (compile_invalidations_overflow_) return true;
    auto touched = [&](uint64_t b, uint64_t e) {
        for (const auto& [lo, hi] : compile_invalidations_)
            if (b < hi && e > lo) return true;
        return false;
    };
    if (touched(pc, pc + static_cast<uint64_t>(staged_entry_.instr_count) * 4)) return true;
    for (const auto& r : staged_entry_.inlined_ranges())
        if (touched(r.first, r.first + static_cast<uint64_t>(r.second) * 4)) return true;
    for (unsigned i = 0; i < staged_entry_.flag_deps_count; ++i) {
        const FlagDep& dep = flag_dep_table_[staged_entry_.flag_deps_off + i];
        if (touched(dep.pc, dep.pc + static_cast<uint64_t>(dep.count) * 4)) return true;
    }
    return false;
}
// A compile that found few free chunks recycles the oldest; one that ran the code budget out
// asks the emulator for a successor. This runs with no table or compiler lock held;
// Emulator::renew_jit retires this instance.
bool FrostJIT::translate_entry(ExecutionContext& emu, uint64_t pc, BlockEntry& out) {
    const bool found = compile_entry(emu, pc, out);
    if (recycler_wanted()) recycle_code_chunks();
    if (renewal_wanted()) emu.renew_jit(this, "code cache full");
    return found;
}
bool FrostJIT::compile_entry(ExecutionContext& emu, uint64_t pc, BlockEntry& out) {
    TranslationClock clock;
    auto copy_locked = [&] {
        auto it = blocks_.find(pc);
        if (it == blocks_.end()) return false;
        out = it->second;
        return true;
    };
    if (!mt_active()) {
        // ST code patches published instructions and toggles W^X; keep the
        // whole compile under the exclusive lock.
        clock.wait([&] { lock_table(); });
        if (!copy_locked()) {
            translate_block(emu, pc);
            load_ahead_locked();
        }
        const bool found = copy_locked();
        blocks_mutex_.unlock();
        return found;
    }
    if (parallel_compiles(emu)) return compile_entry_parallel(emu, pc, out, clock);
    // MT: one compiler at a time, while other CPUs keep reading the table.
    // Codegen only reads blocks_; the edge/counter metadata it appends is
    // read by exclusive-lock holders, which cannot run until it finishes.
    std::unique_lock<std::mutex> compiling(compile_mutex_, std::defer_lock);
    clock.wait([&] {
        if (!compiling.try_lock()) {
            const auto start = std::chrono::steady_clock::now();
            wait_for_table([&] { compiling.lock(); });
            table_lock_wait_ns.fetch_add(TranslationClock::elapsed_ns(start), std::memory_order_relaxed);
        }
        lock_table_shared();
    });
    if (copy_locked()) { blocks_mutex_.unlock_shared(); return true; }
    {
        std::lock_guard<std::mutex> g(compile_invalidations_mu_);
        compile_invalidations_.clear();
        compile_invalidations_overflow_ = false;
    }
    shared_compile_active_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with log_invalidation_for_compiles
    const size_t edge_mark = mt_edges_.size();
    staging_ = true;
    staged_ = false;
    translate_block(emu, pc);
    staging_ = false;
    const size_t edge_end = mt_edges_.size();
    blocks_mutex_.unlock_shared();
    lean_shared_compiles.fetch_add(1, std::memory_order_relaxed);
    clock.wait([&] { lock_table(); });
    shared_compile_active_.store(false, std::memory_order_relaxed);
    const bool raced = blocks_.count(pc) != 0;
    const bool stale = staged_ && staged_entry_invalidated(pc);
    if (staged_ && !raced && !stale) {
        if (staged_linked_) publish_translation(pc, staged_entry_);
        else publish_block(pc, staged_entry_);
    } else if (staged_) {
        // Never published, so nothing can reach this code except its own
        // edges; revoke them. Another translation's edges stay intact.
        for (size_t i = edge_mark; i < edge_end; ++i) {
            mt_edges_[i]->retire();
        }
        // Guest code changed while compiling: translate the current bytes
        // with the table held, which no invalidation can interleave.
        if (stale && !raced) {
            lean_compile_retries.fetch_add(1, std::memory_order_relaxed);
            translate_block(emu, pc);
        }
    }
    staged_entry_ = BlockEntry{};
    const bool found = copy_locked();
    blocks_mutex_.unlock();
    return found;
}
uint64_t (*FrostJIT::lookup_call_target_slow(ExecutionContext& emu, uint64_t pc,
                                           int& instr_count))(CPU*, ExecutionContext*) {
    note_indirect_lookup();
    // MT promotion is driven by atomic entry counters. Read-only table hits
    // need only a shared lock; a miss compiles through translate_entry.
    // The dispatch generation was synced before this lookup, so a later
    // invalidation still revokes the thread-local entries inserted below.
    if (mt_active()) {
        lock_table_shared();
        std::shared_lock<std::shared_mutex> lock(blocks_mutex_, std::adopt_lock);
        const auto it = blocks_.find(pc);
        if (it != blocks_.end()) {
            auto fn = it->second.fn;
            instr_count = fn ? it->second.instr_count : 1;
            tls_last_block_ = LastBlockCache{pc, fn, instr_count};
            inline_cache_insert(pc, fn, instr_count);
            return fn;
        }
    }
    BlockEntry entry;
    auto fn = translate_entry(emu, pc, entry) ? entry.fn : nullptr;
    int cnt = fn ? entry.instr_count : 1;
    tls_last_block_ = LastBlockCache{pc, fn, cnt};
    inline_cache_insert(pc, fn, cnt);
    instr_count = cnt;
    return fn;
}
void FrostJIT::dump_compile_stats() {
    // One periodic reporter thread owns these interval baselines.
    static uint64_t last_blocks, last_ns, last_recompiles, last_shared, last_retries, last_wait;
    static uint64_t last_inv[static_cast<size_t>(CodeInvalidation::Count)][3];
    const uint64_t blocks = blocks_translated.load(std::memory_order_relaxed);
    const uint64_t ns = lean_compile_ns.load(std::memory_order_relaxed);
    const uint64_t recompiles = lean_recompiles.load(std::memory_order_relaxed);
    const uint64_t shared = lean_shared_compiles.load(std::memory_order_relaxed);
    const uint64_t retries = lean_compile_retries.load(std::memory_order_relaxed);
    const uint64_t wait = table_lock_wait_ns.load(std::memory_order_relaxed);
    const uint64_t max_ns = lean_compile_max_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t d_blocks = blocks - last_blocks, d_ns = ns - last_ns;
    fprintf(stderr, "[JIT] compile: blocks=%llu recompiles=%llu ms=%.2f avg_us=%.1f max_us=%.1f "
            "shared=%llu retries=%llu lock_wait_ms=%.2f\n",
            (unsigned long long)d_blocks, (unsigned long long)(recompiles - last_recompiles),
            d_ns / 1e6, d_blocks ? d_ns / 1e3 / d_blocks : 0.0, max_ns / 1e3,
            (unsigned long long)(shared - last_shared), (unsigned long long)(retries - last_retries),
            (wait - last_wait) / 1e6);
    last_blocks = blocks; last_ns = ns; last_recompiles = recompiles;
    last_shared = shared; last_retries = retries; last_wait = wait;
    std::string line;
    for (size_t r = 0; r < static_cast<size_t>(CodeInvalidation::Count); ++r) {
        const uint64_t now[3] = {invalidation_stats[r].calls.load(std::memory_order_relaxed),
                                 invalidation_stats[r].retired.load(std::memory_order_relaxed),
                                 invalidation_stats[r].kept.load(std::memory_order_relaxed)};
        char buf[96];
        snprintf(buf, sizeof(buf), " %s=%llu/%llu/%llu", invalidation_name(static_cast<CodeInvalidation>(r)),
                 (unsigned long long)(now[0] - last_inv[r][0]), (unsigned long long)(now[1] - last_inv[r][1]),
                 (unsigned long long)(now[2] - last_inv[r][2]));
        line += buf;
        for (int k = 0; k < 3; ++k) last_inv[r][k] = now[k];
    }
    fprintf(stderr, "[JIT] invalidate (calls/retired/kept):%s\n", line.c_str());
}
std::vector<std::pair<size_t, size_t>> FrostJIT::published_code() {
    std::shared_lock<std::shared_mutex> lock(blocks_mutex_);
    // The core's own code: its cold stubs, or everything below its emission point when it does not recycle (leases).
    std::vector<std::pair<size_t, size_t>> ranges{recycles_code_ ? cold_stubs_range_ : std::make_pair(size_t{0}, code_buf_used_)};
    for (const auto& kv : blocks_)
        if (kv.second.fn) ranges.emplace_back(reinterpret_cast<const uint8_t*>(kv.second.fn) - code_buf_, kv.second.emitted_bytes);
    return ranges;
}
std::vector<FrostBlock> FrostJIT::block_list() {
    std::shared_lock<std::shared_mutex> lock(blocks_mutex_);
    std::vector<FrostBlock> list;
    list.reserve(blocks_.size());
    for (const auto& kv : blocks_)
        if (kv.second.fn) list.push_back({reinterpret_cast<const uint8_t*>(kv.second.fn), kv.second.emitted_bytes, kv.first});
    return list;
}
void FrostJIT::dump_code_cache_stats() {
    flush_stat_tls();
    std::shared_lock<std::shared_mutex> lock(blocks_mutex_);
    fprintf(stderr, "[JIT] code-cache: used=%zu capacity=%zu limit=%zu blocks=%zu growths=%llu overflows=%llu budget_fallbacks=%llu mt=%d\n",
            code_buf_used(), code_capacity_, code_buf_limit_, blocks_.size(),
            (unsigned long long)code_cache_growths.load(std::memory_order_relaxed),
            (unsigned long long)code_cache_overflows.load(std::memory_order_relaxed),
            (unsigned long long)code_cache_budget_fallbacks.load(std::memory_order_relaxed),
            mt_active() ? 1 : 0);
    {
        size_t retired = 0, released = 0;
        jit_generations::counts(retired, released);
        fprintf(stderr, "[JIT] generations: retired=%zu released=%zu blocked_by_threads=%zu this=%s\n", retired,
                released, jit_generations::blockers(), retired_.load(std::memory_order_relaxed) ? "retired" : "current");
    }
    if (recycles_code_) {
        std::lock_guard<std::mutex> lease(lease_mutex_);
        fprintf(stderr, "[JIT] recycling: rounds=%llu blocks=%llu chunks_reused=%llu waits=%llu compactions=%llu records_swept=%llu free=%zu draining=%zu sealed=%zu retire_slots=%zu\n",
                (unsigned long long)recycle_rounds.load(), (unsigned long long)recycle_blocks.load(),
                (unsigned long long)recycle_chunks.load(), (unsigned long long)recycle_waits.load(),
                (unsigned long long)recycle_compactions.load(), (unsigned long long)recycle_records_swept.load(), free_chunks_.size(),
                draining_chunks_.size(), sealed_chunks_.size(), released() ? size_t{0} : retire_history().capacity);
    }
    // Shape of the published code: guest instructions covered against host bytes emitted, to
    // tell bytes-per-instruction growth from sheer block count when the cache is large.
    {
        uint64_t instrs = 0, bytes = 0, interp_only = 0, selfloop = 0, taken_slots = 0;
        uint64_t size_blocks[9] = {}, size_bytes[9] = {};  // by guest instruction count, 8 = 8 or more
        for (const auto& entry : blocks_) {
            const BlockEntry& block = entry.second;
            const int bucket = std::min(std::max(block.instr_count, 0), 8);
            size_blocks[bucket]++; size_bytes[bucket] += block.emitted_bytes;
            instrs += block.instr_count > 0 ? block.instr_count : 0;
            bytes += block.emitted_bytes;
            interp_only += block.interp_only;
            selfloop += block.has_selfloop_slot;
            taken_slots += block.has_taken_chain_slot;
        }
        fprintf(stderr, "[JIT] code-shape: blocks=%zu arm_instrs=%llu emitted=%llu bytes_per_instr=%.1f instrs_per_block=%.1f "
                        "interp_only=%llu selfloop=%llu taken_slots=%llu\n",
                blocks_.size(), (unsigned long long)instrs, (unsigned long long)bytes,
                instrs ? double(bytes) / double(instrs) : 0.0, blocks_.empty() ? 0.0 : double(instrs) / double(blocks_.size()),
                (unsigned long long)interp_only, (unsigned long long)selfloop, (unsigned long long)taken_slots);
        std::string by_size;
        for (int i = 1; i <= 8; ++i) {
            char field[64];
            snprintf(field, sizeof field, " %d%s:%llu@%.0f", i, i == 8 ? "+" : "", (unsigned long long)size_blocks[i],
                     size_blocks[i] ? double(size_bytes[i]) / double(size_blocks[i]) : 0.0);
            by_size += field;
        }
        fprintf(stderr, "[JIT] code-shape by instrs (blocks@avg bytes):%s\n", by_size.c_str());
    }
    fprintf(stderr, "[JIT] MT publication: edges=%llu\n", (unsigned long long)mt_edges_published_.load());
    fprintf(stderr, "[JIT] side-exit blocks: %llu\n", (unsigned long long)side_exit_blocks.load());
    fprintf(stderr, "[JIT] accesses with a late tag strip: %llu\n", (unsigned long long)lazy_tag_access_count());
    fprintf(stderr, "[JIT] unguarded accesses: %llu\n", (unsigned long long)unguarded_accesses.load(std::memory_order_relaxed));
    fprintf(stderr, "[JIT] native mutex entries: %llu\n", (unsigned long long)native_mutex_entries.load(std::memory_order_relaxed));
    fprintf(stderr, "[JIT] native sincosf entries: %llu\n", (unsigned long long)native_sincosf_entries.load(std::memory_order_relaxed));
    fprintf(stderr, "[JIT] loops that update a float in place: %llu, translated again for an unclean register: %llu\n",
            (unsigned long long)accumulator_loops.load(std::memory_order_relaxed),
            (unsigned long long)accumulator_retries.load(std::memory_order_relaxed));
    fprintf(stderr, "[JIT] NZCV recomputed by fault exits: %llu\n", (unsigned long long)nzcv_recompute_exits.load(std::memory_order_relaxed));
    if (dbg().carry && dbg().carry_after)
        fprintf(stderr, "[JIT] carry when hot: Lean blocks counted=%llu, given Carry=%llu\n", (unsigned long long)lean_budgeted.load(std::memory_order_relaxed) + lean_near.load(),
                (unsigned long long)carry_promotions.load());
    if (dbg().quick_start)
        fprintf(stderr, "[JIT] quick start: blocks=%llu, guest instructions %llu, bytes %llu\n", (unsigned long long)quick_blocks.load(std::memory_order_relaxed),
                (unsigned long long)quick_insts.load(std::memory_order_relaxed), (unsigned long long)quick_bytes.load(std::memory_order_relaxed));
    if (dbg().carry && !dbg().no_carry_follow)
        fprintf(stderr, "[JIT] carry follow: blocks profiled=%zu, trips=%llu, branches flipped=%llu, known from quick start=%llu\n", static_cast<size_t>(carry_profiled.load(std::memory_order_relaxed)),
                (unsigned long long)carry_trips.load(), (unsigned long long)carry_flips.load(),
                (unsigned long long)carry_foreseen.load(std::memory_order_relaxed));
    if (dbg().carry) {
        fprintf(stderr, "[JIT] carry calls followed: %llu, returns followed: %llu\n",
                (unsigned long long)carry_calls_followed.load(std::memory_order_relaxed),
                (unsigned long long)carry_returns_followed.load(std::memory_order_relaxed));
        fprintf(stderr, "[JIT] regions: %llu, guest instructions %llu, indirect branches followed %llu, usual targets known %zu\n",
                (unsigned long long)regions_formed.load(std::memory_order_relaxed), (unsigned long long)region_instrs.load(std::memory_order_relaxed),
                (unsigned long long)region_expects.load(std::memory_order_relaxed), carry_targets_.size());
        fprintf(stderr, "[JIT] carry jumps followed: %llu\n", (unsigned long long)carry_jumps_followed.load(std::memory_order_relaxed));
    }
    if (dbg().carry && !dbg().no_reg_pass)
        fprintf(stderr, "[JIT] register passing: edges into the register entry=%llu, into a partial-entry stub=%llu, into a plain entry of a block that has one=%llu\n",
                (unsigned long long)rp_edges_passed_.load(), (unsigned long long)rp_edges_partial_.load(), (unsigned long long)rp_edges_plain_.load());
    if (dispatch_stats_enabled_) {
        fprintf(stderr, "[JIT] dispatch-cache: last=%llu way0=%llu way1=%llu table=%llu indirect=%llu evictions=%llu miss_empty=%llu miss_half=%llu miss_full=%llu wipes_gen=%llu wipes_owner=%llu caches=%llu bumps=%llu,%llu,%llu,%llu,%llu,%llu sets_max=%d ways=2\n",
                (unsigned long long)dispatch_last_hits_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_way0_hits_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_way1_hits_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_table_lookups_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_indirect_lookups_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_evictions_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_miss_empty_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_miss_half_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_miss_full_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_wipes_gen_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_wipes_owner_.load(std::memory_order_relaxed),
                (unsigned long long)dispatch_caches_.load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[0].load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[1].load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[2].load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[3].load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[4].load(std::memory_order_relaxed),
                (unsigned long long)cache_bumps_[5].load(std::memory_order_relaxed),
                INLINE_CACHE_SETS);
    }
}
// Poll the preemption epoch with loads only: scratch = global epoch; compare
// with the epoch this CPU was granted; the returned jne leaves on a mismatch.
// MT code, and ST back edges without a poll page, poll instead of spending the edge budget, whose
// read-modify-write serializes every back-edge through the store buffer.
// Overwrites RFLAGS.
size_t FrostJIT::emit_preempt_poll(int cpu_reg, int scratch) {
    emit_preempt_compare(cpu_reg, scratch);
    return emit_jcc_rel32_placeholder(0x5);
}
void FrostJIT::emit_preempt_compare(int cpu_reg, int scratch) {
    if (scratch == RAX) {
        // Back edges run this every iteration: load through the 64-bit absolute form, one instruction fewer.
        emit_byte(0xA1);  // mov eax,[moffs64]
        emit_u64(reinterpret_cast<uint64_t>(&g_jit_preempt_epoch));
        note_host_reloc(HostReloc::Image);
    } else {
        emit_mov_imm64(scratch, reinterpret_cast<uint64_t>(&g_jit_preempt_epoch));
        note_host_reloc(HostReloc::Image);
        if (scratch >= 8) emit_byte(0x45);
        emit_byte(0x8B); emit_byte(static_cast<uint8_t>(((scratch & 7) << 3) | (scratch & 7)));  // mov s32,[s]
    }
    if (scratch >= 8) emit_byte(0x44);
    emit_byte(0x3B); emit_modrm_disp(scratch, cpu_reg, offsetof(CPU, jit_epoch_seen));  // cmp s32,[cpu+seen]
}
void FrostJIT::emit_poll_page_read(int reg) {
    if (!code_buf_overflow_) append_fault_site(code_buf_used_, code_buf_used_ + kPollExit);
    if (reg >= 8) emit_byte(0x44);
    emit_byte(0x8B); emit_byte(static_cast<uint8_t>(((reg & 7) << 3) | 5));  // mov r32,[rip+page]
    emit_u32(static_cast<uint32_t>(poll_page_.address() - (code_buf_ + code_buf_used_ + 4)));
}
// An ST slot is patched into a direct jmp with no budget, so a cycle of chained blocks would never return to the
// dispatcher. As in emit_mt_chain_slot, only a backward edge can close a cycle, so only it polls, in front of the slot.
// R11 is free at every slot (register passing never uses it, and the MT slot overwrites it at the same point).
size_t FrostJIT::emit_st_slot_poll(uint64_t target_pc, int cpu_reg, bool ret_layout) {
    if (!target_pc || target_pc > current_start_pc_ || dbg().no_chain) return SIZE_MAX;
    if (!ret_layout && can_read_poll_page()) {
        emit_poll_page_read(R11);  // 7 bytes, then the 5 of the slot
        return SIZE_MAX;
    }
    emit_preempt_compare(cpu_reg, R11);
    if (ret_layout) {
        // The original layout's unpatched slot is a ret; a moved epoch takes one of its own.
        emit_byte(0x74); emit_byte(0x01);  // je over the ret
        emit_ret();
        return SIZE_MAX;
    }
    return emit_jcc_rel8_placeholder(5);  // jne past the slot, into its cold exit
}
void* SlabPages::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_.empty()) {
        void* const mapping = mmap(nullptr, kMapping, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) throw std::bad_alloc();
        mappings_.push_back(mapping);
        for (size_t at = kMapping; at; at -= kPage) free_.push_back(static_cast<char*>(mapping) + at - kPage);
    }
    void* const page = free_.back();
    free_.pop_back();
    ++out_;
    return page;
}
void SlabPages::give_back(void* page) {
    std::lock_guard<std::mutex> lock(mutex_);
    free_.push_back(page);
    --out_;
}
void SlabPages::release() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (out_) return;
    for (void* mapping : mappings_) munmap(mapping, kMapping);
    std::vector<void*>().swap(mappings_);
    std::vector<void*>().swap(free_);
}
uint64_t FrostJIT::edge_word(MtEdge& edge) {
    edge.target.set_word(mt_word_source_.make(core_->mt_slab_pages_));
    return reinterpret_cast<uint64_t>(edge.target.word());
}
MtEdge* FrostJIT::create_chain_edge(uint64_t target_pc, bool cold_entry, size_t off) {
    MtEdgePtr cell(mt_edge_source_.make(core_->mt_slab_pages_));
    cell->source_pc = current_start_pc_;
    cell->cold_entry = cold_entry;
    cell->target_pc = target_pc;
    cell->slot = static_cast<uint32_t>(off);
    MtEdge* edge = cell.get();
    mt_edges_.push_back(std::move(cell));
    return edge;
}
// The edges this compile created become its entry's, each with the registers its slot leaves.
void FrostJIT::collect_edges(BlockEntry& entry) {
    // A serialized compile may run between compaction slices. Its layout already
    // belongs to the current bank, before publish_block stamps the table slot.
    entry.side_bank = side_bank_;
    const RegPass* pass = reg_pass_of(entry);
    for (size_t i = compile_edge_mark_; i < mt_edges_.size(); ++i) {
        MtEdge& edge = *mt_edges_[i];
        if (!edge.cold_entry) {
            if (pass && edge.slot == entry.chain_patch_off) edge.layout = pass->exit_layout;
            else if (pass && entry.has_taken_chain_slot && edge.slot == entry.taken_chain_patch_off) edge.layout = pass->taken_layout;
            else
                for (const SideExitSlot& exit : compiled_side_exits_)
                    if (exit.slot == edge.slot) edge.layout = exit.layout;
        }
        if (mt_active() && !recording_) edge.pending_target = &core_->edge_target(edge.target_pc);
        edge.next_out = entry.edges;
        entry.edges = &edge;
    }
}
// The jump (or call) of an edge. The CPU predicts a direct one from its address alone, where a jump through a word misses with every cold
// predictor entry; a recording keeps the word, which install_cached turns back into a direct jump.
void FrostJIT::emit_edge_jump(MtEdge& edge, bool call) {
    if (recording_ || dbg().no_direct_jumps) {
        emit_mov_imm64(R11, edge_word(edge));
        note_host_reloc(HostReloc::Edge, static_cast<uint32_t>(mt_edges_.size() - 1 - record_edge_mark_));
        emit_byte(0x41); emit_byte(0xFF); emit_byte(call ? 0x13 : 0x23);  // call/jmp qword [r11]
        return;
    }
    emit_rel32_padding();
    emit_byte(call ? 0xE8 : 0xE9); emit_u32(0);
    if (!code_buf_overflow_) edge.target.set_site(code_buf_ + code_buf_used_ - 4);
}
// Until the rel32 behind the next opcode byte lies in one aligned quadword.
void FrostJIT::emit_rel32_padding() {
    switch (reinterpret_cast<uintptr_t>(code_buf_ + code_buf_used_ + 1) & 7) {
        case 5: emit_byte(0x0F); emit_byte(0x1F); emit_byte(0x00); break;
        case 6: emit_byte(0x66); emit_byte(0x90); break;
        case 7: emit_nop(); break;
        default: break;
    }
}
// Emit a test/jump edge. The dispatcher supplies a bounded
// lease; expiry or a host callback sentinel returns through the cold tail.
// With `return_pc` the edge is a guest call: it goes on the return ring, and its landing sits between the call and the cold tail.
size_t FrostJIT::emit_mt_chain_slot(uint64_t target_pc, bool cold_entry, int cpu_reg, uint64_t return_pc) {
    const size_t off = code_buf_used_;
    if (!target_pc || dbg().no_chain) return off;
    MtEdge* edge = create_chain_edge(target_pc, cold_entry, off);
    // A static edge to a higher block start cannot close a cycle on its own: a path of such edges
    // strictly increases the start pc. Only a backward edge (or a self-loop) can recur, so only it
    // carries the callback-sentinel compare and the preemption poll; a forward edge is one
    // jump. An empty edge goes to its cold exit, the code that follows the jump.
    const bool backward = target_pc <= current_start_pc_;
    std::vector<size_t> cold;
    if (backward) {
        // cmp rax,[cpu+jit_stop_pc]; je cold exit
        emit_byte(0x48); emit_byte(0x3B); emit_modrm_disp(RAX, cpu_reg, offsetof(CPU, jit_stop_pc));
        cold.push_back(emit_jcc_rel32_placeholder(0x4));
        if (mt_active()) {
            // Epoch moved since the dispatcher's grant: return for signals and exits.
            cold.push_back(emit_preempt_poll(cpu_reg, R11));
        } else {
            // sub dword [cpu+jit_chain_budget],1; jbe cold exit (also handles zero).
            emit_byte(0x83); emit_modrm_disp(5, cpu_reg, offsetof(CPU, jit_chain_budget)); emit_byte(1);
            cold.push_back(emit_jcc_rel32_placeholder(0x6));
        }
    }
    if (return_pc) emit_return_push(return_pc, true);
    emit_edge_jump(*edge, return_pc != 0);
    if (return_pc) emit_return_landing(return_pc);
    for (size_t p : cold)
        patch_jcc_rel32(p, static_cast<int32_t>(code_buf_used_ - (p + 6)));
    edge->target.cold = reinterpret_cast<uint64_t>(code_buf_ + code_buf_used_);
    if (!code_buf_overflow_) edge->target.store(0, std::memory_order_relaxed);
    return off;
}
// Indirect-branch fast path for a chain-skip BR/BLR/RET exit. Entered with
// RAX = guest target and every vreg/flag committed; RBX = CPU_REG as everywhere,
// and RCX, RDX and R11 are free. Falls through to the caller's cold exit on any
// miss: it stores cpu.pc and returns to the dispatcher. Immutable code that
// reads only data, so it is valid in ST and MT publication alike.
// With `return_pc` it is a BLR that goes on the return ring.
void FrostJIT::emit_indirect_branch_probe(uint64_t return_pc, bool mt) {
    // Every miss lands just past this probe, in reach of a short jump. A shared
    // lookup would be smaller but made an indirect-call loop 44% slower: the
    // call, and the shared branches lose their per-site prediction.
    std::vector<size_t> cold;
    auto miss = [&](uint8_t condition) {
        emit_byte(static_cast<uint8_t>(0x70 | condition)); emit_byte(0);
        cold.push_back(code_buf_used_);
    };
    // RCX = the table bound to this CPU: this thread's, or no_targets_ where every probe must miss.
    emit_load(RCX, CPU_REG, offsetof(CPU, jit_ibl_table));
    // Every generation change advances the epoch, and every native entry takes
    // its lease before it syncs the table, so a stale table fails the epoch
    // compare below. Only code without that compare checks the generation.
    if (mt) {
        emit_byte(0x4C); emit_byte(0x8B); emit_byte(0x59);      // mov r11,[rcx+epoch]
        emit_byte(offsetof(IblTable, epoch));
    } else {
        emit_load(R11, RCX, offsetof(IblTable, generation));
        emit_mov_imm64(RDX, reinterpret_cast<uint64_t>(&cache_generation_));
        note_host_reloc(HostReloc::JitObject);
        emit_byte(0x4C); emit_byte(0x3B); emit_byte(0x1A);      // cmp r11,[rdx]
        miss(0x5);                                               // jne
    }
    // IblTable::slot in x86. Each entry is 16 bytes and pc_mask keeps the
    // index in guest PC bits, so the scale of 4 addresses it. Only the index
    // fits in EDX; compare the full guest PC before reading the chain target.
    emit_byte(0x89); emit_byte(0xC2);                            // mov edx,eax
    emit_byte(0xC1); emit_byte(0xEA); emit_byte(IBL_FOLD_SHIFT); // shr edx,16
    emit_byte(0x31); emit_byte(0xC2);                            // xor edx,eax
    emit_byte(0x23); emit_byte(0x51);                            // and edx,[rcx+pc_mask]
    emit_byte(offsetof(IblTable, pc_mask));
    emit_load(RCX, RCX, offsetof(IblTable, entries));
    emit_byte(0x48); emit_byte(0x3B); emit_byte(0x04);          // cmp rax,[rcx+rdx*4]
    emit_byte(sib(2, RDX, RCX));
    miss(0x5);                                                   // jne
    // Return to dispatch (signals, exit) regularly: the shared 256-edge budget
    // in ST, the read-only preemption epoch once MT code is published.
    if (mt) {
        emit_byte(0x45); emit_byte(0x8B); emit_byte(0x1B);      // mov r11d,[r11]
        emit_byte(0x44); emit_byte(0x3B);                        // cmp r11d,[rbx+seen]
        emit_modrm_disp(R11, CPU_REG, offsetof(CPU, jit_epoch_seen));
        miss(0x5);                                               // jne
    } else {
        emit_byte(0x83);                                         // sub dword [rbx+budget],1
        emit_modrm_disp(5, CPU_REG, offsetof(CPU, jit_chain_budget)); emit_byte(1);
        miss(0x6);                                               // jbe
    }
    if (return_pc) emit_return_push(return_pc, true);
    emit_byte(0xFF); emit_byte(return_pc ? 0x54 : 0x64);         // jmp/call [rcx+rdx*4+entry]
    emit_byte(sib(2, RDX, RCX));
    emit_byte(offsetof(IblEntry, entry));
    if (return_pc) emit_return_landing(return_pc);
    if (code_buf_overflow_) return;
    for (size_t after : cold) {
        const size_t distance = code_buf_used_ - after;
        if (distance > 127) throw std::logic_error("indirect-branch probe outgrew its short jumps");
        code_buf_[after - 1] = static_cast<uint8_t>(distance);
    }
}
// Points an edge at its target's translation, or at the edge's own cold exit when there is none.
EdgeTarget& FrostJIT::edge_target(uint64_t pc) {
    return mt_targets_.at(pc, [](EdgeTarget& target) {
        target.touched = jit_generations::g_epoch.load(std::memory_order_seq_cst);
    });
}
void FrostJIT::reset_edge_targets() {
    // Stamped as found now: an in-flight compile may hold any of them.
    mt_targets_.reset({nullptr, nullptr, jit_generations::g_epoch.load(std::memory_order_seq_cst)});
}
void FrostJIT::link_mt_edge(MtEdge& edge, const BlockEntry* target) {
    uint64_t to = 0;
    if (target && target->fn && !target->interp_only)
        to = edge.cold_entry ? reinterpret_cast<uint64_t>(target->fn)
                             : reinterpret_cast<uint64_t>(chain_target_for(edge.layout, *target));
    if (edge.target.load(std::memory_order_relaxed) == to) return;
    edge.target.store(to, std::memory_order_release);
    if (to) mt_edges_published_.fetch_add(1, std::memory_order_relaxed);
}
// Publication, both directions: the new block's edges to blocks that exist, and the edges that wait for it. `entry` is the
// block's entry in blocks_, `self` the record of its pc.
void FrostJIT::link_mt_block(uint64_t pc, EdgeTarget& self, const BlockEntry& entry) {
    for (MtEdge* edge = entry.edges; edge; edge = edge->next_out) {
        std::lock_guard<std::mutex> lock(mt_targets_.mutex_of(edge->target_pc));
        EdgeTarget& target = *edge->pending_target;
        edge->link_in(target.in);
        link_mt_edge(*edge, target.block);
    }
    std::lock_guard<std::mutex> lock(mt_targets_.mutex_of(pc));
    self.block = &entry;
    if (!dbg().no_chain) refresh_mt_edges(self);
}
void FrostJIT::refresh_mt_edges(EdgeTarget& target) {
    for (MtEdge* edge = target.in; edge;) {
        MtEdge* next = edge->next_in;
        if (edge->live) link_mt_edge(*edge, target.block);
        else edge->unlink_in();  // its source retired without recycling
        edge = next;
    }
}
void FrostJIT::retire_mt_source(const BlockEntry& entry) {
    for (MtEdge* edge = entry.edges; edge; edge = edge->next_out) edge->retire();
}
bool FrostJIT::patch_chain(size_t chain_patch_off, const uint8_t* target_fn) {
    if (!code_buf_) return false;
    if (mt_active()) return false;  // link_mt_block rewrites the edges' own rel32
    if (chain_patch_off + 5 > CODE_BUF_SIZE) return false;
    // Verify the slot still contains the unpatched pattern: `ret` + NOPs
    // (default) or one five-byte NOP (chain-skip lease layout, kSlotNop5).
    // If it's already patched (0xE9), don't patch again.
    if (code_buf_[chain_patch_off] != unpatched_slot_opcode()) return false;
    // Compute the relative displacement: target - (slot + 5).
    int32_t rel = static_cast<int32_t>(target_fn
                            - (code_buf_ + chain_patch_off + 5));
    // W^X: toggle the code buffer to writable before patching. The toggle
    // is cheap if the buffer is already writable (e.g., during translate_block).
    // If W^X is disabled, this is a no-op.
    make_writable();
    // Publication order: write the 4 displacement bytes FIRST, then the
    // opcode byte LAST with release ordering. Only single-thread execution
    // patches whole slots (MT rewrites one rel32), so no CPU runs this
    // slot meanwhile. For the default layout a concurrent fetch would still
    // see either the old `ret` or 0xE9 with a complete rel32; under
    // chain-skip the bytes after the old opcode execute, so that guarantee
    // does not extend to it. A premature 0xE9 (the old order: opcode first)
    // jumps to a wild address. x86 stores are TSO-ordered and the fence
    // constrains the compiler, so the opcode store is globally observed
    // after the rel32 stores. Single-byte stores are atomic on x86.
    memcpy(code_buf_ + chain_patch_off + 1, &rel, 4);
    std::atomic_thread_fence(std::memory_order_release);
    code_buf_[chain_patch_off] = 0xE9;
    // Memory barrier — ensures the writer's stores are globally visible
    // before any other thread (or the same core's instruction fetch)
    // observes the patched bytes. x86 stores are already TSO, but the
    // compiler could reorder; the barrier constrains the compiler too.
    std::atomic_thread_fence(std::memory_order_release);
    // W^X: toggle back to executable so the patched block can run.
    make_executable();
    return true;
}
void FrostJIT::patch_pending_calls(uint64_t target_pc, const uint8_t* target_fn) {
    if (!code_buf_ || !target_fn) return;
    // MT-safe mode: the call slot already dispatches through jit_call_helper
    // (slow_path), so leaving it unpatched is correct — just slower.
    if (mt_active_.load(std::memory_order_relaxed)) return;
    auto it = pending_call_sites_.find(target_pc);
    if (it == pending_call_sites_.end() || it->second.empty()) return;
    // W^X: writable for the duration of all slot rewrites.
    make_writable();
    for (size_t off : it->second) {
        if (off + 5 > CODE_BUF_SIZE) continue;
        // The slot must still be an unpatched `E8` call; skip already-patched
        // sites (defensive — a target translates at most once).
        if (code_buf_[off] != 0xE8) continue;
        // Compute the relative displacement: target - (slot + 5).
        int32_t rel = static_cast<int32_t>(target_fn - (code_buf_ + off + 5));
        memcpy(code_buf_ + off + 1, &rel, 4);
    }
    it->second.clear();  // patched — drop the records
    std::atomic_thread_fence(std::memory_order_release);
    make_executable();
}
// Single-thread only (MT never patches direct calls). The caller holds the
// compiler lock with the buffer writable. Every slot that may target this
// PC's translation returns to its slow path and waits for re-patching.
void FrostJIT::unpatch_direct_calls(uint64_t target_pc) {
    auto it = direct_call_sites_.find(target_pc);
    if (it == direct_call_sites_.end()) return;
    auto& pending = pending_call_sites_[target_pc];
    pending.clear();
    for (const auto& [slot, slow] : it->second) {
        if (slot + 5 > CODE_BUF_SIZE || code_buf_[slot] != 0xE8) continue;
        int32_t rel = static_cast<int32_t>(slow - (slot + 5));
        memcpy(code_buf_ + slot + 1, &rel, 4);
        pending.push_back(slot);
    }
    std::atomic_thread_fence(std::memory_order_release);
}
void FrostJIT::try_chain_block(BlockEntry& entry) {
    // Fall-through chain slot.
    if (!entry.chained && entry.chain_target_pc != 0) {
        auto it = blocks_.find(entry.chain_target_pc);
        if (it != blocks_.end() && it->second.fn != nullptr) {
            // Chain-skip: patch to the successor's chain_entry (past its
            // prologue) so the successor reuses this block's frame.
            const uint8_t* target = chain_target_for(entry, entry.chain_patch_off, it->second);
            if (patch_chain(entry.chain_patch_off, target)) {
                entry.chained = true;
                block_chains_patched++;
            }
        }
    }
    // Taken-path chain slot (BRCOND/CBZ/CBNZ/TBZ/TBNZ): patch the ret at
    // the end of the taken path to jmp directly to the taken target block
    // once it's translated. This skips the dispatcher on loop-back edges.
    if (!entry.taken_chained && entry.has_taken_chain_slot && entry.taken_chain_target_pc != 0) {
        auto it = blocks_.find(entry.taken_chain_target_pc);
        if (it != blocks_.end() && it->second.fn != nullptr) {
            const uint8_t* target = chain_target_for(entry, entry.taken_chain_patch_off, it->second);
            if (patch_chain(entry.taken_chain_patch_off, target)) {
                entry.taken_chained = true;
                block_chains_patched++;
            }
        }
    }
}
void FrostJIT::chain_back_references(uint64_t target_pc) {
    if (mt_active()) return;
    // Legacy instruction-patching path below is single-thread only.
    // Patch any cached block whose chain_target_pc == target_pc.
    //
    // Uses the back_refs_ index for O(k) lookup (k = number of back-
    // refs, typically 1-3); there is no scan of blocks_ (see the end).
    auto target_it = blocks_.find(target_pc);
    if (target_it == blocks_.end()) return;
    const uint8_t* target_fn = (chain_skip_enabled() && target_it->second.chain_entry)
        ? reinterpret_cast<const uint8_t*>(target_it->second.chain_entry)
        : reinterpret_cast<const uint8_t*>(target_it->second.fn);
    if (target_fn == nullptr) return;
    auto try_patch = [&](uint64_t src_pc) {
        auto sit = blocks_.find(src_pc);
        if (sit == blocks_.end()) return;
        BlockEntry& entry = sit->second;
        // Fall-through slot.
        if (!entry.chained && entry.chain_target_pc == target_pc) {
            if (patch_chain(entry.chain_patch_off, chain_target_for(entry, entry.chain_patch_off, target_it->second))) {
                entry.chained = true;
                block_chains_patched++;
            }
        }
        // Taken-path slot.
        if (!entry.taken_chained && entry.has_taken_chain_slot
            && entry.taken_chain_target_pc == target_pc) {
            if (patch_chain(entry.taken_chain_patch_off, chain_target_for(entry, entry.taken_chain_patch_off, target_it->second))) {
                entry.taken_chained = true;
                block_chains_patched++;
            }
        }
    };
    auto it = back_refs_.find(target_pc);
    if (it != back_refs_.end()) {
        for (uint64_t src_pc : it->second) {
            try_patch(src_pc);
        }
    }
    // No entry means no block's chain slot targets target_pc: every slot is
    // registered at translate time and add_back_ref never drops a live one.
    // Scanning ALL blocks when the entry is missing would be costly: that is
    // the normal case for a fresh call or return target, so translation cost
    // would grow with the square of the block count (ART spent ~96% of its
    // translate time in that scan).
}
void FrostJIT::add_back_ref(uint64_t target_pc, uint64_t src_pc) {
    // MT chaining reaches its predecessors through mt_targets_ cells, and
    // the MT transition clears this index; keeping it would cost ~80 bytes
    // per block for no reader.
    if (mt_active()) return;
    back_refs_[target_pc].push_back(src_pc);
}
void FrostJIT::drop_back_refs(uint64_t target_pc, const uint64_t* srcs, size_t count) {
    const auto it = back_refs_.find(target_pc);
    if (it == back_refs_.end()) return;
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](uint64_t pc) { return std::binary_search(srcs, srcs + count, pc); }),
               list.end());
    if (list.empty()) back_refs_.erase(it);
}
void FrostJIT::drop_out_back_refs(uint64_t src_pc, const BlockEntry& entry) {
    // The same two targets publish_translation and register_side_exit_stubs add.
    const uint64_t target = entry.chain_target_pc, taken = entry.taken_chain_target_pc;
    if (target != 0) drop_back_refs(target, &src_pc, 1);
    if (taken != 0 && taken != target) drop_back_refs(taken, &src_pc, 1);
}
void FrostJIT::restore_back_refs(uint64_t target_pc, std::vector<uint64_t> predecessors) {
    predecessors.erase(std::remove_if(predecessors.begin(), predecessors.end(),
                                      [&](uint64_t pc) { return !blocks_.count(pc); }),
                       predecessors.end());
    if (!predecessors.empty()) back_refs_[target_pc] = std::move(predecessors);
}
void FrostJIT::remember_code_granules(uint64_t pc, const BlockEntry& entry) {
    // Called under the table lock before publishing any public entry.
    auto remember = [&](uint64_t start, int count) {
        const uint64_t bytes = static_cast<uint64_t>(std::max(count, 1)) * 4;
        uint64_t last;
        if (__builtin_add_overflow(start, bytes - 1, &last)) last = UINT64_MAX;
        code_index_.add(pc, start, last);
    };
    remember(pc, entry.instr_count);
    for (const auto& range : entry.inlined_ranges()) remember(range.first, range.second);
    for (unsigned i = 0; i < entry.flag_deps_count; ++i) {
        const FlagDep& dep = flag_dep_table_[entry.flag_deps_off + i];
        remember(dep.pc, static_cast<int>(dep.count));
    }
}

// perf's JIT symbol file (tools/perf/Documentation/jit-interface.txt):
// "START SIZE name" per line. The block occupies [fn, current emission end);
// later lines win when a flushed cache reuses an address. The name gives the
// guest PC and its host-window address, which /proc/<pid>/maps resolves to
// the guest library.
namespace {
// One map per process, as perf looks it up by pid. Every publication holds blocks_mutex_, which a fork takes, so the
// length noted before the fork is exactly the parent's blocks that the child inherits.
std::mutex perf_map_mu;
FILE* perf_map_file;
char perf_map_path[64];
long perf_map_length_at_fork = -1;
}  // namespace
void FrostJIT::perf_map_before_fork() {
    std::lock_guard<std::mutex> lock(perf_map_mu);
    perf_map_length_at_fork = perf_map_file ? ftell(perf_map_file) : -1;
}
void FrostJIT::perf_map_after_fork_child() {
    new (&perf_map_mu) std::mutex();
    if (!perf_map_file) return;
    FILE* parent = fopen(perf_map_path, "r");
    fclose(perf_map_file);  // this process's copy of the descriptor; every line was flushed
    perf_map_file = nullptr;
    snprintf(perf_map_path, sizeof(perf_map_path), "/tmp/perf-%d.map", static_cast<int>(getpid()));
    FILE* own = fopen(perf_map_path, "w");
    if (own && parent) {
        char chunk[65536];
        for (long left = perf_map_length_at_fork; left > 0;) {
            const size_t got = fread(chunk, 1, std::min<long>(left, sizeof(chunk)), parent);
            if (!got) break;
            fwrite(chunk, 1, got, own);
            left -= static_cast<long>(got);
        }
        fflush(own);
    }
    if (parent) fclose(parent);
    perf_map_file = own;
}
void FrostJIT::write_perf_map(uint64_t pc, const BlockEntry& entry) {
    const auto* start = reinterpret_cast<const uint8_t*>(entry.fn);
    if (!start || start < code_buf_ || start >= code_buf_ + code_buf_limit_) return;
    const uint8_t* end = start + entry.emitted_bytes;
    std::lock_guard<std::mutex> lock(perf_map_mu);
    FILE*& file = perf_map_file;
    if (!file) {
        snprintf(perf_map_path, sizeof(perf_map_path), "/tmp/perf-%d.map", static_cast<int>(getpid()));
        file = fopen(perf_map_path, "a");
        if (!file) return;
    }
    fprintf(file, "%llx %llx aarch64:%llx @%llx\n",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(start)),
            static_cast<unsigned long long>(end - start),
            static_cast<unsigned long long>(pc),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window_base_) + pc));
    fflush(file);
}

namespace {
// BIFROST_CODE_DUMP: the generated bytes of a block, for objdump. No ptrace
// and no root, unlike reading them back from /proc/<pid>/mem. A guest pc is
// not stable across runs (the guest library base is random), so "large" plus
// the block size is the reliable selector.
void dump_block_code(uint64_t pc, const uint8_t* start, size_t size) {
    static std::mutex mu;
    static unsigned written = 0;
    std::lock_guard<std::mutex> lock(mu);
    if (written >= 400) return;
    char path[80];
    snprintf(path, sizeof(path), "/tmp/bifrost-block-%llx.bin",
             static_cast<unsigned long long>(pc));
    FILE* file = fopen(path, "wb");
    if (!file) return;
    fwrite(start, 1, size, file);
    fclose(file);
    ++written;
}
}  // namespace

void FrostJIT::note_published(uint64_t pc, const BlockEntry& entry) {
    remember_code_granules(pc, entry);
    if (dbg().jit_perf_map) write_perf_map(pc, entry);
    if (dbg().code_dump) {
        const auto* start = reinterpret_cast<const uint8_t*>(entry.fn);
        const size_t size = entry.emitted_bytes;
        if (start && size &&
            (dbg().code_dump_large ? size >= 4096 : pc == dbg().code_dump_pc))
            dump_block_code(pc, start, size);
    }
    if (block_starts_.add(pc) && retired_pcs_.erase(pc))  // a retired block was here before
        lean_recompiles.fetch_add(1, std::memory_order_relaxed);
}
void FrostJIT::publish_block(uint64_t pc, const BlockEntry& entry) {
    note_published(pc, entry);
    if (recycles_code_) note_chunk_publication(pc, entry, *this);
    BlockEntry& slot = blocks_[pc];
    // A replaced entry's slots leave the index (a new entry has no targets yet). Its edges must not be linked again: its chunk
    // no longer finds the block when it is reused.
    if (!mt_active()) drop_out_back_refs(pc, slot);
    else if (slot.edges != entry.edges) retire_mt_source(slot);
    slot = entry;
    slot.side_bank = side_bank_;
}

// Appends the words fetched by the current compile when they are exactly
// the block's contiguous instruction range.
void FrostJIT::attach_code_words(BlockEntry& entry, bool contiguous) {
    const size_t count = block_words_.size();
    if (!contiguous || count == 0 || count != static_cast<size_t>(entry.instr_count)) return;
    size_t dep_words = 0;
    for (const auto& dep : flag_deps_scratch_) dep_words += dep.words.size();
    if (entry.flag_deps_count != flag_deps_scratch_.size() ||
        count + dep_words > code_words_.kMaxRun ||
        code_words_.size() > UINT32_MAX - 2 * code_words_.kMaxRun) return;
    entry.code_words_off = static_cast<uint32_t>(code_words_.append_run(block_words_.data(), count));
    entry.code_words_count = static_cast<uint32_t>(count);
    // Dead-NZCV successor words follow the block's own words.
    for (size_t i = 0; i < flag_deps_scratch_.size(); ++i) {
        flag_dep_table_[entry.flag_deps_off + i].words_off = static_cast<uint32_t>(
            code_words_.append_run(flag_deps_scratch_[i].words.data(), flag_deps_scratch_[i].words.size()));
    }
}

// A translation depends only on its fetched instruction words. It stays
// valid while every word matches and its pages remain mapped executable.
// Reads page flags and the window directly: check_access would clear an
// unregistered userfaultfd-missing flag, which invalidation must not do.
bool FrostJIT::block_code_unchanged(const BlockEntry& entry, uint64_t pc) const {
    const uint64_t bytes = static_cast<uint64_t>(entry.code_words_count) * 4;
    if (!bytes || !guest_memory_ || !window_base_ ||
        !entry.inlined_ranges().empty() ||
        entry.code_words_count != static_cast<uint32_t>(entry.instr_count) ||
        pc > guest_memory_->window_size() || bytes > guest_memory_->window_size() - pc)
        return false;
    const auto* flags = guest_memory_->direct_page_flags();
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    for (uint64_t p = pc / Memory::PAGE_SIZE; p <= (pc + bytes - 1) / Memory::PAGE_SIZE; ++p) {
        const uint8_t f = flags[p].load(std::memory_order_acquire);
        if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return false;
    }
    const auto* old = previous_of(entry);
    const auto& words = old ? old->words : code_words_;
    if (std::memcmp(window_base_ + pc, &words[entry.code_words_off], bytes) != 0)
        return false;
    // The successor streams a dead-NZCV exit relied on must still match.
    for (unsigned i = 0; i < entry.flag_deps_count; ++i) {
        const FlagDep& dep = flag_dep_of(entry, i);
        const uint64_t dep_bytes = static_cast<uint64_t>(dep.count) * 4;
        if (!dep_bytes || dep.words_off == UINT32_MAX ||
            dep.pc > guest_memory_->window_size() || dep_bytes > guest_memory_->window_size() - dep.pc)
            return false;
        for (uint64_t p = dep.pc / Memory::PAGE_SIZE; p <= (dep.pc + dep_bytes - 1) / Memory::PAGE_SIZE; ++p) {
            const uint8_t f = flags[p].load(std::memory_order_acquire);
            if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return false;
        }
        if (std::memcmp(window_base_ + dep.pc, &words[dep.words_off], dep_bytes) != 0)
            return false;
    }
    return true;
}

// Compiles that run under the shared table lock cannot be seen by the
// early-out below. They log every range that changes meanwhile and check it
// before publication. The fences pair with translate_entry: either the
// compile observes the change, or the change is logged.
void FrostJIT::log_invalidation_for_compiles(uint64_t lo, uint64_t hi) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    auto note = [&](FrostJIT& compiler) {
        if (!compiler.shared_compile_active_.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> g(compiler.compile_invalidations_mu_);
        if (compiler.compile_invalidations_.size() >= 64) compiler.compile_invalidations_overflow_ = true;
        else compiler.compile_invalidations_.emplace_back(lo, hi);
    };
    note(*this);
    // A thread that changes a mapping comes here without the table lock, also for a retired instance that the reaper is releasing.
    std::shared_lock<std::shared_mutex> keep(compilers_release_mu_);
    const size_t count = compilers_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) note(*compilers_[i]);
}

void FrostJIT::invalidate_range(uint64_t addr, uint64_t size, CodeInvalidation reason) {
    if (size == 0) return;
    const uint64_t lo = addr & ~Memory::PAGE_MASK;
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end)) { invalidate_all(); return; }
    uint64_t hi;
    if (__builtin_add_overflow(end, Memory::PAGE_MASK, &hi))
        hi = UINT64_MAX & ~Memory::PAGE_MASK;
    else
        hi &= ~Memory::PAGE_MASK;
    if (hi <= lo) { invalidate_all(); return; }
    // Cache maintenance names exact lines. Mapping and protection changes
    // apply to whole pages even when the guest length is not page-aligned.
    const bool by_line = reason == CodeInvalidation::CacheMaintenance;
    const uint64_t first = by_line ? addr : lo, last = by_line ? end : hi;
    log_invalidation_for_compiles(first, last);
    auto& stats = invalidation_stats[static_cast<size_t>(reason)];
    stats.calls.fetch_add(1, std::memory_order_relaxed);
    const uint64_t glo = CodeIndex::granule_of(first);
    const uint64_t last_granule = CodeIndex::granule_of(last - 1);  // last > first
    const uint64_t ghi = last_granule + std::min(CodeIndex::kGranule, UINT64_MAX - last_granule);
    // Data-only ranges (most mappings, data-cache maintenance) touch no
    // indexed granule; answer them without blocking table readers.
    if (!dbg().no_code_page_filter) {
        lock_table_shared();
        std::shared_lock<std::shared_mutex> g(blocks_mutex_, std::adopt_lock);
        if (!code_index_.any(glo, ghi)) return;
    }
    lock_table();
    std::unique_lock<std::shared_mutex> g(blocks_mutex_, std::adopt_lock);
    // 1. Collect victims: blocks whose [pc, pc+instr_count*4) or an inlined
    // BL-leaf dependency range overlaps [first, last). Granules only
    // locate candidates: a 64-byte cache-line publish must neither drop nor
    // scan unrelated translations elsewhere on its page.
    std::vector<uint64_t> victims;
    victims.reserve(4);
    auto ranges_overlap = [&](uint64_t b, uint64_t e) { return b < last && e > first; };
    auto overlaps = [&](uint64_t b, const BlockEntry& entry) {
        if (ranges_overlap(b, b + static_cast<uint64_t>(entry.instr_count) * 4)) return true;
        for (const auto& r : entry.inlined_ranges())
            if (ranges_overlap(r.first, r.first + static_cast<uint64_t>(r.second) * 4)) return true;
        for (unsigned i = 0; i < entry.flag_deps_count; ++i) {
            const FlagDep& dep = flag_dep_of(entry, i);
            if (ranges_overlap(dep.pc, dep.pc + static_cast<uint64_t>(dep.count) * 4)) return true;
        }
        return false;
    };
    if (dbg().no_code_page_filter) {
        for (const auto& kv : blocks_)
            if (overlaps(kv.first, kv.second)) victims.push_back(kv.first);
    } else {
        // mmap/munmap/mprotect and ART GC change data mappings much more often
        // than code mappings, and guest JITs issue IC IVAU per cache line.
        // Visit only blocks indexed on these granules instead of the whole
        // table. The walk handles enormous ranges without visiting every
        // granule.
        code_index_.visit(glo, ghi, [&](uint64_t pc) {
            const auto it = blocks_.find(pc);
            if (it == blocks_.end()) return false;  // retired: prune
            if (overlaps(pc, it->second)) victims.push_back(pc);
            return true;
        });
        // A block spanning several granules in the range is listed on each.
        std::sort(victims.begin(), victims.end());
        victims.erase(std::unique(victims.begin(), victims.end()), victims.end());
    }
    // Cache maintenance and mprotect leave the bytes in place: a block whose
    // words are unchanged and still executable is as valid as a retranslation.
    if (invalidation_keeps_unchanged(reason)) {
        size_t kept = 0;
        for (uint64_t pc : victims) {
            auto it = blocks_.find(pc);
            if (it != blocks_.end() && block_code_unchanged(it->second, pc)) continue;
            victims[kept++] = pc;
        }
        stats.kept.fetch_add(victims.size() - kept, std::memory_order_relaxed);
        victims.resize(kept);
    }
    stats.retired.fetch_add(victims.size(), std::memory_order_relaxed);
    if (victims.empty()) return;
    retire_blocks_locked(victims);
}

void FrostJIT::retire_blocks_locked(const std::vector<uint64_t>& selected) {
    // Caller holds the table lock and has selected exact victims.
    if (selected.empty()) return;
    // A block with mid-block exits owns stub entries (SideExit.cpp); they go with it.
    std::vector<uint64_t> with_stubs;
    if (!side_stubs_.empty()) {
        with_stubs = selected;
        for (uint64_t pc : selected) {
            auto stubs = side_stubs_.find(pc);
            if (stubs == side_stubs_.end()) continue;
            with_stubs.insert(with_stubs.end(), stubs->second.begin(), stubs->second.end());
            side_stubs_.erase(stubs);
        }
        for (uint64_t pc : selected) side_exit_table_.erase(pc);
    }
    const std::vector<uint64_t>& victims = with_stubs.empty() ? selected : with_stubs;
    // Publish the victims to retire_history() before the epoch bump. Threads that can replay
    // the history erase those PCs instead of clearing their whole dispatch cache.
    for (uint64_t vpc : victims) note_retired_pc(vpc);
    invalidate_dispatch_cache(0);
    auto unpatch_slot = [&](size_t off) {
        if (off + 5 > CODE_BUF_SIZE) return;
        if (code_buf_[off] != 0xE9) return;  // not patched — leave alone
        // Chain-skip falls through all five bytes. Leaving the old rel32
        // behind would execute displacement bytes as instructions.
        write_unpatched_slot(off);
    };
    if (!mt_active()) make_writable();
    // The victims' own slots leave their targets' lists after the loop, one pass per target.
    std::vector<std::pair<uint64_t, uint64_t>> out_refs;  // (target, victim)
    for (uint64_t vpc : victims) {
        auto victim_entry = blocks_.find(vpc);
        if (victim_entry != blocks_.end()) {
            retire_mt_source(victim_entry->second);
            if (recycles_code_) note_chunk_retirement(victim_entry->second);
            const uint64_t target = victim_entry->second.chain_target_pc, taken = victim_entry->second.taken_chain_target_pc;
            if (!mt_active() && target != 0) out_refs.emplace_back(target, vpc);
            if (!mt_active() && taken != 0 && taken != target) out_refs.emplace_back(taken, vpc);
        }
        if (mt_active())
            mt_targets_.with(vpc, [](EdgeTarget& target) {
                target.block = nullptr;
                for (MtEdge* edge = target.in; edge; edge = edge->next_in) edge->target.store(0, std::memory_order_release);
            });
        // 2. Unpatch predecessors chained to this victim.
        auto bref = back_refs_.find(vpc);
        if (bref != back_refs_.end()) {
            for (uint64_t src_pc : bref->second) {
                auto sit = blocks_.find(src_pc);
                if (sit == blocks_.end()) continue;
                BlockEntry& se = sit->second;
                if (se.chained && se.chain_target_pc == vpc) {
                    unpatch_slot(se.chain_patch_off);
                    se.chained = false;
                }
                if (se.taken_chained && se.has_taken_chain_slot
                    && se.taken_chain_target_pc == vpc) {
                    unpatch_slot(se.taken_chain_patch_off);
                    se.taken_chained = false;
                }
            }
            back_refs_.erase(bref);
        }
        // 3. Erase the victim. Its bytes are reused only by chunk recycling, after an epoch fence (CodeRecycling.cpp).
        // Direct calls into it return to their slow path and are queued in
        // pending_call_sites_, so a retranslation re-patches them.
        if (!mt_active()) unpatch_direct_calls(vpc);
        if (victim_entry != blocks_.end()) {
            retired_pcs_.insert(vpc);
            // The table stayed locked and only other tables changed since the find.
            blocks_.erase(victim_entry);
        }
        // 4. Drop this thread's fast-path entries for the victim.
        if (tls_last_block_.pc == vpc) tls_last_block_ = LastBlockCache{};
        inline_cache_erase(vpc);
        ibl_erase(vpc);
    }
    std::sort(out_refs.begin(), out_refs.end());
    std::vector<uint64_t> srcs;
    for (size_t i = 0; i < out_refs.size();) {
        const uint64_t target = out_refs[i].first;
        srcs.clear();
        for (; i < out_refs.size() && out_refs[i].first == target; ++i) srcs.push_back(out_refs[i].second);
        drop_back_refs(target, srcs.data(), srcs.size());
    }
    std::atomic_thread_fence(std::memory_order_release);
    if (!mt_active()) make_executable();
}
void FrostJIT::invalidate_all() {
    log_invalidation_for_compiles(0, UINT64_MAX);
    lock_table();
    std::unique_lock<std::shared_mutex> g(blocks_mutex_, std::adopt_lock);
    invalidate_dispatch_cache(1);
    code_index_.clear();
    side_stubs_.clear();
    side_exit_table_.clear();
    for (auto& edge : mt_edges_) edge->retire();
    reset_edge_targets();
    if (blocks_.empty()) return;
    for (const auto& kv : blocks_) retired_pcs_.insert(kv.first);
    if (mt_active()) {
        blocks_.clear(); back_refs_.clear(); reg_pass_.clear(); reg_stubs_.clear();
        tls_last_block_ = LastBlockCache{};
        clear_inline_cache();
        return;
    }
    make_writable();
    for (const auto& kv : blocks_) unpatch_direct_calls(kv.first);
    for (auto& kv : blocks_) {
        BlockEntry& e = kv.second;
        if (e.chained && e.chain_patch_off + 5 <= CODE_BUF_SIZE
            && code_buf_[e.chain_patch_off] == 0xE9) {
            write_unpatched_slot(e.chain_patch_off);
            e.chained = false;
        }
        if (e.taken_chained && e.has_taken_chain_slot
            && e.taken_chain_patch_off + 5 <= CODE_BUF_SIZE
            && code_buf_[e.taken_chain_patch_off] == 0xE9) {
            write_unpatched_slot(e.taken_chain_patch_off);
            e.taken_chained = false;
        }
    }
    blocks_.clear();
    back_refs_.clear();
    reg_pass_.clear(); reg_stubs_.clear();
    // Keep pending_call_sites_ (see invalidate_range rationale).
    tls_last_block_ = LastBlockCache{};
    clear_inline_cache();
    std::atomic_thread_fence(std::memory_order_release);
    make_executable();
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
void FrostJIT::enter_multithreaded() {
    // Sticky: only the FIRST transition into multithreaded execution does
    // the purge. After that every writer checks mt_active_ and bails.
    bool expected = false;
    if (!mt_active_.compare_exchange_strong(expected, true)) return;
    jit_start_preempt_ticker();
    poll_page_.hold();  // frames retained below may still loop in single-thread code
    if (dbg().jit_verify)
        fprintf(stderr, "[VERIFY] suspended: concurrent guest execution requires oracle tests; shared-memory replay is unsafe\n");
    // No second vCPU exists yet. Retire legacy ST instruction patches once,
    // including frames retained by a guest call that created the thread.
    std::unique_lock<std::shared_mutex> lock(blocks_mutex_);
    make_writable();
    for (auto& edge : mt_edges_) edge->retire();
    reset_edge_targets();
    for (auto& kv : blocks_) {
        auto& entry = kv.second;
        for (size_t off : {entry.chain_patch_off, entry.taken_chain_patch_off})
            if (off && off + 5 <= CODE_BUF_SIZE && code_buf_[off] == 0xE9) {
                write_unpatched_slot(off);
            }
    }
    make_executable();
    // MT publication appends code while other host threads execute from
    // this buffer, and they invalidate it. A W^X toggle (per-thread JIT
    // mode keeps W^X on) flips the WHOLE buffer to RW under them: SIGSEGV
    // ACCERR on their next fetch. MT code stays RWX, like the shared JIT.
    if (wex_enabled_) {
        if (mprotect(code_buf_, code_buf_limit_, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            wex_enabled_ = false;
        } else {
            jit_disabled_.store(true, std::memory_order_relaxed);
            fprintf(stderr, "[frostjit] cannot make code buffer RWX for threads: %s\n",
                    strerror(errno));
        }
    }
    invalidate_dispatch_cache(2);
    for (const auto& kv : blocks_) retired_pcs_.insert(kv.first);
    blocks_.clear(); back_refs_.clear(); reg_pass_.clear(); reg_stubs_.clear();
    code_index_.clear();
}
} // namespace arm64emu
