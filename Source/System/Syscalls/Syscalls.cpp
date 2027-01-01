// Syscalls.cpp — Linux AArch64 syscall dispatcher.
//
// Implements Emulator::syscall(), which is called when the guest executes
// SVC #0. The dispatcher reads the syscall number from cpu.regs[8] and
// delegates to the family handlers, in this order:
//
//   syscall_fs               (Files/FileSystem.cpp) — descriptors, paths, metadata, splice
//   syscall_mem              (Memory.cpp)           — mmap/munmap/mremap/mprotect/brk
//   syscall_threads          (Process/Threads.cpp)  — clone/clone3/futex/set_tid_address
//   syscall_time             (Time.cpp)             — clock_gettime/gettimeofday/nanosleep
//   syscall_ioctls           (Files/Ioctl.cpp)      — ioctl (fb, termios, etc.)
//   syscall_signals          (Process/Signals.cpp)  — sigaction/sigprocmask/sigreturn
//   syscall_event_io         (Files/EventIO.cpp)    — epoll/eventfd/timerfd/poll/inotify
//   syscall_sockets          (Files/Sockets.cpp)    — socket/connect/sendmsg/recvmsg
//   syscall_process          (Process/Process.cpp)  — identity/scheduling/wait/exit
//   syscall_compatibility    (Compatibility.cpp)    — newer and rarely used syscalls
//   syscall_host_thunks, syscall_android_launcher, syscall_linker_services
//                            (HostCalls/)           — Bifrost-private numbers >= 0x1000
//
// Each handler returns SYSCALL_NOT_HANDLED if it doesn't recognize `num`.
// Families own disjoint numbers; the first one that handles the call wins.
// Unhandled syscalls fall through to a -ENOSYS return.
//
// When adding a new syscall:
//   1. Pick the family file that owns that kind of operation.
//   2. Add a case in that file's switch.
//   3. Document the syscall number (AArch64 numbering).
//   4. Add a test if possible.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/FrameTrace.hpp"
#include "System/Core/WaitProfile.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Graphics/Thunks/GraphicThunk.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Syscalls/SyscallNames.hpp"
#include <climits>
#include <algorithm>
#include <cerrno>
#include <iterator>
#include <mutex>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace arm64emu {
// ── Syscall histogram (BIFROST_STATS_PERIOD printout) ──────────────────
// With periodic reporting on, every syscall increments an atomic counter. The counts are summed and
// printed (top-N with per-second rate) from Emulator::dump_periodic_stats
// so a "where does the time go" run can attribute the SIGPROF "other"
// bucket to specific syscalls without a clean guest exit.
namespace {
constexpr size_t SYSCALL_HIST_MAX = 4096 + 1;  // includes GraphicThunk::SYSCALL_NUMBER (0x1000)
std::atomic<uint64_t> g_syscall_hist[SYSCALL_HIST_MAX]{};
const char* syscall_name(uint64_t num) { return aarch64_syscall_name(num); }

// ── Syscall trace (BIFROST_SYSCALL_TRACE) ──────────────────────────────
// The calls the trace prints with all six arguments, and the argument that holds each one's path (-1: none). The *at calls
// take a directory descriptor first, so their path is x1; chdir and execve take it in x0. Names come from the AArch64 table
// (SyscallNames.hpp). BIFROST_SYSCALL_TRACE_ALL adds every other call, with three arguments.
struct TracedSyscall {
    uint16_t number;
    int8_t path_arg;
};
constexpr TracedSyscall TRACED_SYSCALLS[] = {
    {48, 1},    // faccessat(dirfd, path, mode)
    {49, 0},    // chdir(path)
    {50, -1},   // fchdir
    {56, 1},    // openat(dirfd, path, flags, mode)
    {57, -1},   // close
    {61, -1},   // getdents64
    {62, -1},   // lseek
    {63, -1},   // read
    {64, -1},   // write
    {72, -1},   // pselect6
    {73, -1},   // ppoll
    {78, 1},    // readlinkat(dirfd, path, buf, size)
    {79, 1},    // fstatat(dirfd, path, statbuf, flags)
    {80, -1},   // fstat
    {93, -1},   // exit
    {94, -1},   // exit_group
    {96, -1},   // set_tid_address
    {98, -1},   // futex
    {99, -1},   // set_robust_list
    {100, -1},  // get_robust_list
    {129, -1},  // kill
    {130, -1},  // tkill
    {131, -1},  // tgkill
    {179, -1},  // sysinfo
    {198, -1},  // socket
    {203, -1},  // connect
    {206, -1},  // sendto
    {207, -1},  // recvfrom
    {211, -1},  // sendmsg
    {212, -1},  // recvmsg
    {215, -1},  // munmap
    {220, -1},  // clone
    {221, 0},   // execve(path, argv, envp)
    {222, -1},  // mmap
    {291, 1},   // statx(dirfd, path, flags, mask, statxbuf)
    {435, -1},  // clone3
};

// Every call that takes a path, checked in one place: EFAULT for a pointer that can't be read, ENAMETOOLONG for a path with
// no end, else 0. Page 0 is never a program's, though Linux programs have one mapped here (vm.mmap_min_addr).
int path_arguments_error(Memory& mem, uint64_t num, const uint64_t* x) {
    int first = -1, second = -1;
    switch (num) {
        case 5: case 6: case 8: case 9: case 11: case 12: case 14: case 15:  // the path-based xattr calls
        case 43: case 45: case 49: case 51: case 221: first = 0; break;      // statfs, truncate, chdir, chroot, execve
        case 36: first = 0; second = 2; break;                               // symlinkat
        case 27: case 33: case 34: case 35: case 48: case 53: case 54:       // inotify_add_watch, mknodat ... fchownat
        case 56: case 78: case 437: case 439: case 452: first = 1; break;    // openat, readlinkat, openat2, faccessat2, fchmodat2
        case 37: case 38: case 276: first = 1; second = 3; break;            // linkat, renameat, renameat2
        case 79: if (x[1] || !(x[3] & 0x1000)) first = 1; break;             // newfstatat, statx: later kernels take a null path
        case 291: if (x[1] || !(x[2] & 0x1000)) first = 1; break;            // with AT_EMPTY_PATH
        case 88: if (x[1]) first = 1; break;                                 // utimensat: null is the descriptor itself
        default: return 0;
    }
    for (const int argument : {first, second}) {
        if (argument < 0) continue;
        const uint64_t start = x[argument];
        if (Memory::untagged_address(start) < Memory::PAGE_SIZE) return EFAULT;
        char text[256];
        uint64_t length = 0;
        for (bool ended = false; !ended;) {
            if (length >= PATH_MAX) return ENAMETOOLONG;
            const uint64_t at = start + length;
            const size_t n = std::min<uint64_t>(sizeof(text), Memory::PAGE_SIZE - (at & Memory::PAGE_MASK));
            try { mem.read(at, text, n); }
            catch (...) { return EFAULT; }
            ended = memchr(text, 0, n) != nullptr;
            length += ended ? strnlen(text, n) : n;
        }
        if (length >= PATH_MAX) return ENAMETOOLONG;
    }
    return 0;
}
// Print the trace line for syscall `num` as it enters.
void trace_syscall_entry(Memory& mem, const CPU& cpu, uint64_t num, bool trace_all) {
    const auto* end = std::end(TRACED_SYSCALLS);
    const auto* traced = std::find_if(std::begin(TRACED_SYSCALLS), end,
                                      [num](const TracedSyscall& entry) { return entry.number == num; });
    const char* name = syscall_name(num);
    if (traced == end) {
        if (trace_all)
            fprintf(stderr, "[syscall t%d] %llu %s a0=0x%llx a1=0x%llx a2=0x%llx pc=0x%llx\n",
                    cpu.tid,
                    static_cast<unsigned long long>(num), name ? name : "(unknown)",
                    static_cast<unsigned long long>(cpu.regs[0]),
                    static_cast<unsigned long long>(cpu.regs[1]),
                    static_cast<unsigned long long>(cpu.regs[2]),
                    static_cast<unsigned long long>(cpu.pc));
        return;
    }
    fprintf(stderr, "[syscall t%d] %llu %s a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx a5=0x%llx pc=0x%llx",
            cpu.tid,
            static_cast<unsigned long long>(num), name ? name : "(unknown)",
            static_cast<unsigned long long>(cpu.regs[0]),
            static_cast<unsigned long long>(cpu.regs[1]),
            static_cast<unsigned long long>(cpu.regs[2]),
            static_cast<unsigned long long>(cpu.regs[3]),
            static_cast<unsigned long long>(cpu.regs[4]),
            static_cast<unsigned long long>(cpu.regs[5]),
            static_cast<unsigned long long>(cpu.pc));
    if (traced->path_arg >= 0) {
        const uint64_t p = cpu.regs[traced->path_arg];
        char path[256];
        size_t n = 0;
        while (p != 0 && n < sizeof(path) - 1) {
            mem.read(p + n, &path[n], 1);
            if (path[n] == 0) break;
            n++;
        }
        path[n] = 0;
        fprintf(stderr, " path=\"%s\"", path);
    }
    fprintf(stderr, "\n");
}
}  // namespace
// Increment the syscall histogram (used by Emulator::syscall AND the JIT
// thunk fast path in InterpreterBridge.cpp so BIFROST_STATS_PERIOD keeps
// attributing thunk calls even when they bypass the main dispatcher).
void note_syscall(uint64_t num) {
    // The periodic reporter is the sole consumer. Keep ordinary guest threads off this shared cache line.
    if (num < SYSCALL_HIST_MAX && dbg().stats_period > 0.0)
        g_syscall_hist[num].fetch_add(1, std::memory_order_relaxed);
}
const char* syscall_name_for_crash(uint64_t num) {
    if (num == GraphicThunk::SYSCALL_NUMBER) return "thunk";
    const char* n = syscall_name(num);
    return n ? n : "?";
}
void dump_syscall_histogram(double dt) {
    // Copy out then sort a top-N by count.
    struct Entry { uint64_t num; uint64_t count; };
    Entry top[16];
    size_t ntop = 0;
    uint64_t total = 0;
    for (size_t i = 0; i < SYSCALL_HIST_MAX; i++) {
        uint64_t c = g_syscall_hist[i].load(std::memory_order_relaxed);
        if (!c) continue;
        total += c;
        // Insertion-sort into the (small) top list, descending.
        size_t pos = ntop;
        for (size_t j = 0; j < ntop; j++) {
            if (c > top[j].count) { pos = j; break; }
        }
        if (pos < 16) {
            if (ntop < 16) ntop++;
            for (size_t k = ntop - 1; k > pos; k--) top[k] = top[k - 1];
            top[pos] = Entry{i, c};
        }
    }
    if (!ntop) return;
    fprintf(stderr, "[%s] syscalls: %llu total (%.1f/s)\n", CODENAME,
            static_cast<unsigned long long>(total),
            dt > 0 ? total / dt : 0.0);
    for (size_t j = 0; j < ntop; j++) {
        const char* name = syscall_name(top[j].num);
        fprintf(stderr, "[%s]   %3llu %-16s %10llu (%.1f%%, %.1f/s)\n", CODENAME,
                static_cast<unsigned long long>(top[j].num),
                name ? name : "?",
                static_cast<unsigned long long>(top[j].count),
                100.0 * top[j].count / total,
                dt > 0 ? top[j].count / dt : 0.0);
    }
}
// ── Main dispatcher ────────────────────────────────────────────────────
// BIFROST_TRACE_UNIMPLEMENTED: report each syscall number that ends in ENOSYS, and each ioctl request that
// ends in ENOTTY, once, with its first arguments and the caller. Probes that expect the failure (clone3,
// futex PI) show up too: read the list for what an app tried right before it went wrong.
namespace {
struct UnimplementedReport {
    Emulator& emu;
    CPU& cpu;
    uint64_t num, a0, a1, a2, lr;
    ~UnimplementedReport() {
        if (!sys_dbg().trace_unimplemented) return;
        const int64_t result = static_cast<int64_t>(cpu.regs[0]);
        const bool enosys = result == -ENOSYS;
        const bool unknown_ioctl = num == 29 && result == -ENOTTY;
        if (!enosys && !unknown_ioctl) return;
        static std::mutex lock;
        static std::set<uint64_t> seen;
        const uint64_t key = unknown_ioctl ? (1ull << 62) | (a1 & 0xffffffffu) : num;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (!seen.insert(key).second) return;
        }
        fprintf(stderr, "[unimplemented] tid=%d %s %llu a0=0x%llx a1=0x%llx a2=0x%llx from %s\n", cpu.tid,
                unknown_ioctl ? "ioctl request" : "syscall", static_cast<unsigned long long>(unknown_ioctl ? a1 : num),
                static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
                static_cast<unsigned long long>(a2), describe_guest_address(emu, lr).c_str());
    }
};
} // namespace
void Emulator::syscall(CPU& cpu) try {
    uint64_t num = cpu.regs[8];
    WaitTimer wait_timer(cpu.tid, num, cpu.regs[0], cpu.regs[1], cpu.regs[30]);  // BIFROST_PROF: time in this call, by kind
    frame_trace::Call frame_call(num, &cpu.regs[0]);  // a benchmark recording: what held up each frame
    BIFROST_ZONE_SYSCALL(num);           // BIFROST_PROF=tracy: the same call on the timeline
    UnimplementedReport unimplemented{*this, cpu, num, cpu.regs[0], cpu.regs[1], cpu.regs[2], cpu.regs[30]};
    note_syscall(num);
    // last-call record for crash reports (cheap: 3 stores, no atomic).
    cpu.last_svc_num = num;
    cpu.last_svc_pc = cpu.pc;
    cpu.last_thunk_sym = (num == GraphicThunk::SYSCALL_NUMBER)
                             ? static_cast<uint64_t>(cpu.regs[9] & 0xFFFFFFFFu)
                             : 0;
    cpu.has_last_svc = true;
    // C API svc hook: lets embedders observe/intercept every guest syscall
    // BEFORE the vDSO clock fast-path and normal dispatch. Returning 1
    // overrides the result (x0) and skips emulator handling.
    if (svc_hook_) {
        uint64_t result = 0;
        if (svc_hook_(svc_hook_ud_, num, &cpu.regs[0], &result)) {
            cpu.regs[0] = result;
            return;
        }
    }
    // vDSO clock fast-path. The vDSO clock stubs
    // (gettimeofday/clock_gettime/clock_getres) trap here with the SVC's
    // return PC inside the vDSO mapping. Read the host clock directly and
    // skip the full syscall dispatch (drain_host_signals + six subsystem
    // lookups). This mirrors real Linux, where vDSO clock reads never enter
    // the kernel and therefore never process pending signals either. The JIT
    // additionally bypasses the interpreter for these calls via
    // jit_vdso_clock_svc, but this check covers the interpreter and any
    // JIT-fallback path too.
    if (in_vdso_range(cpu.pc) &&
        (num == 113 || num == 114 || num == 169) &&
        syscall_vdso_clock(*this, cpu, num)) {
        return;
    }
    // Drain pending host-forwarded signals at every syscall boundary.
    // This keeps signal-delivery latency low even when the guest is in
    // a tight syscall loop (e.g., ppoll waiting for SIGCHLD). Without
    // this, signals would only be drained every 4096 instructions in
    // the run loop, which can be hundreds of milliseconds under the
    // interpreter.
    //
    // CRITICAL: if a handler frame was set up, do NOT execute the syscall.
    // deliver_signal() rewrote x0/x1/x2 (signo/siginfo/ucontext), x30 (the
    // trampoline) and pc (the handler) — the CPU no longer holds syscall
    // arguments, and dispatching would both run the wrong syscall and
    // clobber x0, so the handler would observe a garbage first argument.
    // The interpreter/JIT enter here with PC at SVC+4. Since this syscall
    // has not executed yet, the handler must save the SVC address and its
    // original arguments. Otherwise sigreturn skips the call and exposes
    // its first argument as the result (mmap(NULL, ...) "returns" NULL).
    // This is delivery before SVC, independent of SA_RESTART. A blocking
    // syscall interrupted after entry saves SVC+4 and -EINTR unless its
    // Linux EINTR path and the guest signal action both allow restart.
    const uint64_t return_pc = cpu.pc;
    cpu.pc = return_pc - 4;
    if (drain_host_signals(cpu)) return;
    // Cross-thread (tgkill/tkill/kill) signals land in this CPU's pending
    // queue and are normally drained at the run loop's 4K-instruction
    // boundary. But a JIT self-loop that calls syscalls (e.g. a worker
    // spinning on getpid/nanosleep) chains through native SVC without ever
    // returning to the run loop, so it would never observe the signal.
    // Drain here too (mirroring host signals) and skip the syscall when a
    // handler frame was set up.
    if (drain_pending_signals(cpu)) return;
    cpu.pc = return_pc;
    // If a signal with no handler killed the thread (SIGTERM/SIGKILL
    // default disposition) deliver_signal set cpu.running=false. We must
    // NOT execute the syscall — the guest has been killed. Continuing
    // would execute the syscall (e.g., close(fd)) and then return to the
    // JIT, which would run the `ret` block on a corrupted call chain.
    if (!cpu.running) return;
    // BIFROST_SYSCALL_TRACE: a line as each call enters, and the result of the calls syscall_fs handles.
    const bool trace_syscalls = sys_dbg().syscall_trace;
    if (trace_syscalls) trace_syscall_entry(mem(), cpu, num, sys_dbg().syscall_trace_all);
    if (const int error = path_arguments_error(mem(), num, &cpu.regs[0])) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-error)); return; }
    // Try each subsystem handler in order. The first one that handles
    // the call returns 0 (with the result already in cpu.regs[0]).
    if (trace_syscalls) {
        uint64_t prev = cpu.regs[0];
        if (syscall_fs(*this, cpu, num) != SYSCALL_NOT_HANDLED) {
            fprintf(stderr, "  => ret=%lld (0x%llx)\n",
                    (long long)(int64_t)cpu.regs[0], (unsigned long long)cpu.regs[0]);
            return;
        }
        cpu.regs[0] = prev;
    }
    // Hot-path pre-dispatch: jump straight to the owning subsystem for the
    // most frequent calls instead of walking the six-handler chain. The
    // game's per-frame mesh churn hammers mmap/munmap/brk (mem), and GL/SDL
    // thunk calls use GraphicThunk::SYSCALL_NUMBER (0x1000).
    // Everything else falls through to the generic chain unchanged, so the
    // ownership is provably identical to before.
    switch (num) {
        case 222:   // mmap
        case 215:   // munmap
        case 216:   // mremap
        case 214:   // brk
        case 226:   // mprotect
        case 233:   // madvise
            if (syscall_mem(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
            break;
        // Raw (not vDSO) clocks and process/thread identity still need the
        // common signal, hook and tracing logic above. Skip only unrelated families.
        case 113:   // clock_gettime
        case 114:   // clock_getres
        case 169:   // gettimeofday
            if (syscall_time(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
            break;
        case 172:   // getpid
        case 173:   // getppid
        case 174:   // getuid
        case 175:   // geteuid
        case 176:   // getgid
        case 177:   // getegid
        case 178:   // gettid
            if (syscall_identity(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
            break;
        case 98:    // futex
        case 220:   // clone
        case 435:   // clone3
            if (syscall_threads(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
            break;
        case 0x1000:  // GraphicThunk::SYSCALL_NUMBER (GL/SDL/EGL/Vulkan thunks)
            if (syscall_host_thunks(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
            break;
        default:
            break;
    }
    // Reads, writes, socket calls and locks end with a plain -EINTR when a signal cuts them short. An ioctl's interruption
    // is its driver's business (Binder's queues), and calls with a timeout loop on their own.
    const uint64_t original_arg0 = cpu.regs[0];
    const auto finish_interrupted = [&] {
        if (cpu.regs[0] == static_cast<uint64_t>(static_cast<int64_t>(-EINTR)) && cpu.pc == return_pc && cpu.running)
            restart_unless_signalled(cpu, num, original_arg0);
    };
    if (syscall_fs(*this, cpu, num)               != SYSCALL_NOT_HANDLED) { finish_interrupted(); return; }
    if (syscall_mem(*this, cpu, num)              != SYSCALL_NOT_HANDLED) return;
    if (syscall_threads(*this, cpu, num)          != SYSCALL_NOT_HANDLED) return;
    if (syscall_time(*this, cpu, num)             != SYSCALL_NOT_HANDLED) return;
    if (syscall_ioctls(*this, cpu, num)           != SYSCALL_NOT_HANDLED) return;
    if (syscall_signals(*this, cpu, num)          != SYSCALL_NOT_HANDLED) return;
    if (syscall_event_io(*this, cpu, num)         != SYSCALL_NOT_HANDLED) { finish_interrupted(); return; }
    if (syscall_sockets(*this, cpu, num)          != SYSCALL_NOT_HANDLED) { finish_interrupted(); return; }
    if (syscall_process(*this, cpu, num)          != SYSCALL_NOT_HANDLED) return;
    if (syscall_compatibility(*this, cpu, num)    != SYSCALL_NOT_HANDLED) { finish_interrupted(); return; }
    if (syscall_host_thunks(*this, cpu, num)      != SYSCALL_NOT_HANDLED) return;
    if (syscall_android_launcher(*this, cpu, num) != SYSCALL_NOT_HANDLED) return;
    if (syscall_linker_services(*this, cpu, num)  != SYSCALL_NOT_HANDLED) return;
    // Completely unknown syscall — return -ENOSYS.
    cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-ENOSYS));
} catch (const UnmappedMemory&) {
    // Bad user pointers are syscall errors, not guest instruction faults.
    // Catch before returning through generated code (no unwind metadata).
    cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EFAULT));
}
} // namespace arm64emu
