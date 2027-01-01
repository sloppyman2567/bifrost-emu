// Node.hpp — abstract file handle (the "node" of the world-tree).
//
// Yggdrasil is the VFS subsystem of bifrost-emu. In Norse cosmology,
// Yggdrasil is the world-tree that connects the nine realms; here it
// connects the guest's path namespace to the host filesystem, procfs,
// devfs, and the BIFROST_ROOT sandbox.
//
// A Node is the abstract base for every open file in the guest. Each
// concrete subclass implements the relevant subset of operations:
//   HostNode     — wraps a host fd (read/write/lseek/fstat via host syscalls)
//   MemfdNode    — wraps a memfd_create'd fd (for synthetic /proc content)
//   FbNode       — wraps the GraphicsBackend's /dev/fb0 fd
//   StdioNode    — wraps stdin/stdout/stderr via dup()
//   AudioNode    — wraps the Audio backend (/dev/dsp, /dev/snd)
//   DirNode      — synthetic directory entry (for /proc and /dev listings)
//
// The FdTable owns the shared_ptr<Node> for each guest fd. close()
// drops the refcount; dup()/dup2() create new fds pointing to the
// same Node (shared ownership).
#pragma once
#include "Bifrost/Types.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
// Forward-declare arm64emu::Memory (used by the ioctl() virtual method).
// The real definition lives in arm64emu:: (core/memory.h).
namespace arm64emu {
    class Memory;
}
namespace arm64emu::yggdrasil {
class FdTable;
// ── Node: abstract file handle ────────────────────────────────────────
class Node : public std::enable_shared_from_this<Node> {
public:
    virtual ~Node() {
        for (const EpollWatch& watch : epoll_watches) if (watch.own_host_fd >= 0) ::close(watch.own_host_fd);
    }
    // Read up to `n` bytes at `off` into `buf`. Returns bytes read, or
    // -errno on failure. If `off` is -1, reads from the current file
    // position (which the Node tracks internally).
    virtual ssize_t read(uint64_t off, void* buf, size_t n) = 0;
    // Write `n` bytes from `buf` at `off`. Returns bytes written, or
    // -errno on failure. If `off` is -1, writes at the current position.
    virtual ssize_t write(uint64_t off, const void* buf, size_t n) = 0;
    // Seek to `off` per `whence` (SEEK_SET/SEEK_CUR/SEEK_END). Returns
    // the new offset, or -errno on failure.
    virtual ssize_t lseek(int64_t off, int whence) = 0;
    // Fill in a struct stat. Returns 0 on success, -errno on failure.
    virtual int fstat(struct stat* st) = 0;
    // Procfs content can use a fresh backing memfd on each open. Its guest
    // identity must still match the directory entry and path stat.
    static uint64_t synthetic_inode(const std::string& path) {
        uint64_t h = 1469598103934665603ULL;
        for (unsigned char c : path) { h ^= c; h *= 1099511628211ULL; }
        return h | 0x8000000000000000ULL;
    }
    // `uid` and `gid` are the guest's: what a process's own files belong to.
    void set_proc_identity(const std::string& path, uint32_t uid, uint32_t gid) {
        proc_uid_ = uid; proc_gid_ = gid;
        proc_inode_ = synthetic_inode(path);
        proc_mode_ = path == "/proc/self/auxv" || path == "/proc/self/environ" ? 0400
                     : path == "/proc/sys/kernel/hostname"                     ? 0644
                                                                               : 0444;
        // A process's directory and the files in it belong to its user.
        const bool process = path == "/proc/self" || path.compare(0, 11, "/proc/self/") == 0 ||
                             (path.size() > 6 && path[6] >= '0' && path[6] <= '9');
        proc_root_owned_ = !process;
    }
    bool has_proc_identity() const { return proc_inode_ != 0; }
    // What Linux reports for the procfs file, for nodes whose backing object has a mode and owner of its own.
    mode_t proc_mode() const { return proc_mode_; }
    bool proc_root_owned() const { return proc_root_owned_; }
    int guest_stat(struct stat* st) {
        int r = fstat(st);
        if (r == 0 && proc_inode_) {
            st->st_dev = 0;
            st->st_ino = proc_inode_;
            if (!proc_root_owned_) { st->st_uid = proc_uid_; st->st_gid = proc_gid_; }
        }
        return r;
    }
    // Dispatch an ioctl. Returns 0 on success, -errno on failure, or
    // INT_MIN if this Node does not handle the request (so the caller
    // can fall back to host passthrough or return -ENOTTY). Default
    // implementation returns INT_MIN (not handled). The `argp` is a
    // guest virtual address; the Node implementation is responsible
    // for marshalling through the Memory if it needs to read/write
    // the argp struct.
    //
    // Previously Ioctl.cpp
    // dispatched on the request code with a big if-else chain and
    // guessed the fd type (framebuffer? tty? something else?). Now
    // each Node subclass owns its own ioctl handling: FbNode handles
    // FBIOGET_*, StdioNode/HostNode handle TCGETS/FIONREAD/etc., and
    // the syscall layer just calls node->ioctl().
    static constexpr int IOCTL_NOT_HANDLED = -0x7fffffff;
    virtual int ioctl(uint32_t /*request*/, uint64_t /*argp*/,
                      Memory& /*mem*/) { return IOCTL_NOT_HANDLED; }
    virtual int ioctl_thread(uint32_t request, uint64_t argp, Memory& mem, CPU&, FdTable&) {
        return ioctl(request, argp, mem);
    }
    // Virtual devices may own their guest mmap; default uses the file path.
    virtual int64_t mmap_guest(Memory&, uint64_t, uint64_t, uint64_t,
                              uint64_t, uint64_t) { return IOCTL_NOT_HANDLED; }
    virtual bool owns_guest_mappings() const { return false; }
    virtual void invalidate_mapping(uint64_t, uint64_t) {}
    virtual int protect_mapping(uint64_t, uint64_t, uint64_t) { return 0; }
    // Whether this Node supports seeking (pipes/sockets don't).
    virtual bool seekable() const { return true; }
    // Hint for fcntl F_GETFL — default to O_RDWR.
    virtual int flags() const { return O_RDWR; }
    // Update cached flags for fcntl F_SETFL. Base is no-op; nodes with
    // a flags_ member override to store it so F_GETFL reflects it
    // even when there is no host fd (virtual nodes).
    virtual void set_flags(int) {}
    // Return the host file descriptor for passthrough operations
    // (getdents64, etc.). Returns -1 if this Node has no host fd.
    virtual int host_fd() const { return -1; }
    // Whether this Node represents a directory (for getdents64 dispatch).
    // DirNode overrides to return true; everything else returns false.
    // Lets getdents64 call into the Node instead
    // of requiring a host fd (synthetic /proc and /dev listings work
    // without a host fd).
    virtual bool is_dir() const { return false; }
    // Read directory entries (only valid when is_dir() returns true).
    // Writes linux_dirent64 records into `buf`, returns total bytes
    // written, 0 at end-of-directory, or -errno on failure. `off` is
    // the seek offset (cookie) returned by the previous getdents call,
    // or 0 for the first call.
    //
    // Default implementation returns -ENOTDIR (caller should have
    // checked is_dir() first).
    virtual ssize_t getdents(uint64_t /*off*/, void* /*buf*/, size_t /*n*/) {
        return -ENOTDIR;
    }
    // fcntl F_SETOWN/F_SETSIG state of this open file description: dup()ed descriptors share it. `owner` is
    // the pid that would receive SIGIO (negative: that process group), 0 for none; `sig` the signal sent
    // instead of SIGIO (0 = SIGIO). Nothing is delivered: the emulator raises no async I/O signals.
    std::string socket_path;  // the guest's name of a pathname socket bound inside BIFROST_ROOT
    std::atomic<bool> async_owner_is_thread{false};  // F_SETOWN_EX with F_OWNER_TID
    std::atomic<int32_t> async_owner{0};
    std::atomic<int32_t> async_sig{0};
    // fcntl F_SETLEASE state: F_RDLCK (0), F_WRLCK (1) or F_UNLCK (2, none). Recorded and read back, never
    // broken: the emulator cannot see another opener, so no break signal is sent.
    std::atomic<int32_t> lease{2};
    // The epoll sets this open file is in, by guest descriptor: Linux keys a watch by both, and copies of a descriptor share
    // this node and its one host descriptor. A second copy in the same set is watched through a host descriptor of its own.
    struct EpollWatch {
        std::weak_ptr<Node> epoll;
        int guest_fd;
        int own_host_fd;  // -1 while it uses host_fd()
    };
    std::vector<EpollWatch> epoll_watches;  // guarded by FdTable::epoll_mutex
private:
    uint64_t proc_inode_ = 0;
    mode_t proc_mode_ = 0444;
    bool proc_root_owned_ = false;
    uint32_t proc_uid_ = 0, proc_gid_ = 0;
};
} // namespace arm64emu::yggdrasil
