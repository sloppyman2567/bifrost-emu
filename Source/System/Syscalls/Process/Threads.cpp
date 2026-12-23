// Threads.cpp — thread/signal syscalls: clone/clone3/futex/
// set_tid_address/set_robust_list/get_robust_list/tgkill/tkill/kill.
//
// Extracted verbatim from the original Syscalls.cpp. References to
// private Emulator members (signals_, mem_, get_futex, spawn_thread,
// find_cpu_by_tid, etc.) work via the friend declaration.
#include "System/Core/BlockingSyscall.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/VFS/VFS.hpp"
#include "System/Loader/DynamicLinker.hpp"
#include <optional>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <signal.h>
#include <cstdio>
#include <mutex>
#include <cstring>
#include <vector>
#include <thread>
namespace arm64emu {
// ── Clone flag constants ───────────────────────────────────────────────
// Per Linux kernel include/uapi/linux/sched.h. Named constants replace
// the raw hex values (0x100, 0x80000, etc.) that were sprinkled across
// spawn_thread / fork_guest / the clone syscall handler. This makes the
// code self-documenting and prevents transcription errors.
namespace clone_flags {
    constexpr uint64_t VM                = 0x00000100;  // share memory
    constexpr uint64_t FS                = 0x00000200;  // share cwd, umask, root
    constexpr uint64_t FILES             = 0x00000400;  // share file descriptors
    constexpr uint64_t SIGHAND           = 0x00000800;  // share signal handlers
    constexpr uint64_t PIDFD             = 0x00001000;  // return pidfd to parent
    constexpr uint64_t PTRACE            = 0x00002000;
    constexpr uint64_t VFORK             = 0x00004000;
    constexpr uint64_t PARENT            = 0x00008000;  // same parent as caller
    constexpr uint64_t THREAD            = 0x00010000;  // same thread group
    constexpr uint64_t NEWNS             = 0x00020000;  // new mount namespace
    constexpr uint64_t SYSVSEM           = 0x00040000;
    constexpr uint64_t SETTLS            = 0x00080000;
    constexpr uint64_t PARENT_SETTID     = 0x00100000;
    constexpr uint64_t CHILD_CLEARTID    = 0x00200000;
    constexpr uint64_t DETACHED          = 0x00400000;
    constexpr uint64_t UNTRACED          = 0x00800000;
    constexpr uint64_t CHILD_SETTID      = 0x01000000;
    constexpr uint64_t NEWCGROUP         = 0x02000000;
    constexpr uint64_t NEWUTS            = 0x04000000;
    constexpr uint64_t NEWIPC            = 0x08000000;
    constexpr uint64_t NEWUSER           = 0x10000000;
    constexpr uint64_t NEWPID            = 0x20000000;
    constexpr uint64_t NEWNET            = 0x40000000;
    constexpr uint64_t IO                = 0x80000000;
}  // namespace clone_flags
// Namespace/isolation flags we cannot honor in user-mode emulation.
// Accepting them silently would give the guest NO isolation while it
// believes it has some (e.g. container runtimes, sandboxing libs).
// Returns true when flags must be rejected.
inline bool clone_ns_rejected(uint64_t flags) {
    constexpr uint64_t kNamespaces =
        clone_flags::NEWNS | clone_flags::NEWCGROUP | clone_flags::NEWUTS |
        clone_flags::NEWIPC | clone_flags::NEWUSER | clone_flags::NEWPID |
        clone_flags::NEWNET;
    return (flags & kNamespaces) != 0;
}
// vfork, as glibc's vfork() and both libcs' posix_spawn() (and so system() and popen()) make it:
// CLONE_VM|CLONE_VFORK without CLONE_THREAD, often on a stack of the caller's choosing. It runs as a
// copy-on-write fork. The child cannot corrupt the parent, which a second CPU on the shared stack
// would, and its exit_group does not kill the parent. The differences from a real vfork: the parent
// is not suspended until the child execs or exits, and the child's writes are not seen by the parent
// (glibc's posix_spawn reports an exec failure through such a write; the failure still shows up as
// the child's exit status 127; musl reports it over a pipe and is unaffected).
inline bool clone_is_vfork(uint64_t flags) {
    return (flags & clone_flags::VFORK) && !(flags & clone_flags::THREAD);
}
// Any other process sharing an address space (CLONE_VM without CLONE_VFORK or CLONE_THREAD) would need
// real shared memory between host processes: report it as unsupported.
inline bool clone_shared_process_unsupported(uint64_t flags) {
    return (flags & clone_flags::VM) && !(flags & clone_flags::THREAD) && !(flags & clone_flags::VFORK);
}
// Resolve a guest address to "name+0x..." using the dynamic linker's loaded
// objects and their .dynsym. Used by the BIFROST_FUTEX_BT backtrace dump.
static std::string bt_sym(Emulator& emu, uint64_t addr) {
    char buf[160];
    const DynamicLinker* dl = emu.dyn_linker();
    if (!dl) {
        snprintf(buf, sizeof buf, "%#llx", (unsigned long long)addr);
        return std::string(buf);
    }
    const LoadedObject* obj = dl->find_object_by_addr(addr);
    if (!obj) {
        snprintf(buf, sizeof buf, "%#llx", (unsigned long long)addr);
        return std::string(buf);
    }
    std::string name;
    uint64_t best = 0;  // best absolute symbol start address <= addr
    if (obj->symtab_addr && obj->symtab_count && obj->strtab_addr) {
        for (uint64_t i = 0; i < obj->symtab_count; i++) {
            uint64_t s = obj->symtab_addr + i * 24;  // Elf64_Sym
            uint32_t st_name = 0; uint64_t st_value = 0;
            try {
                st_name = emu.mem().load<uint32_t>(s);
                st_value = emu.mem().load<uint64_t>(s + 8);
            } catch (...) { break; }
            if (st_value == 0) continue;
            uint64_t abs = obj->base_addr + st_value;
            if (abs <= addr && abs >= best) {
                best = abs;
                std::string nm;
                try {
                    for (uint64_t k = 0; k < 256; k++) {
                        char c = (char)emu.mem().load<uint8_t>(obj->strtab_addr + st_name + k);
                        if (c == 0) break;
                        nm += c;
                    }
                } catch (...) {}
                if (!nm.empty()) name = nm;
            }
        }
    }
    if (!name.empty()) {
        snprintf(buf, sizeof buf, "%s+0x%llx", name.c_str(),
                 (unsigned long long)(addr - best));
        return std::string(buf);
    }
    snprintf(buf, sizeof buf, "%s+0x%llx", obj->name.c_str(),
             (unsigned long long)(addr - obj->base_addr));
    return std::string(buf);
}
// Helper: walk a thread's robust futex list and mark each held futex as
// FUTEX_OWNER_DIED, then wake waiters. Called on thread exit. Mirrors
// the kernel's exit_robust_list() (kernel/futex.c). Best-effort: if a
// pointer read fails (unmapped), we stop walking.
//
// NOTE: This logic is inlined in thread_entry() (Source/System/Core/Threads.cpp)
// to avoid cross-TU coupling. The set_robust_list/get_robust_list syscalls
// below just store/retrieve the head pointer; the actual list walk happens
// at thread exit.
int64_t syscall_threads(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    uint64_t a3 = cpu.regs[3], a4 = cpu.regs[4], a5 = cpu.regs[5];
    (void)a4; (void)a5;
    auto& mem_ = emu.mem_;
    auto& signals_ = emu.signals_;
    // Lambda wrappers for Emulator member access (spawn_thread, get_futex).
    // (find_cpu_by_tid / decrement_alive_threads are available via emu.*
    // directly at call sites if needed; the lambda wrappers here are
    // only for the members used by every case.)
    auto spawn_thread = [&](CPU& parent_cpu, uint64_t flags, uint64_t stack_top,
                            uint64_t entry_pc, uint64_t arg, uint64_t tls, uint64_t ptid) {
        return emu.spawn_thread(parent_cpu, flags, stack_top, entry_pc, arg, tls, ptid);
    };
    // A futex word in a shared file mapping is a host futex (see Memory::shared_futex_word).
    auto shared_futex_word = [&](uint64_t addr) -> volatile uint32_t* {
        return sys_dbg().no_shared_futex ? nullptr : mem_.shared_futex_word(addr);
    };
    auto get_futex = [&](uint64_t addr) -> Emulator::FutexSlot* {
        return emu.get_futex(addr);
    };
    // A lone thread's timed wait parks on the host futex (see FUTEX_WAIT). Only a host thread running guest
    // code, such as an audio callback, can wake it, and must do so there. Call with a slot mutex held: taking
    // it orders this load after the guest's store to the word.
    auto wake_private_host_waiters = [&](uint64_t addr, int host_op, int count, uint32_t bitset) -> long {
        if (!emu.private_host_waiters_.load()) return 0;
        uint8_t* word = mem_.guest_to_host_ptr(addr, Memory::GUEST_PROT_READ, sizeof(uint32_t));
        if (!word) return 0;
        const long r = ::syscall(SYS_futex, word, host_op, count, nullptr, nullptr, bitset);
        return r > 0 ? r : 0;
    };
    switch (num) {
        case 220: { // clone(flags, stack, ptid, tls, ctid)
            // AArch64 clone() syscall signature (matches glibc/musl):
            //   x0 = flags        (CLONE_*)
            //   x1 = stack        (top of child stack)
            //   x2 = parent_tidptr
            //   x3 = tls          (new TPIDR_EL0, if CLONE_SETTLS)
            //   x4 = child_tidptr (CLONE_CHILD_SETTID writes TID here)
            //
            // On success: parent gets child TID, child gets 0.
            // The new thread starts at the same PC as the syscall return
            // address (SVC+4), with x0=0.
            //
            // We support two paths:
            //   1. CLONE_VM | CLONE_THREAD: spawn a vCPU on a host thread.
            //   2. No CLONE_VM (fork): host fork() with CoW memory.
            //
            // The argument order is the kernel's SYSCALL_DEFINE5(clone, flags, newsp, parent_tidptr, tls, child_tidptr) in
            // arch/arm64/kernel/process.c: x3 is tls and x4 is ctid, the OPPOSITE of x86_64's clone ABI. Swapping them would set
            // TPIDR_EL0 to the ctid address and break pthread_join, which computes the pthread struct base as TPIDR_EL0 - 0xc8.
            uint64_t flags = a0;
            uint64_t stack = a1;
            uint64_t ptid_ptr = a2;
            uint64_t tls = a3;       // AArch64: x3 = tls
            uint64_t ctid_ptr = a4;  // AArch64: x4 = ctid
            if (clone_ns_rejected(flags)) { ret_err(EINVAL); return 0; }
            if (clone_shared_process_unsupported(flags)) {
                if (sys_dbg().process_trace || dbg().fault_trace)
                    fprintf(stderr, "[clone] tid=%d flags=0x%llx unsupported shared-VM process: ENOSYS\n",
                            cpu.tid, (unsigned long long)flags);
                ret_err(ENOSYS);
                return 0;
            }
            if (!(flags & clone_flags::VM) || clone_is_vfork(flags)) {
                // ── Fork path (no CLONE_VM, or a vfork run as a fork) ──
                // Use host fork() for copy-on-write memory. The child
                // process inherits the entire emulator state and runs
                // independently. The parent's wait4() forwards to host
                // wait4().
                int child_pid = emu.fork_guest(cpu, stack, flags,
                                               ptid_ptr, ctid_ptr, tls);
                if (child_pid < 0) {
                    ret_err(ENOMEM);
                } else {
                    ret_host(static_cast<uint64_t>(child_pid));
                }
                return 0;
            }
            // ── Thread path (CLONE_VM) ──
            // The new thread's entry point is the instruction AFTER the
            // SVC (same as the parent). Both parent and child return from
            // the clone() syscall to the same PC — the child gets x0=0,
            // the parent gets x0=child_tid. The child then checks x0 and
            // branches to the thread function.
            //
            // The child must start at SVC+4 (not at LR, the return address of __clone's caller) so it falls through to the
            // "cbnz x0, parent_return" / "ldr fn/arg / blr fn" sequence in musl's __clone wrapper.
            //
            // NOTE: The interpreter's SVC_IMM handler advances cpu.pc to
            // SVC+4 BEFORE calling syscall(), so cpu.pc is already the
            // correct entry point (the instruction after SVC). We use
            // cpu.pc directly, NOT cpu.pc + 4.
            uint64_t entry_pc = cpu.pc;  // already SVC+4 (set by SVC_IMM handler)
            uint64_t arg = 0;  // x0 will be set to 0 for child
            int child_tid = spawn_thread(cpu, flags, stack, entry_pc, arg, tls, ptid_ptr);
            if (child_tid < 0) {
                ret_err(ENOMEM);
                return 0;
            }
            ret_host(child_tid);
            return 0;
        }
        case 435: { // clone3(clone_args, size) — AArch64 syscall 435
            // clone3 is the modern (Linux 5.3+) replacement for clone().
            // It takes a struct clone_args and a size. We translate the
            // relevant fields to the legacy clone() logic. Unsupported
            // fields (set_tid, set_tid_size, cgroup) are ignored.
            //
            // struct clone_args (64 bytes, AArch64 layout):
            //   +0:  __u64 flags
            //   +8:  __u64 pidfd
            //   +16: __u64 child_tid
            //   +24: __u64 parent_tid
            //   +32: __u64 exit_signal
            //   +40: __u64 stack
            //   +48: __u64 stack_size
            //   +56: __u64 tls
            //   +64: __u64 set_tid        (ignored — requires kernel support)
            //   +72: __u64 set_tid_size   (ignored)
            //   +80: __u64 cgroup         (ignored)
            uint64_t args_ptr = a0;
            uint64_t args_size = a1;
            if (args_ptr == 0) { ret_err(EINVAL); return 0; }
            if (args_size < 64) { ret_err(EINVAL); return 0; }
            uint64_t flags, pidfd, child_tid, parent_tid, exit_signal,
                     stack, stack_size, tls;
            try {
                flags       = mem_.load<uint64_t>(args_ptr + 0);
                pidfd       = mem_.load<uint64_t>(args_ptr + 8);
                child_tid   = mem_.load<uint64_t>(args_ptr + 16);
                parent_tid  = mem_.load<uint64_t>(args_ptr + 24);
                exit_signal = mem_.load<uint64_t>(args_ptr + 32);
                stack       = mem_.load<uint64_t>(args_ptr + 40);
                stack_size  = mem_.load<uint64_t>(args_ptr + 48);
                tls         = mem_.load<uint64_t>(args_ptr + 56);
            } catch (...) {
                ret_err(EFAULT);
                return 0;
            }
            (void)pidfd;       // CLONE_PIDFD — not yet supported
            (void)exit_signal; // we always deliver SIGCHLD to parent
            if (clone_ns_rejected(flags)) { ret_err(EINVAL); return 0; }
            if (clone_shared_process_unsupported(flags)) {
                if (sys_dbg().process_trace || dbg().fault_trace)
                    fprintf(stderr, "[clone] tid=%d flags=0x%llx unsupported shared-VM process: ENOSYS\n",
                            cpu.tid, (unsigned long long)flags);
                ret_err(ENOSYS);
                return 0;
            }
            // The child stack top is stack + stack_size (clone3 specifies
            // the stack base and size separately, unlike clone which takes
            // the stack top directly).
            uint64_t stack_top = stack + stack_size;
            if (stack_size == 0) stack_top = stack;  // fork() idiom
            if (!(flags & clone_flags::VM) || clone_is_vfork(flags)) {
                // Fork path (a vfork runs as a fork, see clone_is_vfork).
                int child_pid = emu.fork_guest(cpu, stack_top, flags,
                                               parent_tid, child_tid, tls);
                if (child_pid < 0) ret_err(ENOMEM);
                else                ret_host(static_cast<uint64_t>(child_pid));
                return 0;
            }
            // Thread path. Entry point = instruction after SVC (same as
            // clone case 220 above). The interpreter's SVC_IMM handler
            // advances cpu.pc to SVC+4 before calling syscall(), so
            // cpu.pc is already the correct entry point.
            //
            // from parent_cpu.regs[4] (x4) — correct for legacy clone()
            // (where x4=ctid on AArch64) but WRONG for clone3, where
            // ctid is in the clone_args struct at offset +16, not in a
            // register. Without this, CLONE_CHILD_SETTID writes the new
            // tid to a garbage address, and CLONE_CHILD_CLEARTID records
            // a garbage clear_child_tid. The latter is fatal: when the
            // child thread exits, thread_entry() clears *clear_child_tid
            // (wrong address) and futex-wakes it — so the REAL ctid
            // (&pd->tid, passed by glibc's allocate_stack) is never
            // zeroed and never woken. pthread_join's lll_wait_tid loop
            // then spins forever on &pd->tid (val stays == child tid).
            //
            // Fix: stage the clone3 child_tid (read from the struct
            // above) into x4 so spawn_thread's regs[4] read sees the
            // correct ctid. x4 is caller-saved across syscalls (only x0
            // is preserved on return), so clobbering it here is safe.
            cpu.regs[4] = child_tid;
            uint64_t entry_pc = cpu.pc;  // already SVC+4
            int tid = spawn_thread(cpu, flags, stack_top, entry_pc, 0, tls, parent_tid);
            if (tid < 0) { ret_err(ENOMEM); return 0; }
            ret_host(static_cast<uint64_t>(tid));
            return 0;
        }
        case 221:  // execve — Exec.cpp
            return syscall_execve(emu, cpu);
        case 98: { // futex(uaddr, op, val, timeout, uaddr2, val3)
            // Real futex implementation: WAIT blocks the calling thread
            // until woken or timeout; WAKE wakes blocked threads. Uses
            // per-address (mutex, condvar) pairs stored in the futex table.
            //
            // Supported ops:
            //   FUTEX_WAIT (0):           block if *uaddr == val
            //   FUTEX_WAKE (1):           wake up to val waiters
            //   FUTEX_WAIT_BITSET (9):    like WAIT but with bitset
            //   FUTEX_WAKE_BITSET (10):   like WAKE but with bitset
            //   FUTEX_REQUEUE (3):        requeue waiters from uaddr to uaddr2
            //   FUTEX_CMP_REQUEUE (4):    requeue with comparison
            //   FUTEX_LOCK_PI / UNLOCK_PI / etc.: not supported (return -ENOSYS)
            uint64_t uaddr = a0;
            uint32_t op = static_cast<uint32_t>(a1);
            uint32_t val = static_cast<uint32_t>(a2);
            uint64_t timeout_ptr = a3;
            uint64_t uaddr2 = a4;
            uint32_t val3 = static_cast<uint32_t>(a5);
            // Mask out private flag — we treat all futexes as private.
            // Also mask out FUTEX_CLOCK_REALTIME (0x100) which selects
            // CLOCK_REALTIME for FUTEX_WAIT_BITSET. Without masking it,
            // FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME (= 0x109) falls
            // through to the default case and returns -ENOSYS, breaking
            // pthread condvars that use absolute CLOCK_REALTIME timeouts.
            op &= ~0x80;  // FUTEX_PRIVATE_FLAG
            op &= ~0x100; // FUTEX_CLOCK_REALTIME
            bool clock_realtime = (static_cast<uint32_t>(a1) & 0x100) != 0;
            switch (op) {
                case 0:  // FUTEX_WAIT
                case 9:  // FUTEX_WAIT_BITSET
                {
                    // FUTEX_WAIT_BITSET (op 9) treats the timeout as an
                    // ABSOLUTE time on CLOCK_MONOTONIC (or CLOCK_REALTIME
                    // if FUTEX_CLOCK_REALTIME was set). FUTEX_WAIT (op 0)
                    // treats the timeout as RELATIVE.
                    bool absolute = (op == 9);
                    // Always check *uaddr == val BEFORE any fast-path
                    // return. The kernel returns -EAGAIN if *uaddr != val,
                    // regardless of whether other threads are alive. Returning 0
                    // without checking would break try-lock patterns (where the
                    // guest expects -EAGAIN when the lock is held by the
                    // current thread).
                    uint32_t cur = mem_.load<uint32_t>(uaddr);
                    if (sys_dbg().futex_trace) {
                        fprintf(stderr, "[FUTX t%d] WAIT op=%u addr=%#llx val=%u cur=%u to=%llx pc=0x%llx lr=0x%llx\n",
                                cpu.tid, (unsigned)op, (unsigned long long)uaddr,
                                val, cur, (unsigned long long)timeout_ptr,
                                (unsigned long long)cpu.pc, (unsigned long long)cpu.regs[30]);
                    }
                    if (cur != val) {
                        ret_err(EAGAIN);
                        return 0;
                    }
                    // A word in a MAP_SHARED file mapping (a memfd or ashmem region:
                    // AudioTrack's control block, for one) is keyed by the host
                    // kernel by its shared page. Another mapping of the page, here
                    // or in another process, wakes it; the in-process table below
                    // keys by guest address and could not. KICK_SIGNAL (no
                    // SA_RESTART) interrupts the wait like any host syscall.
                    volatile uint32_t* host_word = shared_futex_word(uaddr);
                    // Linux restarts a wait without a timeout after a handler with SA_RESTART. One with a timeout returns EINTR.
                    const auto interrupted_wait = [&] {
                        return timeout_ptr ? emu.handle_eintr(cpu) : emu.handle_restartable_eintr(cpu, a0);
                    };
                    int private_flag = 0;
                    // With no other guest thread alive, a timed wait on a private word is the host kernel's too:
                    // its clocks, its ETIMEDOUT, and EINTR for a forwarded host signal, which the in-process
                    // condition variable below would sleep through.
                    if (!host_word && timeout_ptr && emu.alive_threads_.load() == 0) {
                        host_word = reinterpret_cast<volatile uint32_t*>(
                            mem_.guest_to_host_ptr(uaddr, Memory::GUEST_PROT_READ, sizeof(uint32_t)));
                        private_flag = FUTEX_PRIVATE_FLAG;
                    }
                    if (host_word) {
                        struct timespec timeout_ts{};
                        const struct timespec* timeout_host = nullptr;
                        if (timeout_ptr) {
                            timeout_ts.tv_sec = static_cast<time_t>(mem_.load<uint64_t>(timeout_ptr));
                            timeout_ts.tv_nsec = static_cast<long>(mem_.load<uint64_t>(timeout_ptr + 8));
                            timeout_host = &timeout_ts;
                        }
                        const int host_op = private_flag | (absolute
                            ? (FUTEX_WAIT_BITSET | (clock_realtime ? FUTEX_CLOCK_REALTIME : 0))
                            : FUTEX_WAIT);
                        const auto start = std::chrono::steady_clock::now();
                        const struct timespec whole = timeout_ts;
                        int error;
                        for (;;) {
                            if (cpu.has_unblocked_pending_signals()) {
                                ret_err(EINTR);
                                if (interrupted_wait()) return 0;
                            }
                            if (private_flag) emu.private_host_waiters_.fetch_add(1);
                            const long r = blocking_syscall(SYS_futex, host_word, host_op, val, timeout_host,
                                                            nullptr, val3 ? val3 : ~0u);
                            error = r < 0 ? errno : 0;
                            if (private_flag) emu.private_host_waiters_.fetch_sub(1);
                            if (error != EINTR) break;
                            // A forwarded host signal is still in the host queue, a kicked one on this CPU.
                            ret_err(EINTR);
                            if (interrupted_wait()) return 0;
                            // Nothing for the guest: wait for the rest of the time. A 0 would tell it that it was woken.
                            if (timeout_host && !absolute) {
                                const auto left = std::chrono::seconds(whole.tv_sec) + std::chrono::nanoseconds(whole.tv_nsec) -
                                                  (std::chrono::steady_clock::now() - start);
                                const auto ns = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(left).count());
                                timeout_ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
                            }
                        }
                        if (error) ret_err(error); else ret_host(0);
                        return 0;
                    }
                    // An untimed wait with no other thread alive returns 0 as if woken
                    // instead of blocking: glibc's startup locks have hung here.
                    if (!timeout_ptr && emu.alive_threads_.load() == 0) {
                        ret_host(0);
                        return 0;
                    }
                    Emulator::FutexSlot* slot = get_futex(uaddr);
                    std::unique_lock<std::mutex> lk(slot->mu);
                    // Re-check *uaddr == val UNDER the slot lock so that
                    // a concurrent WAKE can't slip in between our initial
                    // check and our waiter increment. Without this, a
                    // waker could see waiters==0 and skip notify, leaving
                    // us sleeping forever.
                    cur = mem_.load<uint32_t>(uaddr);
                    if (cur != val) {
                        ret_err(EAGAIN);
                        return 0;
                    }
                    struct WaitAddress {
                        CPU& cpu;
                        WaitAddress(CPU& cpu, uint64_t address) : cpu(cpu) {
                            cpu.futex_wait_address.store(address);
                        }
                        ~WaitAddress() { cpu.futex_wait_address.store(UINT64_MAX); }
                    } wait_address(cpu, uaddr);
                    // Publishing under the slot lock closes the enqueue/wait
                    // race: kick_cpu_wait takes this lock before notifying.
                    auto interrupted = [&] {
                        return cpu.has_unblocked_pending_signals();
                    };
                    auto ret_wait = [&](int error) {
                        const bool pending = interrupted();
                        ret_err(pending ? EINTR : error);
                        if (pending) {
                            cpu.futex_wait_address.store(UINT64_MAX);
                            lk.unlock();
                            interrupted_wait();
                        }
                    };
                    if (interrupted()) { ret_wait(EINTR); return 0; }
                    // No signal can wake a condition variable. The kernel gives a signal for the process to its first thread
                    // if it can, so that one looks up now and then: main() in pthread_join must still end on SIGTERM.
                    // Returns 0 when woken, ETIMEDOUT, EAGAIN if the word changed meanwhile, or -1 with a handler set up.
                    // Only the slot's count says that a wake came: it can arrive just as a look or the deadline is due.
                    const bool first_thread = cpu.tid == emu.vfs().self_pid();
                    using Clock = std::chrono::steady_clock;
                    auto wait_until = [&](std::optional<Clock::time_point> deadline) {
                        const uint64_t wakes = slot->wakes;
                        for (;;) {
                            if (first_thread && signal_since_check()) {
                                lk.unlock();
                                ret_err(EINTR);
                                const bool delivered = interrupted_wait();
                                lk.lock();
                                if (delivered) return -1;
                                if (slot->wakes != wakes) return 0;
                                if (mem_.load<uint32_t>(uaddr) != val) return EAGAIN;
                                if (interrupted()) return 0;
                            }
                            auto until = deadline;
                            if (first_thread) {
                                const auto look = Clock::now() + std::chrono::milliseconds(100);
                                if (!until || look < *until) until = look;
                            }
                            if (until) slot->cv.wait_until(lk, *until);
                            else slot->cv.wait(lk);
                            if (slot->wakes != wakes) return 0;
                            if (deadline && Clock::now() >= *deadline) return ETIMEDOUT;
                        }
                    };
                    auto finish_wait = [&](int result) {
                        slot->waiters--;
                        if (result >= 0) ret_wait(result);
                        return 0;
                    };
                    slot->waiters++;
                    if (sys_dbg().futex_bt) {
                        fprintf(stderr, "[BT t%d] WAIT op=%u addr=%#llx val=%u cur=%u to=%#llx pc=%s lr=%s\n",
                                cpu.tid, (unsigned)op, (unsigned long long)uaddr, val, cur,
                                (unsigned long long)timeout_ptr, bt_sym(emu, cpu.pc).c_str(),
                                bt_sym(emu, cpu.regs[30]).c_str());
                        uint64_t fp = cpu.regs[29];
                        uint64_t orig_fp = fp;
                        for (int i = 0; i < 32 && fp && (fp & 1) == 0; i++) {
                            uint64_t ra = 0, pfp = 0;
                            try {
                                mem_.read(fp, &pfp, 8);
                                mem_.read(fp + 8, &ra, 8);
                            } catch (...) { break; }
                            fprintf(stderr, "  guest[%2d] fp=0x%llx ra=%s\n",
                                    i, (unsigned long long)fp, bt_sym(emu, ra).c_str());
                            if (pfp <= fp) break;
                            fp = pfp;
                        }
                        if (sys_dbg().btraw) {
                            for (int i = 0; i < 6; i++) {
                                uint64_t a = orig_fp + i * 8;
                                uint64_t w = 0;
                                try { w = mem_.load_64(a); } catch (...) { fprintf(stderr, "  [raw %d] read-fail at %#llx\n", i, (unsigned long long)a); break; }
                                fprintf(stderr, "  [raw %d] %#llx = %#llx\n", i, (unsigned long long)a, (unsigned long long)w);
                            }
                        }
                        uint64_t sp = cpu.regs[31];
                        int nsc = 0;
                        for (uint64_t a = sp & ~0x7ULL; a < sp + 8192 && nsc < 24; a += 8) {
                            uint64_t w = 0;
                            try { w = mem_.load_64(a); } catch (...) { break; }
                            if (w >= Memory::MMAP_BASE_MIN && w <= Memory::MMAP_BASE_MAX) {
                                fprintf(stderr, "  [%#llx] w=%#llx\n", (unsigned long long)a, (unsigned long long)w);
                                nsc++;
                            }
                        }
                        if (sys_dbg().allbt) {
                            std::lock_guard<std::mutex> tlk(emu.threads_mu_);
                            for (auto& gt : emu.threads_) {
                                if (!gt) continue;
                                const CPU& oc = gt->cpu;
                                fprintf(stderr, "  [THR t%d] state=%d pc=%s lr=%s x29=0x%llx sp=0x%llx tid=%d\n",
                                        oc.tid, (int)oc.running, bt_sym(emu, oc.pc).c_str(),
                                        bt_sym(emu, oc.regs[30]).c_str(),
                                        (unsigned long long)oc.regs[29],
                                        (unsigned long long)oc.sp, gt->tid);
                                if (sys_dbg().allbt2 && (oc.regs[29] & 1) == 0) {
                                    uint64_t fp = oc.regs[29];
                                    for (int i = 0; i < 24 && fp && (fp & 1) == 0; i++) {
                                        uint64_t ra = 0, pfp = 0;
                                        try {
                                            mem_.read(fp, &pfp, 8);
                                            mem_.read(fp + 8, &ra, 8);
                                        } catch (...) { break; }
                                        fprintf(stderr, "    t%d[%2d] fp=0x%llx ra=%s\n",
                                                oc.tid, i, (unsigned long long)fp, bt_sym(emu, ra).c_str());
                                        if (pfp <= fp) break;
                                        fp = pfp;
                                    }
                                }
                            }
                        }
                    }
                    // FUTEX_WAIT_BITSET with bitset=0 is invalid per the
                    // kernel, but we treat it as a normal WAIT for
                    // robustness (the guest shouldn't pass 0).
                    if (timeout_ptr == 0) {
                        return finish_wait(wait_until(std::nullopt));
                    } else {
                        // timeout is struct timespec { sec, nsec }
                        uint64_t sec  = mem_.load<uint64_t>(timeout_ptr);
                        uint64_t nsec = mem_.load<uint64_t>(timeout_ptr + 8);
                        if (absolute) {
                            // FUTEX_WAIT_BITSET: timeout is an ABSOLUTE deadline.
                            // (sec, nsec) is used as a steady_clock time_point directly. The guest's CLOCK_MONOTONIC and the host's
                            // steady_clock both count from boot, so their origins coincide closely enough for futex deadlines (a relative
                            // computation would wait the whole clock reading again and break pthread_cond_timedwait(CLOCK_MONOTONIC)).
                            // For CLOCK_REALTIME we use system_clock instead.
                            if (clock_realtime) {
                                // Build absolute system_clock time_point and
                                // convert to steady_clock-relative duration
                                // for the cv.wait_until call.
                                auto abs_sys = std::chrono::system_clock::from_time_t(sec)
                                             + std::chrono::nanoseconds(nsec);
                                auto now_sys = std::chrono::system_clock::now();
                                if (abs_sys <= now_sys) {
                                    slot->waiters--;
                                    ret_wait(ETIMEDOUT);
                                    return 0;
                                }
                                auto rel = std::chrono::duration_cast<
                                    std::chrono::nanoseconds>(abs_sys - now_sys);
                                return finish_wait(wait_until(Clock::now() + rel));
                            } else {
                                // CLOCK_MONOTONIC absolute deadline.
                                // Do NOT build a steady_clock time_point from
                                // (sec,nsec): steady_clock's epoch is arbitrary
                                // and unrelated to CLOCK_MONOTONIC (boot).
                                // Convert to a relative duration via the real
                                // monotonic clock, then wait_for.
                                struct timespec now_ts;
                                ::clock_gettime(CLOCK_MONOTONIC, &now_ts);
                                // tv_sec is signed: negative = past deadline.
                                // Cap huge sec before *1e9 (2^63/1e9).
                                int64_t s_sec = static_cast<int64_t>(sec);
                                if (s_sec < 0) {
                                    slot->waiters--;
                                    ret_wait(ETIMEDOUT);
                                    return 0;
                                }
                                if ((uint64_t)s_sec >= 9223372036ULL) {
                                    return finish_wait(wait_until(std::nullopt));
                                }
                                int64_t now_ns = (int64_t)now_ts.tv_sec * 1000000000LL + now_ts.tv_nsec;
                                int64_t end_ns = (int64_t)sec * 1000000000LL + (int64_t)nsec;
                                int64_t rel_ns = end_ns - now_ns;
                                if (rel_ns <= 0) {
                                    slot->waiters--;
                                    ret_wait(ETIMEDOUT);
                                    return 0;
                                }
                                return finish_wait(wait_until(Clock::now() + std::chrono::nanoseconds(rel_ns)));
                            }
                        } else {
                            // FUTEX_WAIT: timeout is relative.
                            if (sec >= 9223372036ULL / 2) return finish_wait(wait_until(std::nullopt));  // centuries: no overflow below
                            auto duration = std::chrono::seconds(sec) +
                                            std::chrono::nanoseconds(nsec);
                            return finish_wait(wait_until(Clock::now() + std::chrono::duration_cast<Clock::duration>(duration)));
                        }
                    }
                    // NOTE: we do NOT reclaim the FutexSlot here even if
                    // waiters==0. The slot is owned by the shard's
                    // unordered_map, and erasing it while another thread
                    // holds a FutexSlot* from get_futex() would be a
                    // use-after-free. The sharded design (64 shards)
                    // already eliminates the contention problem; slot
                    // reclamation needs epoch-based reclamation or a
                    // free-list and is deferred. The memory cost is
                    // ~88 bytes per distinct futex word ever waited on —
                    // acceptable for typical game workloads.
                }
                case 1:  // FUTEX_WAKE
                case 10: // FUTEX_WAKE_BITSET
                {
                    // WAKE must hold the slot mutex while reading
                    // waiters: a waiter increments it under the same
                    // mutex after re-checking the futex word. A
                    // lock-free read can see 0 just before the
                    // increment lands, skip the notify, and leave the
                    // waiter sleeping forever. Correctness over ~50ns.
                    if (volatile uint32_t* shared = shared_futex_word(uaddr)) {
                        const int count = static_cast<int>(val);
                        if (count <= 0) { ret_host(0); return 0; }
                        const long r = ::syscall(SYS_futex, shared,
                                                 op == 10 ? FUTEX_WAKE_BITSET : FUTEX_WAKE, count,
                                                 nullptr, nullptr, val3 ? val3 : ~0u);
                        if (r < 0) ret_err(errno); else ret_host(static_cast<uint64_t>(r));
                        return 0;
                    }
                    int to_wake = static_cast<int>(val);
                    if (to_wake <= 0) { ret_host(0); return 0; }
                    Emulator::FutexSlot* slot = emu.lookup_futex(uaddr, /*wake_only=*/!sys_dbg().futex_trace);
                    if (!slot) { ret_host(0); return 0; }
                    // Take the slot mutex before reading waiters (trace
                    // included): all waiters mutations happen under it.
                    std::unique_lock<std::mutex> lk(slot->mu);
                    if (sys_dbg().futex_trace) {
                        fprintf(stderr, "[FUTX t%d] WAKE op=%u addr=%#llx want=%d waiters=%d pc=0x%llx lr=0x%llx\n",
                                cpu.tid, (unsigned)op, (unsigned long long)uaddr,
                                to_wake, slot->waiters, (unsigned long long)cpu.pc,
                                (unsigned long long)cpu.regs[30]);
                    }
                    const long host_woken = wake_private_host_waiters(
                        uaddr, op == 10 ? FUTEX_WAKE_BITSET_PRIVATE : FUTEX_WAKE_PRIVATE, to_wake, val3 ? val3 : ~0u);
                    // There are waiters — notify (lock already held).
                    if (slot->waiters == 0) {
                        ret_host(host_woken);
                        return 0;
                    }
                    int woken = std::min(to_wake - static_cast<int>(host_woken), slot->waiters);
                    slot->wake(woken);
                    ret_host(woken + host_woken);
                    return 0;
                }
                case 3:   // FUTEX_REQUEUE
                case 4: { // FUTEX_CMP_REQUEUE
                    // FUTEX_REQUEUE(uaddr, FUTEX_REQUEUE, nr_wake, nr_requeue,
                    //               uaddr2, val3):
                    //   Wake up to `val` (=nr_wake) waiters on uaddr, then
                    //   move up to `val3` (=nr_requeue) remaining waiters
                    //   from uaddr to uaddr2 WITHOUT waking them. They'll
                    //   be woken by a future FUTEX_WAKE on uaddr2.
                    //
                    // FUTEX_CMP_REQUEUE adds a val3 comparison: only
                    // proceed if *uaddr == val3 (the "cmp" is on uaddr,
                    // not uaddr2).
                    //
                    // `val` waiters and ignoring uaddr2), which caused
                    // spurious wakeups in condvar implementations that
                    // rely on requeue to avoid thundering herds. Now we
                    // do a proper requeue: wake `val` waiters, then move
                    // up to `val3` waiters from uaddr's slot to uaddr2's
                    // slot.
                    //
                    // For CMP_REQUEUE, check *uaddr == val3 first.
                    if (op == 4) {
                        uint32_t cur;
                        try {
                            cur = mem_.load<uint32_t>(uaddr);
                        } catch (...) {
                            ret_err(EFAULT);
                            return 0;
                        }
                        if (cur != val3) {
                            ret_err(EAGAIN);
                            return 0;
                        }
                    }
                    // The requeue count travels in the timeout slot as an
                    // integer (Linux: val2 = (u32)(unsigned long)utime);
                    // val3 is only the CMP_REQUEUE comparison value. Using
                    // val3 as the count requeued 0 waiters whenever the
                    // compared sequence was 0, so ART's condition-variable
                    // broadcast (nr_wake 0, nr_requeue INT32_MAX) never
                    // woke its waiter and VM startup hung.
                    int nr_wake = static_cast<int>(val);
                    int nr_requeue = static_cast<int>(static_cast<uint32_t>(timeout_ptr));
                    if (sys_dbg().futex_trace) {
                        fprintf(stderr, "[FUTX t%d] REQUEUE op=%u addr=%#llx addr2=%#llx "
                                "wake=%d requeue=%d val3=%u pc=0x%llx\n",
                                cpu.tid, (unsigned)op, (unsigned long long)uaddr,
                                (unsigned long long)uaddr2, nr_wake, nr_requeue,
                                val3, (unsigned long long)cpu.pc);
                    }
                    if (nr_wake < 0 || nr_requeue < 0) {
                        ret_err(EINVAL);
                        return 0;
                    }
                    if (uaddr2 == 0 && nr_requeue > 0) {
                        ret_err(EINVAL);
                        return 0;
                    }
                    if (uaddr2) {
                        volatile uint32_t* shared1 = shared_futex_word(uaddr);
                        volatile uint32_t* shared2 = shared_futex_word(uaddr2);
                        if (shared1 && shared2) {
                            const long r = ::syscall(SYS_futex, shared1, op == 4 ? FUTEX_CMP_REQUEUE : FUTEX_REQUEUE,
                                                     nr_wake, static_cast<unsigned long>(nr_requeue),
                                                     shared2, val3);
                            if (r < 0) ret_err(errno); else ret_host(static_cast<uint64_t>(r));
                            return 0;
                        }
                    }
                    Emulator::FutexSlot* slot1 = get_futex(uaddr);
                    Emulator::FutexSlot* slot2 = (uaddr2 != 0) ? get_futex(uaddr2) : nullptr;
                    // Lock both slots in address order to avoid deadlock with
                    // a concurrent REQUEUE in the opposite direction. Use
                    // defer_lock so we can acquire in the right order.
                    // Special case: if uaddr2 == uaddr, slot2 == slot1 — lock
                    // only once (Linux returns EINVAL for this, but some guests
                    // pass it; locking the same mutex twice would deadlock).
                    std::unique_lock<std::mutex> lk1(slot1->mu, std::defer_lock);
                    std::unique_lock<std::mutex> lk2;
                    if (slot2 && slot2 != slot1) {
                        lk2 = std::unique_lock<std::mutex>(slot2->mu, std::defer_lock);
                        if (uaddr2 > uaddr) {
                            lk1.lock();
                            lk2.lock();
                        } else {
                            lk2.lock();
                            lk1.lock();
                        }
                    } else {
                        lk1.lock();  // slot2 is null or same as slot1
                    }
                    // Wake up to nr_wake waiters on uaddr.
                    int woken = std::min(nr_wake, slot1->waiters);
                    if (woken > 0) {
                        slot1->wake(woken);
                        // NOTE: do NOT decrement slot1->waiters here — the
                        // woken threads each decrement it themselves when
                        // they return from cv.wait() (see the FUTEX_WAIT
                        // case). Manually subtracting `woken` double-decrements
                        // and undercounts waiters, which makes a later
                        // FUTEX_WAKE think there are no waiters and skip the
                        // notify → lost wakeup / deadlock.
                    }
                    // Move up to nr_requeue remaining waiters to uaddr2.
                    // We can't selectively move condvar waiters (C++ cv
                    // doesn't support "move N waiters to another cv"),
                    // so we wake the remaining waiters and immediately
                    // re-block them on slot2. This isn't a true requeue
                    // (it causes a spurious wakeup on the moved waiters),
                    // but it's the closest C++ primitives allow. The
                    // guest's futex loop (re-check *uaddr2) handles the
                    // spurious wakeup correctly.
                    int requeued = 0;
                    if (slot2 && nr_requeue > 0) {
                        int to_move = std::min(nr_requeue, slot1->waiters);
                        if (to_move > 0) {
                            // Wake the requeued waiters.
                            // They'll return from cv.wait() on slot1, do
                            // slot1->waiters--, then re-check *uaddr via
                            // the guest's futex loop and re-block on slot2
                            // (incrementing slot2->waiters themselves).
                            // We must NOT manually set slot1->waiters=0 or
                            // bump slot2->waiters here — the woken threads'
                            // own decrement/increment handles it. Setting
                            // slot1->waiters=0 would make their decrement
                            // go negative; bumping slot2 would double-count.
                            slot1->wake_all();
                            requeued = to_move;
                        }
                    }
                    // A host futex waiter cannot be moved: wake it, as the waiters above are.
                    const long host_woken = wake_private_host_waiters(uaddr, FUTEX_WAKE_PRIVATE, INT32_MAX, 0);
                    ret_host(static_cast<uint64_t>(woken + requeued + host_woken));
                    return 0;
                }
                default:
                    // PI futexes and others: not supported
                    ret_err(ENOSYS);
                    return 0;
            }
        }
        case 96: { // set_tid_address
            // Stores the tid_address pointer in the calling thread's
            // clear_child_tid field. On real Linux, set_tid_address(2)
            // and CLONE_CHILD_CLEARTID share the SAME task->clear_child_tid
            // field: whichever was set last wins. When the thread exits,
            // the kernel writes 0 to *clear_child_tid and performs a
            // FUTEX_WAKE on it — see exit_mm() in kernel/exit.c.
            //
            // musl relies on this: it calls set_tid_address(&__thread_list_lock)
            // at startup, then spawns threads via clone() with
            // CLONE_CHILD_CLEARTID | ctid=&__thread_list_lock. When the
            // child exits, the kernel clears the lock to 0 and wakes any
            // waiter of __tl_lock — which is how the orphaned lock is
            // released when a thread exits while holding __tl_lock
            // (musl's pthread_exit intentionally does NOT call
            // __tl_unlock before SYS_exit; see the comment in
            // pthread_create.c: "the lock is released, which only
            // happens after SYS_exit has been called, via the exit
            // futex address pointing at the lock").
            //
            // We track set_tid_address_ptr separately only so the
            // get_robust_list-style introspection can still report it;
            // the exit-time cleanup is handled by the clear_child_tid
            // path in thread_entry (which writes 0 + FUTEX_WAKE).
            cpu.set_tid_address_ptr = a0;
            cpu.clear_child_tid     = a0;
            ret_host(cpu.tid);
            return 0;
        }
        case 99: { // set_robust_list(head, len)
            // Record the head of this thread's robust futex list. On
            // thread exit, we walk the list and mark each held futex as
            // FUTEX_OWNER_DIED (see exit_robust_list above).
            cpu.robust_list_head = a0;
            cpu.robust_list_len  = a1;
            // Validate len — must be sizeof(struct robust_list_head) = 24.
            // Some kernels are stricter; we accept any value for forward
            // compat.
            ret_host(0);
            return 0;
        }
        case 100: { // get_robust_list(pid, head_ptr, len_ptr)
            // Return the robust list head for `pid` (0 = current thread).
            // We only support querying the current thread (pid 0 or the
            // caller's TID); other threads' lists are not exposed.
            int pid = static_cast<int>(a0);
            if (pid != 0 && pid != cpu.tid) {
                ret_err(EPERM);  // can't query other threads' robust lists
                return 0;
            }
            if (a1 != 0) {
                try { mem_.store<uint64_t>(a1, cpu.robust_list_head); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            if (a2 != 0) {
                try { mem_.store<uint64_t>(a2, cpu.robust_list_len); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0);
            return 0;
        }
        case 131: { // tgkill(tgid, tid, sig) — send signal to specific thread
            // Deliver the signal to the target thread. If the target is
            // the current thread, deliver directly. If it's another
            // thread, we queue the signal for delivery at the target's
            // next syscall boundary or signal-drain point.
            int tgid = static_cast<int>(a0);
            int tid  = static_cast<int>(a1);
            int sig  = static_cast<int>(a2);
            // Threads are found by tid alone: `tgid` is only checked for being one.
            if (tgid <= 0 || tid <= 0) { ret_err(EINVAL); return 0; }
            if (sig == 0) {
                // Signal 0 asks whether the thread is there.
                if (tid != cpu.tid && !emu.find_cpu_by_tid(tid) && ::kill(tid, 0) < 0 && errno == ESRCH) { ret_err(ESRCH); return 0; }
                ret_host(0);
                return 0;
            }
            if (sig < 1 || sig > MAX_SIGNAL) {
                ret_err(EINVAL);
                return 0;
            }
            if (tid == cpu.tid) {
                // Self-delivery. A handler frame is built on this CPU right away, saving x0 as
                // the syscall's return value and loading x0 = signo: write the return value
                // first and leave x0 alone afterwards (writing it after left x0 = 0 for the
                // handler and restored the first argument as the result).
                ret_host(0);
                const CPU::PendingSig pending{sig, SI_TKILL_EMU, 0,
                    emu.vfs().process_ids().pid, emu.vfs().process_uid()};
                if (SignalTable::is_blocked(cpu, sig)) {
                    if (!cpu.push_pending(pending, true)) cpu.sigpending.fetch_or(1ULL << (sig - 1));
                } else {
                    const CPU::PendingSig* previous = cpu.active_siginfo;
                    cpu.active_siginfo = &pending;
                    deliver_signal(emu, cpu, signals_, sig, SI_TKILL_EMU, 0);
                    cpu.active_siginfo = previous;
                }
                emu.refresh_signalfds();
                return 0;
            } else {
                // Cross-thread delivery: push onto the target CPU's
                // pending queue. The target's run loop drains it at the
                // next 4K-instruction boundary (drain_pending_signals).
                //
                // directly on the target CPU while the target's host
                // thread was concurrently executing on it — a textbook
                // data race (regs/pc/sp/sigmask/sigpending mutated under
                // the target's feet). Now we queue and let the target
                // drain itself, matching the kernel's per-task
                // task->pending queue semantics.
                auto target = emu.find_cpu_by_tid(tid);
                if (target && signal_kills_process(emu, *target, sig)) {
                    emu.signal_exit(cpu, sig);
                } else if (target) {
                    const CPU::PendingSig pending{sig, SI_TKILL_EMU, 0,
                        emu.vfs().process_ids().pid, emu.vfs().process_uid()};
                    if (!target->push_pending(pending, true)) {
                        // Queue full — fall back to setting the bit in
                        // sigpending so the signal isn't lost. The
                        // bit-based delivery path in deliver_pending_signals
                        // will pick it up. (This matches kernel behavior
                        // when task->pending is full — the signal is
                        // recorded in sigpending but loses siginfo.)
                        target->sigpending.fetch_or(1ULL << (sig - 1));
                    }
                    emu.refresh_signalfds();
                    if (!(target->sigmask.load() & (1ULL << (sig - 1))))
                        emu.kick_cpu_wait(*target);
                } else {
                    // Target thread doesn't exist — ESRCH.
                    ret_err(ESRCH);
                    return 0;
                }
            }
            ret_host(0);
            return 0;
        }
        case 130: { // tkill(tid, sig)
            int tid = static_cast<int>(a0);
            int sig = static_cast<int>(a1);
            if (sig == 0) { ret_host(0); return 0; }
            if (sig < 1 || sig > MAX_SIGNAL) { ret_err(EINVAL); return 0; }
            if (tid == cpu.tid || tid == 0) {
                ret_host(0);  // before delivery, as in tgkill: the handler frame saves x0
                const CPU::PendingSig pending{sig, SI_TKILL_EMU, 0,
                    emu.vfs().process_ids().pid, emu.vfs().process_uid()};
                if (SignalTable::is_blocked(cpu, sig)) {
                    if (!cpu.push_pending(pending, true)) cpu.sigpending.fetch_or(1ULL << (sig - 1));
                } else {
                    const CPU::PendingSig* previous = cpu.active_siginfo;
                    cpu.active_siginfo = &pending;
                    deliver_signal(emu, cpu, signals_, sig, SI_TKILL_EMU, 0);
                    cpu.active_siginfo = previous;
                }
                emu.refresh_signalfds();
                return 0;
            } else {
                // Cross-thread: queue on target (see tgkill above).
                auto target = emu.find_cpu_by_tid(tid);
                if (target && signal_kills_process(emu, *target, sig)) {
                    emu.signal_exit(cpu, sig);
                } else if (target) {
                    const CPU::PendingSig pending{sig, SI_TKILL_EMU, 0,
                        emu.vfs().process_ids().pid, emu.vfs().process_uid()};
                    if (!target->push_pending(pending, true)) {
                        target->sigpending.fetch_or(1ULL << (sig - 1));
                    }
                    emu.refresh_signalfds();
                    if (!(target->sigmask.load() & (1ULL << (sig - 1))))
                        emu.kick_cpu_wait(*target);
                } else {
                    ret_err(ESRCH);
                    return 0;
                }
            }
            ret_host(0);
            return 0;
        }
        case 129: { // kill(pid, sig)
            // pid > 0 is a process, 0 the caller's process group, -1 every other guest process and below that the group -pid.
            int pid = static_cast<int>(a0);
            int sig = static_cast<int>(a1);
            if (pid <= 0 && !emu.android_runtime() && emu.vfs().process_ids().pid != 1) {
                if (sig < 0 || sig > MAX_SIGNAL) { ret_err(EINVAL); return 0; }
                // The host's group can also hold the shell or script that started the emulator, so only guest processes are
                // signalled, one by one, and the caller last.
                const int me = emu.vfs().process_ids().pid;
                const auto members = emu.debugger().group_members(pid == 0 ? emu.vfs().process_ids().pgid : pid == -1 ? -1 : -pid);
                bool any = false, self_too = false;
                for (const int member : members) {
                    if (member == me) { self_too = pid != -1; continue; }
                    any |= ::kill(member, sig) == 0;
                }
                if (!any && !self_too) { ret_err(ESRCH); return 0; }
                ret_host(0);
                if (self_too && sig != 0) emu.send_process_signal(cpu, sig);  // leaves x0 to the handler frame, see tgkill
                return 0;
            }
            if (sig == 0) {
                // Signal 0 only asks whether `pid` can be signalled: ourselves always, anything else as
                // the host answers (ESRCH for a process that is gone, EPERM for one that is not ours).
                // Scripts poll `kill -0 $pid` to wait for a process to exit.
                const int me = emu.vfs().process_ids().pid;
                if (pid == me || pid == 0 || pid < 0 || pid == static_cast<int>(::getpid())) { ret_host(0); return 0; }
                if (::kill(pid, 0) < 0) { ret_errno(); return 0; }
                ret_host(0);
                return 0;
            }
            if (sig < 1 || sig > MAX_SIGNAL) { ret_err(EINVAL); return 0; }
            // Self: our PID (1 in the PID-1 model, else the host PID), and
            // pid <= 0 where groups are not modelled (Android apps, PID-1 model). PID 1
            // of a host-identity process is init: an unprivileged signal
            // to it is EPERM, and it must never reach the host's init.
            const int self = emu.vfs().process_ids().pid;
            if (pid == 1 && self != 1) { ret_err(EPERM); return 0; }
            if (pid == self || pid == 0 || pid < 0 ||
                pid == static_cast<int>(::getpid())) {
                // Self-process: process-directed, so the caller, another
                // thread not blocking it, or the process-wide pending set. When the caller
                // takes it, its handler frame is built now and saves x0 as the return value:
                // write 0 first and do not touch x0 afterwards (see tgkill).
                ret_host(0);
                emu.send_process_signal(cpu, sig);
                return 0;
            } else {
                // Other process — forward to host kill() so the target
                // (a forked child process) receives the signal via its
                // host signal handler. This makes kill(child_pid, sig)
                // work for inter-process signaling between forked
                // children.
                int r = ::kill(pid, sig);
                if (r < 0) {
                    ret_errno();  // ESRCH, or EPERM for a process that is not ours
                    return 0;
                }
            }
            ret_host(0);
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
    return 0;
}
} // namespace arm64emu
