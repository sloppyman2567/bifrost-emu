// CPU.hpp — ARM64 register file + PSTATE + per-vCPU state.
//
// A CPU instance represents one virtual CPU (vCPU). The Emulator owns one
// main_cpu_ plus N cloned vCPUs (one per guest thread spawned via clone()).
//
// The CPU owns:
//   - The 31 general-purpose registers (X0..X30) + SP + PC + PSTATE
//   - The 32 SIMD/FP registers (V0..V31), stored as low/high 64-bit halves
//   - Per-vCPU decode cache (2-way set-associative, 1.7 MiB of address space, mapped on first use)
//   - Per-vCPU page cache (for the Memory hot path)
//   - Local exclusive monitor state (for LDXR/STXR atomics)
//   - Thread-local storage pointers (TPIDR_EL0, TPIDRRO_EL0)
//   - Clear-child-tid pointer (for clone(CLONE_CHILD_CLEARTID) + futex)
#pragma once
#include "Bifrost/Types.hpp"
#include "System/Core/GuestRegs.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sys/resource.h>
#include <vector>
namespace arm64emu {
class Emulator;
struct GuestDebugControl;
// Saved CPU state for one signal delivery. Signal frames are PER-THREAD
// (each thread owns its own handler-call stack), so the stack lives in CPU,
// not in the process-wide SignalTable. The definition lives here rather
// than signal.h to avoid a CPU.hpp <-> signal.h include cycle.
// One SIMD&FP register Vn, its 128 bits in host (little-endian) order: lo is
// bits 63:0 (Dn, and the low lanes), hi bits 127:64. Contiguous and 16-byte
// aligned, so generated code moves a whole register with one 16-byte access.
struct alignas(16) VReg {
    uint64_t lo, hi;
};
struct SignalFrame {
    uint64_t regs[31];   // X0..X30
    uint64_t sp;
    uint64_t pc;
    uint32_t pstate;
    int      signo;       // which signal this frame is for
    uint64_t saved_mask;  // signal mask to restore on rt_sigreturn
    uint64_t fault_addr;  // si_addr for SIGSEGV/SIGBUS
    int      si_code;     // si_code for siginfo_t
    bool     on_altstack; // was the handler entered on the altstack?
    // FP/SIMD state must survive handler execution: handlers using NEON
    // (crypto, DSP, image processing) would otherwise see corrupted V regs.
    VReg v[32];
    uint32_t fpcr;
    uint32_t fpsr;
    // TLS + exclusive state: a handler calling pthread funcs or LDXR/STXR
    // would otherwise corrupt TP / succeed a stale reservation across
    // sigreturn. Real hardware clears exclusives on exception entry and
    // the kernel restores TP from sigcontext.
    uint64_t tpidr_el0 = 0;
    uint64_t tpidrro_el0 = 0;
};
// CPU::nzcv_host bits (see there) and conversions to and from the
// architectural NZCV layout (N=31, Z=30, C=29, V=28).
constexpr uint32_t kHostN = 0x8000, kHostZ = 0x4000, kHostC = 0x100, kHostV = 0x1;
constexpr uint32_t host_from_arm_nzcv(uint32_t arm) {
    return ((arm >> 31) & 1 ? kHostN : 0) | ((arm >> 30) & 1 ? kHostZ : 0) |
           ((arm >> 29) & 1 ? 0 : kHostC) | ((arm >> 28) & 1 ? kHostV : 0);
}
constexpr uint32_t arm_from_host_nzcv(uint32_t host) {
    return (host & kHostN ? 1u << 31 : 0) | (host & kHostZ ? 1u << 30 : 0) |
           (host & kHostC ? 0 : 1u << 29) | (host & kHostV ? 1u << 28 : 0);
}
void* jit_no_targets();  // FrostJIT::no_targets_ (Runtime/CodeCache/CodeCache.cpp)

class CPU {
public:
    // The first 256 bytes are the ones generated code reaches with an 8-bit displacement (FrostJIT::kCpuBias): what
    // block exits read, then SP, x0-x25, x29 and x30. Keep the order; FrostJIT.cpp checks the offsets.
    // Host-only: the DispatchCaches::IblTable (indirect-branch targets) generated code
    // looks in, bound at every native entry (FrostJIT::bind_ibl). Never null: a CPU starts with the table that never matches.
    void* jit_ibl_table = jit_no_targets();
    // Host-only: the preemption epoch this CPU last observed at a dispatch
    // boundary (jit_grant_lease). Polled read-only by backward edges and
    // self-loops (single-thread ones only without a poll page, PollPage.hpp);
    // a bumped global epoch returns the thread to the dispatcher.
    uint32_t jit_epoch_seen = 0;
    // NZCV in the image x86 `lahf; seto al` leaves in AX, so generated code
    // stores it in three instructions and reloads it with `add al, 0x7f; sahf`:
    // N = bit 15 (SF), Z = bit 14 (ZF), bit 8 = x86 CF = NOT ARM C (the borrow
    // convention of a subtraction), V = bit 0. Other bits are don't-care (lahf
    // also copies AF, PF and the always-set bit 1, and the JIT stores all of
    // EAX, so bits 31:16 hold whatever RAX had). C++ uses nzcv()/set_nzcv()
    // or the flag accessors, never the raw value, except to save and restore it.
    uint32_t nzcv_host = kHostC;
    uint64_t pc = 0;
    uint64_t sp = 0;
    // We store 32 entries; regs[31] is always 0 (XZR). This lets us index
    // safely without special-casing source operands. For destination
    // operands, callers must still check rd != 31 before storing, OR rely
    // on the fact that writing 0 to regs[31] is harmless (but it would
    // corrupt the XZR semantics if we then read it back expecting 0).
    // We treat writes to regs[31] as no-ops at the call sites.
    GuestRegs regs;
    // Host-managed return boundary for guest SDL thread functions. Nested
    // native call dispatch must unwind when a nonlocal jump reaches it.
    // 0 for none. Below kStopPcLimit, where Linux maps nothing (vm.mmap_min_addr), no code has it. One above may name real code:
    // the JIT keeps its followed paths off such a pc once a native entry has shown it (FrostJIT::keep_stop_apart).
    uint64_t jit_stop_pc = 0;
    static constexpr uint64_t kStopPcLimit = 0x10000;
    // Bound host frames independently of the guest's stack. At the limit,
    // native callers unwind without resuming their guest continuations;
    // the outer dispatcher continues at the already committed CPU.pc.
    static constexpr uint64_t JIT_MAX_CALL_DEPTH = 16;
    uint64_t jit_call_depth = 0;
    bool     running = true;
    int      exit_code = 0;
    // SIMD/FP register file. Each Vn is 128 bits (16 bytes). We store as
    // two 64-bit halves (low and high). FP scalar ops use the low bits.
    VReg v[32] = {};
    uint32_t fpcr = 0;
    uint32_t fpsr = 0;
    // Thread-local storage pointers. glibc's __libc_setup_tls sets
    // TPIDR_EL0 via MSR to point to the TCB (Thread Control Block).
    // All TLS variable access is relative to this register.
    // TPIDRRO_EL0 is the read-only variant (usually same as TPIDR_EL0
    // for the main thread).
    uint64_t tpidr_el0   = 0;
    uint64_t tpidrro_el0 = 0;
    // Thread ID (guest TID). Main thread is 1; cloned threads get 2, 3, ...
    // Forked children (clone without CLONE_VM) get the host PID as their
    // tid, and is_fork_process is set so getpid() returns the host PID
    // instead of 1. This lets the child detect it's a forked process
    // (getpid() != parent_pid) and reset signal handlers accordingly.
    bool no_new_privs = false;
    // PR_SET_TAGGED_ADDR_CTRL: per thread, inherited by new threads and cleared by execve, as on Linux.
    // Data accesses ignore the top byte through Memory, whatever this says.
    bool tagged_addr_abi = false;
    bool dit = false, ssbs = false;  // PSTATE bits the guest can set and read back; no effect here
    uint64_t timer_slack_ns = 50000;
    uint64_t timer_slack_default_ns = 50000;
    int tid = 1;
    bool is_fork_process = false;  // true for fork() children (no CLONE_VM)
    // ── Per-CPU decode cache ───────────────────────────────────────
    // Lives in CPU (not Emulator) so each vCPU has its own cache with
    // no locking. 2-way set-associative: 8192 sets × 2 ways = 16384
    // entries (1.7 MiB of address space per vCPU). This is the hot path —
    // ~100% hit rate for tight loops. A game runs hundreds of vCPUs and
    // most interpret little, so the cache is one anonymous mapping that
    // the kernel provides zero-filled and faults in page by page, mapped
    // on the first interpreted instruction: a vCPU holds only the pages
    // its PCs hash to, and none if it never interprets. (As a vector it
    // was filled at construction: 1.7 MiB resident per thread, about
    // 640 MB for the 363 threads of one game.)
    //
    // upgraded from direct-mapped to 2-way
    // set-associative to reduce conflict misses.
    static constexpr size_t DECODE_CACHE_BITS = 13;   // 8192 sets
    static constexpr size_t DECODE_CACHE_WAYS = 2;
    static constexpr size_t DECODE_CACHE_SIZE = (1 << DECODE_CACHE_BITS) * DECODE_CACHE_WAYS;
    static constexpr size_t DECODE_CACHE_SETS = 1 << DECODE_CACHE_BITS;
    static constexpr size_t DECODE_CACHE_SET_MASK = DECODE_CACHE_SETS - 1;
    struct CacheEntry {
        // ~PC; zero = empty slot, so a fresh zero page is a page of empty entries
        // (~PC is zero only for PC = UINT64_MAX, never an instruction address).
        uint64_t    tag = 0;
        // d.raw is also part of the key: a reused PC may hold new code.
        DecodedInst d;
    };
    class DecodeCache {
    public:
        DecodeCache() = default;
        DecodeCache(const DecodeCache&) {}  // a copied CPU starts with an empty cache of its own
        DecodeCache& operator=(const DecodeCache&) { clear(); return *this; }
        ~DecodeCache();
        // The entries, mapped on first use.
        CacheEntry* entries() {
            if (__builtin_expect(!entries_, 0)) allocate();
            return entries_;
        }
        // LRU bit per set: 0 = way 0 most-recently-used, 1 = way 1 MRU. Valid after entries().
        uint8_t* lru() { return lru_; }
        // Every entry empty again (execve): the pages are released, not rewritten.
        void clear();
    private:
        void allocate();
        CacheEntry* entries_ = nullptr;
        uint8_t* lru_ = nullptr;
    };
    DecodeCache decode_cache;
    uint64_t decode_cache_hits = 0;
    uint64_t decode_cache_misses = 0;
    // Address set via set_tid_address() — used by futex on child
    // termination (set_child_tid). When this thread exits, the kernel
    // writes the TID to *tid_address and performs a futex wake on it.
    // The exit-time write+wake is implemented in thread_entry.
    uint64_t set_tid_address_ptr = 0;
    // ── Robust futex list ───────────────────────────────────────────
    // set_robust_list(head, len) records the head of a linked list of
    // robust futexes held by this thread. When the thread exits (or is
    // killed), the kernel walks the list and unlocks each futex with
    // FUTEX_OWNER_DIED. This is how pthread_mutex with
    // PTHREAD_MUTEX_ROBUST behaves when a thread dies holding the lock.
    //
    // Each list entry is a struct robust_list_head + per-futex nodes:
    //   struct robust_list { struct robust_list *next; };
    //   struct robust_list_head {
    //       struct robust_list list;
    //       long futex_offset;
    //       struct robust_list __user *pending_list;
    //   };
    // The futex word is at (node + futex_offset). We walk via `next`
    // until we hit the head again (circular list) or a limit (to avoid
    // infinite loops on corrupt lists).
    uint64_t robust_list_head = 0;   // guest VA of robust_list_head.list
    uint64_t robust_list_len  = 0;   // len passed to set_robust_list (sanity)
    // Clear-child-tid pointer set via clone(CLONE_CHILD_CLEARTID, ...).
    // When this thread exits, the word at this address is zeroed and a
    // futex wake is performed on it. Required for pthread_join to work.
    uint64_t clear_child_tid = 0;
    // ── Per-thread rseq (restartable sequences) state ───────────────
    // a per-thread rseq area. We model a "proper" single-CPU, non-
    // preempting rseq: we accept the registration, record the area,
    // write cpu_id=0 into the guest's rseq area (we're always on CPU 0),
    // and clear it on unregister / thread exit. We NEVER abort a
    // critical section (no preemption mid-section, no CPU migration),
    // so rseq critical sections always run to completion — which is the
    // correct behavior for a non-preempting single-CPU emulator.
    //
    // struct rseq (Linux uapi, AArch64 — 32 bytes):
    //   +0:  __u32 cpu_id_start   (guest writes; we keep at 0)
    //   +4:  __u32 cpu_id         (kernel writes; -1 = unregistered)
    //   +8:  __u64 rseq_cs        (ptr to current critical section)
    //   +16: __u64 flags          (RSEQ_CS_FLAG_*)
    //   +24: ... (node_id, mm_cid, etc. in newer kernels)
    bool     rseq_registered = false;   // is this thread's rseq active?
    uint64_t rseq_addr       = 0;       // guest VA of the rseq area
    uint32_t rseq_sig        = 0;       // signature passed at registration
    // ── Per-CPU signal state ────────────────────────────────────────
    // The signal mask and altstack live in the CPU so each vCPU has its
    // own state (set by rt_sigprocmask/sigaltstack, read by
    // deliver_signal). Bit numbering is 1-based: bit `signo-1` is set
    // when `signo` is blocked/pending — this matches the Linux kernel
    // sigset_t layout that rt_sigprocmask/rt_sigpending read/write.
    std::atomic<uint64_t> sigmask{0}; // read by cross-thread signal senders
    // Published under the futex slot lock; UINT64_MAX means no active wait.
    std::atomic<uint64_t> futex_wait_address{UINT64_MAX};
    // Pending-signal bitmask (bit `signo-1` set = pending). ATOMIC: the
    // owning thread manipulates it (deliver_signal/deliver_pending_signals/
    // rt_sigprocmask), but a cross-thread tgkill/tkill/kill queue-overflow
    // fallback sets a bit too (see Threads.cpp). A plain RMW there raced the
    // owner's accesses — use fetch_or/fetch_and/load/store.
    std::atomic<uint64_t> sigpending{0};
    // Per-thread handler-call stack for signal delivery. Pushed by
    // deliver_signal, popped by rt_sigreturn. Owned by this CPU (only its
    // own host thread touches it), so no lock is needed — sharing one
    // process-wide vector was a data race (concurrent emplace_back +
    // reallocation dangled the returned SignalFrame& across vCPUs).
    std::vector<SignalFrame> sig_frames;
    // sigsuspend(2) and the waits with a mask install it for their own time.
    // A handler that ends the wait runs under that mask, but its frame (and
    // so rt_sigreturn) holds the one from before the call. These fields
    // bridge the syscall to deliver_signal.
    uint64_t sigsuspend_saved_mask = 0;
    bool     sigsuspend_active = false;
    // What sigtimedwait(2) holds back only while it waits: a handler that
    // ends the wait runs without it.
    uint64_t sigwait_held_mask = 0;
    // ── Per-CPU pending-signal queue ─────────────────────────────────
    // to call deliver_signal() directly on the target CPU while the
    // target's host thread was concurrently executing on it — a textbook
    // data race (regs/pc/sp/sigmask/sigpending mutated under the target's
    // feet). Now cross-thread signal delivery pushes (signo, si_code,
    // fault_addr) onto the target's pending queue under a mutex, and the
    // target's run loop drains its own queue at the next 4K-instruction
    // boundary (the existing drain_host_signals() call point), or sooner
    // when rt_sigreturn, rt_sigprocmask or rt_sigsuspend unblocks it. This
    // matches the kernel's per-task task->pending queue semantics.
    //
    // It grows as needed, up to RLIMIT_SIGPENDING like the kernel's: a sender
    // that finds it full is told so (EAGAIN), and every queued signal arrives.
    struct PendingSig {
        int      signo;
        int      si_code;
        uint64_t fault_addr;
        int      sender_pid = 0;
        uint32_t sender_uid = 0;
        int      child_status = 0;
        int      timer_id = -1;       // SI_TIMER: the POSIX timer, whose si_value is fault_addr
        int      timer_overrun = 0;
        // rt_sigqueueinfo/rt_tgsigqueueinfo: the caller's siginfo is delivered as given. fault_addr holds
        // bytes 16..23, sender_pid/sender_uid bytes 24..31 and child_status si_errno (in the tail padding,
        // so the queue does not grow). Bytes past 31 (SIGCHLD times, fault extras) are not kept.
        bool     caller_siginfo = false;
    };
    static size_t pending_limit() {
        rlimit limit{};
        if (getrlimit(RLIMIT_SIGPENDING, &limit) != 0) return 1024;
        return static_cast<size_t>(std::min<rlim_t>(limit.rlim_cur, 1u << 20));
    }
    std::mutex              pending_mu;
    std::vector<PendingSig> pending_queue;    // a ring; its size is 0 or a power of two
    std::atomic<size_t>     pending_head{0};  // consumer index
    std::atomic<size_t>     pending_tail{0};  // producer index
    // Producer (other thread delivering signal) — returns true if queued,
    // false if the limit is reached. A caller that cannot report that
    // sets the bit in sigpending, so that at least one of them arrives.
    bool push_pending(int signo, int si_code, uint64_t fault_addr,
                      int sender_pid = 0, uint32_t sender_uid = 0, int child_status = 0) {
        return push_pending(PendingSig{signo, si_code, fault_addr, sender_pid, sender_uid, child_status});
    }
    PendingSig& pending_at(size_t index) { return pending_queue[index & (pending_queue.size() - 1)]; }  // with pending_mu
    bool push_pending(const PendingSig& signal, bool coalesce_standard = false) {
        std::lock_guard<std::mutex> lock(pending_mu);
        const size_t t = pending_tail.load(std::memory_order_relaxed);
        const size_t h = pending_head.load(std::memory_order_acquire);
        if (coalesce_standard && signal.signo > 0 && signal.signo < 32) {
            if (sigpending.load() & (1ULL << (signal.signo - 1))) return true;
            for (size_t i = h; i != t; ++i)
                if (pending_at(i).signo == signal.signo) return true;
        }
        if (t - h == pending_queue.size()) {
            if (t - h >= pending_limit()) return false;
            std::vector<PendingSig> larger(std::max<size_t>(8, pending_queue.size() * 2));
            for (size_t i = h; i != t; ++i) larger[i & (larger.size() - 1)] = pending_queue[i & (pending_queue.size() - 1)];
            pending_queue.swap(larger);
        }
        pending_at(t) = signal;
        pending_tail.store(t + 1, std::memory_order_release);
        return true;
    }
    // A POSIX timer keeps one signal queued: a later expiry raises that signal's overrun, by itself and `missed`.
    // Returns the new overrun, or -1 when the timer has no signal queued here.
    int merge_timer_overrun(int timer_id, int missed) {
        std::lock_guard<std::mutex> lock(pending_mu);
        const size_t end = pending_tail.load(std::memory_order_relaxed);
        for (size_t i = pending_head.load(std::memory_order_acquire); i != end; ++i) {
            PendingSig& queued = pending_at(i);
            if (queued.timer_id != timer_id) continue;
            const int64_t total = int64_t(queued.timer_overrun) + 1 + missed;
            queued.timer_overrun = total > INT32_MAX ? INT32_MAX : static_cast<int>(total);
            return queued.timer_overrun;
        }
        return -1;
    }
    // Consumer (this CPU's run loop) — pops one deliverable signal.
    // A synchronous sigwait consumer may also dequeue blocked members
    // of its wait set, without making them eligible for handler delivery.
    bool pop_pending(PendingSig& out, uint64_t wait_set = 0, bool only_wait_set = false) {
        std::lock_guard<std::mutex> lock(pending_mu);
        const size_t h = pending_head.load(std::memory_order_relaxed);
        const size_t t = pending_tail.load(std::memory_order_acquire);
        if (h == t) return false;
        const uint64_t blocked = only_wait_set ? ~wait_set : sigmask.load() & ~wait_set;
        // The lowest signal number first, and the oldest of that number (Linux next_signal).
        size_t selected = t;
        for (size_t i = h; i != t; ++i) {
            const int signo = pending_at(i).signo;
            if (blocked & (1ULL << (signo - 1))) continue;
            if (selected == t || signo < pending_at(selected).signo) selected = i;
        }
        if (selected == t) return false;
        out = pending_at(selected);
        // Leave blocked entries pending without hiding later unblocked ones.
        for (size_t i = selected; i != h; --i)
            pending_at(i) = pending_at(i - 1);
        pending_head.store(h + 1, std::memory_order_release);
        return true;
    }
    uint64_t pending_signal_mask() {
        uint64_t bits = sigpending.load();
        if (!has_pending_signals()) return bits;
        std::lock_guard<std::mutex> lock(pending_mu);
        const size_t end = pending_tail.load(std::memory_order_acquire);
        for (size_t i = pending_head.load(std::memory_order_relaxed); i != end; ++i)
            bits |= 1ULL << (pending_at(i).signo - 1);
        return bits;
    }
    bool has_unblocked_pending_signals() {
        std::lock_guard<std::mutex> lock(pending_mu);
        const uint64_t mask = sigmask.load();
        const size_t end = pending_tail.load();
        for (size_t i = pending_head.load(); i != end; ++i)
            if (!(mask & (1ULL << (pending_at(i).signo - 1)))) return true;
        return (sigpending.load() & ~mask) != 0;
    }
    bool has_pending_signals() const {
        return pending_head.load(std::memory_order_acquire) !=
               pending_tail.load(std::memory_order_acquire);
    }
    // Set when SIGINT was received from the terminal (Ctrl+C) but the
    // guest has SIGINT set to SIG_IGN. The read() handler checks this
    // flag and injects a newline byte so the shell prints a new prompt
    // (mimicking bash/dash behavior). Without this, Ctrl+C at an empty
    // prompt would do nothing visible — the signal is silently dropped
    // and the shell stays blocked on read().
    bool sigint_ignored = false;
    // ── Last-syscall record (crash attribution) ──────────────────────
    // Set on every Emulator::syscall and JIT thunk call. Lets the crash
    // reporter print what the guest last asked the kernel/thunk for.
    // Not copied across clone (child starts clean — see below).
    uint64_t last_svc_num = 0;    // syscall number (0x1000 = graphics thunk)
    uint64_t last_svc_pc = 0;     // guest pc at the call (return addr under JIT)
    uint64_t last_thunk_sym = 0;  // thunk symbol id (x9) when num == 0x1000
    bool     has_last_svc = false;
    struct AltStack {
        uint64_t sp    = 0;     // base address
        uint64_t size  = 0;     // size in bytes
        uint32_t flags = 0;     // SS_DISABLE only; being on the stack follows from SP (SignalTable::on_altstack)
        static constexpr uint32_t SS_ONSTACK_EMU  = 1;
        static constexpr uint32_t SS_DISABLE_EMU  = 2;
        bool disabled() const { return (flags & SS_DISABLE_EMU) != 0 || size == 0; }
        uint64_t top() const { return sp + size; }
    } altstack;
    // ── Local Exclusive Monitor ─────────────────────────────────────
    // AArch64 LL/SC atomics use an "exclusive monitor" — a single-entry
    // hardware tag that records the address of the most recent LDXR/LDAXR.
    // STXR succeeds only if the monitor is still tagged for that address,
    // and clears the tag. Any other memory access, branch, or exception
    // also clears the tag.
    //
    // Per-thread monitor state (each thread has its own, like real HW). The
    // cross-CPU part is the version table in ExclusiveMonitor.hpp.
    bool     excl_tag_valid = false;
    uint64_t excl_tag_addr  = 0;
    uint32_t excl_tag_size  = 0;
    uint64_t excl_value = 0;
    uint64_t excl_value_hi = 0;  // second word of an LDXP/LDAXP X pair
    uint64_t excl_store_hi = 0;  // host-only: second word a translated STXP/STLXP X pair is about to store
    uint64_t excl_ver = 0;       // ExclusiveMonitor bucket version at LDXR time (no lock bit)
    void excl_mark(uint64_t addr, uint32_t size, uint64_t value, uint64_t ver) {
        excl_tag_valid = true;
        excl_tag_addr  = addr;
        excl_tag_size  = size;
        excl_value = value;
        excl_ver = ver;
    }
    void excl_clear() { excl_tag_valid = false; }
    bool excl_check(uint64_t addr, uint32_t size) const {
        if (!excl_tag_valid) return false;
        return excl_tag_addr == addr && excl_tag_size == size;
    }
    // A debugger stop or a preemption request taken in jit_call_helper: native
    // callers unwind to the depth-0 dispatcher (run_block), which clears it.
    bool jit_dispatch_requested = false;
    // Host-only: the guest address of an SVC that a generated block exited
    // without running (zero = none). The dispatcher runs the syscall from C++
    // (FrostJIT::run_pending_svc), so a thread blocked in it holds no
    // generated-code frame and its code buffer can be retired and released.
    uint64_t jit_svc_pc = 0;
    uint32_t jit_chain_budget = 0; // host-only, replenished at dispatch boundaries
    // Host-only: guest instructions and block executions retired by generated code, counted only when the run prints
    // the counts, `-v` or BIFROST_STATS_PERIOD (FrostJIT::block_stats_). Chained edges and self-loop back edges never reach
    // the dispatcher, so the counters a block's prologue and back edge add here are the only complete count. The
    // dispatcher folds them into the JIT's totals and the reporters add whatever is still here.
    //
    // Thirty-two slots, chosen from the block's address: every entry is a read-modify-write, and on one address each
    // entry waits for the previous store to forward (a 33 % penalty on CoreMark with one). Consecutive blocks take
    // different slots; the reporters sum them.
    static constexpr size_t JIT_STAT_SLOTS = 32;
    uint64_t jit_stat_instr[JIT_STAT_SLOTS] = {};
    uint64_t jit_stat_blocks[JIT_STAT_SLOTS] = {};
    uint64_t jit_stat_instr_total() const {
        uint64_t n = 0;
        for (uint64_t v : jit_stat_instr) n += v;
        return n;
    }
    uint64_t jit_stat_blocks_total() const {
        uint64_t n = 0;
        for (uint64_t v : jit_stat_blocks) n += v;
        return n;
    }
    // Host-only: the count of preemption requests (a queued host signal, a
    // stop) this CPU has answered (jit_take_request, Preemption.hpp).
    uint32_t jit_requests_seen = 0;
    // Host-only: the Emulator this CPU runs under. The JIT's entry setup stores it
    // (chain edges skip the setup but keep the CPU), and generated code loads it
    // from here rather than from a frame slot: the 32 KiB chain-skip frame put that
    // slot a page away from the rest of each native call's stack.
    void* jit_emu = nullptr;
    // Host-only: the word a full guest barrier (DMB) locks. A locked
    // read-modify-write orders every earlier load and store before every
    // later one, as MFENCE does for write-back memory, and costs much less.
    // Its value means nothing; only this thread touches it.
    uint64_t jit_fence_word = 0;

    // ── NZCV accessors ───────────────────────────────────────────────
    void set_flag_n(bool v) { if (v) nzcv_host |= kHostN; else nzcv_host &= ~kHostN; }
    void set_flag_z(bool v) { if (v) nzcv_host |= kHostZ; else nzcv_host &= ~kHostZ; }
    void set_flag_c(bool v) { if (v) nzcv_host &= ~kHostC; else nzcv_host |= kHostC; }
    void set_flag_v(bool v) { if (v) nzcv_host |= kHostV; else nzcv_host &= ~kHostV; }
    bool flag_n() const { return nzcv_host & kHostN; }
    bool flag_z() const { return nzcv_host & kHostZ; }
    bool flag_c() const { return !(nzcv_host & kHostC); }
    bool flag_v() const { return nzcv_host & kHostV; }
    // The architectural view: N, Z, C, V in bits 31:28 (the NZCV register,
    // the signal frame's pstate), other bits zero.
    uint32_t nzcv() const { return arm_from_host_nzcv(nzcv_host); }
    void set_nzcv(uint32_t arm) { nzcv_host = host_from_arm_nzcv(arm); }
    // Read a register operand; XZR (31) reads as 0.
    uint64_t r(int r) const { return regs[r & 31]; }
    // Write a register operand; writes to XZR (31) are discarded.
    void w(int r, uint64_t v) { if (r != 31) regs[r] = v; }
    // ── Architectural-state copy ─────────────────────────────────────
    // signal queue has mutex + atomic members. clone() and the ifunc
    // resolver need to copy/restore the architectural state (everything
    // except the pending queue, which is per-thread and shouldn't be
    // inherited anyway). copy_arch_state_from() copies all architectural
    // fields; the caller is responsible for resetting the pending queue
    // and exclusive monitor as needed (see Threads.cpp spawn_thread).
    void copy_arch_state_from(const CPU& src) {
        regs = src.regs;
        sp = src.sp;
        pc = src.pc;
        nzcv_host = src.nzcv_host;
        running = src.running;
        exit_code = src.exit_code;
        std::memcpy(v, src.v, sizeof(v));
        fpcr = src.fpcr;
        fpsr = src.fpsr;
        tpidr_el0 = src.tpidr_el0;
        tpidrro_el0 = src.tpidrro_el0;
        tid = src.tid;
        no_new_privs = src.no_new_privs;
        tagged_addr_abi = src.tagged_addr_abi;
        timer_slack_ns = src.timer_slack_ns;
        timer_slack_default_ns = src.timer_slack_ns;
        is_fork_process = src.is_fork_process;
        // decode_cache: NOT copied (per-thread, fresh in child)
        set_tid_address_ptr = 0;   // child starts with no clear_child_tid
        robust_list_head = 0;
        robust_list_len = 0;
        // rseq: child starts UNregistered (Linux semantics — rseq is
        // per-task, not inherited across clone). start_thread will
        // re-register via rseq(2).
        rseq_registered = false;
        rseq_addr = 0;
        rseq_sig = 0;
        sigmask = src.sigmask.load();
        // A cloned thread does not inherit an in-progress sigsuspend.
        sigsuspend_saved_mask = 0;
        sigsuspend_active = false;
        sigwait_held_mask = 0;
        // last-svc record: child starts clean (no syscalls yet).
        last_svc_num = 0;
        last_svc_pc = 0;
        last_thunk_sym = 0;
        has_last_svc = false;
        // sigpending, altstack: reset by caller (per Linux semantics)
        // pending queue: untouched (each CPU has its own, empty at init)
        excl_tag_valid = false;    // fresh exclusive monitor
        excl_tag_addr = 0;
        excl_tag_size = 0;
    }
    // Non-architectural debugger state; never inherited by clone copies.
    int debug_slot = -1;
    GuestDebugControl* debug_control = nullptr;
    bool debug_skip_poll = false;
    const PendingSig* active_siginfo = nullptr;
};
} // namespace arm64emu
