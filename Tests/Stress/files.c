// files: a small tree that is created, renamed, linked, read and removed through every kind of path, in the directory the
// runner starts the program in.
#define _GNU_SOURCE
#include "stress.h"
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

enum { SLOTS = 8 };
static int slot[SLOTS];
static char root[PATH_MAX];
static ino_t seen[256];
static int seen_count;

static const char *const names[] = {"a", "b", "c", "a/x", "a/y", "b/x", "b/b", "a/x/x", "link", "link/x", "./a", "a/../b", "a/.", "a/..",
                                    "a/", "b//x", "..", ".", "", "a/../../w/b", "link/../c", "b/../a/x", "c/", "c/.."};
static const char *name(void) {
    static char longer[300];
    if (chance(1)) { memset(longer, 'n', 256); return longer; }
    return names[pick(COUNT(names))];
}
static int node(ino_t inode) {  // a file's number in the last walk; a removed file's inode is given to the next one
    for (int i = 0; i < seen_count; ++i) if (seen[i] == inode) return i;
    if (seen_count == COUNT(seen)) seen_count = 0;
    seen[seen_count] = inode;
    return seen_count++;
}
static int directory(void) {  // never a closed one: which of two errors comes first is not worth a difference
    const int at = (int)pick(SLOTS + 4);
    struct stat s;
    // Known and left alone: in an app, a directory that was removed can't be entered, and its ".." is not found. So an app uses
    // none of those.
    if (as_app && at < SLOTS && slot[at] >= 0 && !fstat(slot[at], &s) && !s.st_nlink) return AT_FDCWD;
    return at < SLOTS && slot[at] >= 0 ? slot[at] : AT_FDCWD;
}
static int slot_of(int fd) { for (int i = 0; i < SLOTS; ++i) if (slot[i] == fd) return i; return -1; }

static void say_same(const struct stat *s) {  // the open files it is, by slot
    say(" is");
    for (int i = 0; i < SLOTS; ++i) {
        struct stat other;
        if (slot[i] >= 0 && !fstat(slot[i], &other) && other.st_ino == s->st_ino && other.st_dev == s->st_dev) say("%d", i);
    }
}

// A name can lead out of the tree through ".." and links; nothing is opened there, and the runner mounts it read-only.
static int outside(int fd) {
    char link[40], where[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    const ssize_t size = readlink(link, where, sizeof(where) - 1);
    if (size < 0) return 1;
    where[size] = 0;
    return strncmp(where, root, strlen(root)) != 0;
}

static void say_stat(const struct stat *s) {
    say(" mode%o links%d", s->st_mode, (int)s->st_nlink);
    if (!S_ISDIR(s->st_mode)) say(" size%lld", (long long)s->st_size);
}

static void begin(void) {
    umask(022);
    NEED(!mkdir("w", 0755) && !chdir("w") && getcwd(root, sizeof(root)));
    for (int i = 0; i < SLOTS; ++i) slot[i] = -1;
}

static void say_listing(int fd) {
    char *found[64];
    int count = 0;
    const int copy = openat(fd, ".", O_RDONLY | O_DIRECTORY);
    DIR *stream = copy < 0 ? NULL : fdopendir(copy);
    if (!stream) { say(" !%d", errno); return; }
    for (struct dirent *entry; (entry = readdir(stream)) && count < 64;) {
        char text[300];
        snprintf(text, sizeof(text), "%.250s:%d", entry->d_name, entry->d_type);
        if (strcmp(entry->d_name, "..")) found[count++] = strdup(text);
    }
    closedir(stream);
    for (int i = 1; i < count; ++i)
        for (int j = i; j && strcmp(found[j - 1], found[j]) > 0; --j) { char *t = found[j]; found[j] = found[j - 1]; found[j - 1] = t; }
    for (int i = 0; i < count; ++i) { say(" %s", found[i]); free(found[i]); }
}

static void step(void) {
    const int dir = directory(), at = (int)pick(SLOTS), fd = slot[at];
    const char *one = name(), *two = name();
    char data[6000];
    struct stat s;
    switch (pick(30)) {
    case 0: case 1: case 2: case 3: case 4: {
        static const int access[] = {O_RDONLY, O_WRONLY, O_RDWR};
        int flags = access[pick(3)];
        if (chance(45)) flags |= O_CREAT;
        if (chance(15)) flags |= O_EXCL;
        if (chance(15)) flags |= O_TRUNC;
        if (chance(20)) flags |= O_APPEND;
        if (chance(20)) flags = (flags & 3) | O_DIRECTORY;
        if (chance(10)) flags |= O_NOFOLLOW;
        if (chance(8)) flags = O_PATH | (flags & (O_NOFOLLOW | O_DIRECTORY));
        if (fd >= 0) close(fd);
        slot[at] = -1;
        const int base = dir == fd && fd >= 0 ? AT_FDCWD : dir;
        slot[at] = openat(base, one, flags, 0666);
        say(" open %d %d/%s", at, slot_of(base), one);
        say(" a%d%s%s%s%s%s%s%s", flags & 3, flags & O_CREAT ? "c" : "", flags & O_EXCL ? "x" : "", flags & O_TRUNC ? "t" : "",
            flags & O_APPEND ? "+" : "", flags & O_DIRECTORY ? "d" : "", flags & O_NOFOLLOW ? "n" : "", (flags & O_PATH) == O_PATH ? "p" : "");
        if (slot[at] < 0) say(" !%d", errno);
        else if (outside(slot[at])) { say(" outside"); close(slot[at]); slot[at] = -1; }
        else { NEED(!fstat(slot[at], &s)); say(" ok"); say_same(&s); }
        break;
    }
    case 5: say(" close %d", at); say_result(close(fd)); slot[at] = -1; break;
    case 6: case 7: {
        const size_t size = pick(chance(80) ? 300 : sizeof(data));
        memset(data, 'A' + (int)pick(26), size);
        say(" write %d %zu", at, size);
        say_result(chance(50) ? write(fd, data, size) : pwrite(fd, data, size, pick(9000)));
        break;
    }
    case 8: case 9: {
        const size_t size = pick(sizeof(data));
        memset(data, 0, sizeof(data));
        const long done = chance(50) ? read(fd, data, size) : pread(fd, data, size, pick(9000));
        say(" read %d %zu", at, size);
        say_result(done);
        if (done > 0) say(" %08x", checksum(data, (size_t)done));
        break;
    }
    case 10: {
        static const int whence[] = {SEEK_SET, SEEK_CUR, SEEK_END};
        const int which = (int)pick(3);
        const long offset = (long)pick(8000) - 1000;
        say(" seek %d %ld %d", at, offset, which);
        say_result(fd >= 0 && !fstat(fd, &s) && S_ISDIR(s.st_mode) ? 0 : lseek(fd, offset, whence[which]));
        break;
    }
    case 11: case 12: say(" mkdir %d/%s", slot_of(dir), one); say_result(mkdirat(dir, one, 0777)); break;
    case 13: say(" unlink %d/%s", slot_of(dir), one); say_result(unlinkat(dir, one, 0)); break;
    case 14: say(" rmdir %d/%s", slot_of(dir), one); say_result(unlinkat(dir, one, AT_REMOVEDIR)); break;
    case 15: case 16: {
        const unsigned flags = chance(70) ? 0 : chance(50) ? 1 /* NOREPLACE */ : 2 /* EXCHANGE */;
        const int other = directory();
        say(" rename%u %d/%s %d/%s", flags, slot_of(dir), one, slot_of(other), two);
        long result = syscall(SYS_renameat2, dir, one, other, two, flags);
        // Onto a directory the source is in, and with a trailing slash: Linux 6.12 looks at the slash first, 7.0 at the directory.
        if (result < 0 && (errno == ENOTEMPTY || errno == EINVAL) && (one[strlen(one) - 1] == '/' || two[strlen(two) - 1] == '/')) errno = ENOTDIR;
        say_result(result);
        break;
    }
    case 17: say(" hardlink %s %d/%s", one, slot_of(dir), two); say_result(linkat(AT_FDCWD, one, dir, two, chance(30) ? AT_SYMLINK_FOLLOW : 0)); break;
    case 18:
        if (chance(50)) two = "link";
        say(" symlink %s %d/%s", one, slot_of(dir), two);
        say_result(symlinkat(one, dir, two));
        break;
    case 19: {
        const long size = readlinkat(dir, one, data, 1 + pick(40));
        say(" readlink %d/%s", slot_of(dir), one);
        say_result(size);
        if (size > 0) say(" %.*s", (int)size, data);
        break;
    }
    case 20: case 21: {
        const int flags = chance(40) ? AT_SYMLINK_NOFOLLOW : 0;
        say(" stat%d %d/%s", !!flags, slot_of(dir), one);
        if (fstatat(dir, one, &s, flags)) say(" !%d", errno); else { say_same(&s); say_stat(&s); }
        break;
    }
    case 22: say(" fstat %d", at); if (fstat(fd, &s)) say(" !%d", errno); else { say_same(&s); say_stat(&s); } break;
    case 23: say(" list %d", slot_of(dir)); say_listing(dir); break;
    case 24: {
        if (chance(50)) { say(" chdir %s", one); say_result(chdir(one)); } else if (as_app && fd >= 0 && !fstat(fd, &s) && !s.st_nlink) { say(" fchdir skipped"); } else { say(" fchdir %d", at); say_result(fchdir(fd)); }
        // Stay inside the tree: it is this program's own, and what is above it is not.
        char where[PATH_MAX];
        const char *inside = getcwd(where, sizeof(where)) ? where : NULL;
        if (!inside) { say(" nowhere!%d", errno); NEED(!chdir(root)); break; }
        if (strncmp(where, root, strlen(root))) { say(" outside"); NEED(!chdir(root)); break; }
        say(" in %s", where + strlen(root));
        break;
    }
    case 25: {
        const long size = pick(7000);
        say(" truncate %d %ld", at, size);
        say_result(chance(60) ? ftruncate(fd, size) : truncate(one, size));
        break;
    }
    case 26: {
        const int to = (int)pick(SLOTS);
        if (to == at || fd < 0) { say(" dup skipped"); break; }
        if (slot[to] >= 0) close(slot[to]);
        slot[to] = fcntl(fd, F_DUPFD_CLOEXEC, 20);
        say(" dup %d to %d flags%d", at, to, fcntl(slot[to], F_GETFD));
        break;
    }
    case 27: {
        const int mode = (int)pick(8);
        say(" access %d/%s %d", slot_of(dir), one, mode);
        say_result(faccessat(dir, one, mode, 0));
        break;
    }
    case 28: {
        const int from = (int)pick(SLOTS);
        const size_t size = pick(5000);
        const int whole = chance(50);
        say(" %s %d to %d %zu", whole ? "sendfile" : "copyrange", from, at, size);
        say_result(whole ? sendfile(fd, slot[from], NULL, size) : copy_file_range(slot[from], NULL, fd, NULL, size, 0));
        break;
    }
    case 29: {
        struct timespec times[2];
        for (int i = 0; i < 2; ++i) { times[i].tv_sec = 1000 + pick(1000); times[i].tv_nsec = pick(1000) * 1000; }
        const int mode = 0600 | (int)pick(0200);
        say(" touch %d/%s chmod%o", slot_of(dir), one, mode);
        say_result(utimensat(dir, one, times, 0));
        if (!fstatat(dir, one, &s, 0)) {
            say(" %lld.%09ld %lld", (long long)s.st_mtim.tv_sec, s.st_mtim.tv_nsec, (long long)s.st_atim.tv_sec);
            if (S_ISREG(s.st_mode)) { say_result(fchmodat(dir, one, (mode_t)mode, 0)); }
        }
        break;
    }
    }
}

static void walk(const char *path, int depth) {
    struct stat s;
    if (depth > 6 || lstat(path, &s)) return;
    flush_line();
    say("  %s node%d", path, node(s.st_ino));
    say_stat(&s);
    if (S_ISREG(s.st_mode)) {
        char data[20000];
        const int fd = open(path, O_RDONLY);
        const ssize_t size = fd < 0 ? -1 : read(fd, data, sizeof(data));
        if (size >= 0) say(" %08x", checksum(data, (size_t)size));
        close(fd);
    }
    if (!S_ISDIR(s.st_mode)) return;
    struct dirent **entries;
    const int count = scandir(path, &entries, NULL, alphasort);
    for (int i = 0; i < count; ++i) {
        char inner[PATH_MAX];
        if (strcmp(entries[i]->d_name, ".") && strcmp(entries[i]->d_name, "..") &&
            snprintf(inner, sizeof(inner), "%s/%s", path, entries[i]->d_name) < (int)sizeof(inner)) walk(inner, depth + 1);
        free(entries[i]);
    }
    if (count >= 0) free(entries);
}
static void end(void) {
    for (int i = 0; i < SLOTS; ++i) if (slot[i] >= 0) close(slot[i]);
    if (chdir(root)) { say(" the tree is gone !%d", errno); return; }
    seen_count = 0;
    walk(".", 0);
}
const struct pattern files_pattern = {"files", begin, step, end};
