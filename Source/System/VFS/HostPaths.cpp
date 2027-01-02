// HostPaths.cpp — host passthrough + BIFROST_ROOT path remap.
//
// If BIFROST_ROOT is set in the environment, guest absolute paths
// starting with "/" (except /proc and /dev) are remapped to
// "$BIFROST_ROOT/<path>". This lets the user sandbox guest file I/O to a
// specific directory. What the emulator doesn't serve itself below /proc and
// /dev is the host's, under a name that can't lead anywhere else
// (contained_path, open_device).
//
// If BIFROST_ROOT is not set, the path is passed through to the host
// openat() unchanged.
#include "System/Core/BlockingSyscall.hpp"
#include "System/VFS/VFS.hpp"
#include "System/VFS/Nodes/HostNode.hpp"
#include "System/VFS/Nodes/TerminalIoctls.hpp"  // shared ioctl dispatch
#include "System/VFS/Nodes/InterfaceIoctls.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Loader/RootfsDiscovery.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <mutex>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sched.h>
#include <termios.h>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <linux/openat2.h>
#include <linux/sync_file.h>
#endif
namespace arm64emu::yggdrasil {
// File-local helpers defined below (order matters for single-pass use).
static std::string sandbox_root_str();
static bool have_openat2();
static bool dirfd_confined(int host_dirfd);
static std::string contained_path(const std::string& root, const std::string& guest_path);
static int readonly_open(int host_dirfd, const std::string& path, int flags);
// ── Sandboxed open (openat2 RESOLVE_IN_ROOT) ──────────────────────────
// The lexical `..` normalization in map_guest_path stops "../.." walks,
// but host openat() still FOLLOWS symlinks: a guest symlink inside
// BIFROST_ROOT pointing at /etc/passwd escaped the sandbox (read, write,
// and execve). openat2(RESOLVE_IN_ROOT) confines the ENTIRE resolution —
// "..", absolute symlinks, and absolute components — under a root fd,
// which is strictly stronger than chroot (chroot does not confine
// symlink targets either). Verified: escaping trailing symlink fails
// with ENOENT under IN_ROOT (ELOOP with O_NOFOLLOW).
#ifndef SYS_openat2
// Ancient libc without the openat2 number: every confined open falls
// back to plain openat (documented degradation, same as before).
static constexpr long kNoOpenat2 = -1;
#else
static constexpr long kNoOpenat2 = 0;  // (unused; keeps -Wunused off)
#endif
static bool have_openat2() {
#ifdef SYS_openat2
    // Probe once, race-free: openat2 exists since Linux 5.6; old kernels
    // return ENOSYS. (A plain static here would be a data race across
    // syscall threads.)
    static std::once_flag flag;
    static bool avail = false;
    std::call_once(flag, [] {
        int se = errno;  // preserve: probe clobbers errno either way
        struct open_how probe {};
        probe.flags = O_RDONLY;
        probe.resolve = RESOLVE_IN_ROOT;
        long r = syscall(SYS_openat2, AT_FDCWD, ".", &probe, sizeof(probe));
        if (r >= 0) {
            ::close(static_cast<int>(r));
            avail = true;
        } else {
            // ENOSYS = no openat2. Any other outcome (or success) means
            // the number exists (a lookup error just reflects host cwd).
            avail = (errno != ENOSYS);
        }
        errno = se;
    });
    return avail;
#else
    (void)kNoOpenat2;
    return false;
#endif
}
// Cached O_RDONLY|O_DIRECTORY fd for a sandbox root, so confined opens
// don't pay open+close per call. Reopened if the root changes (tests
// setenv a scratch root). Mutex-guarded: syscalls run on threads.
// Takes the wanted root explicitly so callers snapshot getenv() once.
static int sandbox_root_fd(const std::string& want) {
    static std::mutex mu;
    static std::string cached_path;
    static int cached_fd = -1;
    std::lock_guard<std::mutex> g(mu);
    if (!want.empty() && want == cached_path) return cached_fd;
    // Root changed (or first use): intentionally LEAK the old fd instead
    // of closing it. A concurrent in-flight openat2 may still be using
    // it; closing under it would recycle the number into a wrong-root
    // operation (or EBADF). Roots change ~never outside tests, so one
    // leaked fd per change. Failures are NOT cached: a transient error
    // retries next call instead of sticking permanently.
    if (!want.empty()) {
        int fd = ::open(want.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            cached_path = want;
            cached_fd = fd;
            return fd;
        }
    }
    return -1;
}
// Canonical (symlink-free) form of the cached root for prefix checks.
// Cached under the same mutex; empty when unresolvable.
static std::string sandbox_root_canonical() {
    static std::mutex mu;
    static std::string cached_path;
    static std::string cached_canon;
    std::string want = sandbox_root_str();
    std::lock_guard<std::mutex> g(mu);
    if (want == cached_path) return cached_canon;
    cached_path = want;
    cached_canon.clear();
    if (!want.empty()) {
        char resolved[PATH_MAX];
        if (::realpath(want.c_str(), resolved)) cached_canon = resolved;
    }
    return cached_canon;
}
// Android apps don't talk to the X server, so for them this is a path like any other.
static std::atomic<bool> g_android_guest{false};
void Yggdrasil::set_android_guest() { g_android_guest.store(true, std::memory_order_relaxed); }
bool Yggdrasil::android_guest() { return g_android_guest.load(std::memory_order_relaxed); }
static bool is_xauthority(const std::string& guest_path) {
    const char* xauth = getenv("XAUTHORITY");
    return xauth && xauth[0] == '/' && guest_path == xauth && !Yggdrasil::android_guest();
}
// True when `guest_path` is subject to sandbox confinement under `root`:
// the path is absolute and not one of the passthrough carve-outs (/proc,
// /dev except /dev/socket, exact-$XAUTHORITY). Must stay in sync with
// map_guest_path below.
// Takes the root explicitly so callers snapshot getenv() once.
static bool uses_sandbox(const std::string& root,
                         const std::string& requested) {
    if (root.empty()) return false;
    const std::string guest_path = contained_path(root, requested);
    if (guest_path.empty() || guest_path[0] != '/') return false;
    auto is_under = [](const std::string& p, const char* base) {
        size_t n = std::strlen(base);
        return p.compare(0, n, base) == 0 &&
               (p.size() == n || p[n] == '/');
    };
    if (is_under(guest_path, "/proc")) return false;
    // /dev/socket holds Android init-style service sockets (logdw, ...):
    // they belong to the guest root, unlike host /dev devices.
    if (is_under(guest_path, "/dev") && !is_under(guest_path, "/dev/socket"))
        return false;
    return !is_xauthority(guest_path);
}
#ifdef SYS_openat2
// openat's arguments as an openat2 request below a directory. openat ignores unknown flags, a mode without a file to
// create, and most flags beside O_PATH; openat2 answers EINVAL to them (build_open_how and build_open_flags in Linux's
// fs/open.c), so they are dropped here as the kernel does for openat.
static struct open_how rooted_open_how(int flags, mode_t mode) {
    constexpr int create = O_CREAT | (O_TMPFILE & ~O_DIRECTORY);
    constexpr int known = O_ACCMODE | create | O_EXCL | O_NOCTTY | O_TRUNC | O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC |
                          O_ASYNC | O_DIRECT | O_LARGEFILE | O_DIRECTORY | O_NOFOLLOW | O_NOATIME | O_CLOEXEC | O_PATH;
    flags &= known;
    if (flags & O_PATH) flags &= O_DIRECTORY | O_NOFOLLOW | O_PATH | O_CLOEXEC;
    struct open_how how {};
    how.flags = static_cast<__u64>(flags);
    how.mode = (flags & create) ? static_cast<__u64>(mode & 07777) : 0;
    how.resolve = RESOLVE_IN_ROOT;
    return how;
}
// EAGAIN: while the kernel followed a "..", a rename or mount anywhere on the machine kept it from being sure that the
// path stayed inside. openat2(2) says to try again.
static int open_in_root(int dirfd, const char* path, const struct open_how& how) {
    int fd = -1;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        fd = static_cast<int>(::syscall(SYS_openat2, dirfd, path, &how, sizeof(how)));
        if (fd >= 0 || errno != EAGAIN) break;
        if (attempt >= 10) ::sched_yield();
    }
    return fd;
}
// A path relative to a directory inside the sandbox. Nearly all stay below it. One that climbs above it with "..", or meets an
// absolute link, is looked up again from the sandbox's root: with the directory itself as the root, ".." would stop there.
static int open_below_or_in_root(int host_dirfd, const std::string& relpath, struct open_how how) {
    how.resolve = RESOLVE_BENEATH;
    const int fd = open_in_root(host_dirfd, relpath.c_str(), how);
    if (fd >= 0 || errno != EXDEV) return fd;
    const std::string canonical = sandbox_root_canonical();
    const int rootfd = sandbox_root_fd(sandbox_root_str());
    char where[PATH_MAX];
    if (host_dirfd == AT_FDCWD) {
        if (!::getcwd(where, sizeof(where))) return -1;
    } else {
        const ssize_t size = ::readlink(Yggdrasil::proc_fd_path(host_dirfd).c_str(), where, sizeof(where) - 1);
        if (size < 0) return -1;
        where[size] = 0;
    }
    if (rootfd < 0 || canonical.empty() || !Yggdrasil::path_inside_root(where)) { errno = ENOENT; return -1; }
    std::string path = canonical == "/" ? where : std::string(where).substr(canonical.size());
    path.erase(0, path.find_first_not_of('/'));
    how.resolve = RESOLVE_IN_ROOT;
    return open_in_root(rootfd, (path.empty() ? relpath : path + "/" + relpath).c_str(), how);
}
#endif
// Confined open of an already-remapped absolute host path that is known
// to sit under `root` (the BIFROST_ROOT value the caller snapshotted).
// Strips the root prefix and resolves the remainder under the cached
// root fd with RESOLVE_IN_ROOT. Falls back to plain openat when openat2
// or the root fd is unavailable.
static int open_rooted(const std::string& root, const std::string& host_path,
                       int flags, mode_t mode) {
    std::string rel = host_path.size() > root.size()
                          ? host_path.substr(root.size())
                          : std::string();
    // host_path = root + norm, norm starts with '/' (or is empty for "/").
    while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    if (rel.empty()) rel = ".";
    int rootfd = sandbox_root_fd(root);
    if (rootfd >= 0 && have_openat2()) {
#ifdef SYS_openat2
        struct open_how how = rooted_open_how(flags, mode);
        int fd = open_in_root(rootfd, rel.c_str(), how);
        if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    }
    if (rootfd < 0) {
        // Root configured but unopenable (deleted? perms?): fail CLOSED.
        // Falling back to plain openat here would resolve the remapped
        // absolute path with symlink-following and no confinement.
        errno = ENOENT;
        return -1;
    }
    // No openat2 on this kernel: textual confinement only (symlinks may
    // still escape — documented degradation, same as before this change).
    return ::openat(AT_FDCWD, host_path.c_str(), flags, mode);
}
// Snapshot $BIFROST_ROOT with trailing slashes stripped ("" when unset).
// Callers snapshot once per syscall so the root can't change mid-call.
static std::string sandbox_root_str() {
    const char* r = getenv("BIFROST_ROOT");
    if (!r || !r[0]) return std::string();
    std::string root(r);
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    return root;
}
// True for /proc/<digits>... (any numeric PID dir, including bare
// "/proc/1234"). The guest's own PID (1 in the PID-1 model) canonicalizes to
// /proc/self; procfs only serves /proc/self/*, and anything else fell
// through to the HOST proc table (other PIDs' environ/maps/mem!).
static bool is_numeric_proc_pid(const std::string& p) {
    if (p.compare(0, 6, "/proc/") != 0) return false;
    size_t i = 6, n = p.size();
    if (i >= n) return false;
    while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    if (i == 6) return false;  // "self", "sys", ... — not numeric
    return i == n || p[i] == '/';
}
// Lexically normalize "." and ".." (chroot-style: ".." at the root stays at
// the root). Without this, a guest path of "/../../etc/passwd" produced
// "$ROOT/../../etc/passwd" and read a host file outside the sandbox. The
// result starts with '/' or is empty (for "/" or an all-"." path).
static std::string lexical_normalize(const std::string& guest_path) {
    std::string norm;
    size_t i = 0;
    while (i < guest_path.size()) {
        size_t j = guest_path.find('/', i);
        if (j == std::string::npos) j = guest_path.size();
        std::string comp = guest_path.substr(i, j - i);
        if (comp.empty() || comp == ".") {
            // no-op
        } else if (comp == "..") {
            size_t slash = norm.rfind('/');
            if (slash == std::string::npos) norm.clear();
            else norm.erase(slash);
        } else {
            norm += '/';
            norm += comp;
        }
        i = j + 1;
    }
    return norm;
}
static const FdTable* g_guest_descriptors = nullptr;
void Yggdrasil::set_guest_descriptors(const FdTable* fds) { g_guest_descriptors = fds; }
// A guest path below /proc or /dev is the host's own, so the name must not lead out again: this is the same path without ".." and
// without procfs's links to a folder (root, cwd, a descriptor), as Linux walks them. It can end up anywhere in the guest's tree.
// Empty where the guest has no such file. Any other path comes back as it is.
static std::string contained_path(const std::string& root, const std::string& guest_path) {
    if (root.empty() || (guest_path.compare(0, 5, "/proc") != 0 && guest_path.compare(0, 4, "/dev") != 0)) return guest_path;
    std::vector<std::string> at;
    const auto enter = [&at](const std::string& path) {
        at.clear();
        for (size_t i = 0, j; i < path.size(); i = j + 1) {
            j = std::min(path.find('/', i), path.size());
            if (j > i) at.push_back(path.substr(i, j - i));
        }
    };
    for (size_t i = 0, j; i < guest_path.size(); i = j + 1) {
        j = std::min(guest_path.find('/', i), guest_path.size());
        const std::string name = guest_path.substr(i, j - i);
        const bool last = guest_path.find_first_not_of('/', j) == std::string::npos;
        if (name.empty() || name == ".") continue;
        if (name == "..") { if (!at.empty()) at.pop_back(); continue; }
        at.push_back(name);
        if (at[0] == "dev" && at.size() == 2) {
            static constexpr std::string_view kStandard[] = {"stdin", "stdout", "stderr"};
            const auto standard = std::find(std::begin(kStandard), std::end(kStandard), name);
            if (name == "fd") enter("/proc/self/fd");
            else if (standard != std::end(kStandard)) enter("/proc/self/fd/" + std::to_string(standard - std::begin(kStandard)));
        }
        // /proc/self, /proc/thread-self and /proc/self/task/<tid> hold the same files.
        const size_t files = at.size() < 3 || at[0] != "proc" || (at[1] != "self" && at[1] != "thread-self") ? 0
                             : at.size() > 4 && at[2] == "task" ? 4 : 2;
        if (!files || at.size() <= files) continue;
        if (at[files] == "mem") return {};
        if (at[files] == "root") { at.clear(); continue; }
        if (at[files] == "cwd") {
            char cwd[PATH_MAX];
            if (!::getcwd(cwd, sizeof(cwd)) || !Yggdrasil::path_inside_root(cwd)) return {};
            enter(Yggdrasil::guest_view_of_host_path(cwd));
        } else if (at[files] == "fd" && at.size() == files + 2) {
            // The number is the guest's.
            const std::string& number = at.back();
            if (number.size() > 9 || number.find_first_not_of("0123456789") != std::string::npos) return {};
            const auto node = g_guest_descriptors ? g_guest_descriptors->get(std::stoi(number)) : nullptr;
            if (!node || node->host_fd() < 0) return {};
            if (last) return Yggdrasil::proc_fd_path(node->host_fd());
            char folder[PATH_MAX];
            const ssize_t size = ::readlink(Yggdrasil::proc_fd_path(node->host_fd()).c_str(), folder, sizeof(folder) - 1);
            if (size <= 0) return {};
            folder[size] = 0;
            const std::string host = folder;
            if (Yggdrasil::path_inside_root(folder)) enter(Yggdrasil::guest_view_of_host_path(host));
            else if (host == "/dev" || host.compare(0, 5, "/dev/") == 0) enter(host);
            else return {};
        }
    }
    // An app reaches the PC's hardware through Bifrost alone. Any other device node, such as uinput, which types on the
    // desktop, a camera or another program's shared memory, is not there for it.
    if (Yggdrasil::android_guest() && at.size() > 1 && at[0] == "dev") {
        static constexpr std::string_view kDevices[] = {"null", "zero", "full", "random", "urandom", "tty", "ptmx", "pts", "socket"};
        if (std::find(std::begin(kDevices), std::end(kDevices), at[1]) == std::end(kDevices)) return {};
        if (at[1] == "pts" && at.size() > 2) {
            const bool number = at[2].size() < 5 && at[2].find_first_not_of("0123456789") == std::string::npos;
            if (!number || !own_terminals().contains(std::stoi(at[2]))) return {};
        }
    }
    std::string path;
    for (const std::string& name : at) path += "/" + name;
    return path.empty() ? "/" : path;
}
// Opens a host path below /dev. Anyone may put a link into /dev/shm, so the lookup stays below /dev.
static int open_device(const std::string& path, int flags, mode_t mode) {
#ifdef SYS_openat2
    static const int dev = ::open("/dev", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dev >= 0 && have_openat2()) {
        struct open_how how = rooted_open_how(flags, mode);
        how.resolve = RESOLVE_BENEATH;
        const int fd = open_in_root(dev, path.size() > 5 ? path.c_str() + 5 : ".", how);
        if (fd < 0 && errno == EXDEV) errno = ENOENT;
        return fd;
    }
#endif
    return ::openat(AT_FDCWD, path.c_str(), flags, mode);
}
static int open_passthrough(const std::string& root, const std::string& host_path, int flags, mode_t mode) {
    const bool device = host_path == "/dev" || host_path.compare(0, 5, "/dev/") == 0;
    return !root.empty() && device ? open_device(host_path, flags, mode) : ::openat(AT_FDCWD, host_path.c_str(), flags, mode);
}
// A name below a descriptor of a folder in /dev or /proc, as an absolute path; empty for any other.
static std::string anchored_path(int host_dirfd, const std::string& relative) {
    if (host_dirfd < 0 || relative.empty() || relative[0] == '/' || sandbox_root_str().empty()) return {};
    char folder[PATH_MAX];
    const ssize_t size = ::readlink(Yggdrasil::proc_fd_path(host_dirfd).c_str(), folder, sizeof(folder) - 1);
    if (size <= 0) return {};
    folder[size] = 0;
    std::string host = folder;
    if (Yggdrasil::path_inside_root(folder)) return {};
    for (const char* base : {"/dev", "/proc"})
        if (const size_t n = std::strlen(base); host.compare(0, n, base) == 0 && (host.size() == n || host[n] == '/'))
            return host + "/" + relative;
    return {};
}
// Helper: remap a guest path to a host path using BIFROST_ROOT.
// `root_override` ("" = read env): lets callers that already snapshotted
// the root pass it explicitly so map and open can't disagree under a
// concurrent host setenv (which in practice never happens — guest setenv
// is invisible and the suite sets up-front — but the plumbing is free).
std::string map_guest_path(const std::string& requested,
                           const char* root_override = nullptr) {
    const char* bifrost_root =
        root_override ? root_override : getenv("BIFROST_ROOT");
    if (!bifrost_root || !bifrost_root[0]) return requested;
    if (requested.empty() || requested[0] != '/') return requested;
    const std::string guest_path = contained_path(bifrost_root, requested);
    if (guest_path.empty()) return guest_path;
    // Virtual filesystems are not remapped. Match on a path boundary so
    // "/procedure" and "/device" are NOT mistaken for /proc and /dev
    // (a substr prefix test used to let those bypass the sandbox).
    auto is_under = [](const std::string& p, const char* base) {
        size_t n = std::strlen(base);
        return p.compare(0, n, base) == 0 &&
               (p.size() == n || p[n] == '/');
    };
    // Sandbox denial: numeric-PID proc paths (/proc/1234/...) and
    // /proc/self/mem never reach the host proc table. Unserved, they fell
    // through to HOST /proc — other processes' environ/maps/mem and the
    // emulator's own memory. "" turns into ENOENT naturally downstream
    // (openat("") fails), so no call-site changes are needed. /proc/self/*
    // otherwise keeps host passthrough (compat: task/fd/mountinfo).
    if (is_numeric_proc_pid(guest_path)) return std::string();
    if (is_under(guest_path, "/proc")) return guest_path;
    // Keep in sync with uses_sandbox(): /dev/socket maps into the root.
    if (is_under(guest_path, "/dev") && !is_under(guest_path, "/dev/socket"))
        return guest_path;
    // X11 clients need to read the host X auth cookie. If the guest opens
    // the exact path the host XAUTHORITY points at, pass it through
    // unchanged — it lives in the host session dir (e.g. /run/user/...),
    // outside the BIFROST_ROOT sandbox. Without this, xcb connects to the
    // X socket but the server rejects it with "Authorization required".
    if (is_xauthority(guest_path)) return guest_path;
    std::string root(bifrost_root);
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    return root + lexical_normalize(guest_path);  // empty for "/" (or all-"." paths)
}
// Static method exposed via Yggdrasil so syscall handlers don't need to
// friend HostPaths.cpp's free function.
std::string Yggdrasil::remap_path(const std::string& guest_path) {
    return map_guest_path(guest_path);
}
// ── Library overlay ──────────────────────────────────────────────────
// With no BIFROST_ROOT, guest absolute paths name host files, but the guest's
// libraries are AArch64 and sit in the default rootfs (RootfsDiscovery). A
// read-only access to a library path therefore resolves there, and only there:
// the host's /lib and /usr/lib hold x86-64 files that are never valid for the
// guest, and answering a miss with one (a host libGL.so.1 at /lib64) would stop
// the thunk stub from being offered. This is what lets a guest ld.so
// (--guest-ld) find its libraries and /etc/ld.so.cache without sandboxing the
// program. Only these paths are overlaid, never a write, and never while a
// sandbox is set. Resolution is confined under the rootfs (RESOLVE_IN_ROOT) so
// its absolute symlinks stay inside it.
static bool overlay_target(const std::string& guest_path, std::string& root,
                           std::string& host_path) {
    if (guest_path.empty() || guest_path[0] != '/') return false;
    if (!sandbox_root_str().empty()) return false;
    const std::string norm = lexical_normalize(guest_path);
    auto under = [&norm](const char* base) {
        const size_t n = std::strlen(base);
        return norm.compare(0, n, base) == 0 && (norm.size() == n || norm[n] == '/');
    };
    if (!(under("/lib") || under("/lib64") || under("/usr/lib") || under("/usr/lib64") ||
          norm == "/etc/ld.so.cache"))
        return false;
    root = ::arm64emu::find_default_rootfs();
    if (root.empty()) return false;
    host_path = root + norm;
    return true;
}
int Yggdrasil::open_overlay_path(const std::string& guest_path, bool follow) {
    std::string root, host_path;
    if (!overlay_target(guest_path, root, host_path)) return NO_OVERLAY;
    return open_rooted(root, host_path, O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW), 0);
}
std::unique_ptr<Node> Yggdrasil::open_host(const std::string& guest_path,
                                           int flags, mode_t mode, int* err_out) {
    // Route the raw open through the confined helper so symlink/.. escapes
    // and denied proc paths share one policy. Empty (denied) paths fail
    // inside with ENOENT instead of reaching the host.
    int fd = open_for_guest(AT_FDCWD, guest_path, flags, mode);
    if (fd < 0) {
        *err_out = -errno;
        return nullptr;
    }
    return std::make_unique<HostNode>(fd, flags);
}
// ── Confined raw opens ──────────────────────────────────────────────
// Central choke point for every guest-controlled host open (open/openat,
// execve, chdir). Absolute sandboxed paths resolve under the cached root
// fd with RESOLVE_IN_ROOT; relative paths are confined when cwd is inside
// the root (always, for an executable inside it: enter_root_cwd). A cwd
// outside the root keeps legacy access for executables beside their assets.
// Returns a host fd or -1 with errno set (O_DIRECT retry included).
int Yggdrasil::open_host_fd(const std::string& guest_path, int flags,
                            mode_t mode) {
    if (int e = readonly_open(AT_FDCWD, guest_path, flags)) { errno = e; return -1; }
    std::string root = sandbox_root_str();
    std::string host_path = map_guest_path(guest_path, root.c_str());
    if (host_path.empty()) { errno = ENOENT; return -1; }  // denied proc path
    // Mapping also drops a trailing slash, which makes the name a directory's.
    if (guest_path.size() > 1 && guest_path.back() == '/' && host_path.back() != '/') host_path += '/';
    if ((flags & O_ACCMODE) == O_RDONLY && !(flags & O_CREAT) && !(flags & O_TRUNC) &&
            (flags & O_TMPFILE) != O_TMPFILE) {
        std::string overlay_root, overlay_host;
        if (overlay_target(guest_path, overlay_root, overlay_host)) {
            // A miss is ENOENT, never a host file. O_DIRECT on a directory is retried
            // without it, as for every other open below.
            int fd = open_rooted(overlay_root, overlay_host, flags, 0);
            if (fd < 0 && errno == EINVAL && (flags & O_DIRECT))
                fd = open_rooted(overlay_root, overlay_host, flags & ~O_DIRECT, 0);
            return fd;
        }
    }
    bool confine = uses_sandbox(root, guest_path);
    if (!confine && host_path.front() != '/' && dirfd_confined(AT_FDCWD)) {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof(cwd))) return -1;
        const std::string canonical = sandbox_root_canonical();
        // Resolve relative paths under the guest root, preserving legal
        // ../ traversal and absolute symlinks within it. Using cwd itself
        // as RESOLVE_IN_ROOT would incorrectly make every subdir a root.
        if (!canonical.empty() && path_inside_root(cwd)) {
            host_path = root + "/" + std::string(cwd).substr(canonical.size()) + "/" + host_path;
            confine = true;
        }
    }
    int fd = -1;
    if (confine) {
        fd = open_rooted(root, host_path, flags, mode);
    } else {
        fd = open_passthrough(root, host_path, flags, mode);
    }
    // on x86_64 hosts (the kernel rejects it). But on real AArch64 Linux,
    // O_DIRECT is silently ignored for directories. BusyBox's `ls` opens
    // directories with O_RDONLY|O_DIRECTORY|O_NONBLOCK|O_CLOEXEC (and
    // sometimes O_DIRECT from certain code paths), so we need to handle
    // this difference. If the open fails with EINVAL and O_DIRECT is set,
    // retry without O_DIRECT.
    if (fd < 0 && errno == EINVAL && (flags & O_DIRECT)) {
        if (confine) {
            fd = open_rooted(root, host_path, flags & ~O_DIRECT, mode);
        } else {
            fd = open_passthrough(root, host_path, flags & ~O_DIRECT, mode);
        }
    }
    return fd;
}
// Confined open of a path RELATIVE to an already-open host dir fd
// (explicit-dirfd openat). With a sandbox active the lookup stays inside
// the sandbox's root (open_below_or_in_root); without one it is plain openat.
int Yggdrasil::open_host_at(int host_dirfd, const std::string& relpath,
                            int flags, mode_t mode) {
    // Include AT_FDCWD once chdir has moved inside the root. Outside-root
    // cwd retains the existing host-relative game-asset behavior.
    if (host_dirfd == AT_FDCWD) return open_host_fd(relpath, flags, mode);
    if (const std::string path = anchored_path(host_dirfd, relpath); !path.empty()) return open_host_fd(path, flags, mode);
    if (android_guest() && !dirfd_confined(host_dirfd)) { errno = ENOENT; return -1; }  // a folder outside the app's root
    if (int e = readonly_open(host_dirfd, relpath, flags)) { errno = e; return -1; }
    if (dirfd_confined(host_dirfd) && have_openat2()) {
#ifdef SYS_openat2
        struct open_how how = rooted_open_how(flags, mode);
        int fd = open_below_or_in_root(host_dirfd, relpath, how);
        if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    }
    return ::openat(host_dirfd, relpath.c_str(), flags, mode);
}
int Yggdrasil::enter_root_cwd(const std::string& host_executable,
                              std::string& guest_cwd) {
    guest_cwd.clear();
    const std::string root = sandbox_root_canonical();
    if (root.empty() || !path_inside_root(host_executable.c_str())) return 0;
    // Later lookups re-read BIFROST_ROOT; a relative value would follow
    // the cwd change below.
    if (sandbox_root_str() != root && ::setenv("BIFROST_ROOT", root.c_str(), 1) != 0)
        return -errno;
    char cwd[PATH_MAX];
    if (!::getcwd(cwd, sizeof(cwd)) || !path_inside_root(cwd)) {
        if (::chdir(root.c_str()) != 0) return -errno;
        guest_cwd = "/";
        return 0;
    }
    guest_cwd = guest_view_of_host_path(cwd);
    return 0;
}
// Confined open of a directory for chdir/fchdir preparation. Always
// O_RDONLY|O_DIRECTORY so the result is fchdir-able.
int Yggdrasil::open_host_dir(const std::string& guest_path) {
    return open_host_fd(guest_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
}
// ── Confined parent resolution for path syscalls ────────────────────
// Splits (dirfd, guest_path) into a confined parent dir fd + a single
// basename with no '/'. The parent traversal (the part that can walk
// through symlinks and "..") goes through openat2 RESOLVE_IN_ROOT
// whenever confinement applies; the basename is then passed to the
// caller's *at() verbatim. A trailing symlink in the basename behaves
// chroot-like (followed as-is: mkdir→EEXIST, unlink/rename→operate on
// the link itself, stat→reads target metadata).
//
// Confinement applies when: (a) the guest path is absolute and a sandbox
// root is set (parent opened under the root fd), or (b) the path is
// relative and host_dirfd itself resolves inside the root. Otherwise the
// parent opens exactly as before (legacy behavior, unchanged).
static Yggdrasil::ParentDir open_parent_stripped(int host_dirfd, const std::string& guest_path);
// Linux accepts trailing slashes on mkdir/rmdir/rename of directories ("a/" is "a") and
// "/" names the root itself, so BusyBox `mkdir -p` (which creates "a/", then "a/b/") needs
// both. The basename must not contain '/', so strip them here and remember that we did.
Yggdrasil::ParentDir Yggdrasil::open_parent(int host_dirfd,
                                            const std::string& guest_path) {
    std::string path = guest_path;
    bool trailing = false;
    while (path.size() > 1 && path.back() == '/') { path.pop_back(); trailing = true; }
    // Mapping a path drops "." and "..", so "dir/." would name dir itself in its parent and rmdir would remove it. Name "." in
    // the directory instead: the kernel then refuses as Linux does, and ".." can't lead out of the root.
    const std::string last = path.substr(path.rfind('/') + 1);
    const bool dots = last == "." || last == "..";
    ParentDir pd = open_parent_stripped(host_dirfd, dots ? path + "/_" : path);
    if (dots) pd.base = ".";
    pd.dotdot = last == "..";
    pd.trailing_slash = trailing;
    return pd;
}
static Yggdrasil::ParentDir open_parent_stripped(int host_dirfd, const std::string& guest_path) {
    using ParentDir = Yggdrasil::ParentDir;
    ParentDir pd;
    if (guest_path.empty()) { errno = ENOENT; return pd; }
    if (const std::string path = anchored_path(host_dirfd, guest_path); !path.empty()) return open_parent_stripped(AT_FDCWD, path);
    std::string root = sandbox_root_str();
    std::string dir, base;
    bool confine = false;
    if (!guest_path.empty() && guest_path[0] == '/') {
        std::string host_path = map_guest_path(guest_path, root.c_str());
        if (host_path.empty()) { errno = ENOENT; return pd; }  // denied
        size_t slash = host_path.rfind('/');
        // A direct child of "/" has parent "/", not the empty string ("/tmp".substr(0, 0)).
        std::string parent = slash == 0 ? std::string("/") : host_path.substr(0, slash);
        base = host_path.substr(slash + 1);
        if (!root.empty() && uses_sandbox(root, guest_path)) {
            if (host_path.size() == root.size()) {
                // Guest "/" itself (map yields exactly root): operate on
                // the root dir itself via base="." so mkdir("/") gives
                // EEXIST etc. instead of mis-targeting $ROOT/<rootname>.
                int rootfd = sandbox_root_fd(root);
                if (rootfd < 0) { errno = ENOENT; return pd; }
                pd.fd = rootfd;
                pd.owned = false;
                pd.base = ".";
                return pd;
            }
            // Strip the root prefix for the rootfd-relative open.
            std::string rel = parent.size() > root.size()
                                  ? parent.substr(root.size())
                                  : std::string();
            while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
            if (rel.empty()) {
                // Parent IS the root: borrow the cached rootfd (never
                // closed — leak-on-evict keeps it valid; do not close).
                // Unopenable root fails CLOSED (ENOENT) rather than
                // falling back to an unconfined open.
                int rootfd = sandbox_root_fd(root);
                if (rootfd < 0) { errno = ENOENT; return pd; }
                pd.fd = rootfd;
                pd.owned = false;
                pd.base = base;
                return pd;
            }
            int rootfd = sandbox_root_fd(root);
            if (rootfd < 0) { errno = ENOENT; return pd; }  // fail closed
            int pfd = -1;
            if (have_openat2()) {
#ifdef SYS_openat2
                struct open_how how {};
                how.flags = O_RDONLY | O_DIRECTORY;
                how.resolve = RESOLVE_IN_ROOT;
                pfd = open_in_root(rootfd, rel.c_str(), how);
                if (pfd < 0 && errno != ENOSYS) return pd;  // errno set
#endif
            }
            if (pfd < 0) {
                // No openat2 (or ENOSYS): textual confinement only.
                pfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (pfd < 0) return pd;  // errno set
            }
            pd.fd = pfd;
            pd.owned = true;
            pd.base = base;
            return pd;
        }
        if (!root.empty()) {  // below /dev or /proc
            pd.fd = open_passthrough(root, parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
            if (pd.fd < 0) return ParentDir();  // errno set
            pd.owned = true;
            pd.base = base;
            return pd;
        }
        // No sandbox: plain parent open (identical to before), except "/" itself.
        if (host_path == "/") {
            int rootdir = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (rootdir < 0) return pd;  // errno set
            pd.fd = rootdir;
            pd.owned = true;
            pd.base = ".";  // mkdir("/") is EEXIST, not a lookup of ""
            return pd;
        }
        dir = parent;
    } else {
        // Relative path: split guest-side, resolve parent under dirfd.
        if (Yggdrasil::android_guest() && !dirfd_confined(host_dirfd)) { errno = ENOENT; return pd; }
        size_t slash = guest_path.rfind('/');
        std::string reldir = (slash == std::string::npos)
                                 ? std::string()
                                 : guest_path.substr(0, slash);
        base = (slash == std::string::npos) ? guest_path
                                            : guest_path.substr(slash + 1);
        // open_parent strips trailing slashes, so the basename is never empty here.
        if (base.empty()) { errno = ENOENT; return pd; }
        if (reldir.empty()) {
            // Direct child of dirfd: no parent open needed; the dirfd
            // itself is the parent (borrowed, owned by FdTable/the caller).
            if (host_dirfd == AT_FDCWD) {
                pd.fd = AT_FDCWD;
            } else {
                if (host_dirfd < 0) { errno = EBADF; return pd; }
                struct stat st;
                if (::fstat(host_dirfd, &st) == 0 && !S_ISDIR(st.st_mode)) { errno = ENOTDIR; return pd; }
                pd.fd = host_dirfd;
            }
            pd.owned = false;
            pd.base = base;
            return pd;
        }
        confine = dirfd_confined(host_dirfd);
        int pfd = -1;
        if (confine && have_openat2()) {
#ifdef SYS_openat2
            struct open_how how {};
            how.flags = O_RDONLY | O_DIRECTORY;
            pfd = open_below_or_in_root(host_dirfd, reldir, how);
            if (pfd < 0 && errno != ENOSYS) return pd;  // errno set
#endif
        }
        if (pfd < 0) {
            pfd = ::openat(host_dirfd, reldir.c_str(),
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (pfd < 0) return pd;  // errno set
        }
        pd.fd = pfd;
        pd.owned = true;
        pd.base = base;
        return pd;
    }
    // Absolute path, no sandbox: plain parent open.
    int pfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) return pd;  // errno set
    pd.fd = pfd;
    pd.owned = true;
    pd.base = base;
    return pd;
}
bool Yggdrasil::path_confined(int host_dirfd, const std::string& guest_path) {
    if (guest_path.empty()) return false;
    const std::string root = sandbox_root_str();
    if (root.empty()) return false;
    if (guest_path[0] == '/') return !is_xauthority(guest_path);
    return android_guest() || dirfd_confined(host_dirfd) || !anchored_path(host_dirfd, guest_path).empty();
}
// Resolves the whole path (intermediate and, when following, trailing
// symlinks) inside the root with the same policy as open(), so a symlink
// cannot redirect a metadata or attribute change outside BIFROST_ROOT.
int Yggdrasil::open_confined_path(int host_dirfd, const std::string& guest_path,
                                  bool follow) {
    const int flags = O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW);
    if (guest_path.empty() || guest_path[0] == '/' || host_dirfd == AT_FDCWD)
        return open_host_fd(guest_path, flags, 0);
    return open_host_at(host_dirfd, guest_path, flags, 0);
}
// ── Read-only partitions ──────────────────────────────────────────
// BIFROST_ROOT_READONLY, parsed once per value (tests change it).
static std::vector<std::string> readonly_partitions() {
    static std::mutex mu;
    static std::string cached_value;
    static std::vector<std::string> cached;
    const char* value = getenv("BIFROST_ROOT_READONLY");
    std::string want = value ? value : "";
    std::lock_guard<std::mutex> g(mu);
    if (want != cached_value || (cached.empty() && !want.empty())) {
        cached_value = want;
        cached.clear();
        size_t i = 0;
        while (i <= want.size()) {
            size_t j = want.find(':', i);
            if (j == std::string::npos) j = want.size();
            std::string dir = lexical_normalize(want.substr(i, j - i));
            if (!dir.empty() && want[i] == '/') cached.push_back(dir);  // absolute, never "/" itself
            i = j + 1;
        }
    }
    return cached;
}
// The error for a change at the canonical host path `host`: 0 unless it lies inside the sandbox root and its guest view is
// (under) a listed directory.
static int readonly_host_path(const std::string& host) {
    const std::vector<std::string> dirs = readonly_partitions();
    if (dirs.empty() || sandbox_root_str().empty() || !Yggdrasil::path_inside_root(host.c_str())) return 0;
    const std::string guest = Yggdrasil::guest_view_of_host_path(host);
    for (const std::string& dir : dirs)
        if (guest.compare(0, dir.size(), dir) == 0 && (guest.size() == dir.size() || guest[dir.size()] == '/'))
            return dir.compare(0, 6, "/data/") == 0 ? EACCES : EROFS;
    return 0;
}
static bool host_path_of(int host_fd, std::string& out) {
    char target[PATH_MAX + 1];
    if (host_fd == AT_FDCWD) {
        if (!::getcwd(target, sizeof(target))) return false;
        out = target;
        return true;
    }
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", host_fd);
    ssize_t n = ::readlink(proc, target, PATH_MAX);
    if (n <= 0 || n == PATH_MAX) return false;
    out.assign(target, static_cast<size_t>(n));
    return out[0] == '/';  // not a pipe, socket or anonymous inode
}
int Yggdrasil::readonly_fd(int host_fd) {
    if (readonly_partitions().empty()) return 0;
    std::string host;
    return host_path_of(host_fd, host) ? readonly_host_path(host) : 0;
}
int Yggdrasil::readonly_owner_error(int host_fd) {
    const int error = readonly_fd(host_fd);
    return error == EACCES ? EPERM : error;
}
int Yggdrasil::readonly_entry(const ParentDir& pd) {
    if (readonly_partitions().empty() || !pd.valid()) return 0;
    std::string host;
    if (!host_path_of(pd.fd, host)) return 0;
    if (host.back() != '/') host += '/';
    return readonly_host_path(host + pd.base);
}
bool Yggdrasil::open_mutates(int flags) {
    return (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) || (flags & O_TMPFILE) == O_TMPFILE;
}
// An open that would change a read-only partition fails with EROFS (readonly_fd) before it reaches the host, as Linux
// answers on a read-only mount (fs/namei.c): an existing file opened for writing or truncation, a new file
// created there, an O_TMPFILE there. An existing file opened read-only with O_CREAT succeeds, O_CREAT|O_EXCL
// on one is EEXIST and a directory opened for writing EISDIR, so those reach the host as usual. The shared
// image's file and directory modes back this up should a symlink change between the check and the open.
static int readonly_open(int host_dirfd, const std::string& path, int flags) {
    if (readonly_partitions().empty() || !Yggdrasil::open_mutates(flags)) return 0;
    const bool tmpfile = (flags & O_TMPFILE) == O_TMPFILE;
    const int probe_flags = O_PATH | O_CLOEXEC | (flags & O_NOFOLLOW) | (tmpfile ? O_DIRECTORY : 0);
    int probe = host_dirfd == AT_FDCWD || path.empty() || path[0] == '/'
                    ? Yggdrasil::open_host_fd(path, probe_flags, 0)
                    : Yggdrasil::open_host_at(host_dirfd, path, probe_flags, 0);
    if (probe >= 0) {
        struct stat st {};
        const bool directory = ::fstat(probe, &st) == 0 && S_ISDIR(st.st_mode);
        const bool writes = (flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC);
        const int refused = (tmpfile || (writes && !directory)) && !((flags & O_CREAT) && (flags & O_EXCL))
                                ? Yggdrasil::readonly_fd(probe) : 0;
        ::close(probe);
        return refused;
    }
    if (errno != ENOENT || !(flags & O_CREAT) || tmpfile) return 0;  // the real open reports its error
    Yggdrasil::ParentDir pd = Yggdrasil::open_parent(host_dirfd, path);
    return Yggdrasil::readonly_entry(pd);
}
std::string Yggdrasil::proc_fd_path(int host_fd) {
    return "/proc/self/fd/" + std::to_string(host_fd);
}
bool Yggdrasil::sandbox_inside_root() {
    return !sandbox_root_str().empty();
}
std::string Yggdrasil::sandbox_root_path() {
    return sandbox_root_canonical();
}
bool Yggdrasil::runs_in_this_root(int id) {
    const std::string process = "/proc/" + std::to_string(id);
    struct stat own, other;
    char cwd[PATH_MAX];
    if (::stat("/proc/self/exe", &own) != 0 || ::stat((process + "/exe").c_str(), &other) != 0) return false;
    if (own.st_ino != other.st_ino || own.st_dev != other.st_dev) return false;
    const ssize_t size = ::readlink((process + "/cwd").c_str(), cwd, sizeof(cwd) - 1);
    if (size <= 0) return false;
    cwd[size] = 0;
    return path_inside_root(cwd);
}
bool Yggdrasil::path_inside_root(const char* path) {
    if (!path || !path[0]) return false;
    std::string canon = sandbox_root_canonical();
    if (canon.empty()) return false;
    // Degenerate root "/": everything is inside.
    if (canon == "/") return path[0] == '/';
    size_t n = canon.size();
    if (std::strncmp(path, canon.c_str(), n) != 0) return false;
    return path[n] == '\0' || path[n] == '/';
}
int Yggdrasil::fd_link_target(int host_fd, std::string& target) {
    char proc[64], buffer[PATH_MAX + 1];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", host_fd);
    ssize_t size = ::readlink(proc, buffer, PATH_MAX);
    if (size < 0) return -errno;
    if (size == PATH_MAX) return -ENAMETOOLONG;
    target = guest_view_of_host_path(std::string(buffer, static_cast<size_t>(size)));
    return 0;
}
std::string Yggdrasil::guest_view_of_host_path(std::string path) {
    const std::string root = sandbox_root_canonical();
    if (!root.empty() && root != "/" && path.compare(0, root.size(), root) == 0 &&
        (path.size() == root.size() || path[root.size()] == '/')) {
        path.erase(0, root.size());
        if (path.empty()) path = "/";
    }
    return path;
}
// ── dirfd confinement decision ────────────────────────────────────
// True when `host_dirfd` resolves inside the sandbox root, meaning
// RESOLVE_IN_ROOT lookups under it stay confined. AT_FDCWD is judged by
// the host cwd; real fds via /proc/self/fd/N (canonical kernel paths,
// so the prefix check is exact). Anything unresolvable → false, i.e.
// legacy plain-openat behavior identical to before this change.
static bool dirfd_confined(int host_dirfd) {
    std::string root = sandbox_root_str();
    if (root.empty()) return false;
    char target[PATH_MAX];
    if (host_dirfd == AT_FDCWD) {
        if (!::getcwd(target, sizeof(target))) return false;
    } else {
        char proc[64];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", host_dirfd);
        ssize_t n = ::readlink(proc, target, sizeof(target) - 1);
        if (n <= 0) return false;
        target[n] = '\0';
    }
    return Yggdrasil::path_inside_root(target);
}
// ── HostNode method implementations ───────────────────────────────────
// host_fd() is inline in HostNode.hpp
ssize_t HostNode::read(uint64_t off, void* buf, size_t n) {
    // pread when positioned: lseek+read races on shared fds (two guest
    // threads sharing an fd would scramble each other's file offset).
    if (off != UINT64_MAX) {
        ssize_t r = ::pread(fd_, buf, n, static_cast<off_t>(off));
        return r < 0 ? -errno : r;
    }
    ssize_t r = blocking_syscall(SYS_read, fd_, buf, n);
    return r < 0 ? -errno : r;
}
ssize_t HostNode::write(uint64_t off, const void* buf, size_t n) {
    if (off != UINT64_MAX) {
        ssize_t r = ::pwrite(fd_, buf, n, static_cast<off_t>(off));
        return r < 0 ? -errno : r;
    }
    ssize_t r = blocking_syscall(SYS_write, fd_, buf, n);
    return r < 0 ? -errno : r;
}
ssize_t HostNode::lseek(int64_t off, int whence) {
    ssize_t r = ::lseek(fd_, off, whence);
    return r < 0 ? -errno : r;
}
int HostNode::fstat(struct stat* st) {
    int r = ::fstat(fd_, st);
    return r < 0 ? -errno : 0;
}
// A sync_file ioctl names guest memory and guest descriptors, so the host only
// sees translated copies. Layouts and request numbers match on AArch64 and
// x86-64. A descriptor that is not a sync_file gets the kernel's own ENOTTY.
static int sync_file_merge(int fd, uint64_t argp, Memory& mem, FdTable& fds) {
    sync_merge_data data;
    try { mem.read(argp, &data, sizeof(data)); } catch (const EmuError&) { return -EFAULT; }
    const int guest_other = data.fd2;
    auto other = fds.get(guest_other);
    data.fd2 = other ? other->host_fd() : -1;
    if (data.fd2 < 0) return -ENOENT;  // as sync_file_fdget() finding no file
    if (::ioctl(fd, SYNC_IOC_MERGE, &data) < 0) return -errno;
    auto node = std::make_shared<HostNode>(data.fence, O_RDWR);
    const int gfd = fds.allocate(node);
    if (gfd < 0) return gfd;
    fds.set_cloexec(gfd, true);  // the kernel installs merged fences O_CLOEXEC
    data.fd2 = guest_other;
    data.fence = gfd;
    try { mem.write(argp, &data, sizeof(data)); }
    catch (const EmuError&) { fds.close(gfd); return -EFAULT; }
    return 0;
}
static int sync_file_info_ioctl(int fd, uint64_t argp, Memory& mem) {
    sync_file_info info;
    try { mem.read(argp, &info, sizeof(info)); } catch (const EmuError&) { return -EFAULT; }
    const uint64_t guest_fences = info.sync_fence_info;
    const uint32_t guest_count = info.num_fences;
    info.num_fences = 0;  // first ask for the count; a sync_file's fences do not change
    info.sync_fence_info = 0;
    if (::ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) return -errno;
    if (guest_count) {
        if (guest_count < info.num_fences) return -EINVAL;
        std::vector<sync_fence_info> fences(info.num_fences);
        info.sync_fence_info = reinterpret_cast<uint64_t>(fences.data());
        if (::ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) return -errno;
        try { mem.write(guest_fences, fences.data(), fences.size() * sizeof(fences[0])); }
        catch (const EmuError&) { return -EFAULT; }
    }
    info.sync_fence_info = guest_fences;
    try { mem.write(argp, &info, sizeof(info)); } catch (const EmuError&) { return -EFAULT; }
    return 0;
}
// TIOCGPTPEER opens the slave of a pty master and returns a new descriptor, so it
// needs the fd table. The flags are the open flags (O_RDWR, O_NOCTTY, O_CLOEXEC),
// whose values are the same on AArch64 and x86-64.
int HostNode::ioctl_thread(uint32_t request, uint64_t argp, Memory& mem, CPU& cpu, FdTable& fds) {
    if (request == SYNC_IOC_MERGE) return sync_file_merge(fd_, argp, mem, fds);
    if (request == SYNC_IOC_FILE_INFO) return sync_file_info_ioctl(fd_, argp, mem);
    if (request != ioctl_num::REQ_TIOCGPTPEER) return ioctl(request, argp, mem);
    const int flags = static_cast<int>(argp) & (O_ACCMODE | O_NOCTTY | O_CLOEXEC);
    const int peer = ::ioctl(fd_, request, flags);
    if (peer < 0) return -errno;
    const int gfd = fds.allocate(std::make_shared<HostNode>(peer, flags & ~O_CLOEXEC));
    if (gfd >= 0 && (flags & O_CLOEXEC)) fds.set_cloexec(gfd, true);
    return gfd;
}
// HostNode::ioctl — handle terminal and FIONREAD ioctls by forwarding
// to the host fd. Moved here from Ioctl.cpp's heuristic
// dispatch. refactored to use the shared
// dispatch_terminal_ioctl() helper (was duplicated in StdioNode).
int HostNode::ioctl(uint32_t request, uint64_t argp, Memory& mem) {
    int r = dispatch_terminal_ioctl(fd_, request, argp, mem);
    if (r != Node::IOCTL_NOT_HANDLED) return r;
    r = dispatch_interface_ioctl(fd_, request, argp, mem);  // sockets' struct ifreq queries
    if (r != Node::IOCTL_NOT_HANDLED) return r;
    // Anything else: pass through to the host. The host will return
    // -ENOTTY for unrecognized ioctls, which is what we want.
    return pass_through_ioctl(fd_, request, argp);
}
} // namespace arm64emu::yggdrasil
