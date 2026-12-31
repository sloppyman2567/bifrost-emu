// Signals.cpp — signal-related syscalls, dispatched from Syscalls.cpp.
// Handles: sigaltstack(132), rt_sigsuspend(133), rt_sigaction(134),
// rt_sigprocmask(135), rt_sigpending(136), rt_sigtimedwait(137),
// rt_sigqueueinfo(138), rt_sigreturn(139), rt_tgsigqueueinfo(240).
#include "System/Core/BlockingSyscall.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/Signals.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Core/DebugFlags.hpp"
#include <errno.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
namespace arm64emu {
namespace {
// The siginfo a rt_sigqueueinfo/rt_tgsigqueueinfo caller passes, with si_signo forced to `sig` (Linux
// __copy_siginfo_from_user, which copies sizeof(struct kernel_siginfo), 48 bytes). `raw` is the same
// siginfo for the host call when the target is another process; the generic layout matches x86-64.
bool read_caller_siginfo(Memory& mem, uint64_t addr, int sig, uint8_t (&raw)[128], CPU::PendingSig& out) {
    std::memset(raw, 0, sizeof(raw));
    try { mem.read(addr, raw, 48); } catch (...) { return false; }
    const int32_t signo = sig;
    std::memcpy(raw, &signo, 4);
    out = CPU::PendingSig{};
    out.signo = sig;
    std::memcpy(&out.child_status, raw + 4, 4);
    std::memcpy(&out.si_code, raw + 8, 4);
    std::memcpy(&out.fault_addr, raw + 16, 8);
    std::memcpy(&out.sender_pid, raw + 24, 4);
    std::memcpy(&out.sender_uid, raw + 28, 4);
    out.caller_siginfo = true;
    return true;
}
// Codes the kernel and kill/tgkill fill in: a caller may queue them only to its own thread (EPERM otherwise).
bool si_code_reserved_to_kernel(int code) { return code >= 0 || code == SI_TKILL_EMU; }
// A pending signal that may have just become deliverable (rt_sigreturn, rt_sigprocmask, rt_sigsuspend) is
// delivered now, as Linux does on the way back to user space: first this thread's queue, which keeps the
// siginfo of a rt_tgsigqueueinfo or a cross-thread tgkill, then its bitmask and the process-wide set.
bool deliver_unblocked_pending(Emulator& emu, CPU& cpu) {
    if (cpu.has_pending_signals() && emu.drain_pending_signals(cpu)) return true;
    return (cpu.sigpending.load() | emu.shared_sigpending()) != 0 &&
           deliver_pending_signals(emu, cpu, emu.signals()) > 0;
}
} // namespace
int64_t syscall_signals(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    uint64_t a3 = cpu.regs[3], a4 = cpu.regs[4], a5 = cpu.regs[5];
    (void)a4; (void)a5;
    auto& mem_ = emu.mem();
    auto& signals_ = emu.signals();
    switch (num) {
        case 132: { // sigaltstack(new, old) — AArch64 132
            int r = SignalTable::set_altstack(mem_, cpu, a0, a1);
            ret_host(static_cast<uint64_t>(static_cast<int64_t>(r)));
            return 0;
        }
        case 136: { // rt_sigpending(sigset, sigsetsize) — AArch64 136
            // Blocked signals pending for this thread or the process
            // (Linux do_sigpending).
            if (a1 > 8) { ret_err(EINVAL); return 0; }
            const uint64_t own = cpu.pending_signal_mask();
            const uint64_t pending = (own | emu.shared_sigpending()) & cpu.sigmask.load();
            if (a0 != 0) {
                try {
                    if (a1 == 4) {
                        mem_.store<uint32_t>(a0, static_cast<uint32_t>(pending));
                    } else {
                        mem_.store<uint64_t>(a0, pending);
                    }
                }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0);
            return 0;
        }
        case 138: { // rt_sigqueueinfo(pid, sig, siginfo) — AArch64 138
            // Process-directed, with the caller's siginfo (Linux do_rt_sigqueueinfo): sigqueue(3).
            const int pid = static_cast<int>(a0);
            const int sig = static_cast<int>(a1);
            uint8_t raw[128];
            CPU::PendingSig info;
            if (!read_caller_siginfo(mem_, a2, sig, raw, info)) { ret_err(EFAULT); return 0; }
            // The kernel compares the target with the caller's thread id, not its process id.
            if (si_code_reserved_to_kernel(info.si_code) && pid != cpu.tid) { ret_err(EPERM); return 0; }
            const int self = emu.vfs().process_ids().pid;
            const bool own = pid > 0 && (pid == self || pid == static_cast<int>(::getpid()) ||
                                         emu.find_cpu_by_tid(pid) != nullptr);
            if (!own) {
                if (pid <= 0) { ret_err(ESRCH); return 0; }
                if (pid == 1) { ret_err(EPERM); return 0; }  // the host's init, as kill()
                // Another (forked) process: the host kernel queues it there.
                if (::syscall(SYS_rt_sigqueueinfo, pid, sig, raw) < 0) { ret_errno(); return 0; }
                ret_host(0);
                return 0;
            }
            if (sig < 0 || sig > MAX_SIGNAL) { ret_err(EINVAL); return 0; }
            // Result first: a handler frame built on this thread saves x0 (see tgkill).
            ret_host(0);
            if (sig != 0) emu.send_process_signal(cpu, sig, &info);
            return 0;
        }
        case 240: { // rt_tgsigqueueinfo(tgid, tid, sig, siginfo) — AArch64 240
            // Thread-directed, with the caller's siginfo (Linux do_rt_tgsigqueueinfo): pthread_sigqueue(3),
            // and Crashpad and debuggerd re-raising a crash signal to the thread that took it.
            const int tgid = static_cast<int>(a0);
            const int tid = static_cast<int>(a1);
            const int sig = static_cast<int>(a2);
            uint8_t raw[128];
            CPU::PendingSig info;
            if (!read_caller_siginfo(mem_, a3, sig, raw, info)) { ret_err(EFAULT); return 0; }
            if (tgid <= 0 || tid <= 0) { ret_err(EINVAL); return 0; }
            if (si_code_reserved_to_kernel(info.si_code) && tid != cpu.tid) { ret_err(EPERM); return 0; }
            const int self = emu.vfs().process_ids().pid;
            if (tgid != self && tgid != static_cast<int>(::getpid())) {
                if (tgid == 1) { ret_err(EPERM); return 0; }
                if (::syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, raw) < 0) { ret_errno(); return 0; }
                ret_host(0);
                return 0;
            }
            std::shared_ptr<CPU> target;
            if (tid != cpu.tid) {
                target = emu.find_cpu_by_tid(tid);
                if (!target) { ret_err(ESRCH); return 0; }
            }
            if (sig < 0 || sig > MAX_SIGNAL) { ret_err(EINVAL); return 0; }
            if (sig == 0) { ret_host(0); return 0; }
            const uint64_t bit = 1ULL << (sig - 1);
            if (!target) {
                // The caller: queued with its siginfo and delivered now unless blocked. A crash handler
                // re-raising from inside its handler gets it at rt_sigreturn, before the faulting
                // instruction runs again. Result first: the frame saves x0 (see tgkill).
                ret_host(0);
                if (!cpu.push_pending(info, true)) cpu.sigpending.fetch_or(bit);
                emu.refresh_signalfds();
                deliver_unblocked_pending(emu, cpu);
                return 0;
            }
            // Another thread drains its own queue (see tgkill).
            if (signal_kills_process(emu, *target, sig)) {
                emu.signal_exit(cpu, sig);
            } else {
                if (!target->push_pending(info, true)) target->sigpending.fetch_or(bit);
                emu.refresh_signalfds();
                if (!(target->sigmask.load() & bit)) emu.kick_cpu_wait(*target);
            }
            ret_host(0);
            return 0;
        }
        case 137: { // rt_sigtimedwait(set, info, timeout, sigsetsize)
            // A pending signal from `set` is dequeued and returned without
            // running its handler; otherwise wait for one until `timeout`
            // (NULL = forever). Bionic's sigwait() and ART's signal catcher
            // depend on this blocking: the old EAGAIN stub made them spin
            // forever at ~1M calls/s. Signals outside `set` that are not
            // blocked still run their handlers and end the wait with EINTR.
            if (a3 != 8) { ret_err(EINVAL); return 0; }
            uint64_t wait_set = 0;
            try { wait_set = mem_.load<uint64_t>(a0); }
            catch (...) { ret_err(EFAULT); return 0; }
            wait_set &= ~((1ULL << (BIFROST_SIGKILL - 1)) |
                          (1ULL << (BIFROST_SIGSTOP - 1)));
            bool has_deadline = false;
            struct timespec deadline = {};
            if (a2 != 0) {
                int64_t sec = 0, nsec = 0;
                try {
                    sec = mem_.load<int64_t>(a2);
                    nsec = mem_.load<int64_t>(a2 + 8);
                } catch (...) { ret_err(EFAULT); return 0; }
                if (sec < 0 || nsec < 0 || nsec >= 1000000000) {
                    ret_err(EINVAL);
                    return 0;
                }
                clock_gettime(CLOCK_MONOTONIC, &deadline);
                deadline.tv_sec += sec;
                deadline.tv_nsec += nsec;
                if (deadline.tv_nsec >= 1000000000) {
                    deadline.tv_sec++;
                    deadline.tv_nsec -= 1000000000;
                }
                has_deadline = true;
            }
            // While waiting, `set` counts as blocked, so arriving members
            // are recorded in sigpending instead of being delivered. A
            // handler that interrupts the wait must save the caller's mask
            // (the rt_sigsuspend mechanism), not this temporary one.
            const uint64_t saved_sigmask = cpu.sigmask;
            cpu.sigmask |= wait_set;
            cpu.sigsuspend_saved_mask = saved_sigmask;
            cpu.sigsuspend_active = true;
            auto finish = [&]() {
                cpu.sigmask = saved_sigmask;
                cpu.sigsuspend_active = false;
            };
            cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINTR));
            for (;;) {
                // Cross-thread kill/tgkill entries carry only SI_USER, so
                // folding them into sigpending keeps every pending signal
                // in one place without reordering the producer's queue.
                CPU::PendingSig queued;
                while (cpu.pop_pending(queued, wait_set)) {
                    if (queued.signo >= 1 && queued.signo <= 64 &&
                        (wait_set & (1ULL << (queued.signo - 1)))) {
                        finish();
                        emu.refresh_signalfds();
                        try { build_siginfo(mem_, a1, queued.signo, queued.si_code, queued.fault_addr, &queued); }
                        catch (...) { ret_err(EFAULT); return 0; }
                        ret_host(queued.signo); return 0;
                    }
                    if (queued.signo >= 1 && queued.signo <= 64)
                        cpu.sigpending.fetch_or(1ULL << (queued.signo - 1));
                }
                // The thread's own pending signals first, then the
                // process-wide set (Linux dequeue_signal order).
                const uint64_t ready = cpu.sigpending.load() & wait_set;
                int signo = 0;
                CPU::PendingSig taken{0, SI_USER_EMU, 0};  // a shared rt_sigqueueinfo signal keeps its siginfo
                if (ready) {
                    signo = __builtin_ctzll(ready) + 1;
                    cpu.sigpending.fetch_and(~(1ULL << (signo - 1)));
                } else {
                    for (uint64_t shared = emu.shared_sigpending() & wait_set; shared && !signo;
                         shared &= shared - 1) {
                        const int candidate = __builtin_ctzll(shared) + 1;
                        if (emu.take_shared_signal(candidate, &taken)) signo = candidate;
                    }
                }
                if (signo) {
                    finish();
                    emu.refresh_signalfds();
                    try { build_siginfo(mem_, a1, signo, taken.si_code, taken.fault_addr, &taken); }
                    catch (...) { ret_err(EFAULT); return 0; }
                    ret_host(static_cast<uint64_t>(signo));
                    return 0;
                }
                // Deliver anything else that is unblocked; its frame keeps
                // -EINTR in x0 and the pre-wait mask.
                if (deliver_pending_signals(emu, cpu, signals_) > 0 ||
                    emu.drain_host_signals(cpu))
                    return 0;
                if ((cpu.sigpending.load() | emu.shared_sigpending()) & wait_set) continue;
                if (!cpu.running) { finish(); return 0; }
                struct timespec slice = {0, 10 * 1000 * 1000};
                if (has_deadline) {
                    struct timespec now;
                    clock_gettime(CLOCK_MONOTONIC, &now);
                    int64_t left = (deadline.tv_sec - now.tv_sec) * 1000000000LL +
                                   (deadline.tv_nsec - now.tv_nsec);
                    if (left <= 0) {
                        finish();
                        ret_err(EAGAIN);
                        return 0;
                    }
                    if (left < slice.tv_nsec) slice.tv_nsec = left;
                }
                // Host signals and shutdown kicks end the sleep early;
                // cross-thread signals are seen within one slice.
                ::nanosleep(&slice, nullptr);
            }
        }
        case 133: { // rt_sigsuspend(mask, sigsetsize) — AArch64 133
            uint64_t guest_mask = 0;
            if (a0 != 0) {
                try { guest_mask = mem_.load<uint64_t>(a0); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            const uint64_t saved_sigmask = cpu.sigmask;
            // A caught signal must leave the handler running (and
            // rt_sigreturn restoring) the PRE-sigsuspend mask, not the
            // temporary mask passed to this call. deliver_signal reads
            // these when it builds the frame.
            cpu.sigsuspend_saved_mask = saved_sigmask;
            cpu.sigsuspend_active = true;
            cpu.sigmask = guest_mask & ~((1ULL << (BIFROST_SIGKILL - 1)) |
                                          (1ULL << (BIFROST_SIGSTOP - 1)));
            cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINTR));
            sigset_t host_mask;
            sigemptyset(&host_mask);
            // Full 1..64: the guest mask is 64-bit (RT signals live at
            // 32..64); the old 1..31 loop dropped timer/cancel wakes.
            for (int signo = 1; signo <= 64; signo++) {
                if ((guest_mask >> (signo - 1)) & 1)
                    sigaddset(&host_mask, signo);
            }
            // The host kick is an emulator wakeup, not the guest's signal
            // with the same number. A collector's all-but-restart mask must
            // not prevent queued restart signals or shutdown from waking us.
            Emulator::unblock_host_wakeup(host_mask);
            // Only a signal with a handler ends the wait, not one that is ignored or that a tracer drops. One that comes between the
            // check and the wait must end the wait: with plain sigsuspend it was only noticed at the next one.
            while (!deliver_unblocked_pending(emu, cpu) && !emu.handle_eintr(cpu))
                blocking_syscall(SYS_rt_sigsuspend, &host_mask, _NSIG / 8);
            return 0;
        }
        case 134: { // rt_sigaction(signo, new_act, old_act, sigsetsize)
            int signo = static_cast<int>(a0);
            if (a3 != 8) { ret_err(EINVAL); return 0; }  // sizeof(sigset_t) in the kernel
            int r = emu.install_guest_sigaction(signo, a1, a2);
            ret_host(static_cast<uint64_t>(static_cast<int64_t>(r)));
            return 0;
        }
        case 135: { // rt_sigprocmask(how, new_set, old_set, sigsetsize)
            static const bool trace = (getenv("BIFROST_SIGNAL_TRACE") != nullptr);
            int r = SignalTable::procmask(mem_, cpu, static_cast<int>(a0),
                                          a1, a2, static_cast<size_t>(a3));
            if (trace) {
                uint64_t new_mask_val = 0;
                if (a1 != 0) {
                    try { new_mask_val = mem_.load<uint64_t>(a1); } catch (...) {}
                }
                fprintf(stderr, "[signal] rt_sigprocmask how=%lld "
                        "newmask=0x%llx r=%d cpu.sigmask=0x%llx "
                        "cpu.sigpending=0x%llx\n",
                        static_cast<unsigned long long>(a0),
                        static_cast<unsigned long long>(new_mask_val),
                        r,
                        static_cast<unsigned long long>(cpu.sigmask),
                        static_cast<unsigned long long>(cpu.sigpending.load()));
            }
            bool signal_delivered = false;
            if (r == 0) {
                cpu.regs[0] = 0;  // a handler frame saves it as the result
                signal_delivered = deliver_unblocked_pending(emu, cpu);
            }
            if (!signal_delivered)
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(r)));
            return 0;
        }
        case 139: { // rt_sigreturn — SP points at {siginfo, ucontext}
            SignalFrame frame;
            if ((cpu.sp & 15) || cpu.sp > UINT64_MAX - 128 ||
                !restore_ucontext(mem_, cpu, cpu.sp + 128)) {
                // A bad signal frame raises SIGSEGV, rather than returning
                // a syscall error or silently using the private snapshot.
                signals_.pop_frame(cpu, frame);
                force_signal(emu, cpu, signals_, BIFROST_SIGSEGV, SI_KERNEL_EMU, 0);  // force_sig
                return 0;
            }
            if (signals_.pop_frame(cpu, frame)) {
                // TLS has no slot in the baseline AArch64 ucontext ABI.
                cpu.tpidr_el0 = frame.tpidr_el0;
                cpu.tpidrro_el0 = frame.tpidrro_el0;
                if (dbg().fault_trace) fault_trace_sigreturn(cpu, frame);
            }
            deliver_unblocked_pending(emu, cpu);
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
}
} // namespace arm64emu
