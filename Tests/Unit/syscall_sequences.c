// syscall_sequences.c — random but repeatable sequences of system calls, one line per call with its answer.
//
// Built for the host and for the guest from this one source: Linux is the reference, and test_syscall_sequences.sh
// compares the two transcripts. Calls that depend on the machine (times, addresses, inode numbers) print what does not.
// Usage: syscall_sequences files|memory|events|signals SEED STEPS, in an empty directory.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034
#endif
#ifndef SEEK_DATA
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif
#define COUNT(a) ((unsigned)(sizeof(a) / sizeof *(a)))
#define PICK(...) ((const long[]){__VA_ARGS__}[rnd(COUNT(((const long[]){__VA_ARGS__})))])

static uint64_t state;
static unsigned rnd(unsigned n) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return (unsigned)((state >> 20) % n);
}
static int step;
static unsigned hash(const void *data, long n) {  // eight bytes at a time: the interpreter runs this as well
    const unsigned char *p = data;
    uint64_t h = 1469598103934665603u, word;
    for (; n >= 8; n -= 8, p += 8) {
        memcpy(&word, p, 8);
        h = (h ^ word) * 1099511628211u;
        h ^= h >> 29;
    }
    for (; n > 0; n--) h = (h ^ *p++) * 1099511628211u;
    return (unsigned)(h ^ h >> 32);
}
// One line: what was called and what it answered.
static long say(long result, const char *what, ...) {
    const int error = errno;
    va_list args;
    va_start(args, what);
    printf("%d ", step);
    vprintf(what, args);
    va_end(args);
    if (result < 0) printf(" = -%d\n", error); else printf(" = %ld\n", result);
    return result;
}
static char out[1 << 16], in[1 << 16];
static void fill(long n) { for (long i = 0; i < n; i++) out[i] = (char)rnd(256); }

// ── Files ──────────────────────────────────────────────────────────────
static const char *const names[] = {"a", "b", "c", "d", "d/a", "d/b", "d/e", "l", "d/l", "a/x", "nope/x", "", ".", "..", "d/..", "d/../b", "./c", "d/"};
static const char *name(void) { return names[rnd(COUNT(names))]; }
// No "." or "..". A link may only lead to one of these: with "..", or "." and then "d/..", the calls would leave the
// test's directory and change what is around it.
static const char *plain(void) { return names[rnd(9)]; }
enum { SLOTS = 8 };
static int slot[SLOTS];
static int fd(void) { return rnd(24) ? slot[rnd(SLOTS)] : (int)PICK(-1, 999, AT_FDCWD); }
// A closed or O_PATH descriptor and a position before the file are two mistakes in one call. Which one counts depends on the kernel:
// Linux 7.4 looks at the descriptor first, older ones at the position.
static int two_mistakes(int f, long at) {
    const int flags = fcntl(f, F_GETFL);
    return at < 0 && (flags < 0 || flags & O_PATH);
}
static void put(int f) {
    if (f < 0) return;
    const int i = rnd(SLOTS);
    if (slot[i] >= 0) close(slot[i]);
    slot[i] = f;
}
static void describe(const char *what, int dir, const char *path, int flags) {
    struct stat s;
    memset(&s, 0, sizeof s);
    if (say(fstatat(dir, path, &s, flags), "%s", what)) return;
    const int directory = S_ISDIR(s.st_mode);  // a directory's size and link count belong to the file system
    printf("  mode %o links %ld size %lld\n", s.st_mode, directory ? 0L : (long)s.st_nlink, directory ? 0ll : (long long)s.st_size);
}
static int by_text(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void list(int f) {
    struct entry { uint64_t ino, off; unsigned short len; unsigned char type; char name[]; };
    char *found[64];
    int n = 0;
    lseek(f, 0, SEEK_SET);
    long got = syscall(SYS_getdents64, f, in, sizeof in);
    say(got < 0 ? got : 0, "getdents64");
    for (long at = 0; at < got && n < 64;) {
        struct entry *e = (struct entry *)(in + at);
        at += e->len;
        if (strcmp(e->name, ".") && strcmp(e->name, "..")) found[n++] = e->name;
    }
    qsort(found, n, sizeof *found, by_text);
    for (int i = 0; i < n; i++) printf("  %s\n", found[i]);
}
static void files_step(void) {
    const char *p = name(), *q = name();
    const int f = fd(), g = fd();
    const long n = PICK(0, 1, 7, 100, 4096, 5000, 20000), at = PICK(0, 0, 1, 10, 4095, 4096, 9000, 70000, -1);
    long r;
    switch (rnd(46)) {
        case 0: case 1: case 2: case 3: case 4: case 5: {
            const int flags = (int)(PICK(O_RDONLY, O_WRONLY, O_RDWR, O_RDWR, O_RDWR) |
                                    PICK(0, 0, O_CREAT, O_CREAT, O_CREAT | O_EXCL, O_TRUNC, O_APPEND, O_CREAT | O_APPEND, O_DIRECTORY, O_NOFOLLOW, O_PATH));
            const int mode = (int)PICK(0644, 0600, 0444, 0777);
            r = say(openat(AT_FDCWD, p, flags | O_CLOEXEC, mode), "openat %s access %d creat %d excl %d trunc %d append %d dir %d nofollow %d path %d mode %o", p,
                    flags & 3, !!(flags & O_CREAT), !!(flags & O_EXCL), !!(flags & O_TRUNC), !!(flags & O_APPEND),
                    (flags & O_DIRECTORY) == O_DIRECTORY, !!(flags & O_NOFOLLOW), !!(flags & O_PATH), mode);
            put(r);
            break;
        }
        case 6: case 7: case 8: fill(n); say(write(f, out, n), "write %d %ld", f, n); break;
        case 9: case 10: case 11:
            r = say(read(f, in, n), "read %d %ld", f, n);
            if (r > 0) printf("  %08x\n", hash(in, r));
            break;
        case 12: if (two_mistakes(f, at)) break; fill(n); say(pwrite(f, out, n, at), "pwrite %d %ld at %ld", f, n, at); break;
        case 13:
            if (two_mistakes(f, at)) break;
            r = say(pread(f, in, n, at), "pread %d %ld at %ld", f, n, at);
            if (r > 0) printf("  %08x\n", hash(in, r));
            break;
        case 14: case 15: { const int w = (int)PICK(SEEK_SET, SEEK_CUR, SEEK_END, SEEK_DATA, SEEK_HOLE, 9); struct stat s; if (!fstat(f, &s) && S_ISDIR(s.st_mode)) break; say(lseek(f, at, w), "lseek %d %ld %d", f, at, w); break; }
        case 16: say(ftruncate(f, at), "ftruncate %d %ld", f, at); break;
        case 17: say(truncate(p, at), "truncate %s %ld", p, at); break;
        case 18: { const int m = (int)PICK(0, 1, 2, 3, 8, 0x10, 0x40); if (m == 8 || m == 0x20) break; say(syscall(SYS_fallocate, f, m, at, n), "fallocate %d mode %d at %ld len %ld", f, m, at, n); break; }
        case 19: r = say(dup(f), "dup %d", f); put(r); break;
        case 20: { const int to = slot[rnd(SLOTS)]; if (to < 0) break; say(syscall(SYS_dup3, f, to, PICK(0, O_CLOEXEC, 5)), "dup3 %d to %d", f, to); break; }
        case 21: { const int i = rnd(SLOTS); say(close(slot[i]), "close %d", slot[i]); slot[i] = -1; break; }
        case 22: say(unlinkat(AT_FDCWD, p, 0), "unlink %s", p); break;
        case 23: p = plain(); say(unlinkat(AT_FDCWD, p, AT_REMOVEDIR), "rmdir %s", p); break;
        case 24: say(mkdirat(AT_FDCWD, p, 0755), "mkdir %s", p); break;
        case 25: p = plain(); q = plain(); say(renameat(AT_FDCWD, p, AT_FDCWD, q), "rename %s to %s", p, q); break;
        case 26: { p = plain(); q = plain(); const unsigned how = (unsigned)PICK(1, 2, 3, 8); say(syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, q, how), "renameat2 %s to %s flags %u", p, q, how); break; }
        case 27: {  // one thing wrong at a time: which of two errors comes first is not worth copying
            p = plain();
            const int how = access(p, F_OK) ? 0 : (int)PICK(0, AT_SYMLINK_FOLLOW, 0x20000);
            say(linkat(AT_FDCWD, p, AT_FDCWD, how ? plain() : q, how), "link %s flags %x", p, how);
            break;
        }
        case 28: p = plain(); say(symlinkat(p, AT_FDCWD, q), "symlink %s from %s", p, q); break;
        case 29: { const long size = PICK(0, 1, 100); r = say(syscall(SYS_readlinkat, AT_FDCWD, p, in, size), "readlink %s size %ld", p, size); if (r > 0) printf("  %.*s\n", (int)r, in); break; }
        case 30: { char what[64]; const int fl = (int)PICK(0, AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH, 0x80000); snprintf(what, sizeof what, "fstatat %s flags %x", p, fl); if (strstr(p, "..") || !strcmp(p, ".") || (!*p && fl == AT_EMPTY_PATH)) break; describe(what, AT_FDCWD, p, fl); break; }
        case 31: { char what[32]; snprintf(what, sizeof what, "fstat %d", f); if (f == AT_FDCWD) break; describe(what, f, "", AT_EMPTY_PATH); break; }
        case 32: { const int mode = (int)PICK(F_OK, R_OK, W_OK, X_OK, R_OK | W_OK, 9); say(syscall(SYS_faccessat, AT_FDCWD, p, mode), "faccessat %s %d", p, mode); break; }
        case 33: { if (strstr(p, "..") || !strcmp(p, ".")) break; const int mode = (int)PICK(0644, 0600, 0444, 0755, 0); say(syscall(SYS_fchmodat, AT_FDCWD, p, mode), "chmod %s %o", p, mode); break; }
        case 34: say(fcntl(f, F_GETFL) & (O_ACCMODE | O_APPEND | O_NONBLOCK | O_PATH), "F_GETFL %d", f); break;
        case 35: { const int fl = (int)PICK(0, O_APPEND, O_NONBLOCK, O_APPEND | O_NONBLOCK, O_RDWR); say(fcntl(f, F_SETFL, fl), "F_SETFL %d", f); break; }
        case 36: { const int on = rnd(2); say(fcntl(f, F_SETFD, on), "F_SETFD %d %d", f, on); say(fcntl(f, F_GETFD), "F_GETFD %d", f); break; }
        case 37: { if (f < 0 || g < 0 || f == 999 || g == 999) break; off_t o = at; r = sendfile(f, g, rnd(2) ? &o : 0, n); say(r, "sendfile %d from %d len %ld", f, g, n); printf("  %ld\n", (long)o); break; }
        case 38: { if (f < 0 || g < 0 || f == 999 || g == 999) break; off_t a = at, b = PICK(0, 5, 4096); say(syscall(SYS_copy_file_range, g, &a, f, &b, n, 0), "copy_file_range %d to %d len %ld at %ld", g, f, n, at); printf("  %ld %ld\n", (long)a, (long)b); break; }
        case 39: { fill(300); struct iovec v[3] = {{out, 100}, {out + 100, (size_t)PICK(0, 10)}, {out + 150, 150}}; const int c = (int)PICK(0, 1, 3, 3, -1, 2000); say(writev(f, v, c), "writev %d %d", f, c); break; }
        case 40: { struct iovec v[3] = {{in, 10}, {in + 10, 90}, {in + 100, 5000}}; r = say(readv(f, v, 3), "readv %d", f); if (r > 0) printf("  %08x\n", hash(in, r)); break; }
        case 41: { const int how = (int)PICK(LOCK_SH, LOCK_EX, LOCK_UN, 7) | LOCK_NB; say(flock(f, how), "flock %d %d", f, how); break; }
        case 42: { struct flock l = {.l_type = (short)PICK(F_RDLCK, F_WRLCK, F_UNLCK), .l_whence = (short)PICK(SEEK_SET, SEEK_END), .l_start = at, .l_len = n}; const int how = (int)PICK(F_SETLK, F_OFD_SETLK, F_GETLK); say(fcntl(f, how, &l), "lock %d cmd %s start %ld len %ld", f, how == F_SETLK ? "set" : how == F_GETLK ? "get" : "ofd", at, n); if (how == F_GETLK) printf("  type %d\n", l.l_type); break; }
        case 43: { struct stat s; if (!fstat(f, &s) && S_ISDIR(s.st_mode) && !(fcntl(f, F_GETFL) & O_PATH)) list(f); break; }
        case 44: { struct timespec t[2] = {{PICK(1000, 5), PICK(0, UTIME_OMIT, 1000000000)}, {77, PICK(0, 5, UTIME_OMIT)}}; if (strstr(p, "..") || !strcmp(p, ".")) break; if (!say(utimensat(AT_FDCWD, p, t, (int)PICK(0, AT_SYMLINK_NOFOLLOW)), "utimensat %s", p) && t[1].tv_nsec != UTIME_OMIT) { struct stat s; if (!lstat(p, &s) && !S_ISLNK(s.st_mode)) printf("  %ld.%ld\n", (long)s.st_mtim.tv_sec, s.st_mtim.tv_nsec); } break; }
        default: { static const char *const keys[] = {"user.one", "user.two", "bad", "user."}; const char *k = keys[rnd(4)]; const long size = PICK(0, 2, 64);
            if (strstr(p, "..") || !strcmp(p, ".")) break;
            switch (rnd(6)) {
                case 0: say(setxattr(p, k, "value", 5, (int)PICK(0, XATTR_CREATE, XATTR_REPLACE)), "setxattr %s %s", p, k); break;
                case 1: r = say(getxattr(p, k, in, size), "getxattr %s %s size %ld", p, k, size); if (r > 0 && size) printf("  %.*s\n", (int)r, in); break;
                case 2: say(removexattr(p, k), "removexattr %s %s", p, k); break;
                case 3: if (f >= 0) say(fsetxattr(f, k, "other", 5, 0), "fsetxattr %d %s", f, k); break;
                case 4: if (f < 0) break; r = say(fgetxattr(f, k, in, size), "fgetxattr %d %s size %ld", f, k, size); if (r > 0 && size) printf("  %.*s\n", (int)r, in); break;
                default: say(lgetxattr(p, k, in, size), "lgetxattr %s %s size %ld", p, k, size);
            }
        }
    }
}

// ── Memory ─────────────────────────────────────────────────────────────
enum { PAGES = 48 };
static char *area;
static long page;
// One file on disk and one in memory. Only the second ever ends inside a page: what is written behind the end of the first
// is cleared whenever the kernel saves the file, at a time of its own.
static int backing[2];
static void look(void) {  // every page of the window: its contents, or that it cannot be read
    unsigned all = 0;
    int readable = 0;
    for (int i = 0; i < PAGES; i++) {
        struct iovec to = {in, page}, from = {area + i * page, page};
        const long r = syscall(SYS_process_vm_readv, getpid(), &to, 1L, &from, 1L, 0L);
        all = all * 31 + (r == page ? hash(in, page) : 7u);
        readable += r == page;
    }
    printf("  %d readable %08x\n", readable, all);
}
static void memory_step(void) {
    const long first = rnd(PAGES), count = 1 + rnd(rnd(4) ? 6 : PAGES);
    const long pages = first + count > PAGES ? PAGES - first : count;
    char *at = area + first * page;
    const int prot = (int)PICK(PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE, PROT_READ | PROT_EXEC);
    const int f = backing[rnd(2)];
    const long off = PICK(0, 1, 3, 8, 14, 40);
    char *got;
    switch (rnd(17)) {
        case 0: case 1:
            got = mmap(at, pages * page, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            say(got == at ? 0 : -1, "mmap anon %ld+%ld prot %d", first, pages, prot);
            break;
        case 2: case 3: {
            const int shared = rnd(2);
            got = mmap(at, pages * page, prot, (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, f, off * page);
            say(got == at ? 0 : -1, "mmap file %ld+%ld prot %d shared %d file %d offset %ld", first, pages, prot, shared, f == backing[1], off);
            break;
        }
        case 4: say(munmap(at + PICK(0, 0, 0, 1), pages * page), "munmap %ld+%ld", first, pages); break;
        case 5: case 6: say(mprotect(at, pages * page - PICK(0, 0, 100), prot), "mprotect %ld+%ld prot %d", first, pages, prot); break;
        case 7: case 8: case 9: {  // written by the kernel: a page that cannot be written ends the call, not the program
            // Linux copies all the private pages of a call before it writes any. One that has the same page of a file both
            // shared and private can differ here (seed 2094, 500 steps).
            const long n = PICK(1, 300, 4096, 9000);
            fill(n);
            struct iovec from = {out, n}, to = {at + PICK(0, 17, 4000), n};
            say(syscall(SYS_process_vm_writev, getpid(), &from, 1L, &to, 1L, 0L), "store %ld bytes at page %ld", n, first);
            break;
        }
        case 10: { const int advice = (int)PICK(MADV_DONTNEED, MADV_DONTNEED, MADV_WILLNEED, MADV_NORMAL, MADV_REMOVE, 99, MADV_DONTFORK, MADV_DOFORK); say(madvise(at, pages * page, advice), "madvise %ld+%ld %d", first, pages, advice); break; }
        case 11: say(msync(at, pages * page, (int)PICK(MS_SYNC, MS_ASYNC, MS_INVALIDATE | MS_SYNC, MS_SYNC | MS_ASYNC, 64)), "msync %ld+%ld", first, pages); break;
        case 12: case 13: {
            // A piece of a mapping made here: whether an older range is one mapping or several is the kernel's business.
            const long skip = rnd(3), old = 1 + rnd(5), size = 1 + rnd(7), whole = skip + old + rnd(3);
            const int moves = rnd(2), file = rnd(3), shared = moves || rnd(2), how = prot | (file ? 0 : PROT_READ | PROT_WRITE);
            if (first + whole > PAGES) break;
            got = file ? mmap(at, whole * page, how, (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, f, off * page)
                       : mmap(at, whole * page, how, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (got != at) break;
            if (!file) for (long i = 0; i < whole; i++) memset(at + i * page, (int)rnd(256), 100);
            else if (!shared) {  // a changed page in a private mapping; by the kernel, since the file may have got shorter
                struct iovec from = {out, 50}, to = {at + skip * page, 50};
                fill(50);
                syscall(SYS_process_vm_writev, getpid(), &from, 1L, &to, 1L, 0L);
            }
            char *from = at + skip * page;
            if (moves) {
                const long to = rnd(PAGES);
                if (to + size > PAGES) break;
                got = mremap(from, old * page, size * page, MREMAP_MAYMOVE | MREMAP_FIXED, area + to * page);
                say(got == area + to * page ? 0 : -1, "mremap %ld+%ld of %ld to %ld+%ld file %d shared %d", first + skip, old, whole, to, size, file, shared);
            } else {
                if (first + skip + size > PAGES) break;  // what is behind the window differs between the two
                got = mremap(from, old * page, size * page, 0);
                say(got == from ? 0 : -1, "mremap %ld+%ld of %ld to %ld file %d shared %d", first + skip, old, whole, size, file, shared);
            }
            break;
        }
        case 14: { unsigned char v[PAGES]; say(mincore(at, pages * page, v) ? -1 : 0, "mincore %ld+%ld", first, pages); break; }
        case 15: { const long size = PICK(0, 3, 10, 16) * page + (f == backing[1] ? PICK(0, 0, 500) : 0); say(ftruncate(f, size), "ftruncate file %d to %ld", f == backing[1], size); break; }
        default: {
            const long n = f == backing[1] ? PICK(5, 4096, 6000) : 2 * page, o = f == backing[1] ? PICK(0, 4000, 8192) : PICK(0, 1, 5) * page;
            fill(n);
            say(pwrite(f, out, n, o), "pwrite file %d %ld at %ld", f == backing[1], n, o);
        }
    }
    look();
}

// ── Pipes, sockets, counters, timers and what waits for them ───────────
static int ev[12], evs, ep;
static int one(void) { return rnd(30) ? ev[rnd(evs)] : -1; }
static void ready(void) {
    struct pollfd p[12];
    for (int i = 0; i < evs; i++) p[i] = (struct pollfd){ev[i], POLLIN | POLLOUT | POLLRDHUP | POLLPRI, 0};
    say(poll(p, evs, 0), "poll");
    for (int i = 0; i < evs; i++) printf(" %x", p[i].revents);
    putchar('\n');
}
static void events_step(void) {
    const int f = one();
    const long n = PICK(0, 1, 8, 8, 100, 5000, 60000);
    long r;
    switch (rnd(23)) {
        case 19: case 20: {
            const long part = PICK(0, 8, 8, 100, 3000);
            struct iovec v[3] = {{in, part}, {in + 5000, (size_t)PICK(0, 8, 100)}, {in + 10000, 50000}};
            memset(in, 0, sizeof in);
            r = say(readv(f, v, (int)PICK(1, 2, 3)), "readv %d first %ld", f, part);
            if (r > 0) printf("  %08x\n", hash(in, sizeof in));
            break;
        }
        case 21: {
            if (f >= ev[8]) break;  // counters and timers take each buffer as a write of its own
            fill(2000);
            uint64_t count = 3;
            memcpy(out, &count, 8);
            struct iovec v[3] = {{out, (size_t)PICK(0, 8, 8, 300)}, {out + 300, (size_t)PICK(0, 8, 700)}, {out + 1000, (size_t)PICK(0, 1000)}};
            say(writev(f, v, (int)PICK(1, 2, 3)), "writev %d", f);
            break;
        }
        case 0: case 1: case 2: {
            uint64_t v = PICK(0, 1, 5, 1000);
            fill(n);
            memcpy(out, &v, 8);
            say(write(f, out, n), "write %d %ld", f, n);
            break;
        }
        case 3: case 4: case 5: case 6:
            r = say(read(f, in, n), "read %d %ld", f, n);
            if (r > 0) printf("  %08x\n", hash(in, r));
            break;
        case 7: { const int events = (int)PICK(EPOLLIN, EPOLLOUT, EPOLLIN | EPOLLOUT, EPOLLIN | EPOLLET, EPOLLIN | EPOLLONESHOT, 0); struct epoll_event e = {events, {.u64 = 100 + (unsigned)f}}; const int op = (int)PICK(EPOLL_CTL_ADD, EPOLL_CTL_ADD, EPOLL_CTL_MOD, EPOLL_CTL_DEL, 9); say(epoll_ctl(ep, op, f, &e), "epoll_ctl %d fd %d events %x", op, f, events); break; }
        case 8: case 9: {
            struct epoll_event e[12];
            const int room = (int)PICK(12, 12, 12, 0);
            r = say(epoll_wait(ep, e, room, 0), "epoll_wait %d", room);
            unsigned sum = 0;  // the order is the kernel's
            for (int i = 0; i < r; i++) sum += (unsigned)e[i].data.u64 * 1000 + e[i].events;
            if (r > 0) printf("  %u\n", sum);
            break;
        }
        case 10: { int left = -1; say(ioctl(f, FIONREAD, &left), "FIONREAD %d", f); printf("  %d\n", left); break; }
        case 11: say(shutdown(f, (int)PICK(SHUT_RD, SHUT_WR, 9)), "shutdown %d", f); break;
        case 12: { const int fl = (int)PICK(MSG_PEEK, MSG_TRUNC, 0) | MSG_DONTWAIT; r = say(recv(f, in, n, fl), "recv %d %ld flags %x", f, n, fl); if (r > 0) printf("  %08x\n", hash(in, r < n ? r : n)); break; }
        case 13: fill(n); say(send(f, out, n, MSG_DONTWAIT | MSG_NOSIGNAL), "send %d %ld", f, n); break;
        case 14: {  // a message with a descriptor in it
            char control[CMSG_SPACE(sizeof(int))] = {0};
            struct iovec v = {out, (size_t)PICK(1, 20)};
            struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &ev[0], sizeof(int));
            say(sendmsg(f, &m, MSG_DONTWAIT | MSG_NOSIGNAL), "sendmsg %d with a descriptor", f);
            break;
        }
        case 15: {
            char control[64] = {0};
            struct iovec v = {in, 50};
            struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = rnd(3) ? sizeof control : 0};
            r = say(recvmsg(f, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC), "recvmsg %d", f);
            struct cmsghdr *c = r < 0 ? 0 : CMSG_FIRSTHDR(&m);
            if (r >= 0) printf("  flags %x control %d\n", m.msg_flags & ~MSG_CMSG_CLOEXEC, c ? c->cmsg_type : -1);
            if (c && c->cmsg_type == SCM_RIGHTS) { int got; memcpy(&got, CMSG_DATA(c), sizeof got); printf("  closed %d\n", close(got)); }
            break;
        }
        case 16: { const int g = one(); r = say(syscall(SYS_splice, f, 0L, g, 0L, n, 2L), "splice %d to %d len %ld", f, g, n); break; }
        case 17: { const int g = one(); say(syscall(SYS_tee, f, g, n, 2L), "tee %d to %d len %ld", f, g, n); break; }
        case 18: { struct itimerspec t = {{0, 0}, {PICK(0, 1000), PICK(0, 1, 2000000000)}}, old; const int abs = (int)PICK(0, 0, 1); r = say(timerfd_settime(f, abs, &t, 0), "timerfd_settime %d", f); if (!r) { struct timespec ms = {0, 2000000}; nanosleep(&ms, 0); say(timerfd_gettime(f, &old), "timerfd_gettime"); printf("  armed %d\n", old.it_value.tv_sec || old.it_value.tv_nsec); } break; }
        default: { int v = 0; socklen_t len = sizeof v; const int o = (int)PICK(SO_TYPE, SO_ERROR, SO_DOMAIN, SO_ACCEPTCONN, SO_PASSCRED); say(getsockopt(f, SOL_SOCKET, o, &v, &len), "getsockopt %d %d", f, o); printf("  %d\n", v); }
    }
    ready();
}

// ── Signals ────────────────────────────────────────────────────────────
static volatile sig_atomic_t log_at;
static int log_of[4096];
static void note(int what) { if (log_at < 4095) log_of[log_at++] = what; }
static void handler(int s) { note(s); }
static void detailed(int s, siginfo_t *i, void *context) { (void)context; note(s * 100000 + (i->si_code == SI_QUEUE ? 50000 + i->si_value.sival_int : i->si_code == SI_TKILL ? 1 : i->si_code == SI_USER ? 2 : 3)); }
static void nested(int s) { note(s); raise(SIGUSR2); note(-s); }
static const int sigs[] = {SIGUSR1, SIGUSR2, SIGHUP, SIGCHLD, SIGURG, SIGALRM};
static int sig(void) { return rnd(4) ? sigs[rnd(COUNT(sigs))] : SIGRTMIN + 1 + (int)rnd(3); }
static int label(int s) { return s >= SIGRTMIN ? 1000 + s - SIGRTMIN : s; }  // the two C libraries keep different real-time signals
static void some(sigset_t *set) { sigemptyset(set); for (int i = rnd(5); i > 0; i--) sigaddset(set, sig()); }
static void show(const char *what, const sigset_t *set) {
    printf("  %s", what);
    for (unsigned i = 0; i < COUNT(sigs); i++) if (sigismember(set, sigs[i])) printf(" %d", sigs[i]);
    for (int i = 1; i < 4; i++) if (sigismember(set, SIGRTMIN + i)) printf(" rt%d", i);
    putchar('\n');
}
static int by_value(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static void signals_step(void) {
    const int s = sig(), before = log_at;
    sigset_t set, old;
    switch (rnd(13)) {
        case 0: case 1: case 2: {
            struct sigaction a;
            memset(&a, 0, sizeof a);
            const int kind = rnd(5);
            a.sa_flags = (int)(PICK(0, SA_RESTART, SA_NODEFER, SA_RESETHAND, SA_ONSTACK));
            if (s >= SIGRTMIN) a.sa_flags &= ~(int)SA_RESETHAND;  // one that ends the program has a different number in each library
            if (kind == 1) { a.sa_sigaction = detailed; a.sa_flags |= SA_SIGINFO; }
            else a.sa_handler = kind == 0 ? handler : kind == 2 ? nested : SIG_IGN;
            some(&a.sa_mask);
            if (s == SIGUSR2 && kind == 2) break;  // it would call itself for ever
            say(sigaction(s, &a, 0), "sigaction %d kind %d flags %x", label(s), kind, a.sa_flags);
            break;
        }
        case 3: case 4: { const int how = (int)PICK(SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK); some(&set); say(sigprocmask(how, &set, &old), "sigprocmask %d", how); show("was", &old); break; }
        case 5: case 6: case 7: {
            struct sigaction a;
            sigaction(s, 0, &a);
            sigprocmask(SIG_BLOCK, 0, &old);
            if (a.sa_handler == SIG_DFL && s != SIGCHLD && s != SIGURG) break;  // it would end the program, now or later
            const int how = rnd(3);
            union sigval v = {.sival_int = (int)rnd(100)};
            say(how == 0 ? raise(s) : how == 1 ? kill(getpid(), s) : sigqueue(getpid(), s, v), "send %d how %d", label(s), how);
            break;
        }
        case 8: sigpending(&set); say(0, "sigpending"); show("pending", &set); break;
        case 9: { some(&set); struct timespec none = {0, 0}; siginfo_t i; memset(&i, 0, sizeof i); const int got = sigtimedwait(&set, &i, &none); say(got < 0 ? -1 : label(got), "sigtimedwait"); if (got > 0) printf("  code %d\n", i.si_code == SI_TKILL ? SI_USER : i.si_code /* glibc does this itself */); break; }
        case 10: {
            some(&set);
            const int f = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
            struct signalfd_siginfo i[4];
            const long r = read(f, i, sizeof i);
            say(r, "signalfd");
            for (long k = 0; k < r / (long)sizeof *i; k++) printf("  %d code %d\n", label(i[k].ssi_signo), i[k].ssi_code);
            close(f);
            break;
        }
        case 11: {
            static char stack[65536];
            stack_t to = {.ss_sp = stack, .ss_size = (size_t)PICK(65536, 100), .ss_flags = (int)PICK(0, 0, SS_DISABLE, 99)}, was;
            if (!say(sigaltstack(&to, &was), "sigaltstack")) printf("  was %d\n", was.ss_flags);
            break;
        }
        default: {
            fflush(stdout);
            const int code = (int)rnd(256), killed = rnd(3) == 0;
            const pid_t child = fork();
            if (!child) { if (killed) { signal(SIGTERM, SIG_DFL); sigemptyset(&set); sigprocmask(SIG_SETMASK, &set, 0); kill(getpid(), SIGTERM); } _exit(code); }
            int status = -1;
            pid_t got;
            do got = waitpid(child, &status, 0); while (got < 0 && errno == EINTR);
            say(got == child ? 0 : -1, "waitpid");
            printf("  status %x\n", got == child ? status : 0);
        }
    }
    // Several at once: Linux runs the last one's handler first, an order no program may rely on.
    printf("  handled");
    qsort(log_of + before, log_at - before, sizeof *log_of, by_value);
    for (int i = before; i < log_at; i++) {
        int v = log_of[i], s2 = abs(v) >= 100000 ? v / 100000 : abs(v);
        printf(" %s%d", v < 0 ? "-" : "", label(s2));
        if (v >= 100000) printf(":%d", v % 100000);
    }
    putchar('\n');
    if (log_at > 3000) log_at = 0;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    const char kind = argv[1][0];
    state = 88172645463325252ull ^ (strtoull(argv[2], 0, 0) * 0x9E3779B97F4A7C15ull);
    const int steps = atoi(argv[3]);
    page = sysconf(_SC_PAGESIZE);
    umask(022);
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < SLOTS; i++) slot[i] = -1;
    if (kind == 'm') {
        area = mmap(0, (PAGES + 2) * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        area += page;
        for (int i = 0; i < 2; i++) {
            backing[i] = i ? memfd_create("backing", 0) : open("backing", O_RDWR | O_CREAT | O_TRUNC, 0600);
            fill(sizeof out);
            say(write(backing[i], out, 14 * page + i * 777), "backing");
        }
    } else if (kind == 'e') {
        int p[2];
        pipe2(p, O_NONBLOCK); ev[evs++] = p[0]; ev[evs++] = p[1];
        pipe2(p, O_NONBLOCK); ev[evs++] = p[0]; ev[evs++] = p[1];
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p); ev[evs++] = p[0]; ev[evs++] = p[1];
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, p); ev[evs++] = p[0]; ev[evs++] = p[1];
        ev[evs++] = eventfd(0, EFD_NONBLOCK);
        ev[evs++] = eventfd(3, EFD_NONBLOCK | EFD_SEMAPHORE);
        ev[evs++] = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
        ep = epoll_create1(0);
    } else if (kind == 's') {
        struct sigaction a;
        memset(&a, 0, sizeof a);
        a.sa_handler = handler;
        for (unsigned i = 0; i < COUNT(sigs); i++) if (sigs[i] != SIGCHLD && sigs[i] != SIGURG) sigaction(sigs[i], &a, 0);
        for (int i = 1; i < 4; i++) sigaction(SIGRTMIN + i, &a, 0);
    }
    for (step = 0; step < steps; step++) {
        if (kind == 'f') files_step();
        else if (kind == 'm') memory_step();
        else if (kind == 'e') events_step();
        else signals_step();
        fflush(stdout);
    }
    puts("end");
    return 0;
}
