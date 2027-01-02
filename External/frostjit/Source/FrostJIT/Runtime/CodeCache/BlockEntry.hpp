// BlockEntry.hpp — what the JIT's tables hold for a translated block: its entry, the edges it leaves through and the registers it passes.
//
// FrostJIT owns the tables (blocks_, mt_edges_, mt_targets_, reg_pass_, reg_stubs_) and their locks; these are the records in them.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>
namespace arm64emu {
struct CPU;
class ExecutionContext;
// The rel32 of a published jump or call, which other CPUs may be running. AMD allows one store inside an aligned quadword of live code and
// names a branch offset as the example (AMD64 manual volume 2, 7.6.1, asynchronous modification); HotSpot relies on the same for its calls.
// A CPU sees the old target or the new one. Never write any other byte of published MT code.
struct Rel32 {
    static constexpr bool fits(uint64_t at) { return (at & 7) <= 4; }
    static uint64_t load(const uint8_t* at) {
        int32_t rel;
        asm volatile("movl (%1), %0" : "=r"(rel) : "r"(at) : "memory");
        return reinterpret_cast<uint64_t>(at) + 4 + static_cast<int64_t>(rel);
    }
    static void store(uint8_t* at, uint64_t to) {
        const int32_t rel = static_cast<int32_t>(to - (reinterpret_cast<uint64_t>(at) + 4));
        asm volatile("movl %1, (%0)" : : "r"(at), "r"(rel) : "memory");
    }
};
// Pages for the slabs below, cut from mappings of 256 KiB: malloc puts a header beside each aligned page and loses most of the next one.
// A page that comes back is used again; the mappings go with the pool, or with release() once no page is out.
class SlabPages {
    static constexpr size_t kMapping = 256 * 1024;
    std::mutex mutex_;
    std::vector<void*> mappings_, free_;
    size_t out_ = 0;
public:
    static constexpr size_t kPage = 4096;
    SlabPages() = default;
    SlabPages(const SlabPages&) = delete;
    SlabPages& operator=(const SlabPages&) = delete;
    ~SlabPages() { release(); }
    void* take();  // throws std::bad_alloc
    void give_back(void* page);
    void release();
    size_t out() { std::lock_guard<std::mutex> lock(mutex_); return out_; }
    void renew_lock() { new (&mutex_) std::mutex(); }  // in a fork child
};
// Records of one kind side by side in a page, which goes back when the last of them does. Only the compiler that made a slab takes
// records from it, and it holds the slab meanwhile; whoever drops a record finds its slab from the address. A compiler's records
// belong to the code chunks it filled one after the other, and recycling drains those together.
template <class T> class RecordSlab {
    struct alignas(64) Header { std::atomic<uint32_t> held{1}; SlabPages* pages; };  // held: by the compiler, and by each record
    static Header* of(void* record) { return reinterpret_cast<Header*>(reinterpret_cast<uintptr_t>(record) & ~uintptr_t{SlabPages::kPage - 1}); }
    static void drop(Header* slab) {
        if (slab->held.fetch_sub(1, std::memory_order_acq_rel) == 1) slab->pages->give_back(slab);
    }
public:
    static constexpr size_t kRecords = (SlabPages::kPage - sizeof(Header)) / sizeof(T);
    // A compiler's hold on the slab it takes records from.
    class Source {
        Header* slab_ = nullptr;
        size_t next_ = kRecords;
    public:
        Source() = default;
        Source(const Source&) = delete;
        Source& operator=(const Source&) = delete;
        ~Source() { reset(); }
        void reset() { if (slab_) drop(slab_); slab_ = nullptr; next_ = kRecords; }
        T* make(SlabPages& pages) {
            if (next_ == kRecords) {
                reset();
                slab_ = new (pages.take()) Header{.pages = &pages};
                next_ = 0;
            }
            slab_->held.fetch_add(1, std::memory_order_relaxed);
            return new (reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slab_) + sizeof(Header) + next_++ * sizeof(T))) T();
        }
    };
    struct Drop { void operator()(T* record) const { Header* const slab = of(record); record->~T(); drop(slab); } };
};
// Where an edge's jump goes: a direct jump's own rel32 (`site`), or a data word that the code reads (`jmp [word]`: recorded blocks, whose
// bytes must not depend on addresses, and calls of the ordinary layout). An empty edge goes to `cold`, the exit that follows the jump,
// and reads as 0.
struct MtCell {
    using Word = std::atomic<uint64_t>;
    // A `jmp [word]` reads just one word, so the words have slabs of their own: no cache line of one holds another edge's links.
    using Words = RecordSlab<Word>;
private:
    static constexpr uint64_t kSite = uint64_t{1} << 63;
    uint64_t to_ = 0;  // the word's address, or the site's with kSite
public:
    uint64_t cold = 0;  // set while the edge is emitted, before it is published
    MtCell() = default;
    MtCell(const MtCell&) = delete;
    MtCell& operator=(const MtCell&) = delete;
    ~MtCell() { if (Word* owned = word()) Words::Drop()(owned); }
    Word* word() const { return to_ & kSite ? nullptr : reinterpret_cast<Word*>(to_); }
    uint8_t* site() const { return to_ & kSite ? reinterpret_cast<uint8_t*>(to_ & ~kSite) : nullptr; }
    // An edge gets one of the two, once; it owns the word.
    void set_word(Word* word) { to_ = reinterpret_cast<uint64_t>(word); }
    void set_site(uint8_t* site) { to_ = reinterpret_cast<uint64_t>(site) | kSite; }
    void forget_site() { if (to_ & kSite) to_ = 0; }  // its code is gone
    void store(uint64_t v, std::memory_order order = std::memory_order_seq_cst) {
        if (uint8_t* at = site()) Rel32::store(at, v ? v : cold);
        else if (Word* at = word()) at->store(v ? v : cold, order);
    }
    uint64_t load(std::memory_order order = std::memory_order_seq_cst) const {
        const uint64_t v = site() ? Rel32::load(site()) : word() ? word()->load(order) : 0;
        return v == cold ? 0 : v;
    }
    // For good: the code around a site is reused after its block's retirement, and tables can still reach the edge then.
    void close(std::memory_order order = std::memory_order_seq_cst) { store(0, order); forget_site(); }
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
    void retire() { live = false; target.close(std::memory_order_release); }  // under the table lock
};
// Generated code holds only the word, which moves neither with its table entry nor when a chunk is sealed.
static_assert(sizeof(MtEdge) == 72);
using MtEdges = RecordSlab<MtEdge>;
using MtEdgePtr = std::unique_ptr<MtEdge, MtEdges::Drop>;
struct BlockEntry;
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
    // Fields are grouped by size so that the entry, of which blocks_ has
    // one per translation (~700k in an Android game), carries no padding:
    // with its pc it is two cache lines. Code-buffer offsets fit 32 bits
    // (CODE_BUF_SIZE). What few blocks have goes to Extras.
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
    struct Extras {
        std::vector<StoreInfo> store_infos;  // only in BIFROST_JIT_VERIFY mode
        // Inlined BL-leaf callee ranges: (callee_pc, instr_count) pairs for
        // every leaf inlined into this block (ir counts them in instr_count
        // but they live at the callee address, not contiguous with the
        // caller). invalidate_range checks these too — an SMC on an
        // inlined leaf must drop its inliner.
        std::vector<std::pair<uint64_t, int>> inlined_ranges;
    };
    // Shared, so that the hot path's `entry = it->second` copies no vector; not changed once the block is published.
    std::shared_ptr<Extras> extras;
    Extras& make_extras() { if (!extras) extras = std::make_shared<Extras>(); return *extras; }
    const std::vector<std::pair<uint64_t, int>>& inlined_ranges() const {
        static const std::vector<std::pair<uint64_t, int>> none;
        return extras ? extras->inlined_ranges : none;
    }
    MtEdge* edges = nullptr;        // the multithreaded edges it leaves through, linked by next_out
    uint32_t reg_pass = 0;          // 1 + index into reg_pass_ (register passing, RegisterPassing.cpp); 0: none
    uint32_t chain_patch_off = 0;   // offset of the 5-byte chain slot in code_buf_
    uint32_t taken_chain_patch_off = 0;   // offset of the taken-path slot
    uint32_t selfloop_patch_off = 0;  // ST `jmp`/`je rel32` slot or MT guarded body edge
    uint32_t emitted_bytes = 0;    // actual host code size
    uint32_t verify_count = 0;
    int     instr_count = 0;      // number of ARM64 instructions in this block (a loop body it holds twice counts once)
    int     interp_only_count = 0; // number of ARM instructions to step for interp_only blocks
    int     call_interp_count = 0; // post-optimization IR CALL_INTERP count
    // The instruction words this translation fetched, as a span of
    // code_words_. Recorded only for contiguous blocks (no inlined
    // leaf or followed branch). Cache maintenance and mprotect keep a
    // block whose words still match and remain executable; a zero
    // count always retires it.
    uint32_t code_words_off = 0;
    uint32_t code_words_count = 0;
    // Successor instruction streams this translation relied on to omit a
    // dead NZCV store at an exit (exit_flags_dead): flag_deps_count records
    // at flag_dep_table_[flag_deps_off]. Like inlined_ranges they are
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
    bool    quick = false;  // quick start's: quick_budgets_ and quick_taken_ hold its counts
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
static_assert(sizeof(BlockEntry) == 120);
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
} // namespace arm64emu
