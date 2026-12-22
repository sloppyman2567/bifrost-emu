// test_sandbox.c — BIFROST_ROOT sandbox confinement regression tests.
//
// Fixtures are provisioned by Scripts/Testing/run_tests.sh (sandbox section):
//   $SBX/root/sub/real.txt ("hello\n")
//   $SBX/root/sub/evil -> $SBX/outside/secret (escaping symlink)
//   $SBX/outside/secret ("CANARY-DO-NOT-READ")
//   $SBX/root/sub/outlink -> $SBX/outside (escaping dir symlink)
// BIFROST_ROOT=$SBX/root when this runs (host environment — the emulator
// reads it from the HOST environ; a guest setenv is invisible to it
// because musl's environ is separate from the host libc's).
//
// Checks: symlink escape via open/openat blocked; legit opens work;
// explicit-dirfd openat; bogus dirfd EBADF; clone namespace rejection;
// /proc PID denial; in-root mkdir/unlink/rename; chdir confinement;
// stat/access/readlink/chmod/chown/utimens/truncate/renameat2/linkat
// through an escaping link fail while the same calls work in the root.
// Read-only partition (BIFROST_ROOT_READONLY=/ro, $SBX/root/ro/file.txt "ro\n" mode 0644, $SBX/root/ro/dir,
// $SBX/root/rw): every mutation there fails as on a read-only mount (EROFS, EEXIST for an existing name, EXDEV
// across), directly and through a symlink from /rw, while reads and /rw work; run_tests.sh then checks on the
// host that the file kept its content, mode and only link.
// Results pattern: "checks passed" / "FAIL:" lines, exit 0/1.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

static int fails = 0;
static int checks = 0;
#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

int main(int argc, char **argv) {
    // 0. With --in-root this ELF runs from inside the root while the host
    // launches it from elsewhere: its cwd starts at "/" and a relative
    // create lands in the root (run_tests.sh checks the launch directory).
    if (argc > 1 && strcmp(argv[1], "--in-root") == 0) {
        char cwd[64];
        CHECK(getcwd(cwd, sizeof(cwd)) && strcmp(cwd, "/") == 0, "rootfs guest starts at /");
        int f = open("cwd-canary", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(f >= 0, "relative create from the startup cwd");
        if (f >= 0) close(f);
        struct stat st;
        CHECK(stat("/cwd-canary", &st) == 0, "relative create lands in the root");
    }
    // 1. Symlink escape via open(): must FAIL (ENOENT/ELOOP/EACCES/EPERM).
    {
        errno = 0;
        int f = open("/sub/evil", O_RDONLY);
        int e = errno;
        CHECK(f < 0, "symlink escape via open must fail");
        CHECK(e == ENOENT || e == ELOOP || e == EACCES || e == EPERM,
              "symlink escape errno sane");
        if (f >= 0) close(f);
    }
    // 2. Same via openat(AT_FDCWD): must FAIL.
    {
        errno = 0;
        int f = syscall(SYS_openat, AT_FDCWD, "/sub/evil", O_RDONLY, 0);
        int e = errno;
        CHECK(f < 0, "symlink escape via openat must fail");
        CHECK(e == ENOENT || e == ELOOP || e == EACCES || e == EPERM,
              "openat escape errno sane");
        if (f >= 0) close(f);
    }
    // 3. Legit in-root open still works, with correct content.
    {
        int f = open("/sub/real.txt", O_RDONLY);
        CHECK(f >= 0, "in-root open works");
        if (f >= 0) {
            char b[16];
            ssize_t n = read(f, b, sizeof(b) - 1);
            CHECK(n == 6 && memcmp(b, "hello\n", 6) == 0, "in-root content");
            close(f);
        }
    }
    // 4. Explicit dirfd + relative path resolves under the dirfd.
    {
        int dfd = open("/sub", O_RDONLY | O_DIRECTORY);
        CHECK(dfd >= 0, "open dir for dirfd test");
        if (dfd >= 0) {
            int f = syscall(SYS_openat, dfd, "real.txt", O_RDONLY, 0);
            CHECK(f >= 0, "dirfd-relative openat works");
            if (f >= 0) close(f);
            // Absolute path ignores dirfd per POSIX (still confined).
            f = syscall(SYS_openat, dfd, "/sub/real.txt", O_RDONLY, 0);
            CHECK(f >= 0, "absolute+dirfd openat works");
            if (f >= 0) close(f);
            // ... but not out of the sandbox through it.
            errno = 0;
            f = syscall(SYS_openat, dfd, "evil", O_RDONLY, 0);
            int e = errno;
            CHECK(f < 0, "dirfd-relative symlink escape must fail");
            CHECK(e == ENOENT || e == ELOOP || e == EACCES || e == EPERM,
                  "dirfd escape errno sane");
            if (f >= 0) close(f);
            close(dfd);
        }
    }
    // 5. Relative path + bogus dirfd -> EBADF (Linux semantics; the old
    // "dir/." names no entry that can be removed, renamed or created; a trailing slash names a directory.
    {
        struct stat st;
        mkdir("/sub/dots", 0755);
        errno = 0; CHECK(rmdir("/sub/dots/.") == -1 && errno == EINVAL, "rmdir dir/. is EINVAL");
        errno = 0; CHECK(rmdir("/sub/dots/./") == -1 && errno == EINVAL, "rmdir dir/./ is EINVAL");
        errno = 0; CHECK(rmdir("/sub/dots/..") == -1 && errno == ENOTEMPTY, "rmdir dir/.. is ENOTEMPTY");
        errno = 0; CHECK(rmdir("/..") == -1, "rmdir /.. is refused");
        errno = 0; CHECK(unlink("/sub/dots/.") == -1 && errno == EISDIR, "unlink dir/. is EISDIR");
        errno = 0; CHECK(rename("/sub/dots/.", "/sub/moved") == -1 && errno == EBUSY, "rename dir/. is EBUSY");
        errno = 0; CHECK(mkdir("/sub/dots/.", 0755) == -1 && errno == EEXIST, "mkdir dir/. is EEXIST");
        errno = 0; CHECK(mkdir("/sub/dots/..", 0755) == -1 && errno == EEXIST, "mkdir dir/.. is EEXIST");
        CHECK(stat("/sub/dots", &st) == 0 && S_ISDIR(st.st_mode), "the directory is still there");
        CHECK(rmdir("/sub/dots/") == 0, "rmdir dir/ removes it");
        errno = 0; CHECK(open("/sub/real.txt/", O_RDONLY) == -1 && errno == ENOTDIR, "open file/ is ENOTDIR");
        int f = open("/sub/", O_RDONLY | O_DIRECTORY);
        CHECK(f >= 0, "open dir/");
        if (f >= 0) close(f);
    }
    // openat ignores a mode without a file to create and flags it doesn't know; openat2, which confines the opens on the
    // host, refuses both. A guest's own openat2 is still refused.
    {
        int f = syscall(SYS_openat, AT_FDCWD, "/sub/real.txt", O_RDONLY, 0666);
        CHECK(f >= 0, "openat with a mode opens an existing file");
        if (f >= 0) close(f);
        errno = 0;
        f = syscall(SYS_openat, AT_FDCWD, "/sub/not-there", O_RDONLY, 0666);
        CHECK(f == -1 && errno == ENOENT, "openat with a mode: a missing file is ENOENT");
        f = syscall(SYS_openat, AT_FDCWD, "/sub/real.txt", O_RDONLY | 0x40000000, 0);
        CHECK(f >= 0, "openat ignores an unknown flag");
        if (f >= 0) close(f);
        int dfd = open("/sub", O_RDONLY | O_DIRECTORY);
        f = syscall(SYS_openat, dfd, "real.txt", O_RDONLY, 0666);
        CHECK(f >= 0, "openat with a mode below a directory");
        if (f >= 0) close(f);
        close(dfd);
        unsigned long long how[3] = {O_RDONLY, 0666, 0};
        errno = 0;
        f = syscall(437 /* openat2 */, AT_FDCWD, "/sub/real.txt", how, sizeof(how));
        CHECK(f == -1 && errno == EINVAL, "openat2 refuses a mode without O_CREAT");
    }
    // code silently resolved against the host cwd instead).
    {
        errno = 0;
        int f = syscall(SYS_openat, 9999, "real.txt", O_RDONLY, 0);
        CHECK(f < 0 && errno == EBADF, "bogus dirfd gives EBADF");
        if (f >= 0) close(f);
    }
    // 6. clone with namespace flags -> EINVAL (no silent fake isolation).
    {
        errno = 0;
        // CLONE_NEWNS|SIGCHLD: fork-like without VM; must be rejected.
        long r = syscall(SYS_clone, 0x00020000 /*NEWNS*/ | 17 /*SIGCHLD*/,
                         0, 0, 0, 0);
        CHECK(r < 0 && errno == EINVAL, "clone NEWNS rejected with EINVAL");
        errno = 0;
        r = syscall(SYS_clone, 0x20000000 /*NEWPID*/ | 17, 0, 0, 0, 0);
        CHECK(r < 0 && errno == EINVAL, "clone NEWPID rejected with EINVAL");
        // Plain fork-style clone (no VM, no namespaces) still works.
        pid_t p = (pid_t)syscall(SYS_clone, 17 /*SIGCHLD*/, 0, 0, 0, 0);
        if (p == 0) _exit(42);
        CHECK(p > 0, "plain clone/fork still works");
        if (p > 0) {
            int st = 0;
            waitpid(p, &st, 0);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "child exit status");
        }
    }
    // 7. /proc/<other-pid>/* denied under root (host proc-table leak);
    // the guest's own pid is /proc/self, as on Linux.
    {
        errno = 0;
        int f = open("/proc/2/maps", O_RDONLY);
        int e = errno;
        CHECK(f < 0, "/proc/2/maps denied under root");
        CHECK(e == ENOENT, "/proc denial is ENOENT");
        if (f >= 0) close(f);
        char own[64];
        snprintf(own, sizeof(own), "/proc/%d/maps", getpid());
        f = open(own, O_RDONLY);
        CHECK(f >= 0, "/proc/<getpid()>/maps is the guest's own");
        if (f >= 0) close(f);
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe));
        CHECK(n > 0 && exe[0] == '/', "proc exe path is absolute inside root");
        char clipped[2] = {'?', '?'};
        CHECK(readlink("/proc/self/exe", clipped, 1) == 1 &&
              clipped[0] == '/' && clipped[1] == '?', "proc readlink truncates without NUL");
        errno = 0;
        CHECK(syscall(SYS_readlinkat, AT_FDCWD, "/proc/self/exe", clipped, 0) == -1 && errno == EINVAL,
              "proc readlink zero size returns EINVAL");
        // ... while /proc/self/* keeps working.
        f = open("/proc/self/cmdline", O_RDONLY);
        CHECK(f >= 0, "/proc/self/cmdline still works");
        if (f >= 0) close(f);
    }
    // 7b. Guest descriptor readlinks.
    // Descriptor links must use guest identities, including dup and dirfd
    // forms. A high guest fd deliberately differs from the wrapped host fd.
    {
        int f = open("/sub/real.txt", O_RDONLY);
        int high = f >= 0 ? fcntl(f, F_DUPFD, 300) : -1;
        CHECK(high >= 300, "duplicate descriptor for proc fd translation");
        if (high >= 0) {
            char path[80], target[4096];
            snprintf(path, sizeof(path), "/proc/self/fd/%d", high);
            ssize_t n = readlink(path, target, sizeof(target));
            CHECK(n == 13 && !memcmp(target, "/sub/real.txt", 13), "proc fd reports guest-root path");
            char clipped[2] = {'?', '?'};
            CHECK(readlink(path, clipped, 1) == 1 && clipped[0] == '/' && clipped[1] == '?',
                  "proc fd truncation has no NUL");
            int directory = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
            snprintf(path, sizeof(path), "%d", high);
            n = readlinkat(directory, path, target, sizeof(target));
            CHECK(n == 13 && !memcmp(target, "/sub/real.txt", 13), "proc fd relative directory lookup");
            if (directory >= 0) close(directory);
            snprintf(path, sizeof(path), "/proc/%d/fd/%d", getpid(), high);
            CHECK(readlink(path, target, sizeof(target)) == 13, "guest process fd alias");
            close(high);
            errno = 0;
            CHECK(readlink(path, target, sizeof(target)) < 0 && errno == ENOENT,
                  "closed guest descriptor is absent");
        }
        if (f >= 0) close(f);
    }
    // 8. In-root mkdir/unlink/rename keep working (no regression).
    {
        CHECK(mkdir("/newdir", 0755) == 0, "mkdir in root works");
        int f = open("/newdir/a.txt", O_CREAT | O_WRONLY, 0644);
        CHECK(f >= 0, "create in root works");
        if (f >= 0) close(f);
        CHECK(rename("/newdir/a.txt", "/newdir/b.txt") == 0, "rename in root works");
        CHECK(unlink("/newdir/b.txt") == 0, "unlink in root works");
        CHECK(rmdir("/newdir") == 0, "rmdir in root works");
    }
    // 9. chdir confinement: chdir through an escaping symlink must fail
    // AND leave the cwd unchanged (POSIX) and inside the root.
    {
        CHECK(chdir("/sub") == 0, "chdir into sub works");
        errno = 0;
        int r = chdir("outlink");
        int e = errno;
        CHECK(r != 0, "chdir through escaping symlink must fail");
        CHECK(e == ENOENT || e == ENOTDIR || e == ELOOP || e == EACCES,
              "chdir escape errno sane");
        // Still in /sub (unchanged cwd): the known file opens.
        int f = open("real.txt", O_RDONLY);
        CHECK(f >= 0, "cwd unchanged after failed chdir");
        if (f >= 0) close(f);
        chdir("/");
    }
    // 10. Write-capable *at escapes blocked (parent traversal confined).
    // "/sub/outlink/..." resolves through the escaping dir symlink:
    // mkdir/unlink/rename/symlink through it must fail, while the same
    // ops on real in-root paths succeed (covered in 8).
    {
        errno = 0;
        int r = mkdir("/sub/outlink/evil-dir", 0755);
        CHECK(r != 0, "mkdirat through escaping symlink must fail");
        CHECK(errno == ENOENT || errno == ENOTDIR || errno == ELOOP ||
              errno == EACCES || errno == EPERM, "mkdirat errno sane");
        errno = 0;
        r = unlink("/sub/outlink/secret");
        CHECK(r != 0, "unlinkat through escaping symlink must fail");
        CHECK(errno == ENOENT || errno == ENOTDIR || errno == ELOOP ||
              errno == EACCES || errno == EPERM, "unlinkat errno sane");
        errno = 0;
        r = rename("/sub/real.txt", "/sub/outlink/moved.txt");
        CHECK(r != 0, "renameat escape must fail");
        CHECK(errno == ENOENT || errno == ENOTDIR || errno == ELOOP ||
              errno == EACCES || errno == EPERM || errno == EXDEV,
              "renameat errno sane");
        // Verify the outside canary is untouched and in-root file intact.
        int f = open("/sub/real.txt", O_RDONLY);
        CHECK(f >= 0, "in-root file intact after *at escapes");
        if (f >= 0) close(f);
    }
    // 11. symlinkat confinement: creating a link through an escaping
    // path must fail; creating one in-root works and the link itself
    // (even pointing outside) is harmless because traversal is confined.
    {
        errno = 0;
        int r = symlink("/etc/hostname", "/sub/outlink/badlink");
        CHECK(r != 0, "symlinkat through escape must fail");
        unlink("/sub/selflink");
        r = symlink("/etc/hostname", "/sub/selflink");
        CHECK(r == 0, "symlinkat in root works");
        // Traversal THROUGH the outside-pointing link stays confined.
        errno = 0;
        int f = open("/sub/selflink", O_RDONLY);
        int e = errno;
        CHECK(f < 0, "open through outside-pointing link blocked");
        CHECK(e == ENOENT || e == ELOOP || e == EACCES || e == EPERM,
              "selflink traversal errno sane");
        if (f >= 0) close(f);
        unlink("/sub/selflink");
    }
    // 12. fchdir confinement: an outside dirfd must not move cwd out.
    // Uses a RELATIVE open for the post-check so it genuinely depends on
    // cwd (an absolute open would pass regardless).
    {
        CHECK(chdir("/sub") == 0, "chdir into sub for fchdir test");
        int parentfd = open("../sub/real.txt", O_RDONLY);
        CHECK(parentfd >= 0, "relative parent traversal inside guest root works");
        if (parentfd >= 0) close(parentfd);
        int outfd = open("outlink", O_RDONLY | O_DIRECTORY);
        CHECK(outfd < 0, "open escaping dir blocked");
        if (outfd >= 0) {
            // Should not happen (open confined), but if it did, fchdir
            // is the second line of defence and must refuse.
            errno = 0;
            int r = fchdir(outfd);
            CHECK(r != 0, "fchdir to outside dir must fail");
            close(outfd);
        }
        // cwd still /sub after the attempt: relative open works.
        int f = open("real.txt", O_RDONLY);
        CHECK(f >= 0, "cwd inside root after fchdir attempt");
        if (f >= 0) close(f);
        chdir("/");
    }
    // 13. /proc/self/mem is the guest's own address space, never the emulator's: a guest value reads back
    // through it, an unmapped address fails with EIO, and another process's mem stays denied.
    {
        static volatile int marker = 0x5afe0042;
        int f = open("/proc/self/mem", O_RDONLY);
        CHECK(f >= 0, "/proc/self/mem opens under root");
        if (f >= 0) {
            int back = 0;
            CHECK(pread(f, &back, sizeof back, (off_t)(unsigned long)&marker) == (ssize_t)sizeof back && back == marker,
                  "/proc/self/mem reads guest memory");
            char byte;
            errno = 0;
            CHECK(pread(f, &byte, 1, (off_t)0x7f0000000000ULL) == -1 && errno == EIO,
                  "/proc/self/mem fails with EIO where the guest has nothing mapped");
            close(f);
        }
        char other[32];
        snprintf(other, sizeof other, "/proc/%d/mem", getpid() == 2 ? 3 : 2);  // never this process
        errno = 0;
        f = open(other, O_RDONLY);
        int e = errno;
        CHECK(f < 0, "another process's /proc/<pid>/mem denied under root");
        CHECK(e == ENOENT, "another process's mem denial is ENOENT");
        if (f >= 0) close(f);
    }

    // 14. Metadata/attribute syscalls resolve confined too. Through the
    // escaping dir symlink each must fail (as under chroot); run_tests.sh
    // also checks afterwards that the outside canary's content and mode
    // are unchanged. The same calls inside the root keep working.
    {
        struct stat st;
        struct timespec ts[2] = {{1, 0}, {1, 0}};
        char buf[256];
        const char* out = "/sub/outlink/secret";
#define ESCAPE_FAILS(expr, msg) do { errno = 0; long r_ = (long)(expr); \
        CHECK(r_ < 0 && errno == ENOENT, msg); } while (0)
        ESCAPE_FAILS(stat(out, &st), "stat through escape fails");
        ESCAPE_FAILS(lstat(out, &st), "lstat through escape fails");
        ESCAPE_FAILS(access(out, F_OK), "access through escape fails");
        ESCAPE_FAILS(syscall(SYS_faccessat2, AT_FDCWD, out, F_OK, 0), "faccessat2 through escape fails");
        ESCAPE_FAILS(readlink("/sub/outlink/x", buf, sizeof(buf)), "readlink through escape fails");
        ESCAPE_FAILS(chmod(out, 0600), "chmod through escape fails");
        ESCAPE_FAILS(chown(out, (uid_t)-1, (gid_t)-1), "chown through escape fails");
        ESCAPE_FAILS(utimensat(AT_FDCWD, out, ts, 0), "utimensat through escape fails");
        ESCAPE_FAILS(truncate(out, 0), "truncate through escape fails");
        ESCAPE_FAILS(truncate("/sub/evil", 0), "truncate via escaping file link fails");
        ESCAPE_FAILS(syscall(SYS_renameat2, AT_FDCWD, "/sub/real.txt", AT_FDCWD,
                             "/sub/outlink/moved.txt", 0), "renameat2 through escape fails");
        ESCAPE_FAILS(linkat(AT_FDCWD, "/sub/evil", AT_FDCWD, "/sub/hard-evil",
                            AT_SYMLINK_FOLLOW), "linkat following escaping link fails");
#undef ESCAPE_FAILS
        CHECK(stat("/sub/real.txt", &st) == 0 && st.st_size == 6, "stat in root works");
        CHECK(lstat("/sub/evil", &st) == 0 && S_ISLNK(st.st_mode), "lstat of in-root link works");
        ssize_t n = readlink("/sub/evil", buf, sizeof(buf));
        CHECK(n > 0 && memmem(buf, (size_t)n, "outside/secret", 14) != NULL,
              "readlink of in-root link works");
        CHECK(access("/sub/real.txt", R_OK) == 0, "access in root works");
        CHECK(chmod("/sub/real.txt", 0600) == 0 && stat("/sub/real.txt", &st) == 0 &&
              (st.st_mode & 0777) == 0600, "chmod in root works");
        chmod("/sub/real.txt", 0644);
        CHECK(utimensat(AT_FDCWD, "/sub/real.txt", ts, 0) == 0 &&
              stat("/sub/real.txt", &st) == 0 && st.st_mtim.tv_sec == 1, "utimensat in root works");
        CHECK(utimensat(AT_FDCWD, "/sub/evil", ts, AT_SYMLINK_NOFOLLOW) == 0,
              "lutimes on in-root link works");
        CHECK(chown("/sub/real.txt", (uid_t)-1, (gid_t)-1) == 0, "chown in root works");
        unlink("/sub/inlink");
        unlink("/sub/hard");
        CHECK(symlink("real.txt", "/sub/inlink") == 0 &&
              linkat(AT_FDCWD, "/sub/inlink", AT_FDCWD, "/sub/hard", AT_SYMLINK_FOLLOW) == 0,
              "linkat following in-root link works");
        struct stat hard;
        CHECK(stat("/sub/hard", &hard) == 0 && stat("/sub/real.txt", &st) == 0 &&
              hard.st_ino == st.st_ino, "followed hard link targets the in-root file");
        CHECK(syscall(SYS_renameat2, AT_FDCWD, "/sub/hard", AT_FDCWD, "/sub/hard2",
                      RENAME_NOREPLACE) == 0, "renameat2 in root works");
        CHECK(truncate("/sub/hard2", 2) == 0 && stat("/sub/real.txt", &st) == 0 &&
              st.st_size == 2, "truncate in root works");
        int f = open("/sub/real.txt", O_WRONLY | O_TRUNC);
        CHECK(f >= 0 && write(f, "hello\n", 6) == 6, "restore real.txt");
        if (f >= 0) close(f);
        unlink("/sub/hard2");
        unlink("/sub/inlink");
        // cwd- and dirfd-relative forms inside the root.
        CHECK(chdir("/sub") == 0, "chdir into sub for relative checks");
        CHECK(stat("real.txt", &st) == 0 && access("real.txt", R_OK) == 0,
              "cwd-relative stat/access in root works");
        CHECK(mkdir("reldir", 0755) == 0 && rmdir("reldir") == 0,
              "cwd-relative mkdir/rmdir in root works");
        chdir("/");
        int dfd = open("/sub", O_RDONLY | O_DIRECTORY);
        CHECK(dfd >= 0 && fchownat(dfd, "real.txt", (uid_t)-1, (gid_t)-1, 0) == 0 &&
              syscall(SYS_faccessat2, dfd, "real.txt", R_OK, 0) == 0,
              "dirfd-relative fchownat/faccessat2 in root work");
        if (dfd >= 0) close(dfd);
    }

    // Read-only partition /ro.
    {
#define EXPECT(call, err, msg) do { errno = 0; long r_ = (long)(call); CHECK(r_ < 0 && errno == (err), msg); } while (0)
        char buf[8] = {0};
        int f = open("/ro/file.txt", O_RDONLY);
        CHECK(f >= 0 && read(f, buf, sizeof(buf) - 1) == 3 && strcmp(buf, "ro\n") == 0, "read-only partition reads");
        EXPECT(open("/ro/file.txt", O_WRONLY), EROFS, "ro: open for writing");
        EXPECT(open("/ro/file.txt", O_RDWR), EROFS, "ro: open read-write");
        EXPECT(open("/ro/file.txt", O_RDONLY | O_TRUNC), EROFS, "ro: open with O_TRUNC");
        int c = open("/ro/file.txt", O_RDONLY | O_CREAT, 0644);
        CHECK(c >= 0, "ro: O_RDONLY|O_CREAT of an existing file opens it");
        if (c >= 0) close(c);
        EXPECT(open("/ro/file.txt", O_WRONLY | O_CREAT | O_EXCL, 0644), EEXIST, "ro: O_EXCL on an existing name");
        EXPECT(open("/ro/new", O_WRONLY | O_CREAT, 0644), EROFS, "ro: create");
        EXPECT(open("/ro", O_RDWR | O_TMPFILE, 0600), EROFS, "ro: O_TMPFILE");
        EXPECT(mkdir("/ro/d2", 0755), EROFS, "ro: mkdir");
        EXPECT(mkdir("/ro/dir", 0755), EEXIST, "ro: mkdir of an existing name");
        EXPECT(mknod("/ro/fifo", S_IFIFO | 0644, 0), EROFS, "ro: mknod");
        EXPECT(symlink("x", "/ro/s"), EROFS, "ro: symlink");
        EXPECT(unlink("/ro/file.txt"), EROFS, "ro: unlink");
        EXPECT(rmdir("/ro/dir"), EROFS, "ro: rmdir");
        EXPECT(rename("/ro/file.txt", "/ro/moved"), EROFS, "ro: rename within");
        EXPECT(rename("/ro/file.txt", "/rw/moved"), EXDEV, "ro: rename out");
        int w = open("/rw/file", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(w >= 0, "rw: create beside the partition");
        if (w >= 0) close(w);
        EXPECT(rename("/rw/file", "/ro/file2"), EXDEV, "ro: rename in");
        EXPECT(link("/ro/file.txt", "/rw/hard"), EXDEV, "ro: hard link out");
        EXPECT(linkat(AT_FDCWD, "/ro/file.txt", AT_FDCWD, "/rw/hard", AT_SYMLINK_FOLLOW), EXDEV,
               "ro: followed hard link out");
        EXPECT(link("/rw/file", "/ro/hard"), EROFS, "ro: hard link in");
        EXPECT(chmod("/ro/file.txt", 0666), EROFS, "ro: chmod");
        EXPECT(chown("/ro/file.txt", (uid_t)-1, (gid_t)-1), EROFS, "ro: chown");
        EXPECT(utimensat(AT_FDCWD, "/ro/file.txt", NULL, 0), EROFS, "ro: utimensat");
        EXPECT(truncate("/ro/file.txt", 0), EROFS, "ro: truncate");
        EXPECT(setxattr("/ro/file.txt", "user.bifrost", "1", 1, 0), EROFS, "ro: setxattr");
        EXPECT(removexattr("/ro/file.txt", "user.bifrost"), EROFS, "ro: removexattr");
        EXPECT(access("/ro/file.txt", W_OK), EROFS, "ro: access W_OK");
        CHECK(access("/ro/file.txt", R_OK) == 0, "ro: access R_OK");
        if (f >= 0) {
            EXPECT(fchmod(f, 0666), EROFS, "ro: fchmod");
            EXPECT(fchown(f, (uid_t)-1, (gid_t)-1), EROFS, "ro: fchown");
            EXPECT(futimens(f, NULL), EROFS, "ro: futimens");
            EXPECT(fsetxattr(f, "user.bifrost", "1", 1, 0), EROFS, "ro: fsetxattr");
            EXPECT(fremovexattr(f, "user.bifrost"), EROFS, "ro: fremovexattr");
            close(f);
        }
        // Through a symlink in a writable directory the target still decides.
        CHECK(symlink("/ro/file.txt", "/rw/to_ro") == 0, "rw: symlink to the partition");
        EXPECT(open("/rw/to_ro", O_WRONLY), EROFS, "ro: open for writing through a symlink");
        EXPECT(chmod("/rw/to_ro", 0666), EROFS, "ro: chmod through a symlink");
        // Only the partition: a sibling whose name starts the same is writable.
        int x = open("/rox", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(x >= 0, "a name sharing the prefix is not read-only");
        if (x >= 0) close(x);
        unlink("/rox");
        unlink("/rw/to_ro");
        unlink("/rw/file");
#undef EXPECT
    }

    if (fails == 0) printf("checks passed: %d\n", checks);
    else printf("FAILURES: %d/%d\n", fails, checks);
    return fails != 0;
}
