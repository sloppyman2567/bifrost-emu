// Scheduling.cpp — scheduling/priority syscalls, dispatched from
// syscall_process() in Process.cpp. Handles:
//   - ptrace (case 117)
//   - ioprio_set / ioprio_get (case 30, 31)
//   - sched_setparam / setscheduler / getscheduler / getparam (case 118-121)
//   - sched_setaffinity / sched_getaffinity / sched_yield (case 122, 123, 124)
//   - sched_get_priority_max / sched_get_priority_min (case 125, 126)
//   - sched_rr_get_interval / sched_setattr / sched_getattr (case 127, 274, 275)
//   - setpriority / getpriority (case 140, 141)
//   - getpgid (case 155)
//   - getcpu (case 168)
//
// NOTE: this file is not a friend of Emulator. It accesses
// private state via the public accessors emu.mem(), emu.fds(), etc.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/VFS/VFS.hpp"
#include <errno.h>
#include <algorithm>
#include <cstring>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
namespace arm64emu {
// What Android apps are told about scheduling: the default policy, and yes to every change. A phone grants its apps the
// negative nice values and audio priorities a desktop user has no right to, and a refusal is an exception in Java.
static int64_t android_scheduling(Emulator& emu, CPU& cpu, uint64_t num) {
    const uint64_t a1 = cpu.regs[1], a2 = cpu.regs[2];
    auto& mem_ = emu.mem();
    try {
        if (num == 121 && a1) mem_.store<uint32_t>(a1, 0);  // sched_param { int sched_priority; }
        if (num == 127 && a1) {
            const int64_t slice[2] = {0, 10000000};  // 10 ms
            mem_.write(a1, slice, sizeof(slice));
        }
        if (num == 275 && a1 && a2 >= 4) {
            uint8_t attr[56]{};
            const uint32_t size = static_cast<uint32_t>(std::min<uint64_t>(a2, sizeof(attr)));
            memcpy(attr, &size, sizeof(size));
            mem_.write(a1, attr, size);
        }
    } catch (...) { ret_err(EFAULT); return 0; }
    ret_host(num == 141 ? 20 : 0);  // getpriority answers 20 - nice
    return 0;
}
// The sched_* calls, setpriority and ioprio_*: a guest thread is a host thread, so the host kernel checks and applies them,
// with the user's own rights, to threads of guest processes only.
static int64_t host_scheduling(Emulator& emu, CPU& cpu, uint64_t num) {
    const uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2], a3 = cpu.regs[3];
    auto& mem_ = emu.mem();
    const auto thread = [&](uint64_t tid) {
        if (static_cast<int>(tid) == 0) return static_cast<int>(::syscall(SYS_gettid));
        return static_cast<int>(tid) < 0 ? 0 : emu.debugger().host_thread(static_cast<int>(tid));
    };
    if (num == 140 || num == 141 || num == 30 || num == 31) {
        const bool io = num < 100, set = num == 140 || num == 30;
        // Both number process, group and user in this order, from 0 and from 1. The host's own group and user also have
        // programs that aren't the guest's.
        const int which = static_cast<int>(a0) - (io ? 1 : 0), who = static_cast<int>(a1);
        if (which < 0 || which > 2) { ret_err(EINVAL); return 0; }
        std::vector<int> threads;
        if (which == 0) {
            if (const int one = thread(a1)) threads.push_back(one);
        } else if (which == 1) {
            if (who >= 0) threads = emu.debugger().host_threads(who ? who : emu.vfs().process_ids().pgid);
        } else if (who == 0 || static_cast<uint32_t>(who) == emu.vfs().process_uid()) {
            threads = emu.debugger().host_threads(-1);
        }
        long best = -1;
        int error = ESRCH;
        for (const int tid : threads) {
            const long r = io ? ::syscall(set ? SYS_ioprio_set : SYS_ioprio_get, 1, tid, static_cast<int>(a2))
                              : ::syscall(set ? SYS_setpriority : SYS_getpriority, PRIO_PROCESS, tid, static_cast<int>(a2));
            if (r < 0) { error = errno; if (set) { best = -1; break; } continue; }
            best = std::max(best, r);
        }
        if (best < 0) { ret_err(error); return 0; }
        ret_host(static_cast<uint64_t>(best));
        return 0;
    }
    const int tid = thread(a0);
    // The kernel looks at the pointers first.
    if (static_cast<int>(a0) < 0 || (num != 120 && num != 127 && a1 == 0 && num != 119)) { ret_err(EINVAL); return 0; }
    if (tid == 0) { ret_err(ESRCH); return 0; }
    long r = 0;
    try {
        switch (num) {
            case 118: case 119: {
                int priority = 0;  // struct sched_param
                const uint64_t from = num == 118 ? a1 : a2;
                if (from == 0) { ret_err(EINVAL); return 0; }
                mem_.read(from, &priority, sizeof(priority));
                r = num == 118 ? ::syscall(SYS_sched_setparam, tid, &priority)
                               : ::syscall(SYS_sched_setscheduler, tid, static_cast<int>(a1), &priority);
                break;
            }
            case 120: r = ::syscall(SYS_sched_getscheduler, tid); break;
            case 121: {
                int priority = 0;
                r = ::syscall(SYS_sched_getparam, tid, &priority);
                if (r == 0) mem_.write(a1, &priority, sizeof(priority));
                break;
            }
            case 127: {
                struct timespec slice{};
                r = ::sched_rr_get_interval(tid, &slice);
                if (r == 0) mem_.write(a1, &slice, sizeof(slice));
                break;
            }
            case 274: {  // struct sched_attr begins with its size, as the caller knows it; 0 is the first version's 48
                std::vector<uint8_t> attr(4096);
                uint32_t size = mem_.load<uint32_t>(a1);
                if (size == 0) size = 48;
                if (size <= attr.size()) mem_.read(a1, attr.data(), size);
                memcpy(attr.data(), &size, sizeof(size));
                r = ::syscall(SYS_sched_setattr, tid, attr.data(), static_cast<unsigned>(a2));
                if (r < 0 && errno == E2BIG) { mem_.write(a1, attr.data(), sizeof(size)); errno = E2BIG; }
                break;
            }
            case 275: {
                if (a2 > 4096) { ret_err(EINVAL); return 0; }
                std::vector<uint8_t> attr(4096);
                r = ::syscall(SYS_sched_getattr, tid, attr.data(), static_cast<unsigned>(a2), static_cast<unsigned>(a3));
                uint32_t size = 0;
                memcpy(&size, attr.data(), sizeof(size));
                if (r == 0) mem_.write(a1, attr.data(), std::min<uint64_t>(size, a2));
                break;
            }
            default: return SYSCALL_NOT_HANDLED;
        }
    } catch (...) { ret_err(EFAULT); return 0; }
    if (r < 0) { ret_errno(); return 0; }
    ret_host(static_cast<uint64_t>(r));
    return 0;
}
int64_t syscall_scheduling(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    auto& mem_ = emu.mem();
    switch (num) {
        case 117: { // ptrace — guest task state, never host registers
            int64_t result = emu.debugger().ptrace(cpu, a0, static_cast<int>(a1), a2, cpu.regs[3]);
            if (sys_dbg().ptrace_trace)
                fprintf(stderr, "[ptrace] tid=%d request=%#llx target=%d addr=%#llx data=%#llx result=%lld\n",
                        cpu.tid, (unsigned long long)a0, static_cast<int>(a1),
                        (unsigned long long)a2, (unsigned long long)cpu.regs[3], (long long)result);
            ret_host(result);
            return 0;
        }
        case 124: { // sched_yield — AArch64 124
            // sched_yield (124; sched_setaffinity is 122) really yields to the host scheduler: threads that rely on
            // sched_yield() must not spin-lock.
            int r = ::sched_yield();
            if (r < 0) { ret_errno(); return 0; }
            ret_host(r);
            return 0;
        }
        case 30: case 31: case 118: case 119: case 120: case 121: case 127: case 140: case 141: case 274: case 275:
            return emu.android_runtime() ? android_scheduling(emu, cpu, num) : host_scheduling(emu, cpu, num);
        case 122: { // sched_setaffinity(pid, cpusetsize, mask)
            // A Linux program gets back the mask it set. It isn't enforced: the CPUs the guest sees aren't the host's.
            if (a2 == 0 && a1 > 0) { ret_err(EFAULT); return 0; }
            uint64_t mask = 0;
            try { mem_.read(a2, &mask, std::min<uint64_t>(a1 & 0xffffffffu, sizeof(mask))); }
            catch (...) { ret_err(EFAULT); return 0; }
            if (!emu.android_runtime()) {
                mask &= (1ULL << yggdrasil::kGuestCpuCount) - 1;
                const int tid = static_cast<int>(a0);
                if (tid < 0 || (tid != 0 && !emu.debugger().host_thread(tid))) { ret_err(ESRCH); return 0; }
                if (mask == 0) { ret_err(EINVAL); return 0; }
                if (!emu.debugger().set_affinity(cpu, tid, mask)) { ret_err(ESRCH); return 0; }
            }
            ret_host(0);
            return 0;
        }
        case 123: { // sched_getaffinity(pid, cpusetsize, mask) — AArch64 123
            // Returns the CPU affinity mask. The kernel fills in
            // min(cpusetsize, ceil(ncpus/8)) bytes and returns that count.
            // We advertise kGuestCpuCount CPUs (a reasonable default for
            // modern systems), so the mask is 1 byte (0xFF) — but we fill
            // the full cpusetsize with the mask pattern so guests
            // requesting larger masks get valid data.
            //
            // kGuestCpuCount (yggdrasil/yggdrasil.hpp) is the single
            // source of truth shared with the synthetic sysfs tree and
            // /proc/cpuinfo — the three must never drift apart.
            if (a2 == 0) { ret_err(EFAULT); return 0; }
            if (a1 == 0) { ret_err(EINVAL); return 0; }
            // Advertise kGuestCpuCount CPUs (one bit per CPU, 0
            // elsewhere). Cap the cpusetsize at 256 bytes (2048 CPUs)
            // to prevent OOM from a corrupted size argument.
            uint64_t cpusetsize = std::min<uint64_t>(a1, 256);
            std::vector<uint8_t> mask(cpusetsize, 0);
            uint64_t set = emu.debugger().affinity(cpu, static_cast<int>(a0));
            if (set == 0) set = (1ULL << yggdrasil::kGuestCpuCount) - 1;
            for (int i = 0; i < yggdrasil::kGuestCpuCount; ++i)
                if (set >> i & 1) mask[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
            try { mem_.write(a2, mask.data(), cpusetsize); }
            catch (...) { ret_err(EFAULT); return 0; }
            // Return the number of bytes written.
            ret_host(static_cast<uint64_t>(cpusetsize));
            return 0;
        }
        case 125:   // sched_get_priority_max(policy)
        case 126: { // sched_get_priority_min(policy)
            const int policy = static_cast<int>(a0);
            const int r = num == 125 ? ::sched_get_priority_max(policy) : ::sched_get_priority_min(policy);
            if (r < 0) { ret_errno(); return 0; }
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        case 155: { // getpgid(pid) — AArch64 155
            // The caller's group matches /proc/self/stat (process_ids).
            // Other PIDs are forked guests, real host processes, except in
            // the PID-1 model, which reports one group.
            const auto ids = emu.vfs().process_ids();
            const int pid = static_cast<int>(a0);
            if (pid == 0 || pid == ids.pid) { ret_host(static_cast<uint64_t>(ids.pgid)); return 0; }
            if (ids.pid == 1) { ret_host(1); return 0; }
            const pid_t group = ::getpgid(pid);
            if (group < 0) { ret_errno(); return 0; }
            ret_host(static_cast<uint64_t>(group));
            return 0;
        }
        case 168: { // getcpu(cpu, node, tcache) — AArch64 168
            // AArch64 168 is getcpu (ppoll is at 73). One NUMA node, and CPU 0 or the first one of the thread's affinity mask.
            if (a0 != 0) {
                const uint64_t set = emu.debugger().affinity(cpu, 0);
                try { mem_.store<uint32_t>(a0, set ? static_cast<uint32_t>(__builtin_ctzll(set)) : 0); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            if (a1 != 0) {
                try { mem_.store<uint32_t>(a1, 0); }
                catch (...) { ret_err(EFAULT); return 0; }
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
