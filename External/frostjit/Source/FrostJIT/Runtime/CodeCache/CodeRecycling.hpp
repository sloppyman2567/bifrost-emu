// CodeRecycling.hpp — the code chunks of the shared instance and the worker that reuses the oldest ones (CodeRecycling.cpp).
#pragma once
#include "FrostJIT/Carry/CarryProfile.hpp"
#include "FrostJIT/Runtime/CodeCache/BlockEntry.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <utility>
#include <vector>
namespace arm64emu {
struct CodeRecyclingState {
    // ── Code chunk recycling (Runtime/CodeCache/CodeRecycling.cpp) ─────────────────────────────────────────────────────────────────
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
    // The buffer asks for huge pages, and the kernel may move memory about for over 100 ms to make one, at the first write to it. So the
    // worker below writes to them first (prepare_code_pages), as far ahead of the leases as code_pages_ahead says.
    static constexpr size_t kHugePage = 2 * 1024 * 1024;
    std::atomic<bool> code_pages_wanted_{false};
    std::atomic<size_t> code_pages_ready_{0};  // the huge pages that start before this offset have been written to
    // One lazily created worker per shared MT instance. It never runs generated code or registers
    // as a guest. Idle workers wait for a low-water request or for pages to prepare; no polling or work at ordinary dispatch.
    std::mutex recycler_mutex_;
    std::condition_variable recycler_wake_;
    pthread_t recycler_thread_{};
    bool recycler_started_ = false, recycler_busy_ = false;
    std::atomic<bool> recycler_stop_{false};  // also checked between slices on final teardown
    bool recycle_waited_ = false;  // under lease_mutex_, as the start below: such a compile happened since the last drain
    bool recycling_now_ = false;   // under lease_mutex_: a round is retiring its batch (neither sealed nor draining)
    // What a round does at most per hold of the table lock in multithreaded code, and what it does before it looks for a waiting
    // thread (table_wanted) and lets it go first: 10 to 20 us, about what a waiter spins before it sleeps.
    static constexpr size_t kRetireSlice = 512, kRetireStep = 16;    // block candidates
    static constexpr size_t kMigrateSlice = 1024, kMigrateStep = 64;  // entries of the side tables
    static constexpr size_t kEdgeSlice = 2048, kEdgeStep = 32;
    static constexpr size_t kPruneSlicePages = 48, kPruneStepPages = 4;  // of the code index
    std::chrono::steady_clock::time_point drain_started_{};
    size_t side_tables_after_compaction_ = 0;
    bool has_reclaimed_edges_ = false;  // under lease_mutex_, set only once a chunk has drained
    std::atomic<unsigned> table_waiters_{0};  // threads that found the table, the core compiler or the leases taken, spinning or asleep
    std::atomic<unsigned> table_turns_{0};    // how many such waits have ended
    std::pair<size_t, size_t> cold_stubs_range_{0, 0};  // {offset, bytes}
};
} // namespace arm64emu
