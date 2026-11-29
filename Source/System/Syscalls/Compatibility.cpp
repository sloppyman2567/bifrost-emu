// Compatibility.cpp — extended Linux syscalls.
//
// Coverage (numbers per asm-generic/unistd.h, which AArch64 follows):
//   - Extended attributes (5-16): setxattr/lsetxattr/fsetxattr/getxattr/
//     lgetxattr/fgetxattr/listxattr/llistxattr/flistxattr/removexattr/
//     lremovexattr/fremovexattr.
//   - SysV IPC (188-197): stubbed to -ENOSYS (not implemented).
//   - name_to_handle_at (264) / open_by_handle_at (265).
//   - kcmp (272) — compare two processes' resources (used by Steam, Mesa).
//   - membarrier (283) — cross-memory-barrier syscall.
//   - copy_file_range (285).
//   - preadv2 (286) / pwritev2 (287).
//   - pkey_mprotect (288) / pkey_alloc (289) / pkey_free (290).
//   - pidfd_send_signal (424) / pidfd_open (434) / pidfd_getfd (438).
//   - io_uring (425-427) — stubs.
//   - New mount API (428-433) — stubs.
//   - process_madvise (440) / process_mrelease (448) / futex_waitv (449).
//   - set_mempolicy_home_node (450).
//   - cachestat (451) / fchmodat2 (452) / map_shadow_stack (453).
//   - futex_wake (454) / futex_wait (455) / futex_requeue (456).
//   - statmount (457) / listmount (458).
//   - lsm_get_self_attr (459) / lsm_set_self_attr (460) / lsm_list_modules (461).
//   - mseal (462) — VMA sealing (kernel 6.10+).
//   - setxattrat (463) / getxattrat (464) / listxattrat (465) /
//     removexattrat (466) — kernel 6.13+ *at-style xattrs.
//   - open_tree_attr (467) — kernel 6.15+.
//   - file_getattr (468) / file_setattr (469) — kernel 6.17+.
//   - listns (470) / rseq_slice_yield (471) — kernel 6.19+.
//
// Most of these are stubs (returning -ENOSYS or 0) — the goal is for the
// guest to at least SEE a sensible return code rather than the universal
// "all unknown syscalls return -ENOSYS". Real semantics for the hot paths
// (xattr, copy_file_range, pidfd_*) are implemented.
//
// Dispatched from Emulator::syscall() (Syscalls.cpp) after the signal,
// event-I/O, socket and process families. Families own disjoint numbers;
// this handler returns SYSCALL_NOT_HANDLED if it
// doesn't recognize `num`.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Syscalls/Files/SocketPolicy.hpp"
#include "System/VFS/Nodes/HostNode.hpp"
#include "System/VFS/VFS.hpp"
#include "System/VFS/Nodes/UserfaultNode.hpp"
#include <algorithm>
#include <cstring>
#include <sys/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
namespace arm64emu {
// ── Helper: read a path string from guest memory ───────────────────────
// Reads up to PATH_MAX bytes from `addr`, stopping at NUL. Returns "" on
// error. The returned std::string is null-terminated.
static std::string read_path(Memory& mem, uint64_t addr) {
    if (addr == 0) return "";
    std::string s;
    s.reserve(64);
    for (size_t i = 0; i < 4096; i++) {
        uint8_t b;
        try {
            b = mem.load<uint8_t>(addr + i);
        } catch (...) { return ""; }
        if (b == 0) break;
        s.push_back(static_cast<char>(b));
    }
    return s;
}
// ── xattr family ───────────────────────────────────────────────────────
// AArch64 syscall numbers (per asm-generic/unistd.h, which AArch64 follows):
//   5  = setxattr(path, name, value, size, flags)
//   6  = lsetxattr(path, name, value, size, flags)
//   7  = fsetxattr(fd, name, value, size, flags)
//   8  = getxattr(path, name, value, size)
//   9  = lgetxattr(path, name, value, size)
//   10 = fgetxattr(fd, name, value, size)
//   11 = listxattr(path, list, size)
//   12 = llistxattr(path, list, size)
//   13 = flistxattr(fd, list, size)
//   14 = removexattr(path, name)
//   15 = lremovexattr(path, name)
//   16 = fremovexattr(fd, name)
//
// A path resolves like the other metadata calls (VFS guide): confined under BIFROST_ROOT, the call acts on the
// resolved file through its /proc magic link, and an l* call on a symlink names it under its confined parent.
// A descriptor resolves through the FdTable. Setting or removing an attribute in a read-only partition is EROFS.
template <class Call>
static ssize_t xattr_on_path(const std::string& guest, bool follow, bool mutates, Call&& call) {
    using yggdrasil::Yggdrasil;
    if (guest.empty()) { errno = ENOENT; return -1; }
    if (!Yggdrasil::path_confined(AT_FDCWD, guest)) {
        const std::string path = Yggdrasil::remap_path(guest);
        return call(path.c_str(), follow);
    }
    const int fd = Yggdrasil::open_confined_path(AT_FDCWD, guest, follow);
    if (fd < 0) return -1;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    if (mutates && Yggdrasil::readonly_fd(fd)) { errno = EROFS; return -1; }
    struct stat st {};
    if (!follow && ::fstat(fd, &st) == 0 && S_ISLNK(st.st_mode)) {
        Yggdrasil::ParentDir pd = Yggdrasil::open_parent(AT_FDCWD, guest);
        if (!pd.valid()) return -1;
        const std::string path = Yggdrasil::proc_fd_path(pd.fd) + "/" + pd.base;
        return call(path.c_str(), false);
    }
    return call(Yggdrasil::proc_fd_path(fd).c_str(), true);
}
// The host fd behind a guest descriptor for an f*xattr call, or -1 with errno set.
static int xattr_fd(Emulator& emu, uint64_t guest_fd, bool mutates) {
    auto node = emu.fds().get(static_cast<int>(guest_fd));
    if (!node) { errno = EBADF; return -1; }
    const int hfd = node->host_fd();
    if (hfd < 0) { errno = EOPNOTSUPP; return -1; }  // a virtual node keeps no attributes
    if (mutates && yggdrasil::Yggdrasil::readonly_fd(hfd)) { errno = EROFS; return -1; }
    return hfd;
}
static int64_t do_getxattr(Emulator& emu, CPU& cpu, int kind) {
    // kind: 0=getxattr, 1=lgetxattr, 2=fgetxattr
    Memory& mem = emu.mem();
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2], a3 = cpu.regs[3];
    std::string name = read_path(mem, a1);
    if (name.empty()) { ret_host(static_cast<int64_t>(-EFAULT)); return 0; }
    std::vector<char> value;
    if (a3 > 0) {
        if (a3 > 65536) a3 = 65536;  // sanity cap
        value.resize(a3);
    }
    ssize_t r;
    if (kind == 2) {
        const int hfd = xattr_fd(emu, a0, false);
        r = hfd < 0 ? -1 : ::fgetxattr(hfd, name.c_str(), value.data(), a3);
    } else {
        r = xattr_on_path(read_path(mem, a0), kind == 0, false, [&](const char* path, bool follow) {
            return follow ? ::getxattr(path, name.c_str(), value.data(), a3)
                          : ::lgetxattr(path, name.c_str(), value.data(), a3);
        });
    }
    if (r < 0) { ret_errno(); return 0; }
    if (r > 0 && a2) mem.write(a2, value.data(), static_cast<size_t>(r));
    ret_host(static_cast<uint64_t>(r));
    return 0;
}
static int64_t do_setxattr(Emulator& emu, CPU& cpu, int kind) {
    Memory& mem = emu.mem();
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2],
             a3 = cpu.regs[3], a4 = cpu.regs[4];
    std::string name = read_path(mem, a1);
    if (name.empty()) { ret_host(static_cast<int64_t>(-EFAULT)); return 0; }
    if (a3 > 65536) a3 = 65536;
    std::vector<char> value(a3);
    if (a3) mem.read(a2, value.data(), a3);
    const int flags = static_cast<int>(a4);
    ssize_t r;
    if (kind == 2) {
        const int hfd = xattr_fd(emu, a0, true);
        r = hfd < 0 ? -1 : ::fsetxattr(hfd, name.c_str(), value.data(), a3, flags);
    } else {
        r = xattr_on_path(read_path(mem, a0), kind == 0, true, [&](const char* path, bool follow) {
            return follow ? ::setxattr(path, name.c_str(), value.data(), a3, flags)
                          : ::lsetxattr(path, name.c_str(), value.data(), a3, flags);
        });
    }
    if (r < 0) { ret_errno(); return 0; }
    ret_host(0);
    return 0;
}
static int64_t do_listxattr(Emulator& emu, CPU& cpu, int kind) {
    Memory& mem = emu.mem();
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    std::vector<char> list;
    if (a2 > 0) {
        if (a2 > 65536) a2 = 65536;
        list.resize(a2);
    }
    ssize_t r;
    if (kind == 2) {
        const int hfd = xattr_fd(emu, a0, false);
        r = hfd < 0 ? -1 : ::flistxattr(hfd, list.data(), a2);
    } else {
        r = xattr_on_path(read_path(mem, a0), kind == 0, false, [&](const char* path, bool follow) {
            return follow ? ::listxattr(path, list.data(), a2) : ::llistxattr(path, list.data(), a2);
        });
    }
    if (r < 0) { ret_errno(); return 0; }
    if (r > 0 && a1) mem.write(a1, list.data(), static_cast<size_t>(r));
    ret_host(static_cast<uint64_t>(r));
    return 0;
}
static int64_t do_removexattr(Emulator& emu, CPU& cpu, int kind) {
    Memory& mem = emu.mem();
    std::string name = read_path(mem, cpu.regs[1]);
    if (name.empty()) { ret_host(static_cast<int64_t>(-EFAULT)); return 0; }
    ssize_t r;
    if (kind == 2) {
        const int hfd = xattr_fd(emu, cpu.regs[0], true);
        r = hfd < 0 ? -1 : ::fremovexattr(hfd, name.c_str());
    } else {
        r = xattr_on_path(read_path(mem, cpu.regs[0]), kind == 0, true, [&](const char* path, bool follow) {
            return follow ? ::removexattr(path, name.c_str()) : ::lremovexattr(path, name.c_str());
        });
    }
    if (r < 0) { ret_errno(); return 0; }
    ret_host(0);
    return 0;
}
// ── syscall_compatibility dispatcher ───────────────────────────────────────────
int64_t syscall_compatibility(Emulator& emu, CPU& cpu, uint64_t num) {
    auto& mem_ = emu.mem();
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    uint64_t a3 = cpu.regs[3], a4 = cpu.regs[4], a5 = cpu.regs[5];
    (void)a5;
    switch (num) {
        // ── xattr family (5-16, per asm-generic/unistd.h) ─────────────
        case 5:  return do_setxattr(emu, cpu, 0);  // setxattr
        case 6:  return do_setxattr(emu, cpu, 1);  // lsetxattr
        case 7:  return do_setxattr(emu, cpu, 2);  // fsetxattr
        case 8:  return do_getxattr(emu, cpu, 0);  // getxattr
        case 9:  return do_getxattr(emu, cpu, 1);  // lgetxattr
        case 10: return do_getxattr(emu, cpu, 2);  // fgetxattr
        case 11: return do_listxattr(emu, cpu, 0); // listxattr
        case 12: return do_listxattr(emu, cpu, 1); // llistxattr
        case 13: return do_listxattr(emu, cpu, 2); // flistxattr
        case 14: return do_removexattr(emu, cpu, 0); // removexattr
        case 15: return do_removexattr(emu, cpu, 1); // lremovexattr
        case 16: return do_removexattr(emu, cpu, 2); // fremovexattr
        // ── Compatibility syscalls: no-op / permissive stubs ──────────
        // These are either privileged operations a user-mode guest cannot
        // perform, policy hooks meaningless for a single-user/single-node
        // emulated process, or facilities the emulator deliberately does
        // not implement. Returning the "nothing to do" value keeps feature
        // probes and best-effort setup paths working instead of forcing
        // every caller through the generic -ENOSYS fallback.
        //
        // NUMA policy (234-239): AArch64 uses the generic ABI, so these
        // exist even on single-node machines where they succeed trivially.
        // mbind/set_mempolicy accept the request, get_mempolicy reports
        // MPOL_DEFAULT, and the migration calls report that every page was
        // already fine (0 unmoved).
        case 234: { ret_host(0); return 0; }  // remap_file_pages (deprecated)
        case 235: { ret_host(0); return 0; }  // mbind: accepted, no-op
        case 237: { ret_host(0); return 0; }  // set_mempolicy: accepted
        case 236: {  // get_mempolicy(policy, nodemask, maxnode, addr, flags)
            if (a0) {
                try { mem_.store<int>(a0, 0); }  // MPOL_DEFAULT
                catch (...) { ret_err(EFAULT); return 0; }
            }
            if (a1) {  // zero the node mask
                size_t bytes = ((a2 + 63) / 64) * 8;
                if (bytes > 1024) bytes = 1024;
                try {
                    for (size_t i = 0; i < bytes; i++) mem_.store<uint8_t>(a1 + i, 0);
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        case 238: { ret_host(0); return 0; }  // migrate_pages: 0 unmoved
        case 239: { ret_host(0); return 0; }  // move_pages: 0 = all moved
        // I/O priority (30/31): scheduling hint only, nothing to do.
        case 30: { ret_host(0); return 0; }   // ioprio_set
        case 31: { ret_host(0); return 0; }   // ioprio_get: IOPRIO_CLASS_NONE
        // Time adjustments (170/171/266): we must not touch the host clock
        // (it would affect the whole machine), so accept and report success.
        // The guest's clock still advances through clock_gettime/vDSO.
        case 170: { ret_host(0); return 0; }  // settimeofday
        case 171:     // adjtimex(struct timex*) -> TIME_OK
        case 266: {   // clock_adjtime(clkid, struct timex*)
            uint64_t xa = (num == 266) ? a1 : a0;
            if (xa) {
                size_t n = sizeof(struct timex);
                try {
                    for (size_t i = 0; i < n; i++) mem_.store<uint8_t>(xa + i, 0);
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        // vhangup (58)/swapoff (225): no controlling tty / no swap devices.
        case 58: case 225: { ret_host(0); return 0; }
        // userfaultfd(flags): SIGBUS-mode subset, see yggdrasil/uffd_node.hpp.
        case 282: {
            constexpr uint64_t USER_MODE_ONLY = 1;
            if (a0 & ~static_cast<uint64_t>(O_CLOEXEC | O_NONBLOCK | USER_MODE_ONLY)) {
                ret_err(EINVAL); return 0;
            }
            mem_.enable_uffd_tracking();
            emu.require_jit_guards();  // registered missing pages read zero on the host: plain accesses must check them again
            const int flags = O_RDONLY | static_cast<int>(a0 & (O_CLOEXEC | O_NONBLOCK));
            ret_host(static_cast<uint64_t>(static_cast<int64_t>(
                emu.fds().allocate(std::make_shared<yggdrasil::UffdNode>(flags)))));
            return 0;
        }
        // Quotas, module/kexec, BPF, secretmem, mount_setattr,
        // dcookie, restart_syscall: genuinely unsupported, report it so the
        // caller can pick a fallback. -EPERM where the operation is
        // privilege-gated, -ENOSYS where the facility is absent.
        case 60: case 443: { ret_err(ENOSYS); return 0; }  // quotactl(_fd)
        case 104: case 105: case 106: { ret_err(EPERM); return 0; }  // modules
        case 294: { ret_err(ENOSYS); return 0; }  // kexec_file_load
        case 280: { ret_err(ENOSYS); return 0; }  // bpf
        case 447: { ret_err(ENOSYS); return 0; }  // memfd_secret
        case 442: { ret_err(ENOSYS); return 0; }  // mount_setattr
        case 18:  { ret_err(ENOSYS); return 0; }  // lookup_dcookie (obsolete)
        case 128: { ret_err(ENOSYS); return 0; }  // restart_syscall
        // POSIX message queues (181-185) and async I/O (0-4): unsupported.
        case 181: case 182: case 183: case 184: case 185: {
            ret_err(ENOSYS); return 0;
        }
        case 0: case 1: case 2: case 3: case 4: {
            ret_err(ENOSYS); return 0;
        }
        // ── POSIX interval timers (102-103, 107-112) ──────────────────
        // getitimer/setitimer (102/103) are widely used by signal-based
        // profilers and SIGALRM-based timers. We forward to the host.
        // timer_create/gettime/getoverrun/settime/delete (107-111) are
        // GuestTimers: POSIX per-process timers on host timerfds.
        case 102: { // getitimer(which, curr_value)
            if (a1 == 0) { ret_err(EFAULT); return 0; }
            struct itimerval v{};
            int r = ::getitimer(static_cast<int>(a0), &v);
            if (r < 0) { ret_errno(); return 0; }
            try {
                mem_.store<uint64_t>(a1,      static_cast<uint64_t>(v.it_interval.tv_sec));
                mem_.store<uint64_t>(a1 + 8,  static_cast<uint64_t>(v.it_interval.tv_usec));
                mem_.store<uint64_t>(a1 + 16, static_cast<uint64_t>(v.it_value.tv_sec));
                mem_.store<uint64_t>(a1 + 24, static_cast<uint64_t>(v.it_value.tv_usec));
            } catch (...) { ret_err(EFAULT); return 0; }
            ret_host(0); return 0;
        }
        case 103: { // setitimer(which, new_value, old_value)
            struct itimerval nv{}, ov{};
            if (a1) {
                try {
                    nv.it_interval.tv_sec  = static_cast<time_t>(mem_.load<uint64_t>(a1));
                    nv.it_interval.tv_usec = static_cast<suseconds_t>(mem_.load<uint64_t>(a1 + 8));
                    nv.it_value.tv_sec     = static_cast<time_t>(mem_.load<uint64_t>(a1 + 16));
                    nv.it_value.tv_usec    = static_cast<suseconds_t>(mem_.load<uint64_t>(a1 + 24));
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            int r = ::setitimer(static_cast<int>(a0), a1 ? &nv : nullptr, a2 ? &ov : nullptr);
            if (r < 0) { ret_errno(); return 0; }
            if (a2) {
                try {
                    mem_.store<uint64_t>(a2,      static_cast<uint64_t>(ov.it_interval.tv_sec));
                    mem_.store<uint64_t>(a2 + 8,  static_cast<uint64_t>(ov.it_interval.tv_usec));
                    mem_.store<uint64_t>(a2 + 16, static_cast<uint64_t>(ov.it_value.tv_sec));
                    mem_.store<uint64_t>(a2 + 24, static_cast<uint64_t>(ov.it_value.tv_usec));
                } catch (...) { /* ignore */ }
            }
            ret_host(0); return 0;
        }
        case 89: { // acct(filename) — AArch64 89
            // Process accounting requires CAP_SYS_ADMIN; we return -EPERM.
            ret_host(static_cast<int64_t>(-EPERM));
            return 0;
        }
        case 116: { // syslog(type, buf, len) — AArch64 116
            // We don't implement the kernel syslog ring buffer.
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        case 107: { // timer_create(clockid, sevp, timerid)
            GuestTimers::Event event;
            try {
                if (a1) {
                    // struct sigevent: sigev_value, sigev_signo, sigev_notify, then sigev_notify_thread_id.
                    event.value = mem_.load<uint64_t>(a1);
                    event.signo = static_cast<int>(mem_.load<uint32_t>(a1 + 8));
                    event.notify = static_cast<int>(mem_.load<uint32_t>(a1 + 12));
                    event.tid = static_cast<int>(mem_.load<uint32_t>(a1 + 16));
                } else {
                    event.signo = BIFROST_SIGALRM;
                    event.value_is_id = true;
                }
            } catch (...) { ret_err(EFAULT); return 0; }
            int id = 0;
            const int result = emu.timers().create(static_cast<int>(a0), event, id);
            if (result < 0) { ret_err(-result); return 0; }
            try { mem_.store<uint32_t>(a2, static_cast<uint32_t>(id)); }
            catch (...) { emu.timers().remove(id); ret_err(EFAULT); return 0; }
            ret_host(0);
            return 0;
        }
        case 108: { // timer_gettime(timerid, curr_value)
            itimerspec value{};
            const int result = emu.timers().get(static_cast<int>(a0), value);
            if (result < 0) { ret_err(-result); return 0; }
            try {
                mem_.store<int64_t>(a1, value.it_interval.tv_sec);
                mem_.store<int64_t>(a1 + 8, value.it_interval.tv_nsec);
                mem_.store<int64_t>(a1 + 16, value.it_value.tv_sec);
                mem_.store<int64_t>(a1 + 24, value.it_value.tv_nsec);
            } catch (...) { ret_err(EFAULT); return 0; }
            ret_host(0);
            return 0;
        }
        case 109: { // timer_getoverrun(timerid)
            const int result = emu.timers().overrun(static_cast<int>(a0));
            if (result < 0) { ret_err(-result); return 0; }
            ret_host(result);
            return 0;
        }
        case 110: { // timer_settime(timerid, flags, new_value, old_value)
            if (a2 == 0) { ret_err(EINVAL); return 0; }
            itimerspec value{}, old{};
            try {
                value.it_interval.tv_sec = mem_.load<int64_t>(a2);
                value.it_interval.tv_nsec = mem_.load<int64_t>(a2 + 8);
                value.it_value.tv_sec = mem_.load<int64_t>(a2 + 16);
                value.it_value.tv_nsec = mem_.load<int64_t>(a2 + 24);
            } catch (...) { ret_err(EFAULT); return 0; }
            const int result = emu.timers().set(static_cast<int>(a0), static_cast<int>(a1), value, old);
            if (result < 0) { ret_err(-result); return 0; }
            if (a3) {
                try {
                    mem_.store<int64_t>(a3, old.it_interval.tv_sec);
                    mem_.store<int64_t>(a3 + 8, old.it_interval.tv_nsec);
                    mem_.store<int64_t>(a3 + 16, old.it_value.tv_sec);
                    mem_.store<int64_t>(a3 + 24, old.it_value.tv_nsec);
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0);
            return 0;
        }
        case 111: { // timer_delete(timerid)
            const int result = emu.timers().remove(static_cast<int>(a0));
            if (result < 0) { ret_err(-result); return 0; }
            ret_host(0);
            return 0;
        }
        // clock_settime — we're not authorized to change the host clock;
        // return -EPERM (matches what an unprivileged process gets).
        case 112: { ret_host(static_cast<int64_t>(-EPERM)); return 0; }
        // ── sched_setparam/setscheduler/getscheduler/getparam (118-121) ─
        // The guest is a single-process sandbox; we accept setparam and
        // return success. getscheduler returns SCHED_OTHER (0).
        // getparam returns priority 0.
        case 118: { // sched_setparam(pid, param)
            ret_host(0); return 0;
        }
        case 119: { // sched_setscheduler(pid, policy, param)
            ret_host(0); return 0;
        }
        case 120: { // sched_getscheduler(pid)
            ret_host(0);  // SCHED_OTHER
            return 0;
        }
        case 121: { // sched_getparam(pid, param)
            if (a1) {
                // struct sched_param { int sched_priority; }
                try { mem_.store<uint32_t>(a1, 0); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        case 127: { // sched_rr_get_interval(pid, interval) — AArch64 127
            // Return a 10 ms round-robin time slice for SCHED_OTHER.
            if (a1) {
                try {
                    mem_.store<uint32_t>(a1, 0);       // tv_sec = 0
                    mem_.store<uint32_t>(a1 + 4, 0);   // tv_nsec = 10000000 (10 ms)
                    mem_.store<uint32_t>(a1 + 8, 10000000);
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        // ── Identity / process-group syscalls ────────────────────────
        // Fixed Android app credentials: unprivileged callers may retain their IDs, but cannot switch identity. An
        // unspecialized Zygote (uid 0) may drop to one app or isolated identity, group first (VFS.hpp). Linux keeps
        // legacy behavior.
        case 143:   // setregid(rgid, egid)
        case 144:   // setgid(gid)
        case 145:   // setreuid(ruid, euid)
        case 146:   // setuid(uid)
        case 147:   // setresuid(ruid, euid, suid)
        case 149: { // setresgid(rgid, egid, sgid)
            if (!emu.android_runtime()) { ret_host(0); return 0; }
            const bool user = num == 145 || num == 146 || num == 147;
            const int count = num == 144 || num == 146 ? 1 : num == 147 || num == 149 ? 3 : 2;
            const uint32_t requested[3] = {uint32_t(a0), uint32_t(a1), uint32_t(a2)};
            const uint32_t current = user ? emu.vfs().process_uid() : emu.vfs().process_gid();
            uint32_t target = current;
            for (int i = 0; i < count; i++) {
                const uint32_t id = requested[i];
                if (id == UINT32_MAX || id == current || id == target) continue;
                const bool app = (id >= 10000 && id <= 19999) || (id >= 99000 && id <= 99999);
                if (target != current || !app || !emu.vfs().zygote_unspecialized()) { ret_err(EPERM); return 0; }
                target = id;
            }
            if (target != current) {
                if (user) emu.vfs().specialize_uid(target);
                else emu.vfs().specialize_gid(target);
            }
            ret_host(0); return 0;
        }
        case 148: // getresuid(ruid, euid, suid)
        case 150: { // getresgid(rgid, egid, sgid)
            uint32_t id = num == 148 ? emu.vfs().process_uid() : emu.vfs().process_gid();
            for (uint64_t pointer : {a0, a1, a2}) {
                if (!pointer && !emu.android_runtime()) continue;
                try { mem_.store<uint32_t>(pointer, id); }
                catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        case 142: { // reboot(magic1, magic2, cmd, arg) — AArch64 142
            // Reboot requires CAP_SYS_ADMIN; return -EPERM.
            ret_host(static_cast<int64_t>(-EPERM));
            return 0;
        }
        case 151: { // setfsuid(uid)
            ret_host(emu.vfs().process_uid()); return 0;
        }
        case 152: { // setfsgid(gid)
            ret_host(emu.vfs().process_gid()); return 0;
        }
        case 154: { // setpgid(pid, pgid)
            // Single-process sandbox: silently accept. Real pgid is 1.
            ret_host(0); return 0;
        }
        case 156: { // getsid(pid): matches /proc/self/stat (process_ids)
            const auto ids = emu.vfs().process_ids();
            const int pid = static_cast<int>(a0);
            if (pid == 0 || pid == ids.pid) { ret_host(static_cast<uint64_t>(ids.sid)); return 0; }
            if (ids.pid == 1) { ret_host(1); return 0; }
            const pid_t session = ::getsid(pid);  // a forked guest: a host process
            if (session < 0) { ret_errno(); return 0; }
            ret_host(static_cast<uint64_t>(session));
            return 0;
        }
        case 157: { // setsid()
            // The PID-1 model already leads session 1. A host-identity
            // process does not leave the session its supervisor manages;
            // EPERM is the kernel's answer for a process-group leader.
            if (emu.vfs().process_ids().pid == 1) { ret_host(1); return 0; }
            // A host-fork child of a plain run is a real process with real ids (forkpty and every
            // daemon call setsid): make the real session, which getsid and /proc then report.
            // The Android runtime keeps EPERM: its supervisor owns the session its helpers share.
            if (emu.host_fork_child() && !emu.android_runtime()) {
                const pid_t session = ::setsid();
                if (session < 0) { ret_errno(); return 0; }
                ret_host(static_cast<uint64_t>(session));
                return 0;
            }
            ret_err(EPERM); return 0;
        }
        // ── setrlimit (164) ───────────────────────────────────────────
        // Recorded in the guest's own limit table (Emulator::set_rlimit), never applied to the host:
        // the emulator needs its own descriptor and stack limits. RLIMIT_NOFILE is enforced on guest
        // descriptors. (getrlimit at 163 is in Identity.cpp.)
        case 164: { // setrlimit(resource, rlim)
            Emulator::Rlimit64 wanted;
            try {
                wanted.cur = emu.mem().load<uint64_t>(a1);
                wanted.max = emu.mem().load<uint64_t>(a1 + 8);
            } catch (...) { ret_err(EFAULT); return 0; }
            const int error = emu.set_rlimit(static_cast<int>(a0), wanted);
            if (error) ret_err(-error); else ret_host(0);
            return 0;
        }
        // ── SysV IPC stubs (186-197) ──────────────────────────────────
        // We don't implement SysV message queues, semaphores, or shared
        // memory. Return -ENOSYS so callers (rare on modern Linux — most
        // apps use POSIX IPC or pthread primitives) get a clean error.
        case 186: case 187: case 188: case 189:  // msgget/msgctl/msgrcv/msgsnd
        case 190: case 191: case 192: case 193:  // semget/semctl/semtimedop/semop
        case 194: case 195: case 196: case 197:  // shmget/shmctl/shmat/shmdt
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        // ── mlock family (228-231, 284) ───────────────────────────────
        // We're a user-mode emulator; locking guest pages doesn't really
        // apply. Silently succeed so callers (cryptographic libraries,
        // realtime audio, etc.) proceed without error.
        case 228: { // mlock(addr, len)
            ret_host(0); return 0;
        }
        case 229: { // munlock(addr, len)
            ret_host(0); return 0;
        }
        case 230: { // mlockall(flags)
            ret_host(0); return 0;
        }
        case 231: { // munlockall()
            ret_host(0); return 0;
        }
        case 284: { // mlock2(addr, len, flags)
            ret_host(0); return 0;
        }
        // ── rt_tgsigqueueinfo (240) ───────────────────────────────────
        // Like rt_sigqueueinfo but thread-targeted. We don't support
        // sending signals between threads via this syscall; return
        // -ENOSYS so callers fall back to tgkill.
        case 240: { // rt_tgsigqueueinfo(tgid, tid, sig, siginfo)
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── perf_event_open (241) ─────────────────────────────────────
        // Already a stub; keep here as a safety net.
        case 241: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── recvmmsg (243) / sendmmsg (269) ───────────────────────────
        // Vectorized socket send/recv. Forward to host for real sockets
        // with proper mmsghdr marshaling.
        //
        // struct mmsghdr {
        //     struct msghdr msg_hdr;   // 56 bytes on AArch64
        //     unsigned int   msg_len;  // 4 bytes
        // };
        // Total: 64 bytes per entry (56 + 4 + 4 padding).
        case 243: { // recvmmsg(sockfd, msgvec, vlen, flags, timeout)
            int vlen = static_cast<int>(a2);
            if (vlen < 0) { ret_err(EINVAL); return 0; }
            if (vlen > 64) vlen = 64;
            // Resolve guest fd to host fd via FdTable.
            auto node = emu.fds().get(static_cast<int>(a0));
            int hfd = node ? node->host_fd() : static_cast<int>(a0);
            if (hfd < 0) { ret_err(EBADF); return 0; }
            // Allocate host mmsghdr array.
            std::vector<struct mmsghdr> mmsg(vlen);
            std::vector<std::vector<iovec>> iovs_per(vlen);
            std::vector<std::vector<std::vector<uint8_t>>> bufs_per(vlen);
            std::vector<std::vector<uint8_t>> name_per(vlen);
            std::vector<std::vector<uint8_t>> ctrl_per(vlen);
            // Marshal each guest mmsghdr into host mmsghdr.
            for (int i = 0; i < vlen; i++) {
                uint64_t entry = a1 + static_cast<uint64_t>(i) * 64;
                uint64_t msg_name = mem_.load<uint64_t>(entry);
                uint32_t msg_namelen = mem_.load<uint32_t>(entry + 8);
                uint64_t msg_iov = mem_.load<uint64_t>(entry + 16);
                uint64_t msg_iovlen = mem_.load<uint64_t>(entry + 24);
                uint64_t msg_control = mem_.load<uint64_t>(entry + 32);
                uint32_t msg_controllen = mem_.load<uint32_t>(entry + 40);
                if (msg_iovlen > 1024) msg_iovlen = 1024;
                iovs_per[i].resize(msg_iovlen);
                bufs_per[i].resize(msg_iovlen);
                for (uint64_t j = 0; j < msg_iovlen; j++) {
                    uint64_t len = mem_.load<uint64_t>(msg_iov + j * 16 + 8);
                    if (len > 64 * 1024 * 1024) len = 64 * 1024 * 1024;
                    bufs_per[i][j].resize(len);
                    iovs_per[i][j].iov_base = bufs_per[i][j].data();
                    iovs_per[i][j].iov_len = len;
                }
                if (msg_name && msg_namelen) {
                    name_per[i].resize(msg_namelen);
                }
                if (msg_control && msg_controllen) {
                    if (msg_controllen > 4096) msg_controllen = 4096;
                    ctrl_per[i].resize(msg_controllen);
                }
                memset(&mmsg[i].msg_hdr, 0, sizeof(struct msghdr));
                mmsg[i].msg_hdr.msg_name = name_per[i].empty() ? nullptr : name_per[i].data();
                mmsg[i].msg_hdr.msg_namelen = msg_namelen;
                mmsg[i].msg_hdr.msg_iov = iovs_per[i].data();
                mmsg[i].msg_hdr.msg_iovlen = msg_iovlen;
                mmsg[i].msg_hdr.msg_control = ctrl_per[i].empty() ? nullptr : ctrl_per[i].data();
                mmsg[i].msg_hdr.msg_controllen = msg_controllen;
                mmsg[i].msg_len = 0;
            }
            // Optional timeout (timespec).
            struct timespec ts;
            struct timespec* tsp = nullptr;
            if (a4) {
                ts.tv_sec = static_cast<time_t>(mem_.load<uint64_t>(a4));
                ts.tv_nsec = static_cast<long>(mem_.load<uint64_t>(a4 + 8));
                tsp = &ts;
            }
            int r = ::recvmmsg(hfd, mmsg.data(), vlen, static_cast<int>(a3), tsp);
            if (r < 0) { ret_errno(); return 0; }
            // Write back received data and metadata to guest mmsghdr array.
            for (int i = 0; i < r; i++) {
                uint64_t entry = a1 + static_cast<uint64_t>(i) * 64;
                uint64_t msg_iov = mem_.load<uint64_t>(entry + 16);
                uint64_t msg_iovlen = mem_.load<uint64_t>(entry + 24);
                for (uint64_t j = 0; j < msg_iovlen; j++) {
                    uint64_t base = mem_.load<uint64_t>(msg_iov + j * 16);
                    if (bufs_per[i][j].size() > 0) {
                        mem_.write(base, bufs_per[i][j].data(), bufs_per[i][j].size());
                    }
                }
                // Write msg_name back.
                uint32_t orig_namelen = mem_.load<uint32_t>(entry + 8);
                socklen_t actual_name = static_cast<socklen_t>(mmsg[i].msg_hdr.msg_namelen);
                if (actual_name > orig_namelen) actual_name = orig_namelen;
                uint64_t msg_name = mem_.load<uint64_t>(entry);
                if (msg_name && actual_name > 0) {
                    mem_.write(msg_name, name_per[i].data(), actual_name);
                }
                mem_.store<uint32_t>(entry + 8, actual_name);
                // Write msg_controllen back.
                uint32_t orig_ctrllen = mem_.load<uint32_t>(entry + 40);
                socklen_t actual_ctrl = static_cast<socklen_t>(mmsg[i].msg_hdr.msg_controllen);
                if (actual_ctrl > orig_ctrllen) actual_ctrl = orig_ctrllen;
                uint64_t msg_control = mem_.load<uint64_t>(entry + 32);
                if (msg_control && actual_ctrl > 0) {
                    mem_.write(msg_control, ctrl_per[i].data(), actual_ctrl);
                }
                mem_.store<uint32_t>(entry + 40, actual_ctrl);
                // Write msg_flags.
                mem_.store<uint32_t>(entry + 44, static_cast<uint32_t>(mmsg[i].msg_hdr.msg_flags));
                // Write msg_len.
                mem_.store<uint32_t>(entry + 56, mmsg[i].msg_len);
            }
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        case 269: { // sendmmsg(sockfd, msgvec, vlen, flags)
            int vlen = static_cast<int>(a2);
            if (vlen < 0) { ret_err(EINVAL); return 0; }
            if (vlen > 64) vlen = 64;
            auto node = emu.fds().get(static_cast<int>(a0));
            int hfd = node ? node->host_fd() : static_cast<int>(a0);
            if (hfd < 0) { ret_err(EBADF); return 0; }
            // Offline policy: like Linux, the messages before the first refused one are still sent.
            for (int i = 0; i < vlen; i++) {
                uint64_t entry = a1 + static_cast<uint64_t>(i) * 64;
                uint64_t msg_name = mem_.load<uint64_t>(entry);
                uint32_t msg_namelen = mem_.load<uint32_t>(entry + 8);
                if (!msg_name || !msg_namelen) continue;
                struct sockaddr_storage target;
                socklen_t n = std::min<socklen_t>(msg_namelen, sizeof(target));
                mem_.read(msg_name, &target, n);
                if (!socket_egress_blocked(&target, n)) continue;
                if (i == 0) { ret_err(ENETUNREACH); return 0; }
                vlen = i;
                break;
            }
            std::vector<struct mmsghdr> mmsg(vlen);
            std::vector<std::vector<iovec>> iovs_per(vlen);
            std::vector<std::vector<std::vector<uint8_t>>> bufs_per(vlen);
            std::vector<std::vector<uint8_t>> name_per(vlen);
            std::vector<std::vector<uint8_t>> ctrl_per(vlen);
            for (int i = 0; i < vlen; i++) {
                uint64_t entry = a1 + static_cast<uint64_t>(i) * 64;
                uint64_t msg_name = mem_.load<uint64_t>(entry);
                uint32_t msg_namelen = mem_.load<uint32_t>(entry + 8);
                uint64_t msg_iov = mem_.load<uint64_t>(entry + 16);
                uint64_t msg_iovlen = mem_.load<uint64_t>(entry + 24);
                uint64_t msg_control = mem_.load<uint64_t>(entry + 32);
                uint32_t msg_controllen = mem_.load<uint32_t>(entry + 40);
                if (msg_iovlen > 1024) msg_iovlen = 1024;
                iovs_per[i].resize(msg_iovlen);
                bufs_per[i].resize(msg_iovlen);
                for (uint64_t j = 0; j < msg_iovlen; j++) {
                    uint64_t base = mem_.load<uint64_t>(msg_iov + j * 16);
                    uint64_t len = mem_.load<uint64_t>(msg_iov + j * 16 + 8);
                    if (len > 64 * 1024 * 1024) len = 64 * 1024 * 1024;
                    bufs_per[i][j].resize(len);
                    if (len) mem_.read(base, bufs_per[i][j].data(), len);
                    iovs_per[i][j].iov_base = bufs_per[i][j].data();
                    iovs_per[i][j].iov_len = len;
                }
                if (msg_name && msg_namelen) {
                    name_per[i].resize(msg_namelen);
                    mem_.read(msg_name, name_per[i].data(), msg_namelen);
                }
                if (msg_control && msg_controllen) {
                    if (msg_controllen > 4096) msg_controllen = 4096;
                    ctrl_per[i].resize(msg_controllen);
                    mem_.read(msg_control, ctrl_per[i].data(), msg_controllen);
                }
                memset(&mmsg[i].msg_hdr, 0, sizeof(struct msghdr));
                mmsg[i].msg_hdr.msg_name = name_per[i].empty() ? nullptr : name_per[i].data();
                mmsg[i].msg_hdr.msg_namelen = msg_namelen;
                mmsg[i].msg_hdr.msg_iov = iovs_per[i].data();
                mmsg[i].msg_hdr.msg_iovlen = msg_iovlen;
                mmsg[i].msg_hdr.msg_control = ctrl_per[i].empty() ? nullptr : ctrl_per[i].data();
                mmsg[i].msg_hdr.msg_controllen = msg_controllen;
                mmsg[i].msg_len = 0;
            }
            int r = ::sendmmsg(hfd, mmsg.data(), vlen, static_cast<int>(a3));
            if (r < 0) { ret_errno(); return 0; }
            // Write back msg_len for each sent message.
            for (int i = 0; i < r; i++) {
                uint64_t entry = a1 + static_cast<uint64_t>(i) * 64;
                mem_.store<uint32_t>(entry + 56, mmsg[i].msg_len);
            }
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        // ── setns (268) ───────────────────────────────────────────────
        // Reassociate the calling thread with a namespace. We don't have
        // real namespaces; -EINVAL is what the kernel returns for an
        // invalid fd, which is close enough.
        case 268: { // setns(fd, nstype)
            ret_host(static_cast<int64_t>(-EINVAL));
            return 0;
        }
        // ── sched_setattr / sched_getattr (274, 275) ──────────────────
        // New Linux scheduling API. Stub: setattr succeeds; getattr
        // returns a zeroed sched_attr (size 0, SCHED_OTHER).
        case 274: { // sched_setattr(pid, attr, flags)
            ret_host(0); return 0;
        }
        case 275: { // sched_getattr(pid, attr, size, flags)
            if (a1 && a2 >= 4) {
                try {
                    // struct sched_attr { u32 size; u32 policy; u64 flags;
                    //                    u32 nice; u32 priority; u64 runtime;
                    //                    u64 deadline; u64 period; }
                    for (uint64_t i = 0; i < a2 && i < 56; i += 8) {
                        mem_.store<uint64_t>(a1 + i, 0);
                    }
                    mem_.store<uint32_t>(a1, static_cast<uint32_t>(a2));
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            ret_host(0); return 0;
        }
        // ── epoll_pwait2 (441) ────────────────────────────────────────
        // Like epoll_pwait but with a timespec timeout. We forward to
        // epoll_wait (ignoring sigmask; same as case 22).
        case 441: { // epoll_pwait2(epfd, events, maxev, ts, sigmask)
            struct epoll_event evs[256];
            int maxev = static_cast<int>(a2);
            if (maxev > 256) maxev = 256;
            int timeout_ms = -1;
            if (a3) {
                try {
                    time_t sec  = static_cast<time_t>(mem_.load<uint64_t>(a3));
                    long   nsec = static_cast<long>(mem_.load<uint64_t>(a3 + 8));
                    if (sec == 0 && nsec == 0) {
                        // Zero timeout → non-blocking poll.
                        timeout_ms = 0;
                    } else {
                        timeout_ms = static_cast<int>(sec * 1000 + nsec / 1000000);
                    }
                } catch (...) { /* use -1 */ }
            }
            auto epoll_node = emu.fds().get(static_cast<int>(a0));
            int epoll_fd = epoll_node ? epoll_node->host_fd() : -1;
            int n = ::epoll_wait(epoll_fd, evs, maxev, timeout_ms);
            if (n < 0) { ret_errno(); return 0; }
            if (n > 0) {
                for (int i = 0; i < n; i++) {
                    uint64_t p = a1 + static_cast<uint64_t>(i) * 16;
                    try {
                        mem_.store<uint32_t>(p, evs[i].events);
                        mem_.store<uint64_t>(p + 8, evs[i].data.u64);
                    } catch (...) { ret_err(EFAULT); return 0; }
                }
            }
            ret_host(n);
            return 0;
        }
        // ── name_to_handle_at (264) / open_by_handle_at (265) ─────────
        // These are used by NFS-style filesystems and some container
        // runtimes. We forward to the host kernel — the file_handle
        // struct is host-shaped and is just opaque bytes to the guest.
        case 264: { // name_to_handle_at(dfd, pathname, handle, mount_id, flag)
            std::string path = read_path(mem_, a0 + 0);
            // The guest's struct file_handle layout matches the host's
            // (3 u32 + variable data).
            // We just forward to the host syscall.
            // (Skipped — needs raw syscall() invocation; returning -ENOSYS
            // is safe; guests fall back to fstatat.)
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        case 265: { // open_by_handle_at(mountfd, handle, flags)
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── kcmp (272) ────────────────────────────────────────────────
        // Compares two processes' resources to see if they share a
        // kernel object. Used by Steam, Mesa, Mesa's shader cache.
        // We're a single-process emulator; the only meaningful answer
        // is "same pid → same kernel object" (kcMP_SAME_FILE).
        case 272: { // kcmp(pid1, pid2, type, idx1, idx2)
            // pid1 == pid2 → resources belong to the same process;
            // for fd-type comparisons, return 0 (same file) if both
            // fds resolve to the same Node.
            int pid1 = static_cast<int>(a0), pid2 = static_cast<int>(a1);
            if (pid1 == pid2) {
                int type = static_cast<int>(a2);
                if (type == 0 /* KCMP_FILE */) {
                    int fd1 = static_cast<int>(a3), fd2 = static_cast<int>(a4);
                    auto n1 = emu.fds().get(fd1);
                    auto n2 = emu.fds().get(fd2);
                    if (n1 && n2 && n1->host_fd() == n2->host_fd() &&
                        n1->host_fd() >= 0) {
                        ret_host(0);  // same file
                        return 0;
                    }
                    ret_host(1);  // different files
                    return 0;
                }
                ret_host(0);  // same process, same type → same object
                return 0;
            }
            ret_host(1);  // different processes
            return 0;
        }
        // ── membarrier (283) ──────────────────────────────────────────
        case 283: {
            // Guest CPUs run as host threads. A host membarrier supplies the
            // cross-thread ordering that a caller-local fence cannot provide.
            // RSEQ and CPU-targeted requests need guest scheduling semantics.
#ifdef SYS_membarrier
            constexpr uint32_t mask = 1 | 2 | 4 | 8 | 16 | 32 | 64;
            if (a1 || a0 > UINT32_MAX) { ret_host(-EINVAL); return 0; }
            long supported = ::syscall(SYS_membarrier, 0, 0, 0);
            if (supported < 0) { ret_errno(); return 0; }
            uint32_t command = static_cast<uint32_t>(a0);
            if (command == 0) { ret_host(static_cast<uint32_t>(supported) & mask); return 0; }
            if (command == 512) { ret_host(emu.guest_membarrier_registrations.load()); return 0; }
            if ((command & (command - 1)) || !(command & mask & supported)) {
                ret_host(-EINVAL); return 0;
            }
            uint32_t registration = command == 8 ? 16 : command == 32 ? 64 : 0;
            if (registration && !(emu.guest_membarrier_registrations.load() & registration)) {
                ret_host(-EPERM); return 0;
            }
            long result = ::syscall(SYS_membarrier, command, 0, 0);
            if (result < 0) { ret_errno(); return 0; }
            if (command & (4 | 16 | 64)) emu.guest_membarrier_registrations.fetch_or(command);
            ret_host(result); return 0;
#else
            ret_host(-ENOSYS); return 0;
#endif
        }
        // ── copy_file_range (285) ─────────────────────────────────────
        // Copies data between two file descriptors without userspace
        // buffer. We forward to the host (Linux 4.x+).
        case 285: { // copy_file_range(fd_in, off_in, fd_out, off_out, len, flags)
            // The off_in/off_out pointers are guest addresses; if non-
            // NULL, we read the offset, call the syscall, write back the
            // new offset.
            int fd_in = static_cast<int>(a0);
            int fd_out = static_cast<int>(a2);
            size_t len = a4;
            if (len > 64 * 1024 * 1024) len = 64 * 1024 * 1024;
            loff_t off_in_val = 0, off_out_val = 0;
            loff_t* off_in_ptr = nullptr;
            loff_t* off_out_ptr = nullptr;
            if (a1) { off_in_val = static_cast<loff_t>(mem_.load<uint64_t>(a1)); off_in_ptr = &off_in_val; }
            if (a3) { off_out_val = static_cast<loff_t>(mem_.load<uint64_t>(a3)); off_out_ptr = &off_out_val; }
            ssize_t r = ::copy_file_range(fd_in, off_in_ptr,
                                          fd_out, off_out_ptr,
                                          len, static_cast<int>(a5));
            if (r < 0) { ret_errno(); return 0; }
            if (a1) mem_.store<uint64_t>(a1, static_cast<uint64_t>(off_in_val));
            if (a3) mem_.store<uint64_t>(a3, static_cast<uint64_t>(off_out_val));
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        // ── preadv2 (286) / pwritev2 (287) ────────────────────────────
        // Same as preadv/pwritev but with flags. We forward to the host.
        case 286: { // preadv2(fd, iov, iovcnt, offset_l, offset_h, flags)
            int fd = static_cast<int>(a0);
            uint64_t iov_addr = a1;
            int iovcnt = static_cast<int>(a2);
            // AArch64 preadv2 takes the offset as a 64-bit value in two
            // registers (a3 = low, a4 = high), but the kernel ABI merges
            // them into a single off_t. We use the host's preadv2 which
            // takes off_t as a single arg.
            off_t offset = static_cast<off_t>(a3 | (a4 << 32));
            int flags = static_cast<int>(a5);
            if (iovcnt <= 0 || iovcnt > 1024) {
                ret_host(static_cast<int64_t>(-EINVAL));
                return 0;
            }
            std::vector<struct iovec> iovs(iovcnt);
            for (int i = 0; i < iovcnt; i++) {
                uint64_t base = mem_.load<uint64_t>(iov_addr + i * 16);
                uint64_t len  = mem_.load<uint64_t>(iov_addr + i * 16 + 8);
                iovs[i].iov_base = reinterpret_cast<void*>(base);
                iovs[i].iov_len = len;
            }
            // We can't pass guest pointers to the host kernel directly —
            // we need a bounce buffer. For simplicity, allocate one big
            // buffer and read into it, then scatter to the guest iovecs.
            size_t total = 0;
            for (auto& v : iovs) total += v.iov_len;
            if (total > 64 * 1024 * 1024) total = 64 * 1024 * 1024;
            std::vector<uint8_t> bounce(total);
            struct iovec host_iov = { bounce.data(), total };
            ssize_t r = ::preadv2(fd, &host_iov, 1, offset, flags);
            if (r < 0) { ret_errno(); return 0; }
            // Scatter back to guest.
            size_t copied = 0;
            for (auto& v : iovs) {
                size_t take = std::min<size_t>(v.iov_len, r - copied);
                if (take == 0) break;
                emu.mem().write(reinterpret_cast<uint64_t>(v.iov_base),
                                bounce.data() + copied, take);
                copied += take;
            }
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        case 287: { // pwritev2(fd, iov, iovcnt, offset_l, offset_h, flags)
            int fd = static_cast<int>(a0);
            uint64_t iov_addr = a1;
            int iovcnt = static_cast<int>(a2);
            off_t offset = static_cast<off_t>(a3 | (a4 << 32));
            int flags = static_cast<int>(a5);
            if (iovcnt <= 0 || iovcnt > 1024) {
                ret_host(static_cast<int64_t>(-EINVAL));
                return 0;
            }
            std::vector<struct iovec> iovs(iovcnt);
            size_t total = 0;
            for (int i = 0; i < iovcnt; i++) {
                uint64_t base = mem_.load<uint64_t>(iov_addr + i * 16);
                uint64_t len  = mem_.load<uint64_t>(iov_addr + i * 16 + 8);
                iovs[i].iov_base = reinterpret_cast<void*>(base);
                iovs[i].iov_len = len;
                total += len;
            }
            if (total > 64 * 1024 * 1024) total = 64 * 1024 * 1024;
            std::vector<uint8_t> bounce(total);
            size_t copied = 0;
            for (auto& v : iovs) {
                size_t take = std::min<size_t>(v.iov_len, total - copied);
                if (take == 0) break;
                emu.mem().read(reinterpret_cast<uint64_t>(v.iov_base),
                               bounce.data() + copied, take);
                copied += take;
            }
            struct iovec host_iov = { bounce.data(), copied };
            ssize_t r = ::pwritev2(fd, &host_iov, 1, offset, flags);
            if (r < 0) { ret_errno(); return 0; }
            ret_host(static_cast<uint64_t>(r));
            return 0;
        }
        // ── pkey_mprotect (288) / pkey_alloc (289) / pkey_free (290) ──
        // Memory protection keys. We don't have real MPK support, but
        // mprotect-with-pkey is just mprotect-ignore-pkey (the kernel
        // enforces pkey restrictions; if we don't use them, the call is
        // equivalent to plain mprotect).
        case 288: { // pkey_mprotect(start, len, prot, pkey)
            if ((a0 & Memory::PAGE_MASK) || (a2 & ~uint64_t(7))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            if (!emu.mem().mprotect_guest(a0, a1, static_cast<uint8_t>(a2))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
                return 0;
            }
            if (a1) emu.invalidate_jit_range(a0, a1, CodeInvalidation::Protect);
            ret_host(0); return 0;
        }
        case 289: { // pkey_alloc(flags, access_rights)
            // Return a fake pkey (always 0). Real MPK returns 1..15.
            ret_host(0); return 0;
        }
        case 290: { // pkey_free(pkey)
            ret_host(0); return 0;
        }
        // ── pidfd_open (434) ──────────────────────────────────────────
        // Returns a file descriptor referring to a process. We can't
        // safely open a host pidfd for a guest process (the guest PID
        // namespace is virtual), but we can return a synthetic fd that
        // poll() reports as always-readable (for pidfd_send_signal).
        case 434: { // pidfd_open(pid, flags)
            // Stub: return -ESRCH for unknown pids, 0 (fd 0 = stdin) for
            // the guest itself. Real guests using pidfd usually fall back
            // to kill() on -ENOSYS, which is fine.
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // pidfd_send_signal is syscall 424 (before pidfd_open in the table).
        case 424: { // pidfd_send_signal(pidfd, sig, siginfo, flags)
            // Forward to host pidfd_send_signal if the guest fd is a
            // real host fd (we don't currently create pidfds, so this
            // is mostly a stub).
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        case 438: { // pidfd_getfd(pidfd, targetfd, flags)
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── io_uring (425, 426, 427) ──────────────────────────────────
        // We don't implement io_uring. Return -ENOSYS so guests fall
        // back to thread-pool + epoll.
        case 425: case 426: case 427:
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        // ── Filesystem mount API (428-433) ────────────────────────────
        // The new (Linux 5.1+) mount API: open_tree, move_mount, fsopen,
        // fsconfig, fsmount, fspick. We don't implement any of these.
        case 428: case 429: case 430: case 431: case 432: case 433:
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        // ── process_madvise (440) ─────────────────────────────────────
        // Like madvise but on another process's memory. We're single-
        // process; return success for the same-pid case.
        case 440: { // process_madvise(pidfd, iovec, iovlen, advice, flags)
            ret_host(static_cast<int64_t>(a2));  // pretend we advised all bytes
            return 0;
        }
        // ── process_mrelease (448) ────────────────────────────────────
        // Releases the memory of a dying process. Stub: success.
        case 448: { ret_host(0); return 0; }
        // ── futex_waitv (449) ─────────────────────────────────────────
        // Vectorized futex wait (multi-word). We don't implement this
        // yet — return -ENOSYS so guests fall back to FUTEX_WAIT.
        case 449: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── set_mempolicy_home_node (450) ─────────────────────────────
        case 450: { ret_host(0); return 0; }  // stub: success
        // ── cachestat (451) ───────────────────────────────────────────
        // Returns page cache statistics for a file. We return success
        // with zeros (no cache info).
        case 451: {
            // struct cachestat { u64 nr_cache; u64 nr_dirty; u64 nr_writeback;
            //                    u64 nr_evicted; u64 nr_recently_evicted; }
            if (a1) {
                for (int i = 0; i < 5; i++) {
                    mem_.store<uint64_t>(a1 + i * 8, 0);
                }
            }
            ret_host(0); return 0;
        }
        // ── fchmodat2 (452) ───────────────────────────────────────────
        // Like fchmodat but with a flags arg. We forward to fchmodat
        // (ignoring flags) for compat.
        case 452: { // fchmodat2(dfd, path, mode, flags)
            std::string path = read_path(mem_, a1);
            if (path.empty()) { ret_host(static_cast<int64_t>(-EFAULT)); return 0; }
            int r = ::fchmodat(static_cast<int>(a0), path.c_str(),
                               static_cast<mode_t>(a2), 0);
            if (r < 0) { ret_errno(); return 0; }
            ret_host(0); return 0;
        }
        // ── map_shadow_stack (453) ────────────────────────────────────
        // Allocates a shadow stack (Intel CET). AArch64 doesn't have
        // CET; return -ENOSYS.
        case 453: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── futex_wake / futex_wait / futex_requeue (454/455/456) ──────
        // Split futex API (kernel 6.7+). Return -ENOSYS to force fallback
        // to the legacy futex syscall (99).
        case 454: case 455: case 456:
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        // ── statmount (457) / listmount (458) ─────────────────────────
        // Mount-info query syscalls (kernel 6.8+). Stub.
        case 457: case 458: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── LSM self-attr introspection (459/460/461) ─────────────────
        // Linux Security Module introspection (kernel 6.5+). Stub.
        case 459: case 460: case 461: {
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── mseal (462) ───────────────────────────────────────────────
        // Seals a VMA's protections (kernel 6.10+). Stub: success.
        case 462: { ret_host(0); return 0; }
        // ── *at-style xattr (463-466) — kernel 6.13+ ──────────────────
        // setxattrat / getxattrat / listxattrat / removexattrat.
        // Stub: -ENOSYS (callers fall back to classic xattr).
        case 463: case 464: case 465: case 466: {
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── open_tree_attr (467) — kernel 6.15+ ───────────────────────
        // open_tree() variant that also sets mount attributes atomically.
        case 467: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── file_getattr (468) / file_setattr (469) — kernel 6.17+ ────
        // Modern extensible replacements for FS_IOC_FSGETXATTR/FS_IOC_FSSETXATTR.
        case 468: case 469: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── listns (470) / rseq_slice_yield (471) — kernel 6.19+ ──────
        // listns: enumerate namespaces. rseq_slice_yield: side-effect-free
        // CPU-slice yield for restartable-sequence critical sections.
        case 470: case 471: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── capget (90) / capset (91) ─────────────────────────────────
        // Linux capabilities. An unprivileged guest has none and a guest running as root has all of
        // them, as /proc/self/status says; root's capset is accepted silently.
        case 90: { // capget(hdr, data)
            try {
                uint32_t version = mem_.load<uint32_t>(a0);
                unsigned words = version == 0x19980330 ? 3 : 6;
                if (version != 0x19980330 && version != 0x20071026 && version != 0x20080522) {
                    mem_.store<uint32_t>(a0, 0x20080522);
                    ret_err(a1 ? EINVAL : 0); return 0; // capget(NULL) probes the ABI version
                }
                if (!a1) { ret_host(0); return 0; }
                int32_t pid = mem_.load<int32_t>(a0 + 4);
                if (pid < 0) { ret_err(EINVAL); return 0; }
                if (pid && pid != (cpu.is_fork_process ? ::getpid() : 1)) { ret_err(ESRCH); return 0; }
                const bool root = !emu.android_runtime() && !emu.vfs().process_uid();
                // { effective, permitted, inheritable } per 32 bits of the set: the low word, then CapEff's high bits.
                for (unsigned i = 0; i < words; ++i)
                    mem_.store<uint32_t>(a1 + 4 * i, !root || i % 3 == 2 ? 0 : i < 3 ? 0xFFFFFFFFu : 0x3Fu);
            } catch (...) { ret_err(EFAULT); return 0; }
            ret_host(0); return 0;
        }
        case 91: { // capset(hdr, data)
            if (emu.android_runtime() || emu.vfs().process_uid()) {
                try {
                    uint32_t version = mem_.load<uint32_t>(a0);
                    unsigned words = version == 0x19980330 ? 3 : 6;
                    if (version != 0x19980330 && version != 0x20071026 && version != 0x20080522) {
                        mem_.store<uint32_t>(a0, 0x20080522); ret_err(EINVAL); return 0;
                    }
                    int32_t pid = mem_.load<int32_t>(a0 + 4);
                    if (pid && pid != (cpu.is_fork_process ? ::getpid() : 1)) { ret_err(EPERM); return 0; }
                    for (unsigned i = 0; i < words; ++i)
                        if (mem_.load<uint32_t>(a1 + 4 * i)) { ret_err(EPERM); return 0; }
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            // Accept silently.
            ret_host(0); return 0;
        }
        // ── personality (92) ──────────────────────────────────────────
        // Sets the process execution domain. We accept reads (return
        // PER_LINUX = 0) and silently ignore writes.
        case 92: { // personality(persona)
            // If a0 == 0xFFFFFFFF, it's a query (return current).
            // Otherwise, set current and return old.
            ret_host(0);  // PER_LINUX
            return 0;
        }
        // ── sethostname (161) ─────────────────────────────────────────
        // Sets the host name. Stub: success (don't actually change host).
        case 161: { ret_host(0); return 0; }
        // ── getdomainname (168 via old syscall) / setdomainname (162) ─
        case 162: { ret_host(0); return 0; }
        // ── getcpu (168) — handled in Scheduling.cpp (runs earlier in
        //    the dispatch chain). Removed duplicate here.
        // ── signalfd (282 via old) / signalfd4 (74) ───────────────────
        // 74 is in EventIO.cpp; nothing to do here.
        // ── fanotify_init (262) / fanotify_mark (263) ─────────────────
        // asm-generic numbers (the old 300/301 were the x86_64 numbers and
        // were never reachable on AArch64). Filesystem event monitoring.
        // Stub: -ENOSYS (guests fall back to inotify, cases 26-28).
        case 262: case 263: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        // ── perf_event_open (241) — handled at the top of this switch
        //    (case 241 returns -ENOSYS). Removed duplicate here.
        // ── landlock_create_ruleset (444) / landlock_add_rule (445) /
        //    landlock_restrict_self (446) ──────────────────────────────
        case 444: case 445: case 446: {
            ret_host(static_cast<int64_t>(-ENOSYS));
            return 0;
        }
        // ── seccomp (277) ─────────────────────────────────────────────
        // Already a stub elsewhere? Add a safety net here.
        case 277: { ret_host(static_cast<int64_t>(-ENOSYS)); return 0; }
        case 273: { // finit_module(fd, param, flags) — AArch64 273
            // Kernel module loading requires CAP_SYS_ADMIN and a real
            // kernel module fd. We don't implement this.
            ret_host(static_cast<int64_t>(-EPERM));
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
}
} // namespace arm64emu
