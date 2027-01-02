// VFS.hpp — the world-tree: guest path → Node resolver.
//
// Yggdrasil is the VFS subsystem of bifrost-emu. In Norse cosmology,
// Yggdrasil is the world-tree that connects the nine realms; here it
// connects the guest's path namespace to five "worlds":
//
//   1. ProcFS    — /proc/self/{exe,cmdline,maps,status,auxv,environ},
//                  /proc/{meminfo,cpuinfo,version}, /proc/sys/kernel/osrelease
//   2. SysFS     — /sys/devices/system/cpu/* (synthetic CPU
//                  topology, all served from kGuestCpuCount) and
//                  /sys/class/power_supply/* (the host's supplies, read-only)
//   3. DevFS     — /dev/{null,zero,urandom,random,tty,fb0,stdin,stdout,stderr,
//                  dsp,snd,ptmx,pts/*}
//   4. PathRemap — BIFROST_ROOT sandbox (if set)
//   5. Host      — openat() passthrough on the (possibly remapped) host path
//
//   Guest path ──► Yggdrasil::open() ──► Node* ──► FdTable::allocate()
//                                                    │
//                                                    ▼
//                                                guest fd
//
// The FdTable owns the shared_ptr<Node> for each guest fd. close() drops
// the refcount; dup()/dup2() create new fds pointing to the same Node.
//
// renamed from `VFS` to `Yggdrasil` to give the subsystem
// an identity (matching the Norse theme of bifrost + FrostJIT). The
// class names `VFS`, `VNode`, `HostVNode`, etc. were renamed to
// `Yggdrasil`, `Node`, `HostNode`, etc. The file layout was split
// from `vfs/vfs.{h,cpp}` + `vfs/vfs_table.{h,cpp}` into per-concern
// files under `yggdrasil/`. No behavior change beyond the
// improvements documented in CHANGELOG.md.
#pragma once
#include "Bifrost/Types.hpp"
#include "System/VFS/Nodes/Node.hpp"
#include <cstdint>
#include <atomic>
#include <climits>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
// Forward-declare the arm64emu types we reference (the real definitions
// live in arm64emu:: — Graphics.hpp and audio/audio.h). These must be
// declared at the arm64emu scope so the yggdrasil namespace can refer
// to them without qualification.
namespace arm64emu {
    class FrostGraphics;
    class Audio;
    class Memory;
}
namespace arm64emu::yggdrasil {
struct BinderDomain;
// ── Guest CPU topology: the single source of truth ─────────
// Every guest-visible CPU-count source advertises this many
// CPUs: sched_getaffinity (Syscalls/Process/Scheduling.cpp), the
// synthetic sysfs tree (yggdrasil/sysfs.cpp) and
// /proc/cpuinfo (yggdrasil/procfs.cpp). Bionic's
// sysconf(_SC_NPROCESSORS_ONLN) reads
// /sys/devices/system/cpu/online, so the sysfs tree and the
// affinity mask MUST agree — a mismatch (or a missing sysfs,
// which made sysconf return -1) made libunity's job system
// compute a zero worker count and stall the presentation
// thread. Change the count here only; never per-file.
inline constexpr int kGuestCpuCount = 8;
// ── Yggdrasil: path → Node resolver ───────────────────────────────────
// The pseudo-terminals this guest made, by number; a fork's child knows its parent's. The others in /dev/pts are the user's, and an
// Android app must not read what is typed there. Linux allows 4,096 by default.
class OwnTerminals {
public:
    void insert(int number) { if (fits(number)) bits_[number / 64].fetch_or(1ull << number % 64, std::memory_order_relaxed); }
    bool contains(int number) const { return fits(number) && bits_[number / 64].load(std::memory_order_relaxed) >> number % 64 & 1; }
private:
    static bool fits(int number) { return number >= 0 && number < 4096; }
    std::atomic<uint64_t> bits_[64]{};
};
OwnTerminals& own_terminals();
class FdTable;
class Yggdrasil {
public:
    Yggdrasil();
    void stop_binder();
    void set_binder_broker(std::string path) { binder_broker_ = std::move(path); }
    int report_android_process_state(int32_t state);
    // Select before opening Binder devices. Only /dev/binder gets a manager;
    // hardware/vendor domains retain the raw transport contract.
    void enable_android_services();
    // Serve Bionic system properties at /dev/__properties__ (Android runtime).
    void enable_android_properties() { android_properties_ = true; }
    // Credentials a guest sees: the host account's until the Android runtime sets the single installed-app
    // process's fixed identity before load, which is also its Binder sender UID.
    void set_process_identity(uint32_t uid, uint32_t gid) {
        process_uid_ = binder_uid_ = uid; process_gid_ = gid;
        set_android_user(uid, gid);
    }
    uint32_t process_uid() const { return process_uid_; }
    uint32_t process_gid() const { return process_gid_; }
    // An Android Zygote (--android-zygote) starts as uid/gid 0 and specializes each forked child once, as
    // SpecializeCommon does: the group while still uid 0, then the user, both to an app or isolated identity.
    // A uid-0 Zygote never opens Binder, so the broker never sees a root sender.
    void set_zygote_identity() { set_process_identity(0, 0); zygote_ = true; }
    bool zygote_unspecialized() const { return zygote_ && process_uid_ == 0; }
    void specialize_gid(uint32_t gid) { set_process_identity(process_uid_, gid); }
    void specialize_uid(uint32_t uid) { set_process_identity(uid, process_gid_); }
    static bool binder_device_stat(const std::string& path, struct stat* st);
    // Synthetic stat for the SysFS tree (fstatat/statx/faccessat do
    // not consult Yggdrasil::open — they go straight to the host via
    // remap_path). Mirrors binder_device_stat: fills `st` from the
    // same classifier that serves the open path, so a guest that
    // stats /sys/devices/system/cpu/* before opening sees the same
    // types and sizes (a host /sys would report the HOST's core
    // count and contradict sched_getaffinity). Returns false when
    // `path` is not part of the synthetic tree.
    static bool sysfs_stat(const std::string& path, struct stat* st);
    bool procfs_stat(const std::string& path, int flags, struct stat* st, int& result);
    // Resolve a guest path to a Node. Returns nullptr on failure (with
    // errno set via the `*err_out` parameter).
    //
    // Resolution order:
    //   1. ProcFS  (/proc/*)
    //   2. SysFS   (/sys/* — always synthetic)
    //   3. DevFS   (/dev/*)
    //   4. PathRemap (BIFROST_ROOT sandbox)
    //   5. Host passthrough (openat on the remapped path)
    std::unique_ptr<Node> open(const std::string& guest_path,
                               int flags, mode_t mode, int* err_out);
    // Read a NUL-terminated path string from guest memory. Reads at most
    // 4096 bytes to prevent runaway reads from bad pointers.
    static std::string read_path(::arm64emu::Memory& mem, uint64_t addr);
    // Remap a guest path to a host path using BIFROST_ROOT.
    // (Defined in yggdrasil/host.cpp — exposed here so syscall handlers
    // can call it for path-based syscalls like unlinkat/renameat/etc.)
    static std::string remap_path(const std::string& guest_path);
    // Confined raw host open (fd or -1 with errno). Used by open_host
    // internally and by execve/chdir which need the fd, not a Node.
    static int open_host_fd(const std::string& guest_path, int flags,
                            mode_t mode = 0);
    // Startup cwd for a guest whose executable (host path) lives inside
    // BIFROST_ROOT: the host cwd moves into the root, as after chroot(2)
    // and chdir("/"), unless it already lies inside; BIFROST_ROOT becomes
    // absolute first. Sets `guest_cwd` to the guest view of the new cwd.
    // An executable outside the root (an app beside its assets) keeps the
    // host cwd and leaves `guest_cwd` empty. Returns 0 or -errno.
    static int enter_root_cwd(const std::string& host_executable,
                              std::string& guest_cwd);
    // Confined open relative to a host directory fd or AT_FDCWD. A cwd
    // outside the configured root (an executable outside it) retains
    // legacy host-relative access.
    static int open_host_at(int host_dirfd, const std::string& relpath,
                            int flags, mode_t mode = 0);
    // Confined O_RDONLY|O_DIRECTORY open for chdir preparation.
    static int open_host_dir(const std::string& guest_path);
    // Confined parent dir + basename for path syscalls (mkdirat,
    // unlinkat, renameat, fstatat, ...). The parent traversal — the part
    // that can walk through symlinks and ".." — is confined with
    // RESOLVE_IN_ROOT whenever a sandbox (or a confined dirfd) applies;
    // the basename never contains '/'. Callers use pd.fd/pd.base and do
    // nothing else: the destructor closes owned fds (leak-proof on all
    // error paths). Invalid results carry errno (check valid()).
    struct ParentDir {
        int fd = -1;
        bool owned = false;
        // The path ended in '/' (stripped from `base`): the final component must be
        // a directory, which callers whose syscall differs on that (unlink, rename,
        // symlink, link, mknod) enforce themselves.
        bool trailing_slash = false;
        bool dotdot = false;  // the path ended in ".."; base is then "." in the directory it names
        std::string base;
        ~ParentDir() { if (owned && fd >= 0) ::close(fd); }
        ParentDir() = default;
        ParentDir(const ParentDir&) = delete;
        ParentDir& operator=(const ParentDir&) = delete;
        ParentDir(ParentDir&& o) noexcept
            : fd(o.fd), owned(o.owned), trailing_slash(o.trailing_slash), dotdot(o.dotdot), base(std::move(o.base)) {
            o.fd = -1;
            o.owned = false;
        }
        // AT_FDCWD is a valid parent for a bare relative name.
        bool valid() const { return (fd >= 0 || fd == AT_FDCWD) && !base.empty(); }
    };
    static ParentDir open_parent(int host_dirfd,
                                 const std::string& guest_path);
    // The guest is an Android app: no device nodes, sockets or processes of the host but those Bifrost means it to have.
    static void set_android_guest();
    static bool android_guest();
    // The table that /proc/self/fd/N names; null while there is none.
    static void set_guest_descriptors(const FdTable* fds);
    // True for a process or thread that Bifrost runs in this same root.
    static bool runs_in_this_root(int id);
    // True when BIFROST_ROOT confinement applies to (host_dirfd,
    // guest_path): any absolute path, or a relative path under a
    // dirfd/cwd inside the root, /dev or /proc. Metadata and attribute syscalls then use
    // open_confined_path; otherwise they keep their direct host call.
    static bool path_confined(int host_dirfd, const std::string& guest_path);
    // O_PATH|O_CLOEXEC fd for a confined path, resolved with
    // RESOLVE_IN_ROOT (O_NOFOLLOW unless `follow`), or -1 with errno.
    // Operate on it with AT_EMPTY_PATH calls or through proc_fd_path().
    static int open_confined_path(int host_dirfd, const std::string& guest_path,
                                  bool follow);
    // "/proc/self/fd/N": the kernel magic link to exactly that open file.
    static std::string proc_fd_path(int host_fd);
    // Library overlay (no BIFROST_ROOT only): an absolute guest path under /lib,
    // /lib64, /usr/lib, /usr/lib64 or /etc/ld.so.cache is looked up in the default
    // rootfs and nowhere else (a host file there is never a valid guest library).
    // Returns an O_PATH fd (resolved confined under the rootfs), -1 with errno when
    // the path is overlaid but absent or unreadable there, or NO_OVERLAY when it is
    // not overlaid and the caller proceeds with the host path. Read-only callers
    // (stat, access, readlink; open_host_fd for read-only opens) use it.
    static constexpr int NO_OVERLAY = -2;
    static int open_overlay_path(const std::string& guest_path, bool follow);
    // Read-only partitions of the sandbox: BIFROST_ROOT_READONLY lists guest directories (colon-separated,
    // "/system:/vendor"), and, as on Android's read-only mounts, nothing in them may change. Mutating calls
    // check the object they resolved and fail with EROFS. A listed directory under /data (an app's installed code) is not a
    // mount of its own: there the system owns the files and an app gets EACCES. Inactive without a sandbox root or the variable.
    // That error when the open host file `host_fd` (an O_PATH fd included) lies in a listed directory, else 0.
    static int readonly_fd(int host_fd);
    // The same for the entry `pd.base` of the directory `pd.fd`, also when it is a listed directory itself.
    static int readonly_entry(const ParentDir& pd);
    // The same for a change that only a file's owner may make (mode, owner, times): EPERM in place of EACCES.
    static int readonly_owner_error(int host_fd);
    // ── Owners as an Android app sees them (AndroidOwners.cpp) ──
    // Off until the Android runtime names this process's user. `host_fd` is what a path or descriptor led to.
    static void set_android_user(uint32_t uid, uint32_t gid);
    static void show_android_owner(int host_fd, struct stat* st);  // host_fd -1: a file with no descriptor at hand
    // Whether one of the folders with every app's data refuses the app R_OK, W_OK or X_OK in `access`.
    static bool android_folder_denies(int host_fd, int access);
    static int android_create_error(const ParentDir& parent);    // EEXIST, EACCES or 0
    static bool android_remove_denied(const ParentDir& parent);
    // open_host_at, or EACCES where the app may not list or create. Bifrost's own opens go to open_host_at itself.
    static int open_for_guest(int host_dirfd, const std::string& path, int flags, mode_t mode);
    static void host_owner(uint32_t& uid, uint32_t& gid);  // chown to the app itself is chown to the host's user
    // True when an open with these flags may change what it opens (write access, create, truncate, O_TMPFILE).
    static bool open_mutates(int flags);
    // True when a BIFROST_ROOT sandbox is active.
    static bool sandbox_inside_root();
    // Canonical host path of the BIFROST_ROOT sandbox ("" when inactive).
    static std::string sandbox_root_path();
    // True when `path` (a canonical getcwd-style path) lies inside the
    // canonical sandbox root (boundary-aware). False when unresolvable.
    static bool path_inside_root(const char* path);
    // Kernel /proc target for a real host fd, with the canonical sandbox
    // prefix removed so linker/realpath callers see a guest absolute path.
    static int fd_link_target(int host_fd, std::string& target);
    // Guest view of a canonical host path: the sandbox prefix removed.
    static std::string guest_view_of_host_path(std::string path);
    // Explicit-dirfd open: absolute paths behave exactly like open()
    // (dirfd ignored per POSIX); relative paths resolve under host_dirfd
    // (a real host dir fd, or AT_FDCWD with the same confinement policy).
    // ProcFS/DevFS only match absolute paths, so relative opens go
    // straight to the confined host helper.
    std::unique_ptr<Node> open_at(int host_dirfd,
                                  const std::string& guest_path,
                                  int flags, mode_t mode, int* err_out);
    // Set the ELF path (used by /proc/self/exe). Called once from
    // Emulator::load_elf_file().
    void set_elf_path(const std::string& path, const std::string& backing_path = {}) {
        elf_path_ = path;
        elf_backing_path_ = backing_path;
    }
    const std::string& elf_path() const { return elf_path_; }
    // The host file behind elf_path() (the same as elf_path() when there is no sandbox).
    const std::string& elf_backing_path() const { return elf_backing_path_; }
    void set_initial_stack(uint64_t address) { initial_stack_ = address; }
    // Live /proc/self/cmdline contents, read from the guest's argv block.
    void set_cmdline_provider(std::function<std::string()> cb) {
        cmdline_provider_ = std::move(cb);
    }
    void set_environ_provider(std::function<std::string()> cb) {
        environ_provider_ = std::move(cb);
    }
    // Where guest memory lies in the host's address space, for the host's account of it.
    void set_guest_window(const void* base, uint64_t size) {
        guest_window_ = reinterpret_cast<uint64_t>(base);
        guest_window_size_ = size;
    }
    // The guest's soft and hard limit for RLIMIT_* `resource`.
    void set_limits_provider(std::function<void(int, uint64_t&, uint64_t&)> cb) { limits_provider_ = std::move(cb); }
    // The other processes of the guest's fork family: their live threads by pid, and one thread's status fields.
    void set_family_task_providers(std::function<std::vector<int>(int)> tasks,
                                   std::function<bool(int, int, std::string&)> status) {
        family_tasks_provider_ = std::move(tasks);
        family_status_provider_ = std::move(status);
    }
    // The processes this one sees in /proc, and what one of them reads in a /proc/self file (GuestDebugger::process_file).
    void set_process_providers(std::function<std::vector<int>()> list, std::function<bool(int, const std::string&, std::string&)> file) {
        process_list_provider_ = std::move(list);
        process_file_provider_ = std::move(file);
    }
    // This process's /proc/self/{stat,statm,cmdline,comm} or the path behind exe, for the others.
    std::string own_process_file(const std::string& file) const;
    // The program of the process that `path`, a /proc/<pid>/exe, names; false if this process can't see it.
    bool process_exe(const std::string& path, std::string& program) const;
    void set_debug_status_provider(std::function<bool(int, std::string&)> cb) {
        debug_status_provider_ = std::move(cb);
    }
    // The guest's own pid as getpid() reports it: the host pid, or 1 for an
    // embedder that never sets it. /proc/<that pid> names the same process as /proc/self.
    // `parent_pid` is the host pid that forked this process, taken before the fork: reading getppid() in the
    // child can already see the adopter when the parent exits first.
    void set_self_pid(int pid, int parent_pid = 0);
    int self_pid() const { return self_pid_; }
    int initial_ppid_ = 0;  // the host parent when self_pid_ was set; 0 in the PID-1 model
    // The process identity getpid/getppid/getpgid/getsid and /proc report:
    // the host process's own, or the PID-1 model of an embedder that never
    // called set_self_pid.
    // An orphan (its starting parent has died and the host adopted it) sees parent 1, the guest's init, as on
    // Linux and Android; the host's adopter (a session manager, a subreaper) is not a guest process.
    struct ProcessIds { int pid, ppid, pgid, sid; };
    ProcessIds process_ids() const;
    // Full /proc/<pid>/status text; `task_fields` (the debugger's "Key:\tvalue" lines) overrides what it knows.
    std::string proc_status_text(const std::string& task_fields = {}) const;
    // /proc/self/smaps or smaps_rollup, and statm (ProcMemoryUsage.cpp).
    std::string proc_smaps_text(bool rollup) const;
    std::string proc_statm_text() const;
    // What is in memory, in pages: one answer for statm, stat and status.
    struct ResidentPages { uint64_t all = 0, shared = 0; };  // shared: of those, the ones a file or a shared mapping backs
    ResidentPages resident_pages() const;
    // Call before the guest runs: the emulator's program and libraries that are in memory by now are not the guest's.
    void note_emulator_pages();
    // /proc/self/stat (`tid` < 0) or /proc/self/task/<tid>/stat: the guest's identity, name and task count over the
    // host's own state and times.
    std::string proc_stat_text(int tid = -1) const;
    // A task of another process in the fork family; `fields` is its family_status_provider_ text.
    std::string family_stat_text(int pid, int tid, const std::string& fields, size_t threads) const;
    std::string canonical_proc_path(const std::string& path) const;
    // Wire up the graphics backend (for /dev/fb0). May be null if the
    // emulator was built without SDL2 and the guest never opens /dev/fb0.
    void set_graphics(::arm64emu::FrostGraphics* gfx) { gfx_ = gfx; }
    // Wire up the audio backend (for /dev/dsp, /dev/snd). May be null.
    void set_audio(::arm64emu::Audio* audio) { audio_ = audio; }
    // ── Live memory layout for /proc/self/maps ─────────────────────
    // The Emulator registers a callback that returns every guest mapping
    // in address order, printed in the kernel's /proc/<pid>/maps format.
    struct MapEntry {
        uint64_t    start;
        uint64_t    end;
        char        perms[5];  // "rwxp\0"
        uint64_t    offset = 0;            // file offset of `start`
        uint64_t    dev = 0, inode = 0;    // host st_dev/st_ino of the file
        std::string label;     // guest path, "[stack]"/"[heap]"/"[vdso]" or ""
    };
    // The provider's list is shared and immutable: it stays the same object until the guest's mappings change, so
    // `same_list` tells a caller that text built from the last one is still current.
    class MapList {
    public:
        MapList() = default;
        explicit MapList(std::shared_ptr<const std::vector<MapEntry>> list) : list_(std::move(list)) {}
        std::vector<MapEntry>::const_iterator begin() const { return list_->begin(); }
        std::vector<MapEntry>::const_iterator end() const { return list_->end(); }
        bool empty() const { return !list_ || list_->empty(); }
        bool same_list(const MapList& other) const { return list_ && list_ == other.list_; }
    private:
        std::shared_ptr<const std::vector<MapEntry>> list_;
    };
    void set_maps_provider(std::function<MapList()> cb) {
        maps_provider_ = std::move(cb);
    }
    // The sizes of all mappings in pages, for statm, stat and status: programs read those every frame, and building the
    // list above only to add it up can cost more than a frame.
    struct MapTotals { uint64_t pages = 0, text = 0, data = 0; };  // text is executable, data private and writable
    void set_map_totals_provider(std::function<MapTotals()> cb) {
        map_totals_provider_ = std::move(cb);
    }
    // Guest memory access for /proc/self/mem: false where the range is not accessible.
    void set_memory_access(std::function<bool(uint64_t, void*, size_t)> read,
                           std::function<bool(uint64_t, const void*, size_t)> write) {
        memory_read_ = std::move(read);
        memory_write_ = std::move(write);
    }
    // What each of `count` pages from page number `first_page` is, for /proc/self/pagemap: one byte
    // per page, 0 unmapped, 1 anonymous, 2 file-backed.
    void set_pagemap_provider(std::function<void(uint64_t, size_t, uint8_t*)> cb) {
        pagemap_provider_ = std::move(cb);
    }
    // ── Guest process name (comm) for /proc/self/comm ─────────────
    // The Emulator registers a callback that returns the current
    // guest_comm_ (set by prctl PR_SET_NAME, defaults to ELF basename).
    void set_comm_provider(std::function<std::string()> cb) {
        comm_provider_ = std::move(cb);
    }
    // Per-task names for /proc/self/task/<tid>/comm. Both hooks return
    // false when <tid> is not a task of this process.
    void set_task_comm_hooks(std::function<bool(int, std::string&)> get,
                             std::function<bool(int, const std::string&)> set) {
        task_comm_get_ = std::move(get);
        task_comm_set_ = std::move(set);
    }
    // Live guest TIDs of this process (leader first) for the /proc/self/task listing.
    void set_task_list_provider(std::function<std::vector<int>()> cb) { task_list_provider_ = std::move(cb); }
    // ── Guest cwd tracking (chdir/getcwd) ──────────────────────────
    // The Emulator registers the guest's current working directory
    // here so the getcwd syscall can return the real path (the host
    // cwd is meaningless because BIFROST_ROOT sandboxing decouples
    // them). Updated by chdir/fchdir; queried by getcwd.
    void set_cwd_provider(std::function<std::string()> getter,
                          std::function<bool(const std::string&)> setter) {
        cwd_getter_ = std::move(getter);
        cwd_setter_ = std::move(setter);
    }
    const std::string& cwd() const { return guest_cwd_; }
    void set_cwd(const std::string& c) { guest_cwd_ = c; }
    bool has_cwd_provider() const { return cwd_setter_ != nullptr; }
    bool apply_chdir(const std::string& path) {
        if (cwd_setter_) return cwd_setter_(path);
        return false;
    }
    // Expose the maps provider for /proc/self/maps.
    const std::function<MapList()>& maps_provider() const {
        return maps_provider_;
    }
    // Expose the cwd getter for getcwd syscall.
    bool has_cwd_getter() const { return cwd_getter_ != nullptr; }
    std::string get_cwd() const {
        return cwd_getter_ ? cwd_getter_() : guest_cwd_;
    }
private:
    std::mutex binder_mu_;
    bool android_services_ = false;
    bool android_properties_ = false;
    uint32_t process_uid_ = ::geteuid(), process_gid_ = ::getegid();
    uint32_t binder_uid_ = 0;  // never the host account: host IDs must not select privileged Android paths
    bool zygote_ = false;
    std::once_flag property_area_once_;
    std::string property_area_;  // built from the root on first open
    std::unordered_map<std::string, std::shared_ptr<BinderDomain>> binder_domains_;
    std::string binder_broker_;
    std::string elf_path_;
    // Exact host file selected by the ELF loader, independent of guest cwd.
    std::string elf_backing_path_;
    uint64_t initial_stack_ = 0;
    std::function<std::string()> cmdline_provider_;
    std::function<std::string()> environ_provider_;
    std::function<bool(int, std::string&)> debug_status_provider_;
    std::function<std::vector<int>(int)> family_tasks_provider_;
    std::function<bool(int, int, std::string&)> family_status_provider_;
    std::function<std::vector<int>()> process_list_provider_;
    std::function<bool(int, const std::string&, std::string&)> process_file_provider_;
    int self_pid_ = 1;
    ::arm64emu::FrostGraphics* gfx_ = nullptr;
    ::arm64emu::Audio* audio_ = nullptr;
    std::function<MapList()> maps_provider_;
    std::function<MapTotals()> map_totals_provider_;
    uint64_t emulator_file_pages_ = 0;  // note_emulator_pages
    // The /proc/self/maps text of the list it was built from (`maps_text_`), so a repeated read of an unchanged
    // layout copies a string instead of formatting every line.
    std::mutex maps_text_mu_;  // try-locked only: `Emulator::fork_guest` does not hold it
    MapList maps_text_list_;
    std::string maps_text_;
    static void append_maps_line(std::string& out, const MapEntry& e);
    uint64_t guest_window_ = 0, guest_window_size_ = 0;
    std::function<void(int, uint64_t&, uint64_t&)> limits_provider_;
    std::function<bool(uint64_t, void*, size_t)> memory_read_;
    std::function<bool(uint64_t, const void*, size_t)> memory_write_;
    std::function<void(uint64_t, size_t, uint8_t*)> pagemap_provider_;
    std::function<std::string()> comm_provider_;
    std::function<bool(int, std::string&)> task_comm_get_;
    std::function<bool(int, const std::string&)> task_comm_set_;
    std::function<std::vector<int>()> task_list_provider_;
    std::function<std::string()> cwd_getter_;
    std::function<bool(const std::string&)> cwd_setter_;
    std::string guest_cwd_ = "/";
    // Sub-resolvers (defined in yggdrasil/procfs.cpp / SysFS.cpp /
    // DevFS.cpp / HostPaths.cpp). Each returns nullptr if it doesn't handle
    // the path.
    std::unique_ptr<Node> open_procfs(const std::string& path,
                                      int flags, mode_t mode, int* err_out);
    std::unique_ptr<Node> resolve_procfs(const std::string& path,
                                      int flags, mode_t mode, int* err_out);
    std::unique_ptr<Node> open_sysfs(const std::string& path,
                                     int flags, mode_t mode, int* err_out);
    std::unique_ptr<Node> open_devfs(const std::string& path,
                                     int flags, mode_t mode, int* err_out);
    std::unique_ptr<Node> open_host(const std::string& path,
                                    int flags, mode_t mode, int* err_out);
};
// ── FdTable: guest fd → Node mapping ──────────────────────────────────
//
// threads (each on its own host thread) call openat/close/read/write/dup
// concurrently, all touching `table_`. Without a lock, concurrent insert +
// erase + find on std::unordered_map is undefined behavior — the map can
// be corrupted, causing crashes, wrong fd lookups, or use-after-free of
// Node pointers. All public methods now take `mu_` internally.
class FdTable {
public:
    FdTable();
    ~FdTable() { close_range(0, INT32_MAX); }
    // Allocate a new guest fd holding `node`. Returns the fd, or -errno (-EMFILE once the lowest
    // free descriptor would reach the RLIMIT_NOFILE soft limit; the node is released then).
    int allocate(std::shared_ptr<Node> node);
    // RLIMIT_NOFILE for guest descriptors: numbers at or above `limit` are never allocated.
    void set_fd_limit(int limit) { fd_limit_.store(limit, std::memory_order_relaxed); }
    int fd_limit() const { return fd_limit_.load(std::memory_order_relaxed); }
    // Close the emulator's own descriptor of a file the guest had mapped. That would drop the process's record locks on the
    // file, which munmap doesn't do, so while there may be some it is kept until the guest closes the file.
    void close_mapped_file(int host_fd);
    // The process has taken a POSIX record lock. Closing any descriptor of a file drops the process's locks on it; the host
    // does that for a host descriptor, but dup()ed guest descriptors share one that stays open.
    void record_locks_used() { record_locks_used_.store(true, std::memory_order_relaxed); }
    // Look up the Node for `fd`. Returns nullptr if fd is not open.
    std::shared_ptr<Node> get(int fd) const;
    // Close `fd`. Returns 0 on success, -errno on failure.
    int close(int fd);
    // Duplicate `fd` to the lowest available fd. Returns new fd or -errno.
    // If `min_fd` > 0, scan for the lowest free fd >= min_fd (F_DUPFD).
    int dup(int fd, int min_fd = 0);
    // Duplicate `fd` to `new_fd` (closing `new_fd` if open). Returns
    // `new_fd` on success or -errno.
    int dup2(int fd, int new_fd);
    // Close every open fd in [first, last]. Used by close_range(2).
    // Iterates only over the open fds (not every integer in the range),
    // so a huge range with few open fds is O(open_fds), not O(range).
    void close_range(int first, int last);
    // Set FD_CLOEXEC on every open fd in [first, last] (CLOSE_RANGE_CLOEXEC).
    void cloexec_range(int first, int last);
    // True if `fd` is open.
    bool is_open(int fd) const;
    // FD_CLOEXEC is a property of the descriptor, not of the shared Node: dup()ed
    // descriptors start without it and F_SETFD changes only one of them. execve
    // closes every flagged descriptor (close_on_exec). allocate/dup/dup2 and close
    // clear the flag; creators that were given O_CLOEXEC set it afterwards.
    void set_cloexec(int fd, bool on);
    bool cloexec(int fd) const;
    void close_on_exec();
    // Number of open fds.
    size_t size() const;
    void invalidate_device_mappings(uint64_t addr, uint64_t size);
    int protect_device_mappings(uint64_t addr, uint64_t size, uint64_t prot);
    // Held across a host fork() so the child's copy of mu_ is not locked by a thread that does not exist there.
    std::mutex& mutex_for_fork() { return mu_; }
    // Guards every Node::epoll_watches. Held across a fork like mu_, and never taken while mu_ is held.
    std::mutex& epoll_mutex() { return epoll_mu_; }
private:
    // guest fd → shared Node. shared_ptr so dup()/dup2() can alias.
    mutable std::mutex mu_;
    std::mutex epoll_mu_;
    std::unordered_map<int, std::shared_ptr<Node>> table_;
    std::unordered_set<int> cloexec_;  // descriptors with FD_CLOEXEC; guarded by mu_
    std::atomic<int> fd_limit_{INT_MAX};
    std::atomic<bool> record_locks_used_{false};
    void drop_record_locks(Node* closed);
    // See close_mapped_file. By device and inode, which are asked for once: a program can unmap a locked file any number of
    // times, and every close of any file looks here.
    std::map<std::pair<dev_t, ino_t>, std::vector<int>> held_mapped_files_;
    std::vector<std::weak_ptr<Node>> mapping_devices_;
    std::atomic<bool> has_mapping_devices_{false};
    std::vector<std::shared_ptr<Node>> mapping_devices_snapshot();
};
} // namespace arm64emu::yggdrasil
