// Threads.cpp — guest thread (vCPU) lifecycle.
//
// Implements Emulator::spawn_thread / join_threads / find_cpu_by_tid and
// the thread_entry trampoline that runs a cloned guest thread on a host
// OS thread until the guest calls exit/exit_group.
//
// Also implements fork_guest() via host fork(): CoW duplicate of the
// emulator; the child normally keeps the JIT, fixes g_active_emu_, and
// returns 0 into the syscall handler (parent wait4s via host wait4).
//
// This file is a friend of Emulator (System/Core/Emulator.hpp) so it can
// access private state: threads_, threads_mu_, next_tid_, alive_threads_.
#include "System/Core/Emulator.hpp"
#include "System/VFS/Nodes/SignalFdNode.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/Signals.hpp"   // exit_robust_list helper
#include "System/Core/ExclusiveMonitor.hpp"
#include "System/Loader/DynamicLinker.hpp"  // allocate_thread_tls (SDL threads)
#include "System/Loader/GuestLibcSymbol.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "FrostJIT/Runtime/DiskCache/PersistentCache.hpp"
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include "System/Graphics/Thunks/GraphicThunk.hpp"    // GraphicThunk::wake_sdl_semaphores (stop_sdl_threads)
#include "System/Audio/AudioThunk.hpp"
#include "Bifrost/Version.hpp"
#include <algorithm>
#include <array>
#include <execinfo.h>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <system_error>
#include <mutex>
#include <shared_mutex>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <thread>
#include <vector>
namespace arm64emu {
// SMC / mapping invalidation fan-out (see Emulator.hpp). Pointer snapshot
// under threads_mu_, invalidation after release: a target thread may be
// inside run_block (which takes blocks_mutex_ briefly on its slow path),
// so holding threads_mu_ across invalidate_range risks lock-order issues
// with paths that take threads_mu_ while holding a blocks lock (none
// today — this ordering keeps it that way).
void Emulator::invalidate_jit_range(uint64_t addr, uint64_t size, CodeInvalidation reason) {
    std::vector<std::shared_ptr<GuestThread>> per_thread;
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            if (gt && gt->jit) per_thread.push_back(gt);
        }
    }
    // Every shared instance that can still run code: a retired generation's threads may not have
    // left it yet, and it must not keep running code the guest has rewritten.
    const auto invalidate = [&](uint64_t start, uint64_t length) {
        jit_.for_each_live([&](FrostJIT* shared) { frost_invalidate_range(*shared, start, length, reason); });
        for (auto& gt : per_thread) frost_invalidate_range(*gt->jit, start, length, reason);
    };
    if (reason == CodeInvalidation::CacheMaintenance) addr = mem_.data_address(addr);
    invalidate(addr, size);
    // ART publishes code through a writable view and executes a different
    // view of the same bytes. No Memory lock may be held while retiring code.
    if (reason == CodeInvalidation::CacheMaintenance || reason == CodeInvalidation::Protect ||
        reason == CodeInvalidation::Discard) {
        for (auto [alias, length] : mem_.executable_aliases(addr, size)) invalidate(alias, length);
    }
}
void Emulator::invalidate_jit_all() {
    std::vector<std::shared_ptr<GuestThread>> per_thread;
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            if (gt && gt->jit) per_thread.push_back(gt);
        }
    }
    jit_.for_each_live([&](FrostJIT* shared) { frost_invalidate_all(*shared); });
    for (auto& gt : per_thread) frost_invalidate_all(*gt->jit);
}
// The robust-list exit walk is inlined in thread_entry below; the
// syscall-side version in Threads.cpp is authoritative — keep in sync.
void thread_entry(Emulator* emu, Emulator::GuestThread* gt) {
    // The child's CPU state was set up by spawn_thread() before the
    // host thread was created. We just run it to completion.
    CPU& cpu = gt->cpu;
    emu->debugger().register_task(cpu);
    // ── JIT dispatch ──
    // Default (shared-JIT): spawned threads share the main's FrostJIT
    // (emu->jit_), saving 64 MiB per thread. blocks_mutex_ is held only
    // for table mutations, released before block execution.
    // Opt out via BIFROST_NO_SHARED_JIT=1 for per-thread JIT (lock-free,
    // 64 MiB per thread).
    // Shared mode re-reads the current instance on every dispatch: a full code cache that cannot
    // recycle its chunks is replaced by a fresh FrostJIT (Emulator::renew_jit).
    FrostJIT* own_jit = gt->jit.get();
    bool use_jit = (own_jit != nullptr || emu->jit_.get() != nullptr);
    constexpr uint64_t HANG_LIMIT = 50'000'000;
    // Opt-in diagnostic (BIFROST_HANG_WATCHDOG): never stop a valid thread.
    static const bool hang_watchdog = dbg().hang_watchdog;
    uint64_t last_pc = static_cast<uint64_t>(-1);
    uint64_t same_pc_count = 0;
    uint64_t count = 0;
    uint32_t preempt_seen = g_jit_preempt_epoch.load(std::memory_order_relaxed);
    try {
        while (cpu.running) {
            try {
                if (use_jit) {
                    // JIT dispatch — uses either the per-thread FrostJIT
                    // (BIFROST_NO_SHARED_JIT=1) or the shared main FrostJIT
                    // (default, Task 3). The shared mode serializes run_block
                    // via blocks_mutex_; the per-thread mode is lock-free.
                    FrostJIT* thread_jit = own_jit ? own_jit : emu->jit_.get();
                    if (thread_jit) frost_run_block(*thread_jit, cpu, *emu);
                    else emu->step(cpu);  // a fork child abandoned the inherited JIT
                } else {
                    emu->step(cpu);
                }
            } catch (UnmappedMemory& e) {
                // A fault is a synchronous signal for this thread, as on the
                // main thread (Lifecycle.cpp). Without a handler the default
                // action has already ended the process through group_exit.
                if (!force_signal(*emu, cpu, emu->signals(), e.signo(), e.segv_code(), e.addr)) {
                    std::string mod;
                    uint64_t off = 0;
                    try {
                        if (auto* dl = emu->dyn_linker()) {
                            if (const LoadedObject* obj = dl->find_object_by_addr(cpu.pc)) {
                                mod = obj->name;
                                off = cpu.pc - obj->base_addr;
                            }
                        }
                    } catch (...) {}
                    report_crash(cpu, emu->mem(), "thread unmapped memory", e.addr, nullptr,
                                 mod.empty() ? nullptr : mod.c_str(), off);
                    break;
                }
            } catch (DecodeError& e) {
                // Also synchronous: a NULL/zero-page call is SIGSEGV, any
                // other undecodable instruction SIGILL. With a handler the
                // thread keeps running, as the main loop does.
                if (dbg().crash_dump) fprintf(stderr, "[decode] %s\n", e.what());
                const uint64_t fault_pc = cpu.pc;
                const int signo = fault_pc < 4096 ? BIFROST_SIGSEGV : BIFROST_SIGILL;
                const int si_code = fault_pc < 4096 ? SEGV_MAPERR_EMU : ILL_ILLOPC_EMU;
                if (!force_signal(*emu, cpu, emu->signals(), signo, si_code, fault_pc)) {
                    // The default disposition already ended the process.
                    std::string mod;
                    uint64_t off = 0;
                    try {
                        if (auto* dl = emu->dyn_linker()) {
                            if (const LoadedObject* obj = dl->find_object_by_addr(fault_pc)) {
                                mod = obj->name;
                                off = fault_pc - obj->base_addr;
                            }
                        }
                    } catch (...) {}
                    report_crash(cpu, emu->mem(),
                                 signo == BIFROST_SIGSEGV ? "thread sigsegv null pc"
                                                          : "thread sigill illegal inst",
                                 fault_pc, nullptr, mod.empty() ? nullptr : mod.c_str(), off);
                    break;
                }
            }
            count++;
            // Same-PC hang watchdog.
            if (hang_watchdog) {
                if (cpu.pc == last_pc) {
                    same_pc_count++;
                    if (same_pc_count > HANG_LIMIT) {
                        fprintf(stderr,
                            "[%s] thread %d: hang watchdog: PC=0x%llx executed "
                            "%llu times without progress; aborting\n",
                            CODENAME, cpu.tid,
                            static_cast<unsigned long long>(cpu.pc),
                            static_cast<unsigned long long>(same_pc_count));
                        break;
                    }
                } else {
                    last_pc = cpu.pc;
                    same_pc_count = 0;
                }
            }
            // Drain host-forwarded signals every ~4K instructions so
            // spawned threads can receive SIGINT/SIGTERM/etc. Without
            // this, only the main thread sees host signals.
            // Also drain per-CPU pending signals (queued by cross-thread
            // tgkill/tkill/kill) — fix for the cross-thread CPU-mutation
            // race.
            // Native MT loops return to this loop once per preemption tick
            // rather than every few thousand edges, so a tick drains too.
            const bool preempt_tick = jit_preempt_tick(preempt_seen);
            if ((count & 0xFFF) == 0) {
                emu->drain_host_signals(cpu);
                emu->drain_pending_signals(cpu);
                emu->add_guest_instructions(4096);
            } else if (preempt_tick) {
                emu->drain_host_signals(cpu);
                emu->drain_pending_signals(cpu);
            }
            if ((count & 0xFFFFF) == 0) {
                if (!emu->mem().is_mapped(cpu.pc, 4)) {
                    std::string mod;
                    uint64_t off = 0;
                    try {
                        if (auto* dl = emu->dyn_linker()) {
                            if (const LoadedObject* obj = dl->find_object_by_addr(cpu.pc)) {
                                mod = obj->name;
                                off = cpu.pc - obj->base_addr;
                            }
                        }
                    } catch (...) {}
                    report_crash(cpu, emu->mem(), "thread pc unmapped", cpu.pc, nullptr,
                                 mod.empty() ? nullptr : mod.c_str(), off);
                    break;
                }
            }
        }
    } catch (const std::exception& e) {
        fprintf(stderr, "[%s] thread %d: exception: %s\n",
                CODENAME, cpu.tid, e.what());
    }
    // ── Robust futex cleanup ──
    // Walk this thread's robust futex list and mark each held futex as
    // FUTEX_OWNER_DIED, then wake waiters. This lets pthread_mutex with
    // PTHREAD_MUTEX_ROBUST work correctly when a thread dies holding
    // the lock. Best-effort: if a pointer read fails, we stop walking.
    emu->debugger().exited(cpu, cpu.exit_code);
    if (cpu.robust_list_head != 0) {
        Memory& mem = emu->mem();
        uint64_t head = cpu.robust_list_head;
        int64_t futex_offset;
        uint64_t node;
        try {
            node = mem.load<uint64_t>(head + 0);
            futex_offset = static_cast<int64_t>(mem.load<uint64_t>(head + 8));
        } catch (...) {
            node = 0;
        }
        constexpr int ROBUST_LIMIT = 32768;
        for (int i = 0; i < ROBUST_LIMIT && node != 0 && node != head; i++) {
            uint64_t futex_addr = node + futex_offset;
            uint32_t val;
            try {
                val = mem.load<uint32_t>(futex_addr);
            } catch (...) { break; }
            uint32_t tid_field = val & 0x3FFFFFFF;
            if (tid_field == static_cast<uint32_t>(cpu.tid)) {
                uint32_t new_val = (val & ~0x3FFFFFFF) | 0x40000000;
                try { mem.store<uint32_t>(futex_addr, new_val); }
                catch (...) { break; }
                auto* slot = emu->get_futex(futex_addr);
                {
                    std::lock_guard<std::mutex> lk(slot->mu);
                    slot->wake_all();
                }
            }
            try { node = mem.load<uint64_t>(node); }
            catch (...) { break; }
        }
    }
    // CLONE_CHILD_CLEARTID / set_tid_address: zero the word at
    // clear_child_tid and perform a futex wake on it. This is how
    // pthread_join unblocks, AND — critically for musl — how an
    // orphaned __tl_lock is released when a thread exits while
    // holding it (musl's pthread_exit deliberately leaves __tl_lock
    // held on exit; the kernel's exit-time clear_child_tid handling
    // is what releases it).
    //
    // On real Linux, set_tid_address(2) and CLONE_CHILD_CLEARTID
    // share the same task->clear_child_tid field. We model the same
    // behavior in CPU state: set_tid_address() updates clear_child_tid
    // directly. So a single clear_child_tid write here covers both
    // the CLONE_CHILD_CLEARTID and set_tid_address contracts.
    //
    // path that wrote cpu.tid (not 0) to the address. When musl's
    // main thread called set_tid_address(&__thread_list_lock) and
    // then spawned a child with CLONE_CHILD_CLEARTID | ctid=&__thread_list_lock,
    // BOTH fields pointed to the same address. The clear_child_tid
    // path correctly wrote 0, but the set_tid_address_ptr path then
    // OVERWROTE it with the child's TID — leaving the lock orphaned
    // at value=tid after exit. This caused a deadlock in musl's
    // __tl_lock when the next pthread_create/pthread_join tried to
    // acquire it (CAS 0→tid failed, FUTEX_WAIT val=tid blocked
    // forever because no one would ever unlock).
    if (cpu.clear_child_tid) {
        // Must not throw: this cleanup is outside the run loop's try
        // block. An unmapped/vanished ctid page used to escape as
        // std::terminate (and skip decrement_alive_threads).
        try {
            emu->mem().store<uint32_t>(cpu.clear_child_tid, 0);
            auto* slot = emu->get_futex(cpu.clear_child_tid);
            {
                std::lock_guard<std::mutex> lk(slot->mu);
                slot->wake_all();
            }
        } catch (...) {
            // Guest tore down the ctid page before exit — nothing to wake.
        }
    }
    // set_tid_address_ptr is now redundant with clear_child_tid (they
    // share the same field per Linux semantics — see set_tid_address
    // syscall handler). The cleanup above already wrote 0 and woke
    // any waiters. We keep the field in CPU state only for debugging
    // / introspection; no second write is needed here.
    // state. We do NOT write cpu_id=-1 into the guest rseq area (the
    // area may already be unmapped if the thread's stack was torn down,
    // and the write raced with glibc's own cleanup in multi-threaded
    // tests causing hangs). Just clear the CPU-side bookkeeping.
    cpu.rseq_registered = false;
    cpu.rseq_addr = 0;
    cpu.rseq_sig = 0;
    // A host-fork child has no main() below a worker's host thread: after a group exit, returning would end only this
    // thread, and the emulator's own threads (each child starts a debugger service) would keep the dead process alive,
    // so the parent's wait never returns. End it as the guest ended: by its fatal signal, else with its code.
    if (emu->host_fork_child() && emu->group_exit_requested()) {
        PersistentCache::flush_all();  // _exit skips the atexit flush
        Emulator::exit_by_guest_signal();  // returns when no signal killed the guest
        ::_exit(emu->group_exit_code_.load(std::memory_order_acquire));
    }
    emu->decrement_alive_threads();
    // Final action: mark reapable, then return. Must be the LAST statement
    // (reap_finished_threads may join and drop the last shared_ptr).
    gt->finished.store(true, std::memory_order_release);
}
int Emulator::spawn_thread(CPU& parent_cpu, uint64_t flags, uint64_t stack_top,
                           uint64_t entry_pc, uint64_t arg, uint64_t tls, uint64_t ptid_ptr) {
    if ((sys_dbg().process_trace || dbg().fault_trace) && !(flags & 0x00010000))
        fprintf(stderr, "[clone] tid=%d flags=0x%llx stack=0x%llx inherited-sp=0x%llx pc=0x%llx\n",
                parent_cpu.tid, (unsigned long long)flags, (unsigned long long)stack_top,
                (unsigned long long)parent_cpu.sp, (unsigned long long)entry_pc);
    // arg is the pthread start_routine argument, but Linux clone() semantics
    // require the child to return to the caller (entry_pc) with x0=0; the
    // pthread library wrapper is responsible for fetching arg from a TLS slot
    // or register set up by the parent before clone(). We accept the parameter
    // to keep the API forward-compatible with a future clone-with-arg variant.
    (void)arg;
    // Reap exited threads before allocating a new one, bounding per-thread
    // state (decode cache + optional JIT) under thread churn. Safe now that
    // thread_entry drops its exclusive-monitor reservation before it can be
    // reaped (the dangling CPU* that corrupted the host heap).
    reap_finished_threads();
    auto gt = std::make_shared<GuestThread>();
    // Initialize the child CPU. The child inherits the parent's register
    // state (like clone() does on Linux) except:
    //   x0 = 0   (child return value)
    //   pc = entry_pc (instruction after the clone syscall)
    //   sp = stack_top when nonzero, otherwise retain the parent's SP
    //   TPIDR_EL0 = tls (if CLONE_SETTLS)
    //   tid = new TID
    //   clear_child_tid = ctid (if CLONE_CHILD_CLEARTID)
    //   robust_list_head = 0 (child starts with no robust futexes)
    //   sigmask = parent's sigmask (CLONE_THREAD shares signal handlers,
    //            but each thread has its own mask to be inherited from the parent.
    //
    // Copy the parent's architectural state (GPRs, FPRs, PSTATE, etc.)
    // without touching the pending queue or exclusive monitor. The reset
    // block below then explicitly clears sigpending, altstack, etc.
    // per Linux clone() semantics.
    gt->cpu.copy_arch_state_from(parent_cpu);
    gt->cpu.regs[0] = 0;
    gt->cpu.pc = entry_pc;
    // arm64 copy_thread only replaces SP for a nonzero stack argument.
    // Raw clone(CLONE_VM, 0, ...) is valid; setting SP=0 breaks the first
    // child stack access and prevents construction of its signal frame.
    if (stack_top) gt->cpu.sp = stack_top;
    gt->cpu.running = true;
    // Reset per-thread state that shouldn't be inherited from the parent.
    gt->cpu.clear_child_tid = 0;
    gt->cpu.robust_list_head = 0;
    gt->cpu.robust_list_len = 0;
    gt->cpu.excl_tag_valid = false;  // fresh exclusive monitor
    gt->cpu.decode_cache_hits = 0;
    gt->cpu.decode_cache_misses = 0;
    // A cloned thread starts with an empty pending signal set and a
    // disabled altstack: a signal pending in the parent must not run the
    // handler a second time in the child, and the child must not deliver
    // its signals to a stack the parent owns.
    gt->cpu.sigpending.store(0);
    gt->cpu.altstack = CPU::AltStack{};
    // The child must not inherit stale decode cache entries from the
    // parent (they are keyed by PC, but the LRU state should start fresh).
    gt->cpu.decode_cache.clear();
    // Named clone flag constants (per Linux include/uapi/linux/sched.h).
    // Use a BIFROST_ prefix to avoid collision with system headers
    // that may #define CLONE_SETTLS etc.
    constexpr uint64_t BIFROST_CLONE_SETTLS          = 0x00080000;
    constexpr uint64_t BIFROST_CLONE_CHILD_CLEARTID  = 0x00200000;
    constexpr uint64_t BIFROST_CLONE_CHILD_SETTID    = 0x01000000;
    if (flags & BIFROST_CLONE_SETTLS) {
        gt->cpu.tpidr_el0 = tls;
        gt->cpu.tpidrro_el0 = tls;
    }
    // For CLONE_CHILD_CLEARTID/CLONE_CHILD_SETTID, the ctid pointer is
    // in x4 (a4) of the parent's clone() call on AArch64 (x3 is tls: the opposite of x86_64).
    // The syscall handler passes tls from a3; here ctid is read from regs[4].
    uint64_t ctid_ptr = parent_cpu.regs[4];
    if (flags & BIFROST_CLONE_CHILD_CLEARTID) {
        gt->cpu.clear_child_tid = ctid_ptr;
    }
    int child_tid = next_tid_.fetch_add(1);
    // A shared-Binder process uses its host PID for the leader. In a PID
    // namespace that can be a small number in our synthetic worker range.
    // Never give a worker the leader's identity (TLS, futex and Binder users
    // must be able to distinguish them).
    if (child_tid == main_cpu_.tid) child_tid = next_tid_.fetch_add(1);
    gt->cpu.tid = child_tid;
    gt->tid = child_tid;
    inherit_task_comm(parent_cpu.tid, child_tid);
    if ((flags & BIFROST_CLONE_CHILD_SETTID) && ctid_ptr) {
        mem_.store<uint32_t>(ctid_ptr, child_tid);
    }
    // Before the child can run, as in the kernel's copy_process path: a thread reads its own tid at once (musl's
    // __tl_lock takes a free lock "recursively" on tid 0), and once it has exited and been joined, the word may lie in
    // memory another thread reuses. A bad pointer is ignored: the kernel does not check this put_user either.
    constexpr uint64_t BIFROST_CLONE_PARENT_SETTID = 0x00100000;
    if ((flags & BIFROST_CLONE_PARENT_SETTID) && ptid_ptr) {
        try { mem_.store<uint32_t>(ptid_ptr, child_tid); } catch (...) {}
    }
    // ── Shared-JIT mode (default) ──
    // Spawned threads share the main thread's FrostJIT instance, saving
    // 64 MiB of code-cache memory per thread (8 threads = 512 MiB saved).
    // The block table is protected by blocks_mutex_ (held only for table
    // mutations, released before block execution so threads can block in
    // syscalls without deadlocking). Per-thread state (watchdog, hotness)
    // is thread-local. The code buffer is RWX (W^X disabled in shared
    // mode) so translation and execution can happen concurrently.
    //
    // Opt OUT via BIFROST_NO_SHARED_JIT=1: each spawned thread gets its
    // own FrostJIT (64 MiB code cache, lock-free execution). Use this
    // for compute-bound multi-threaded guests where lock contention on
    // blocks_mutex_ hurts throughput more than the memory cost.
    //
    // by releasing blocks_mutex_ before block execution.
    static bool no_shared_jit = (getenv("BIFROST_NO_SHARED_JIT") != nullptr);
    if (jit_enabled_ && jit_ && no_shared_jit) {
        gt->jit = make_frost_jit();
        if (gt->jit) {
            frost_set_direct_window(*gt->jit, mem_.direct_window(), &mem_);
            // Other threads invalidate this JIT (invalidate_jit_range) while
            // its owner executes from it: single-thread W^X toggling made
            // the running buffer RW (SIGSEGV ACCERR on the next fetch).
            frost_enter_multithreaded(*gt->jit);
        }
    }
    // Before a second vCPU can execute, unpatch all chain slots and
    // permanently disable runtime code writes, so the RWX code buffer is
    // never modified under a running core (x86 needs the executing core to
    // serialize after a code write). The main JIT needs this in per-thread
    // mode too: workers invalidate it while main runs. No-op after the
    // first spawn.
    if (jit_) frost_enter_multithreaded(*jit_.get());
    mark_guest_multithreaded_();
    GuestThread* gtp = gt.get();
    // Start the host thread and install its handle BEFORE publishing the
    // GuestThread to threads_. std::thread's constructor starts the thread
    // immediately, so the guest can run to completion and set `finished`
    // before the handle assignment; publishing first let a concurrent
    // reap_finished_threads()/kill_other_threads() observe (and join) a
    // half-assigned std::thread — host-heap corruption. Installing the
    // handle first means any published GuestThread is fully initialised.
    if (!debugger_->register_task(gtp->cpu, &parent_cpu)) return -1;
    alive_threads_.fetch_add(1);
    try { gtp->host_thread = std::thread(thread_entry, this, gtp); }
    catch (const std::system_error&) {
        debugger_->exited(gtp->cpu, 1);
        alive_threads_.fetch_sub(1);
        return -1;
    }
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        threads_.push_back(std::move(gt));
    }
    return child_tid;
}
// exit_group ends a Linux process whatever its threads are doing. Here each one has to notice, and one inside a host
// library's own wait (an SDL mutex, a driver) may never do so. Past this time the process ends without it.
static constexpr auto EXIT_GRACE = std::chrono::seconds(1);
void Emulator::abandon_thread(std::shared_ptr<GuestThread> gt) {
    gt->host_thread.detach();
    new std::shared_ptr<GuestThread>(std::move(gt));  // never freed: the thread may still use it
    abandoned_threads_.fetch_add(1, std::memory_order_acq_rel);
}
void Emulator::join_threads() {
    // Snapshot under the lock, then join OUTSIDE it. A finishing worker
    // can take threads_mu_ on some exit paths (find_cpu_by_tid,
    // invalidate_jit_range) — joining while holding it deadlocks. Same
    // reasoning as kill_other_threads' comment.
    //
    // After the main thread's own exit the process lives until the last
    // thread exits, or until a group exit (exit_group / fatal signal on a
    // worker) stops them all: poll instead of blocking in join so that
    // request reaches threads already moved out of threads_. Repeat until
    // no thread is left, since survivors may spawn more.
    for (;;) {
        std::vector<std::shared_ptr<GuestThread>> victims;
        {
            std::lock_guard<std::mutex> g(threads_mu_);
            victims.swap(threads_);
        }
        if (victims.empty()) return;
        for (auto& gt : victims) {
            if (gt->host_thread.joinable())
                ::pthread_kill(gt->host_thread.native_handle(), KICK_SIGNAL);
        }
        bool stopped = false;
        std::chrono::steady_clock::time_point deadline;
        for (auto& gt : victims) {
            if (!gt->host_thread.joinable()) continue;
            while (!gt->finished.load(std::memory_order_acquire)) {
                if (!stopped && group_exit_requested()) {
                    stopped = true;
                    deadline = std::chrono::steady_clock::now() + EXIT_GRACE;
                    for (auto& v : victims) v->cpu.running = false;
                    wake_all_futexes();
                }
                if (stopped) {
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    ::pthread_kill(gt->host_thread.native_handle(), KICK_SIGNAL);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (gt->finished.load(std::memory_order_acquire)) gt->host_thread.join();
            else abandon_thread(gt);
        }
    }
}
// Fatal guest signal that ended this process (0: ordinary exit). One
// Emulator runs per host process, so it is process state; fork children
// start at 0 because it is only set while the process is ending.
static std::atomic<int> g_guest_exit_signal{0};
void Emulator::group_exit(CPU& caller, int code, int signo) {
    if (sys_dbg().process_trace || dbg().fault_trace)
        fprintf(stderr, "[guest-exit] tid=%d code=%d pc=0x%llx sp=0x%llx last-svc=%llu at=0x%llx\n",
                caller.tid, code, (unsigned long long)caller.pc, (unsigned long long)caller.sp,
                (unsigned long long)caller.last_svc_num, (unsigned long long)caller.last_svc_pc);
    caller.exit_code = code;
    caller.running = false;
    bool expected = false;
    if (!group_exit_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;  // another thread already ended the process
    debugger_->exited(caller, code, signo, true);
    g_guest_exit_signal.store(signo, std::memory_order_release);
    group_exit_code_.store(code, std::memory_order_release);
    if (&caller != &main_cpu_) {
        main_cpu_.exit_code = code;
        main_cpu_.running = false;
    }
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            gt->cpu.running = false;
            if (&gt->cpu != &caller && gt->host_thread.joinable())
                ::pthread_kill(gt->host_thread.native_handle(), KICK_SIGNAL);
        }
    }
    wake_all_futexes();
    // Interrupt the main loop's host syscall (sleep, read, ...). run() ends the process from there, so a main thread that
    // never leaves its host call would keep it alive: this thread then ends it.
    if (&caller == &main_cpu_ || !main_host_thread_set_.load(std::memory_order_acquire) ||
        ::pthread_equal(main_host_thread_, ::pthread_self())) return;
    const auto deadline = std::chrono::steady_clock::now() + EXIT_GRACE;
    while (!main_left_loop_.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            fprintf(stderr, "[%s] the main thread is still blocked in a host call; exiting without it\n", CODENAME);
            PersistentCache::flush_all();  // quick_exit skips the atexit flush
            std::quick_exit(code);
        }
        ::pthread_kill(main_host_thread_, KICK_SIGNAL);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
void Emulator::signal_exit(CPU& caller, int signo) {
    if (signo != BIFROST_SIGKILL) {
        group_exit(caller, 128 + signo, signo);
        return;
    }
    // A cooperative group exit gives every thread EXIT_GRACE to notice, and
    // SIGKILL gives none. Keep the exit status of the cooperative path.
    if (sys_dbg().process_trace || dbg().fault_trace)
        fprintf(stderr, "[guest-exit] tid=%d SIGKILL\n", caller.tid);
    g_guest_exit_signal.store(BIFROST_SIGKILL, std::memory_order_release);
    debugger_->exited(caller, 128 + BIFROST_SIGKILL, BIFROST_SIGKILL, true);
    std::fflush(nullptr);
    std::quick_exit(128 + BIFROST_SIGKILL);
}
void Emulator::exit_by_guest_signal() {
    const int signo = g_guest_exit_signal.load(std::memory_order_acquire);
    // Guest and host Linux share signal numbers (asm-generic and x86_64).
    if (signo <= 0 || signo >= NSIG) return;
    std::fflush(nullptr);
    struct sigaction act {};
    act.sa_handler = SIG_DFL;
    sigfillset(&act.sa_mask);
    ::sigaction(signo, &act, nullptr);
    // This is an intentional guest death. Linux ignores RLIMIT_CORE for
    // piped core dumps, which can hold the child's parent in wait4.
    // Change dumpability only now, so genuine host crashes keep their cores.
    if (::prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L) != 0) {
        // If a sandbox denies prctl, still suppress ordinary core files
        // where possible and deliver the original signal.
        struct rlimit nodump;
        if (::getrlimit(RLIMIT_CORE, &nodump) == 0) {
            nodump.rlim_cur = 0;
            ::setrlimit(RLIMIT_CORE, &nodump);
        }
    }
    ::kill(::getpid(), signo);
    // Every thread may block it; unblock only while waiting here.
    sigdelset(&act.sa_mask, signo);
    ::sigsuspend(&act.sa_mask);
    ::_exit(128 + signo);
}
void Emulator::reap_finished_threads() {
    // Detached SDL threads are joined + freed here too.
    reap_retired_sdl_threads();
    // Collect finished threads under the lock, then join outside it. The
    // shared_ptr in `dead` pins each GuestThread (and its CPU/JIT) until
    // its host thread has fully returned, so a concurrent find_cpu_by_tid
    // or invalidate_jit_* holder can never touch freed state.
    std::vector<std::shared_ptr<GuestThread>> dead;
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        auto it = threads_.begin();
        while (it != threads_.end()) {
            if ((*it)->finished.load(std::memory_order_acquire)) {
                dead.push_back(std::move(*it));
                it = threads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& gt : dead) {
        if (gt->host_thread.joinable()) gt->host_thread.join();
    }
    if (!dead.empty()) {
        std::lock_guard<std::mutex> g(comm_mu_);
        for (auto& gt : dead) task_comms_.erase(gt->tid);
    }
}
void Emulator::wake_all_futexes() {
    for (size_t i = 0; i < FUTEX_SHARDS; i++) {
        std::lock_guard<std::mutex> g(futex_shards_[i].mu);
        for (auto& kv : futex_shards_[i].slots) {
            std::lock_guard<std::mutex> lk(kv.second->mu);
            if (kv.second->waiters > 0) kv.second->wake_all();
        }
    }
}
void Emulator::kill_other_threads(CPU& caller, bool process_ends) {
    // Before the joins: a worker that calls exit_group at the same time waits for this (group_exit).
    if (process_ends) main_left_loop_.store(true, std::memory_order_release);
    vfs_.stop_binder();
    // Snapshot victims under the lock; stop + join outside it (a victim
    // in thread exit takes futex shard locks; joining under threads_mu_
    // while another path takes threads_mu_ inside would deadlock).
    std::vector<std::shared_ptr<GuestThread>> victims;
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        auto it = threads_.begin();
        while (it != threads_.end()) {
            if (&(*it)->cpu == &caller) { ++it; continue; }
            (*it)->cpu.running = false;
            victims.push_back(std::move(*it));
            it = threads_.erase(it);
        }
    }
    if (victims.empty()) return;
    // Wake futex sleepers so they observe running==false instead of
    // sleeping through the join below.
    wake_all_futexes();
    // Interrupt any victim blocked in a host syscall (read/nanosleep/…)
    // so it returns EINTR and exits instead of hanging the join.
    for (auto& gt : victims) {
        if (gt->host_thread.joinable())
            ::pthread_kill(gt->host_thread.native_handle(), KICK_SIGNAL);
    }
    const auto deadline = std::chrono::steady_clock::now() + EXIT_GRACE;
    for (auto& gt : victims) {
        if (!gt->host_thread.joinable()) continue;
        while (!gt->finished.load(std::memory_order_acquire)) {
            if (process_ends && std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            // Again: a kick that lands before the thread starts to wait is lost.
            ::pthread_kill(gt->host_thread.native_handle(), KICK_SIGNAL);
        }
        // No alive_threads_ fixup: each victim runs the normal thread
        // exit path (robust cleanup + decrement) on its way out.
        if (gt->finished.load(std::memory_order_acquire)) gt->host_thread.join();
        else abandon_thread(gt);
    }
}
void Emulator::stop_sdl_threads() {
    // Snapshot the SDL threads (live + detached) under the lock, PINNING each
    // with a shared_ptr, then stop+join outside it (the thread entry takes
    // sdl_threads_mu_ in wait_sdl_thread, so joining under it could deadlock).
    std::vector<std::shared_ptr<SdlThread>> pts;
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        pts.reserve(sdl_threads_.size() + retired_sdl_threads_.size());
        for (auto& [h, st] : sdl_threads_) pts.push_back(st);
        for (auto& st : retired_sdl_threads_) pts.push_back(st);
    }
    if (pts.empty()) return;
    // Ask each SDL thread to stop: its interpreter loop exits on the next
    // step() return when cpu.running is false.
    for (auto& st : pts) st->cpu.running = false;
    // Wake any thread blocked inside a host SDL wait (SDL_SemWait): post
    // every host SDL semaphore the guest created so the host call returns
    // and the loop can observe running==false.
    if (GraphicThunk* th = graphics_.thunk()) {
        th->wake_sdl_semaphores();
        th->wake_sdl_conditions();
    }
    // Interrupt host syscalls, then join + free exactly once per record.
    for (auto& st : pts) {
        if (st->host_thread.joinable())
            ::pthread_kill(st->host_thread.native_handle(), KICK_SIGNAL);
    }
    // A thread can still be stuck in a host call nothing will end now (a
    // mutex held by a dead guest thread, ...). Give them a bounded time, then
    // detach: run() leaves through quick_exit, which ends them with the process.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    size_t stuck = 0;
    for (auto& st : pts) {
        std::lock_guard<std::mutex> fg(st->finish_mu);
        if (st->reaped) continue;
        while (!st->finished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        st->reaped = true;
        if (!st->finished.load(std::memory_order_acquire)) {
            // Its guest stack stays mapped: the thread may still run on it.
            if (st->host_thread.joinable()) st->host_thread.detach();
            stuck++;
            continue;
        }
        if (st->host_thread.joinable()) st->host_thread.join();
        if (st->stack_top && st->stack_size)
            mem_.untrack_allocation(st->stack_top - st->stack_size, st->stack_size);
        if (st->handle_addr) mem_.untrack_allocation(st->handle_addr, 32);
    }
    abandoned_threads_.fetch_add(stuck, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        sdl_threads_.clear();
        retired_sdl_threads_.clear();
    }
}
void Emulator::reap_retired_sdl_threads() {
    // Join detached threads that have finished and free their guest
    // resources. Keeps a detached thread's stack/handle/record from leaking.
    std::vector<std::shared_ptr<SdlThread>> ready;
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        auto it = retired_sdl_threads_.begin();
        while (it != retired_sdl_threads_.end()) {
            if ((*it)->finished.load(std::memory_order_acquire)) {
                ready.push_back(std::move(*it));
                it = retired_sdl_threads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& st : ready) {
        std::lock_guard<std::mutex> fg(st->finish_mu);
        if (st->reaped) continue;
        st->reaped = true;
        if (st->host_thread.joinable()) st->host_thread.join();
        if (st->stack_top && st->stack_size)
            mem_.untrack_allocation(st->stack_top - st->stack_size, st->stack_size);
        if (st->handle_addr) mem_.untrack_allocation(st->handle_addr, 32);
    }
}
void Emulator::kick_cpu_wait(CPU& target) {
    {
        std::lock_guard<std::mutex> lock(threads_mu_);
        if (&target == &main_cpu_) {
            if (main_host_thread_set_.load()) ::pthread_kill(main_host_thread_, KICK_SIGNAL);
        } else {
            for (auto& thread : threads_) {
                if (&thread->cpu == &target && target.running && thread->host_thread.joinable()) {
                    ::pthread_kill(thread->host_thread.native_handle(), KICK_SIGNAL);
                    break;
                }
            }
        }
    }
    uint64_t address = target.futex_wait_address.load();
    if (address != UINT64_MAX) {
        auto* slot = get_futex(address);
        std::lock_guard<std::mutex> lock(slot->mu);
        slot->wake_all();
    }
}

// ── Task names (comm) ─────────────────────────────────────────────────
void Emulator::set_guest_comm(const std::string& name) {
    std::lock_guard<std::mutex> g(comm_mu_);
    guest_comm_ = name.substr(0, 15);  // TASK_COMM_LEN - 1
    task_comms_.clear();
}
bool Emulator::find_task_comm(int tid, std::string& name) const {
    std::lock_guard<std::mutex> g(comm_mu_);
    if (tid != vfs_.self_pid()) {
        auto it = task_comms_.find(tid);
        if (it != task_comms_.end()) {
            name = it->second;
            return true;
        }
        name = guest_comm_;
        return false;
    }
    name = guest_comm_;
    return true;
}
std::vector<int> Emulator::task_ids() {
    std::vector<int> tids{vfs_.self_pid()};
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (const auto& gt : threads_)
            if (!gt->finished.load(std::memory_order_acquire)) tids.push_back(gt->tid);
    }
    std::lock_guard<std::mutex> g(sdl_threads_mu_);
    for (const auto& entry : sdl_threads_)
        if (!entry.second->finished.load(std::memory_order_acquire)) tids.push_back(static_cast<int>(entry.second->tid));
    for (const auto& st : retired_sdl_threads_)
        if (!st->finished.load(std::memory_order_acquire)) tids.push_back(static_cast<int>(st->tid));
    return tids;
}
void Emulator::inherit_task_comm(int parent_tid, int child_tid) {
    std::string name = task_comm(parent_tid);
    std::lock_guard<std::mutex> g(comm_mu_);
    task_comms_[child_tid] = std::move(name);
}
bool Emulator::set_task_comm(int tid, const std::string& requested) {
    const std::string name = requested.substr(0, 15);
    const bool leader = tid == vfs_.self_pid();
    {
        std::lock_guard<std::mutex> g(comm_mu_);
        if (leader) {
            guest_comm_ = name;
        } else {
            auto it = task_comms_.find(tid);
            if (it == task_comms_.end()) return false;
            it->second = name;
        }
    }
    // Host thread name: SDL threads and a leader without a run() thread
    // keep theirs; the guest-visible name above is authoritative.
    if (leader) {
        if (main_host_thread_set_.load(std::memory_order_acquire))
            ::pthread_setname_np(main_host_thread_, name.c_str());
        tracy_consider_process(name);  // an Android app names its process after its package
        return true;
    }
    std::lock_guard<std::mutex> g(threads_mu_);
    for (auto& gt : threads_) {
        if (gt->tid == tid && gt->host_thread.joinable() &&
            !gt->finished.load(std::memory_order_acquire)) {
            ::pthread_setname_np(gt->host_thread.native_handle(), name.c_str());
            break;
        }
    }
    return true;
}
std::shared_ptr<CPU> Emulator::find_cpu_by_tid(int tid) {
    if (tid == main_cpu_.tid) return std::shared_ptr<CPU>(&main_cpu_, [](CPU*){});
    std::lock_guard<std::mutex> g(threads_mu_);
    for (auto& gt : threads_) {
        if (gt->tid == tid) return std::shared_ptr<CPU>(gt, &gt->cpu);
    }
    return nullptr;
}
// ── Fork support ───────────────────────────────────────────────────────
// BIFROST_FORK_STUCK_SECONDS: a fork child that is still not through an execve after N seconds reports where its
// guest thread is (as library+offset, from the guest mappings) and, by signalling its own blocked host thread,
// where that is. It carries on afterwards. Meant for a child that sits waiting for something that does not exist
// in it; a long-lived child that never execs is reported once as well.
namespace {
pthread_t g_watched_host_thread;
void report_host_stack(int) {
    void* frames[48];
    const int count = backtrace(frames, 48);
    static const char heading[] = "[fork-stuck] host stack of the forking thread:\n";
    (void)!::write(2, heading, sizeof(heading) - 1);
    backtrace_symbols_fd(frames, count, 2);
}
}  // namespace
void Emulator::watch_fork_child(CPU& cpu) {
    g_watched_host_thread = pthread_self();
    struct sigaction action{};
    action.sa_handler = report_host_stack;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    ::sigaction(SIGSYS, &action, nullptr);  // not forwarded to the guest
    const unsigned seconds = sys_dbg().fork_stuck_seconds;
    CPU* watched = &cpu;
    std::thread([this, seconds, watched] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        if (fork_child_exec_done_.load(std::memory_order_acquire)) return;
        const auto mappings = mem_.mappings_snapshot();
        const auto where = [&](uint64_t address) {
            char text[512];
            for (const auto& mapping : mappings)
                if (address >= mapping.start && address < mapping.end) {
                    snprintf(text, sizeof(text), "0x%llx (%s+0x%llx)", static_cast<unsigned long long>(address),
                             mapping.file ? mapping.file->path.c_str() : "anonymous",
                             static_cast<unsigned long long>(address - mapping.start + mapping.offset));
                    return std::string(text);
                }
            snprintf(text, sizeof(text), "0x%llx (unmapped)", static_cast<unsigned long long>(address));
            return std::string(text);
        };
        fprintf(stderr, "[fork-stuck] pid %d has not finished an execve after %u s: guest pc %s, lr %s, "
                "last x8 %llu\n", static_cast<int>(::getpid()), seconds, where(watched->pc).c_str(),
                where(watched->regs[30]).c_str(), static_cast<unsigned long long>(watched->regs[8]));
        ::pthread_kill(g_watched_host_thread, SIGSYS);
    }).detach();
}
// Fork is implemented via host fork(): the child process inherits a
// copy-on-write duplicate of the entire emulator state (Memory, CPU,
// JIT cache). This is the simplest correct approach — the child runs
// independently with its own address space, and the parent's wait4()
// forwards to host wait4().
//
// The child keeps the JIT and its translations when the fork held every
// JIT lock, so that their tables are consistent. If those locks could not
// be taken in time, or threads have JITs of their own, the child drops the
// JIT and runs interpreted until it calls execve.
//
// The child returns 0 from fork_guest into the syscall handler and
// continues in the normal run loop; no _exit() here.
int Emulator::fork_guest(CPU& parent_cpu, uint64_t child_stack,
                         uint64_t flags, uint64_t ptid_ptr,
                         uint64_t ctid_ptr, uint64_t tls) {
    // Flush stdio buffers before forking — otherwise the child inherits
    // unflushed buffer data and prints it again on exit.
    fflush(stdout);
    fflush(stderr);
    debugger_->before_fork();
    // The child is a copy of this process in which only this thread exists, so a lock another thread holds at the
    // fork stays locked there for good (and what it guards may be half updated). Take every lock the child, or the
    // guest code it runs, uses at once, as pthread_atfork handlers do: the comm table, the private futex maps (the
    // child inherits guest words but none of the parent's host waiters, Linux fork(2)), the thread lists, the guest
    // descriptor table, the JIT list and the guest memory index. Try them all and release on any failure, so no lock is waited
    // for while another is held and threads that nest them in a different order cannot deadlock with the fork.
    std::unique_lock<std::mutex> comm_lock(comm_mu_, std::defer_lock);
    std::unique_lock<std::mutex> linux_children_lock(linux_children_mu_, std::defer_lock);
    std::unique_lock<std::mutex> signal_lock(signals_.mutex_for_fork(), std::defer_lock);
    std::array<std::unique_lock<std::mutex>, FUTEX_SHARDS> futex_locks;
    for (size_t i = 0; i < FUTEX_SHARDS; ++i)
        futex_locks[i] = std::unique_lock<std::mutex>(futex_shards_[i].mu, std::defer_lock);
    std::unique_lock<std::mutex> threads_lock(threads_mu_, std::defer_lock);
    std::unique_lock<std::mutex> sdl_threads_lock(sdl_threads_mu_, std::defer_lock);
    auto* graphics = dyn_linker_ ? graphics_.thunk() : nullptr;
    std::unique_lock<std::mutex> sdl_iconv_lock;
    if (auto* mu = graphics ? graphics->sdl_iconv_mutex_for_fork() : nullptr)
        sdl_iconv_lock = std::unique_lock<std::mutex>(*mu, std::defer_lock);
    std::unique_lock<std::mutex> descriptors_lock(fds_.mutex_for_fork(), std::defer_lock);
    std::unique_lock<std::mutex> timers_lock(timers_.mutex_for_fork(), std::defer_lock);
    std::unique_lock<std::mutex> jit_list_lock(jit_.mutex_for_fork(), std::defer_lock);
    std::unique_lock<std::shared_mutex> memory_lock(mem_.mutex_for_fork(), std::defer_lock);
    // The child keeps the JIT when every live instance's locks are held too (FrostJIT::try_lock_for_fork); a
    // per-thread JIT (BIFROST_NO_SHARED_JIT) belongs to a thread the child will not have, so it never does.
    std::vector<FrostJIT*> jits_locked;
    bool keep_jit = false;
    const auto unlock_jits = [&] {
        for (FrostJIT* jit : jits_locked) frost_unlock_after_fork(*jit);
        jits_locked.clear();
    };
    const auto lock_jits = [&] {
        if (!jit_enabled_ || !jit_) return true;
        for (auto& thread : threads_) if (thread->jit) return true;  // threads_mu_ is held
        bool all = true;
        jit_.for_each_live_held([&](FrostJIT* jit) {  // jit_list_lock is held
            if (!all) return;
            if (frost_try_lock_for_fork(*jit)) jits_locked.push_back(jit);
            else all = false;
        });
        if (!all) unlock_jits();
        return all;
    };
    const auto release_all = [&] {
        unlock_jits();
        for (auto* lock : {&memory_lock}) if (lock->owns_lock()) lock->unlock();
        for (auto* lock : {&jit_list_lock, &timers_lock, &descriptors_lock, &sdl_iconv_lock, &sdl_threads_lock, &threads_lock, &comm_lock, &signal_lock, &linux_children_lock})
            if (lock->owns_lock()) lock->unlock();
        for (auto& lock : futex_locks) if (lock.owns_lock()) lock.unlock();
    };
    const auto try_all = [&] {
        bool held = linux_children_lock.try_lock() && signal_lock.try_lock() && comm_lock.try_lock();
        for (size_t i = 0; held && i < FUTEX_SHARDS; ++i) held = futex_locks[i].try_lock();
        held = held && threads_lock.try_lock() && sdl_threads_lock.try_lock() &&
               (!sdl_iconv_lock.mutex() || sdl_iconv_lock.try_lock()) && descriptors_lock.try_lock() &&
               timers_lock.try_lock() && jit_list_lock.try_lock() && memory_lock.try_lock() && lock_jits();
        if (!held) release_all();
        keep_jit = held && !jits_locked.empty();
        return held;
    };
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto pause = std::chrono::microseconds(20);
        while (!try_all()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                // Never worse than before: the locks that were always taken, and a child that may inherit the rest.
                fprintf(stderr, "[fork] could not quiesce all locks within 3 s; forking without them\n");
                linux_children_lock.lock();
                signal_lock.lock();
                comm_lock.lock();
                for (auto& lock : futex_locks) lock.lock();
                break;
            }
            std::this_thread::sleep_for(pause);
            pause = std::min(pause * 2, std::chrono::microseconds(2000));
        }
    }
    const pid_t forking_pid = ::getpid();
    // Signals wait in the kernel meanwhile: the child drops its copy of the queue before it can receive one of its own.
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pid_t child_pid = ::fork();
    if (child_pid == 0) host_signal_queue_.reset_in_fork_child();
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    debugger_->fork_return(child_pid, parent_cpu);
    if (sdl_iconv_lock.owns_lock()) sdl_iconv_lock.unlock();
    else if (child_pid == 0 && graphics) graphics->abandon_sdl_iconv_after_fork();
    if (child_pid < 0) {
        return -1;
    }
    if (child_pid > 0) linux_children_.insert_or_assign(child_pid, false);
    if (child_pid == 0) {
        linux_children_.clear();
        recently_reaped_linux_children_.fill({});
        linux_child_observers_.clear();
        observed_discarded_linux_children_.clear();
        recently_reaped_linux_child_ = 0;
        linux_child_exit_pending_.store(false, std::memory_order_relaxed);
    }
    signal_lock.unlock();
    linux_children_lock.unlock();
    if (child_pid == 0) {
        tracy_fork_child();
        host_fork_child_ = true;
        fork_parent_pid_ = forking_pid;
        g_exclusive_monitor.unlock_all_in_fork_child();
        for (auto& shard : futex_shards_) {
            // Do not destroy copied condition variables: their waiter
            // counts refer to vanished parent threads and destruction can
            // wait forever. Abandon them in this CoW child, as with the
            // inherited std::thread handles below; exec/exit reclaims them.
            for (auto& slot : shard.slots) (void)slot.second.release();
            shard.slots.clear();
        }
    }
    // The child's guest memory and descriptors are consistent copies now; the parent's other threads may go on.
    if (memory_lock.owns_lock()) {
        if (child_pid == 0) {
            memory_lock.release();  // not unlocked: the queue of waiters it copied must not be handed the lock
            mem_.reset_mutex_in_fork_child();
        } else {
            memory_lock.unlock();
        }
    }
    if (descriptors_lock.owns_lock()) descriptors_lock.unlock();
    if (child_pid == 0 && keep_jit) {
        for (FrostJIT* jit : jits_locked) frost_reset_after_fork_child(*jit);
        jits_locked.clear();
    } else {
        unlock_jits();
    }
    if (jit_list_lock.owns_lock()) jit_list_lock.unlock();
    if (child_pid == 0) {
        (void)timers_lock.release();  // after_fork_child makes a fresh lock
        timers_.after_fork_child();
    } else if (timers_lock.owns_lock()) {
        timers_lock.unlock();
    }
    for (auto& lock : futex_locks) lock.unlock();
    if (child_pid > 0) {
        if (sdl_threads_lock.owns_lock()) sdl_threads_lock.unlock();
        if (threads_lock.owns_lock()) threads_lock.unlock();
        comm_lock.unlock();
    }
    if (child_pid == 0) {
        // The forking thread is the child's only task (copy_process).
        if (parent_cpu.tid != vfs_.self_pid()) {
            auto it = task_comms_.find(parent_cpu.tid);
            if (it != task_comms_.end()) guest_comm_ = it->second;
        }
        task_comms_.clear();
        comm_lock.unlock();
        // ── Child process ──
        // Set up the child's CPU state: return value 0.
        // The child returns from clone() just like the parent — it
        // continues executing the guest from the instruction after SVC.
        // The normal run loop in main() will handle the child's exit.
        //
        // IMPORTANT: Only change SP if child_stack is non-zero.
        // fork() calls clone() with stack=0, meaning "child uses the
        // same stack as parent". Setting SP to 0 crashes the child.
        if (child_stack != 0) {
            parent_cpu.sp = child_stack;
        }
        parent_cpu.regs[0] = 0;  // child return value
        parent_cpu.running = true;
        constexpr uint64_t BIFROST_CLONE_SETTLS          = 0x00080000;
        constexpr uint64_t BIFROST_CLONE_CHILD_SETTID    = 0x01000000;
        constexpr uint64_t BIFROST_CLONE_CHILD_CLEARTID  = 0x00200000;
        if (flags & BIFROST_CLONE_SETTLS) {
            parent_cpu.tpidr_el0 = tls;
            parent_cpu.tpidrro_el0 = tls;
        }
        int child_tid = static_cast<int>(getpid());
        parent_cpu.tid = child_tid;
        parent_cpu.is_fork_process = true;  // getpid() returns the host PID
        // fork(2): the child starts with no pending signals.
        parent_cpu.sigpending.store(0);
        parent_cpu.pending_head.store(parent_cpu.pending_tail.load());
        shared_sigpending_.store(0);
        shared_siginfo_valid_ = 0;
        shared_linux_realtime_.clear();
        vfs_.set_self_pid(child_tid, fork_parent_pid_);
        mem_.uffd_drop_registrations();
        if ((flags & BIFROST_CLONE_CHILD_SETTID) && ctid_ptr) {
            mem_.store<uint32_t>(ctid_ptr, child_tid);
        }
        if (flags & BIFROST_CLONE_CHILD_CLEARTID) {
            parent_cpu.clear_child_tid = ctid_ptr;
        }
        // The JIT goes on in the child when fork_guest held all of its locks (keep_jit): its tables are
        // consistent, its locks were re-created above and its code buffer is this process's own copy, so the child
        // starts with every translation the parent made (a Zygote child skips the runtime's warm-up). Otherwise
        // (a lock could not be taken in time, per-thread JITs) the child runs interpreted: the JIT is abandoned,
        // not destroyed, because this thread may still be inside its code buffer (as restart_jit_for_exec does),
        // and invalidation then finds none.
        if (!keep_jit) {
            jit_enabled_ = false;
            jit_.abandon();
        }
        // After fork(), the child inherits g_active_emu_ from the parent,
        // which points to the PARENT's Emulator — a dangling pointer in
        // the child's address space. When SIGINT (Ctrl-C) arrives in the
        // child, the host signal handler dereferences the dangling
        // pointer, either crashing or silently dropping the signal. This
        // is why Ctrl-C doesn't interrupt `toybox sh -c 'sleep 5'` —
        // the child (running sleep) gets SIGINT but can't forward it.
        // Fix: call install_host_signal_handlers() which sets
        // g_active_emu_ = this (the child's own Emulator).
        install_host_signal_handlers();
        if (sys_dbg().fork_stuck_seconds) watch_fork_child(parent_cpu);
        // After fork(), only the calling thread exists in the child. Host
        // threads the parent owned (guest vCPUs, SDL workers, the stats
        // reporter) did NOT survive; their std::thread objects are still
        // joinable but refer to nonexistent threads, so join()/detach()
        // can throw and destroying them calls std::terminate. Leak the
        // handles instead — a forked child normally execve()s immediately,
        // and a child that doesn't gets a clean single-threaded state
        // (alive_threads_=0 re-enables the single-thread futex paths).
        // threads_mu_ and sdl_threads_mu_ are still held from before the fork (unlocked here), or, after the
        // fallback above, locked here as they always were.
        if (!threads_lock.owns_lock()) threads_lock.lock();
        for (auto& fd : linux_signalfds_)
            if (auto node = fd.lock()) node->after_fork_child();
        (void)new std::vector<std::shared_ptr<GuestThread>>(std::move(threads_));
        threads_lock.unlock();
        if (!sdl_threads_lock.owns_lock()) sdl_threads_lock.lock();
        (void)new std::unordered_map<uint64_t, std::shared_ptr<SdlThread>>(
            std::move(sdl_threads_));
        (void)new std::vector<std::shared_ptr<SdlThread>>(
            std::move(retired_sdl_threads_));
        sdl_threads_lock.unlock();
        if (stats_reporter_thread_.joinable()) {
            stats_reporter_stop_.store(true, std::memory_order_relaxed);
            (void)new std::thread(std::move(stats_reporter_thread_));
        }
        alive_threads_.store(0);
        // The child's only host thread is the forking one.
        main_host_thread_set_.store(&parent_cpu == &main_cpu_, std::memory_order_release);
        // Host threads don't survive fork(): release thunk-owned pump
        // threads (audio etc.) so their shutdown join() can't hang the
        // child, and let them spawn fresh ones.
        if (graphics_.audio_thunk())
            graphics_.audio_thunk()->detach_pump_for_fork_child();
        debugger_->after_fork(parent_cpu);
        // Return 0 to indicate "child". The syscall handler will put
        // this in x0, and the normal run loop continues.
        return 0;
    }
    // ── Parent process ──
    // CLONE_PARENT_SETTID: write child PID to *ptid in the parent's memory.
    constexpr uint64_t BIFROST_CLONE_PARENT_SETTID = 0x00100000;
    if ((flags & BIFROST_CLONE_PARENT_SETTID) && ptid_ptr) {
        mem_.store<uint32_t>(ptid_ptr, static_cast<uint32_t>(child_pid));
    }
    return child_pid;
}
// ── SDL thunk threads (SDL_CreateThread / SDL_WaitThread) ─────────────
// The game spawns worker threads (timer, music, event) via
// SDL_CreateThread and joins them with SDL_WaitThread. These are REAL
// concurrent guest threads: the guest SDL_Thread* handle is a small
// guest-addressable struct whose word 0 is a "done" futex flag and word 8
// holds the exit code. The host thread runs the guest function until it
// RETs to a sentinel LR (0x1000, the same unmapped sentinel the GLFW
// borrow-CPU runner uses), then records the exit code and futex-wakes the
// done word so SDL_WaitThread unblocks.
//
// Guest handle layout (allocated via mem_.mmap_alloc, all zeroed):
//   +0  u64 done   (0 = running, 1 = finished) — futex word
//   +8  u64 status (int32 exit code from the thread function)
void sdl_thread_entry(Emulator* emu, Emulator::SdlThread* st) {
    CPU& cpu = st->cpu;
    constexpr uint64_t SENTINEL_LR = 0x1000;
    uint64_t count = 0;
    uint32_t preempt_seen = g_jit_preempt_epoch.load(std::memory_order_relaxed);
    int32_t exit_code = 0;
    try {
        // Nested JIT call helpers and post-call exits honor this boundary,
        // including a setjmp/longjmp continuation that returns to the thread
        // sentinel instead of the helper's original LR.
        cpu.jit_stop_pc = SENTINEL_LR;
        while (cpu.running && cpu.pc != SENTINEL_LR) {
            try {
                if (emu->jit_) frost_run_block(*emu->jit_.get(), cpu, *emu);
                else emu->step(cpu);
            } catch (DecodeError&) {
                // Synchronous SIGSEGV (zero-page call) or SIGILL; with a
                // handler the thread keeps running.
                const uint64_t fault_pc = cpu.pc;
                const int signo = fault_pc < 4096 ? BIFROST_SIGSEGV : BIFROST_SIGILL;
                const int si_code = fault_pc < 4096 ? SEGV_MAPERR_EMU : ILL_ILLOPC_EMU;
                if (!force_signal(*emu, cpu, emu->signals(), signo, si_code, fault_pc)) {
                    fprintf(stderr,
                        "[%s] SDL thread 0x%llx: %s at pc=0x%llx (no handler — terminating)\n",
                        CODENAME, static_cast<unsigned long long>(st->handle_addr),
                        signo == BIFROST_SIGSEGV ? "SIGSEGV (NULL deref)"
                                                 : "SIGILL (illegal instruction)",
                        static_cast<unsigned long long>(fault_pc));
                    break;
                }
            }
            count++;
            const bool preempt_tick = jit_preempt_tick(preempt_seen);
            if ((count & 0xFFF) == 0) {
                emu->drain_host_signals(cpu);
                emu->drain_pending_signals(cpu);
                emu->add_guest_instructions(4096);
            } else if (preempt_tick) {
                emu->drain_host_signals(cpu);
                emu->drain_pending_signals(cpu);
            }
            if ((count & 0xFFFFF) == 0) {
                if (!emu->mem().is_mapped(cpu.pc, 4)) break;
            }
        }
        // The thread function's return value is in x0/w0 (AArch64 ABI:
        // SDL_ThreadFunction returns int). Read it as the exit code.
        exit_code = static_cast<int32_t>(cpu.regs[0] & 0xFFFFFFFF);
    } catch (const std::exception& e) {
        fprintf(stderr, "[%s] SDL thread 0x%llx: exception: %s "
                "pc=0x%llx sp=0x%llx lr=0x%llx\n",
                CODENAME, static_cast<unsigned long long>(st->handle_addr),
                e.what(), static_cast<unsigned long long>(cpu.pc),
                static_cast<unsigned long long>(cpu.sp),
                static_cast<unsigned long long>(cpu.regs[30]));
    }
    // Record the exit code + set the done flag, then futex-wake any
    // SDL_WaitThread waiter on the handle's done word.
    if (st->handle_addr) {
        Memory& mem = emu->mem();
        try {
            mem.store<uint64_t>(st->handle_addr + 8,
                                static_cast<uint64_t>(static_cast<uint32_t>(exit_code)));
            mem.store<uint64_t>(st->handle_addr + 0, 1);
        } catch (...) {}
        auto* slot = emu->get_futex(st->handle_addr);
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->wake_all();
        }
    }
    emu->decrement_alive_threads();
    // Final action: mark host-side completion so the reaper (detached
    // threads) or a racing stop can join us without a half-dead record.
    st->finished.store(true, std::memory_order_release);
}
void Emulator::mark_guest_multithreaded_() {
    if (guest_linker_ && !libc_single_threaded_looked_up_.load(std::memory_order_acquire)) {
        static std::mutex lookup_mutex;
        std::lock_guard<std::mutex> lock(lookup_mutex);
        if (!libc_single_threaded_looked_up_.load(std::memory_order_relaxed)) {
            if (!libc_single_threaded_addr_)
                libc_single_threaded_addr_ = find_guest_libc_symbol(mem_, "__libc_single_threaded");
            libc_single_threaded_looked_up_.store(true, std::memory_order_release);
        }
    }
    // The exported variable is a char; neighbouring bytes belong to other variables.
    if (libc_single_threaded_addr_) mem_.store<uint8_t>(libc_single_threaded_addr_, 0);
}
uint64_t Emulator::call_on_scratch_cpu_(uint64_t fn, uint64_t tls, const int64_t* args, size_t n_args) {
    CPU scratch;
    scratch.copy_arch_state_from(main_cpu_);
    scratch.tpidr_el0 = tls;
    scratch.tpidrro_el0 = tls;
    scratch.tid = next_tid_.fetch_add(1);
    scratch.is_fork_process = false;
    return call_guest_function(scratch, fn, args, n_args, nullptr, 0);
}
uint64_t Emulator::allocate_thread_tls_() {
    const uint64_t tls = allocate_thread_block_();
    if (!tls) return 0;
    // glibc's start_thread calls __ctype_init before user code (nptl/pthread_create.c), and these threads
    // never pass through it. A new TLS block holds null ctype pointers before glibc 2.42 (isalpha and even
    // %.3f go wrong) and the C locale's since then, whatever setlocale chose. musl has no such function.
    static std::mutex lookup_mutex;
    uint64_t ctype_init;
    {
        std::lock_guard<std::mutex> lock(lookup_mutex);
        if (!ctype_init_looked_up_) {
            ctype_init_ = guest_linker_ ? find_guest_libc_function(mem_, "__ctype_init")
                                        : dyn_linker_->resolve_symbol("__ctype_init");
            ctype_init_looked_up_ = true;
        }
        ctype_init = ctype_init_;
    }
    if (ctype_init) call_on_scratch_cpu_(ctype_init, tls, nullptr, 0);
    return tls;
}
uint64_t Emulator::allocate_thread_block_() {
    if (!dyn_linker_) return 0;
    if (!guest_linker_) return dyn_linker_->allocate_thread_tls(mem_);
    // _dl_allocate_tls calls malloc: make sure it takes its locks (the caller is about to run a thread).
    mark_guest_multithreaded_();
    static std::mutex lookup_mutex;
    uint64_t allocate_tls;
    {
        std::lock_guard<std::mutex> lock(lookup_mutex);
        if (!guest_dl_allocate_tls_looked_up_) {
            guest_dl_allocate_tls_ = find_guest_loader_symbol(mem_, "_dl_allocate_tls");
            guest_dl_allocate_tls_looked_up_ = true;
        }
        allocate_tls = guest_dl_allocate_tls_;
    }
    // No glibc ld.so (musl): the built-in layout is all there is.
    if (!allocate_tls) return dyn_linker_->allocate_thread_tls(mem_);
    // The call runs on a throwaway vCPU whose own (empty) TLS block only has to carry malloc's
    // per-thread state for the duration of the call.
    const uint64_t scratch_tls = dyn_linker_->allocate_thread_tls(mem_);
    if (!scratch_tls) return 0;
    const int64_t null_mem = 0;
    return call_on_scratch_cpu_(allocate_tls, scratch_tls, &null_mem, 1);
}
uint64_t Emulator::spawn_sdl_thread(uint64_t fn, uint64_t data) {
    // SDL asks for no size, so a real thread gets the pthread default, which
    // glibc takes from RLIMIT_STACK: 8 MiB on a default Linux. Games rely on it
    // (vkQuake's workers alloca whole textures). The pages are only committed
    // when touched, and the guards make an overflow fault at once instead of
    // writing into whatever is mapped next to the stack.
    constexpr uint64_t STACK_SIZE = 8 * 1024 * 1024;
    constexpr uint64_t STACK_MAPPING = STACK_SIZE + 2 * Memory::PAGE_SIZE;
    uint64_t stack = mem_.mmap_alloc_callback_stack(STACK_SIZE);
    if (stack == 0) return 0;
    // Per-thread glibc TLS (TPIDR_EL0). Mirrors the clone path's TLS.
    uint64_t tls = 0;
    if (dyn_linker_) {
        tls = allocate_thread_tls_();
    }
    // Guest SDL_Thread* handle: a 32-byte zeroed block.
    constexpr uint64_t HANDLE_SIZE = 32;
    uint64_t handle = mem_.mmap_alloc(HANDLE_SIZE);
    if (handle == 0) {
        mem_.untrack_allocation(stack - Memory::PAGE_SIZE, STACK_MAPPING);
        return 0;
    }
    {
        std::vector<uint8_t> zeros(HANDLE_SIZE, 0);
        mem_.write(handle, zeros.data(), HANDLE_SIZE);
    }
    auto st = std::make_shared<SdlThread>();
    st->cpu.regs[0] = data;               // SDL_ThreadFunction(void* data)
    st->cpu.pc = fn;
    st->cpu.sp = stack + STACK_SIZE;
    st->cpu.regs[30] = 0x1000;            // sentinel LR: RET here = thread done
    st->cpu.running = true;
    st->cpu.set_nzcv(0);
    st->cpu.tid = next_tid_.fetch_add(1);
    if (st->cpu.tid == main_cpu_.tid) st->cpu.tid = next_tid_.fetch_add(1);
    st->tid = static_cast<uint64_t>(st->cpu.tid);
    inherit_task_comm(vfs_.self_pid(), st->cpu.tid);
    // The whole mapping, guards included: this is what gets unmapped.
    st->stack_top = stack - Memory::PAGE_SIZE + STACK_MAPPING;
    st->stack_size = STACK_MAPPING;
    st->tls = tls;
    st->handle_addr = handle;
    if (tls) {
        st->cpu.tpidr_el0 = tls;
        st->cpu.tpidrro_el0 = tls;
    }
    // SDL threads run guest code through the shared main JIT — same
    // MT-safe gate as spawn_thread (no-op after the first spawn).
    if (jit_) frost_enter_multithreaded(*jit_.get());
    alive_threads_.fetch_add(1);
    mark_guest_multithreaded_();
    SdlThread* stp = st.get();
    // Start the host thread and install its handle BEFORE publishing to the
    // map: std::thread's ctor starts the thread immediately, so a wait/
    // detach/stop could otherwise observe a half-assigned std::thread.
    stp->host_thread = std::thread(sdl_thread_entry, this, stp);
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        sdl_threads_[handle] = std::move(st);
    }
    return handle;
}
int64_t Emulator::wait_sdl_thread(uint64_t handle, uint64_t status_ptr) {
    // Find the thread by its guest handle, PINNING the record (shared_ptr)
    // so a concurrent detach/stop can't free it while we wait/join.
    std::shared_ptr<SdlThread> st;
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        auto it = sdl_threads_.find(handle);
        if (it == sdl_threads_.end()) {
            // Unknown handle (e.g. WaitThread on a NULL thread): no-op.
            if (status_ptr) {
                try { mem_.store<int32_t>(status_ptr, 0); } catch (...) {}
            }
            return 0;
        }
        st = it->second;  // pin
    }
    // Block until the done flag is set. The thread entry futex-wakes this
    // word after the guest function returns.
    {
        auto* slot = get_futex(handle);
        std::unique_lock<std::mutex> lk(slot->mu);
        slot->cv.wait(lk, [&]() {
            uint64_t done = 0;
            try { done = mem_.load<uint64_t>(handle); } catch (...) { return true; }
            return done != 0;
        });
    }
    // Read the exit code and write it through the status pointer.
    int32_t exit_code = 0;
    try {
        exit_code = static_cast<int32_t>(
            mem_.load<uint64_t>(handle + 8) & 0xFFFFFFFF);
    } catch (...) {}
    if (status_ptr) {
        try { mem_.store<int32_t>(status_ptr, exit_code); } catch (...) {}
    }
    // Join the host thread and free the guest resources (stack + handle).
    // TLS is intentionally not freed (matching clone() threads: their
    // TLS block is also not reclaimed on join).
    //
    // ORDER IS CRITICAL: join FIRST, erase AFTER. The thread entry sets
    // the done flag + futex-wakes BEFORE it returns from sdl_thread_entry,
    // so when the cv wait above returns the host thread may still be
    // running (decrement_alive_threads + return). erasing the SdlThread
    // first destroys its std::thread member while still joinable →
    // std::terminate ("terminate called without an active exception").
    // The join is cheap: the thread is one instruction from returning.
    // Join + free guest resources exactly once. stop_sdl_threads()
    // (shutdown) and the detached-thread reaper may act on the same record;
    // finish_mu + reaped make exactly one of them join/free.
    {
        std::lock_guard<std::mutex> fg(st->finish_mu);
        if (!st->reaped) {
            st->reaped = true;
            if (st->host_thread.joinable()) st->host_thread.join();
            if (st->stack_top && st->stack_size)
                mem_.untrack_allocation(st->stack_top - st->stack_size, st->stack_size);
            if (st->handle_addr) mem_.untrack_allocation(st->handle_addr, 32);
        }
    }
    {
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        sdl_threads_.erase(handle);
    }
    return 0;
}
void Emulator::detach_sdl_thread(uint64_t handle) {
    std::lock_guard<std::mutex> g(sdl_threads_mu_);
    auto it = sdl_threads_.find(handle);
    if (it == sdl_threads_.end()) return;  // unknown/NULL: SDL no-op
    // Move to the retired list: no waiter will join it, so the run-loop
    // reaper joins it once `finished` and frees the guest stack/handle (and
    // stop_sdl_threads covers shutdown). This REPLACES the old
    // release()-and-leak, which left the guest stack live while the detached
    // thread ran on it and raced a concurrent SDL_WaitThread's join.
    retired_sdl_threads_.push_back(std::move(it->second));
    sdl_threads_.erase(it);
}
} // namespace arm64emu
