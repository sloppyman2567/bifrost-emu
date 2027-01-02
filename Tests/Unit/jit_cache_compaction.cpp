// Host-only side-table invariants. Built with -fno-access-control, like jit_emitter_slow_paths.
// We deliberately stop at the bank change so that a publication and invalidation always land
// between two slices. No timing assumptions, generated code or scheduler luck required.
#include "System/Core/Emulator.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include <cassert>
#include <cstdio>
#include <memory>
using namespace arm64emu;
using J = FrostJIT;

// A large program with some pages full of block starts, as a JavaScript engine writes them, and many with a few: a lookup must
// still find its slot within a few steps.
static void check_target_slots() {
    LockedMap<EdgeTarget> map;
    for (uint64_t page = 0; page < 16384; ++page)
        for (uint64_t pc = 0; pc < (page % 8 ? 128 : 1024); pc += 4) map.at(0x7200000000 + page * 4096 + pc);
    size_t steps = 0;
    for (const auto& shard : map.shards_)
        for (size_t i = 0; i < shard.map.slot_count(); ++i)
            if (const auto& slot = shard.map.slots_[i]; slot.entry) steps += ((i - slot.hash) & shard.map.mask_) + 1;
    std::printf("jit_cache_compaction: %.1f slots a lookup\n", double(steps) / map.size());
    assert(steps < 3 * map.size());
}

int main() {
    check_target_slots();
    auto emu = std::make_unique<Emulator>();
    auto owner = std::make_unique<J>();
    J& j = *owner;
    j.set_renewable(true);
    j.mt_active_.store(true);
    j.set_direct_window(emu->mem().direct_window(), &emu->mem());
    constexpr uint64_t first = 0x50000, next = first + 0x1000;
    assert(emu->mem().map_range(first, 8192));
    assert(emu->mem().mprotect_guest(first, 8192, 7));
    auto block = [&](J& dst, uint64_t pc, uint32_t offset) {
        BlockEntry e;
        e.fn = reinterpret_cast<decltype(e.fn)>(j.code_buf_ + offset);
        const uint32_t words[] = {offset, offset + 1};
        emu->mem().write(pc, words, 4);
        emu->mem().write(pc + 128, words + 1, 4);
        e.instr_count = e.code_words_count = e.flag_deps_count = 1;
        e.code_words_off = dst.code_words_.append_run(words, 2);
        e.flag_deps_off = dst.flag_dep_table_.size();
        dst.flag_dep_table_.push_back({pc + 128, 1, e.code_words_off + 1});
        RegPass p;
        p.entry_layout = 0x020102;
        p.regs_entry_off = offset + 8;
        p.stub_first = dst.reg_stubs_.size();
        p.stub_count = 1;
        dst.reg_stubs_.push_back({offset + 16, 2});
        e.reg_pass = dst.add_reg_pass(p);
        return e;
    };
    auto check = [&](uint64_t pc, uint32_t offset) {
        const auto& e = j.blocks_.at(pc);
        assert(j.block_code_unchanged(e, pc));
        assert(j.reg_pass_of(e)->regs_entry_off == offset + 8);
        if (J::chain_skip_enabled()) assert(j.chain_target_for(uint64_t{0x0101}, e) == j.code_buf_ + offset + 16);
    };

    // Identical offsets in two banks must name different words, flag dependencies and stub entries.
    j.publish_block(first, block(j, first, 32));
    j.previous_tables_ = std::make_unique<J::PreviousTables>();
    j.previous_tables_->words.swap(j.code_words_);
    j.previous_tables_->deps.swap(j.flag_dep_table_);
    j.previous_tables_->passes.swap(j.reg_pass_);
    j.previous_tables_->stubs.swap(j.reg_stubs_);
    j.side_bank_ = !j.side_bank_;
    // The serialized compiler collects edges before publishing. Its new layout and the
    // previous bank's unrelated layout deliberately have the same one-based index.
    BlockEntry fresh;
    fresh.chain_patch_off = 72;
    RegPass pass;
    pass.exit_layout = 0x0101;
    fresh.reg_pass = j.add_reg_pass(pass);
    auto* edge = j.create_chain_edge(first, false, fresh.chain_patch_off);
    j.collect_edges(fresh);
    assert(edge->layout == pass.exit_layout);
    j.mt_edges_.truncate(0);
    j.reg_pass_.truncate(0);

    auto compiler = std::unique_ptr<J>(new J(j));
    compiler->staged_entry_ = block(*compiler, next, 64);
    compiler->staged_ = true;
    compiler->prepare_publication(next);
    auto out = compiler->staged_entry_;
    j.adopt_staged(*compiler, next, out);
    assert(out.side_bank == j.side_bank_ && j.blocks_.at(next).side_bank == j.side_bank_);
    check(first, 32);
    check(next, 64);
    j.invalidate_range(first + 128, 4, CodeInvalidation::CacheMaintenance);
    check(first, 32);
    const uint32_t changed = 99;
    emu->mem().write(first + 128, &changed, 4);
    j.invalidate_range(first + 128, 4, CodeInvalidation::CacheMaintenance);
    assert(!j.blocks_.count(first));
    check(next, 64);
    j.previous_tables_.reset();
    j.publish_block(first, block(j, first, 96));
    assert(j.blocks_.at(first).side_bank == j.side_bank_);

    // Run the real path twice. Only drained edge cells can go away, and a surviving cell's raw
    // address must not change even if its owning slot moved into a hole in an earlier slice.
    j.mt_edge_source_.reset();
    j.mt_word_source_.reset();
    const size_t initial_slabs = j.mt_slab_pages_.out();
    // Keep the last word in a full slab, not the lone word in the final slab.
    // Its siblings must release their individual records without moving this word.
    constexpr size_t words = MtCell::Words::kRecords, edges = 16 * words + 1, survivor = edges - 2;
    for (size_t i = 0; i < edges; ++i) {
        MtEdgePtr edge(j.mt_edge_source_.make(j.mt_slab_pages_));
        j.edge_word(*edge);
        if (i % words) assert(edge->target.word() == j.mt_edges_[i - 1]->target.word() + 1);
        edge->reclaimed = i != survivor;
        j.mt_edges_.push_back(std::move(edge));
    }
    auto* live = j.mt_edges_[survivor].get();
    live->target.cold = 123;
    live->target.store(456);
    auto* word = live->target.word();
    j.mt_edge_source_.reset();  // as on lease change: only the edges retain their slabs
    j.mt_word_source_.reset();
    const auto& held = MtCell::Words::of(word)->held;
    assert(held == words);
    assert(j.mt_slab_pages_.out() == initial_slabs + 17 + (edges + MtEdges::kRecords - 1) / MtEdges::kRecords);
    j.has_reclaimed_edges_ = true;
    for (unsigned round = 1; round <= 2; ++round) {
        while (!j.side_tables_due_locked()) j.code_words_.push_back(0);
        j.recycle_wanted_.store(true);
        j.recycle_code_chunks();
        std::unique_lock<std::mutex> lock(j.recycler_mutex_);
        j.recycler_wake_.wait(lock, [&] { return !j.recycler_busy_ && !j.recycle_wanted(); });
        lock.unlock();
        assert(j.recycle_compactions.load() == round && !j.previous_tables_);
        assert(j.code_words_.size() == 4 && j.flag_dep_table_.size() == 2);
        assert(j.reg_pass_.size() == 2 && j.reg_stubs_.size() == 2);
        assert(j.mt_edges_.size() == 1 && j.mt_edges_[0].get() == live);
        assert(j.mt_edges_.capacity() == j.mt_edges_.kMaxRun);
        assert(j.mt_slab_pages_.out() == initial_slabs + 2);  // its own and its word's
        assert(held == 1);
        assert(live->target.word() == word && word->load() == 456);
        assert(live->target.load() == 456);
        live->target.store(0);
        assert(live->target.load() == 0 && word->load() == 123);
        live->target.store(456);
        check(first, 96);
        check(next, 64);
    }
    j.mt_edges_.clear();
    assert(j.mt_slab_pages_.out() == initial_slabs);
    std::puts("jit_cache_compaction: generation change, staged publication, invalidation and edge ownership PASS");
}
