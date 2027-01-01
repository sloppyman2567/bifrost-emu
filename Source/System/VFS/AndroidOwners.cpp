// AndroidOwners.cpp — who owns a file, as an Android app sees it.
//
// On the host every file of an app's root belongs to the user who runs Bifrost. Android gives an app its own files only: the
// folders that hold every app's data are the system's, and an app may pass through them but neither list them nor create
// anything there. The owners and modes are those of android15-release: system/core/rootdir/init.rc, and installd for
// /data/user/0.
//
// Decisions are made on the file that a path or descriptor led to, never on the text of the path, so a symlink, a relative
// path and a descriptor all get the same answer.
#include "System/VFS/VFS.hpp"
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
namespace arm64emu::yggdrasil {
namespace {
constexpr uint32_t kRoot = 0, kSystem = 1000, kMediaRw = 1023, kShell = 2000, kMisc = 9998, kFirstApp = 10000, kFirstCacheGroup = 20000;

struct Folder {
    std::string_view path;
    uint32_t uid, gid;
    mode_t mode;
    bool app_files;  // what is inside belongs to the app, not to the folder's owner
    bool guarded;    // the app has the permissions of `mode` here; elsewhere only the owner is shown, because Bifrost's own
                     // framework code runs in the app's process and keeps its files there
};
// A file belongs to the last folder in this list that holds it.
constexpr Folder kFolders[] = {
    {"/", kRoot, kRoot, 0755, false, false},
    {"/data", kSystem, kSystem, 0771, false, true},
    {"/data/app", kSystem, kSystem, 0771, false, true},
    {"/data/dalvik-cache", kRoot, kRoot, 0771, false, false},
    {"/data/local", kRoot, kRoot, 0751, false, false},
    {"/data/local/tmp", kShell, kShell, 0771, false, false},
    {"/data/misc", kSystem, kMisc, 01771, false, false},
    {"/data/misc/asgard", kSystem, kSystem, 0771, true, false},
    {"/data/misc/profiles", kSystem, kSystem, 0771, true, false},
    {"/data/system", kSystem, kSystem, 0775, false, false},
    {"/data/user", kSystem, kSystem, 0711, false, true},
    {"/data/user/0", kSystem, kSystem, 0771, true, true},
    {"/data/user_de", kSystem, kSystem, 0711, false, true},
    {"/data/user_de/0", kSystem, kSystem, 0771, true, true},
    {"/storage", kRoot, kRoot, 0755, false, false},
    {"/storage/emulated", kRoot, kMediaRw, 0755, true, false},
};

struct AppUser { uint32_t uid, gid; };
std::atomic<uint64_t> app_user{0};  // uid and gid of this process; valid when `enabled`
std::atomic<bool> enabled{false};
AppUser user() {
    const uint64_t both = app_user.load(std::memory_order_relaxed);
    return {static_cast<uint32_t>(both), static_cast<uint32_t>(both >> 32)};
}
// A Zygote before it specializes and the system's own processes are not held to an app's permissions.
bool guards_apply() { return enabled.load(std::memory_order_relaxed) && user().uid >= kFirstApp; }

// The folder that what `host_fd` has open is in, or is (`itself`); null outside the app's root.
const Folder* look_up(int host_fd, bool& itself) {
    static const std::string root = Yggdrasil::sandbox_root_path();
    char link[32], target[PATH_MAX];
    itself = false;
    ssize_t length = -1;
    if (host_fd == AT_FDCWD) {
        length = ::readlink("/proc/self/cwd", target, sizeof(target));
    } else if (host_fd >= 0) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", host_fd);
        length = ::readlink(link, target, sizeof(target));
    }
    if (root.empty() || length <= 0 || length == PATH_MAX) return nullptr;
    std::string_view path(target, static_cast<size_t>(length));
    if (path.substr(0, root.size()) != root) return nullptr;
    path.remove_prefix(root.size());
    if (path.empty()) path = "/";
    if (path[0] != '/') return nullptr;
    const Folder* found = nullptr;
    for (const Folder& folder : kFolders) {
        const size_t n = folder.path.size();
        if (path.substr(0, n) != folder.path || (path.size() != n && n != 1 && path[n] != '/')) continue;
        found = &folder;
        itself = path.size() == n;
    }
    return found;
}
// The same for a file whose status is known. Games ask for the same files over and over, and the kernel takes 2.5 us to name one,
// so a thread remembers its last answers. A rename, a link and a new file under an old inode number change the change time.
const Folder* folder_of(int host_fd, const struct stat& st, bool& itself) {
    struct Answer { dev_t dev; ino_t ino; struct timespec changed; const Folder* folder; bool itself; };
    static thread_local Answer answers[64];
    Answer& answer = answers[(st.st_ino ^ st.st_ino >> 6) % 64];
    if (answer.ino != st.st_ino || answer.dev != st.st_dev || answer.changed.tv_sec != st.st_ctim.tv_sec ||
        answer.changed.tv_nsec != st.st_ctim.tv_nsec) {
        const Folder* folder = look_up(host_fd, itself);
        answer = {st.st_dev, st.st_ino, st.st_ctim, folder, itself};
    }
    itself = answer.itself;
    return answer.folder;
}
const Folder* guarded_folder(int host_fd) {
    struct stat st;
    if (!guards_apply() || (host_fd == AT_FDCWD ? ::stat(".", &st) : ::fstat(host_fd, &st)) != 0 || !S_ISDIR(st.st_mode)) return nullptr;
    bool itself = false;
    const Folder* folder = folder_of(host_fd, st, itself);
    return folder && itself && folder->guarded ? folder : nullptr;
}
}  // namespace

void Yggdrasil::set_android_user(uint32_t uid, uint32_t gid) {
    app_user.store(uid | static_cast<uint64_t>(gid) << 32, std::memory_order_relaxed);
    enabled.store(true, std::memory_order_relaxed);
}

void Yggdrasil::show_android_owner(int host_fd, struct stat* st) {
    static const uid_t host_user = ::geteuid();
    if (!enabled.load(std::memory_order_relaxed) || st->st_uid != host_user) return;  // a host file of another user stays
    const AppUser app = user();
    st->st_uid = app.uid;
    st->st_gid = app.gid;
    bool itself = false;
    const Folder* folder = host_fd < 0 ? nullptr : folder_of(host_fd, *st, itself);
    if (!folder || (folder->app_files && !itself)) return;
    st->st_uid = folder->uid;
    st->st_gid = folder->gid;
    if (itself && S_ISDIR(st->st_mode)) st->st_mode = S_IFDIR | folder->mode;
}

bool Yggdrasil::android_folder_denies(int host_fd, int access) {
    const Folder* folder = guarded_folder(host_fd);
    return folder && (access & ~folder->mode & 7);
}

int Yggdrasil::android_create_error(const ParentDir& parent) {
    if (!guards_apply() || !parent.valid() || !android_folder_denies(parent.fd, W_OK)) return 0;
    struct stat st;
    return ::fstatat(parent.fd, parent.base.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 ? EEXIST : EACCES;
}

bool Yggdrasil::android_remove_denied(const ParentDir& parent) {
    return android_create_error(parent) == EEXIST;  // a missing name is the host's ENOENT
}

int Yggdrasil::open_for_guest(int host_dirfd, const std::string& path, int flags, mode_t mode) {
    const auto refuse = [] { errno = EACCES; return -1; };
    if (!guards_apply() || (flags & O_PATH)) return open_host_at(host_dirfd, path, flags, mode);
    if ((flags & O_TMPFILE) == O_TMPFILE) {
        const int folder = open_confined_path(host_dirfd, path, true);
        const bool denied = folder >= 0 && android_folder_denies(folder, W_OK);
        if (folder >= 0) ::close(folder);
        return denied ? refuse() : open_host_at(host_dirfd, path, flags, mode);
    }
    int fd = -1;
    if (flags & O_CREAT) {
        // Most of these name a file that is there: only one that isn't needs a look at its folder.
        if (!(flags & O_EXCL)) fd = open_host_at(host_dirfd, path, flags & ~O_CREAT, mode);
        struct stat st;
        if (fd >= 0 && ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) { ::close(fd); errno = EISDIR; return -1; }
        if (fd < 0) {  // asked again as it is: creating "name/", for one, is EISDIR whatever is there
            if (android_create_error(open_parent(host_dirfd, path)) == EACCES) return refuse();
            fd = open_host_at(host_dirfd, path, flags, mode);
        }
    } else {
        fd = open_host_at(host_dirfd, path, flags, mode);
    }
    if (fd < 0 || !android_folder_denies(fd, R_OK)) return fd;
    ::close(fd);
    return refuse();
}

void Yggdrasil::host_owner(uint32_t& uid, uint32_t& gid) {
    if (!enabled.load(std::memory_order_relaxed)) return;
    // Any other owner is refused, also when its number is the host user's, by asking for one that only root may give.
    constexpr uint32_t kUnchanged = UINT32_MAX;
    if (uid == user().uid) uid = ::geteuid();
    else if (uid != kUnchanged) uid = kRoot;
    // Android marks an app's cache folders with a group of their own, which the app is in (multiuser_get_cache_gid).
    if (gid == user().gid || gid == user().uid + (kFirstCacheGroup - kFirstApp)) gid = ::getegid();
    else if (gid != kUnchanged) gid = kRoot;
}
}  // namespace arm64emu::yggdrasil
