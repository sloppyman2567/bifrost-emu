// test_android_owners.c — file owners and the folders with every app's data, as an Android app sees them (AndroidOwners.cpp).
//
// Run by Scripts/Testing/test_android_owners.sh with an app's id, in a root laid out as Asgard's: every folder is the host
// user's with mode 755, and /data/data is a link to user/0. The wanted owners and modes are init.rc's and installd's.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, what, errno); failures++; } } while (0)
#define REFUSED(call, error) do { errno = 0; long r_ = (long)(call); CHECK(r_ == -1 && errno == (error), #call); } while (0)

static void owned(const char *path, unsigned uid, unsigned gid, int mode) {
    struct stat st, again;
    unsigned char extended[256] = {0};  // struct statx: stx_uid at 20, stx_gid at 24, stx_mode at 28
    unsigned x_uid, x_gid;
    unsigned short x_mode;
    CHECK(lstat(path, &st) == 0 && st.st_uid == uid && st.st_gid == gid, path);
    if (mode >= 0) CHECK((st.st_mode & 07777) == (unsigned)mode, path);
    CHECK(syscall(SYS_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, 0x7ff, extended) == 0, path);
    memcpy(&x_uid, extended + 20, 4); memcpy(&x_gid, extended + 24, 4); memcpy(&x_mode, extended + 28, 2);
    CHECK(x_uid == st.st_uid && x_gid == st.st_gid && x_mode == st.st_mode, "statx agrees with stat");
    int fd = open(path, O_PATH | O_NOFOLLOW);
    CHECK(fd >= 0 && fstat(fd, &again) == 0 && again.st_uid == uid && again.st_gid == gid && again.st_mode == st.st_mode, "fstat agrees with stat");
    close(fd);
}

static int entries(const char *path) {
    DIR *dir = opendir(path);
    int count = 0;
    if (!dir) return -1;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

int main(void) {
    const unsigned me = getuid(), group = getgid();
    CHECK(me == 10123 && group == 10123, "the test runs as an app");

    // ── owners ──
    owned("/", 0, 0, 0755);
    owned("/data", 1000, 1000, 0771);
    owned("/data/user", 1000, 1000, 0711);
    owned("/data/user/0", 1000, 1000, 0771);
    owned("/data/user_de/0", 1000, 1000, 0771);
    owned("/data/app", 1000, 1000, 0771);
    owned("/data/app/own-1/base.apk", 1000, 1000, -1);
    owned("/data/local/tmp", 2000, 2000, 0771);
    owned("/data/misc", 1000, 9998, 01771);
    owned("/system/lib", 0, 0, -1);
    owned("/data/user/0/own", me, group, -1);
    owned("/data/user/0/own/files", me, group, -1);
    owned("/data/data/own/files", me, group, -1);
    owned("/data/misc/profiles/cur", me, group, -1);
    owned("/storage/emulated/0", me, group, -1);

    // ── the app's own folder is its own ──
    const char *file = "/data/data/own/files/note", *moved = "/data/user/0/own/files/moved";
    int fd = open(file, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1, "it creates a file");
    owned(file, me, group, 0600);
    CHECK(fchown(fd, me, group) == 0 && chown(file, me, group) == 0 && chown(file, me, -1) == 0 && chown(file, -1, 20123) == 0, "chown to itself, as a copy that keeps the owner does");
    REFUSED(chown(file, 1000, -1), EPERM);
    CHECK(fchmod(fd, 0640) == 0 && chmod(file, 0600) == 0, "chmod");
    CHECK(access(file, R_OK | W_OK) == 0 && access("/data/data/own", R_OK | W_OK | X_OK) == 0, "access");
    CHECK(mkdir("/data/data/own/new", 0700) == 0 && rename(file, moved) == 0 && unlink(moved) == 0 && rmdir("/data/data/own/new") == 0, "mkdir, rename, unlink");
    CHECK(entries("/data/data/own") > 2, "it lists its folder");
    REFUSED(open("/data/data/own", O_CREAT | O_RDONLY, 0600), EISDIR);
    close(fd);

    // ── every app's folders: passed through, not listed, not changed ──
    const char *shared[] = {"/data", "/data/", "/data/data", "/data/data/", "/data/user", "/data/user/0", "/data/user_de/0", "/data/app",
                            "/data/user/0/own/..", "/data/user/0/own/link"};
    for (size_t i = 0; i < sizeof shared / sizeof *shared; i++) {
        char inside[128];
        snprintf(inside, sizeof inside, "%s/made", shared[i]);
        CHECK(access(shared[i], F_OK) == 0 && access(shared[i], X_OK) == 0, shared[i]);
        REFUSED(access(shared[i], R_OK), EACCES);
        REFUSED(access(shared[i], W_OK), EACCES);
        REFUSED(open(shared[i], O_RDONLY), EACCES);
        REFUSED(open(shared[i], O_RDONLY | O_DIRECTORY), EACCES);
        REFUSED(open(shared[i], O_RDWR | O_TMPFILE, 0600), EACCES);
        REFUSED(open(inside, O_CREAT | O_WRONLY, 0600), EACCES);
        REFUSED(mkdir(inside, 0700), EACCES);
        REFUSED(symlink("x", inside), EACCES);
        REFUSED(open(inside, O_RDONLY), ENOENT);
        REFUSED(unlink(inside), ENOENT);
        REFUSED(chmod(shared[i], 0777), EPERM);
    }
    REFUSED(mkdir("/data/user/0/own", 0700), EEXIST);
    REFUSED(mkdir("/data/user/0", 0700), EEXIST);
    REFUSED(rename("/data/user/0/own", "/data/user/0/own2"), EACCES);
    REFUSED(rename("/data/user/0/own/files", "/data/user/0/files"), EACCES);
    REFUSED(rmdir("/data/user/0/other"), EACCES);
    int way = open("/data/user/0", O_PATH | O_DIRECTORY);
    CHECK(way >= 0, "the shared folder opens with O_PATH");
    REFUSED(openat(way, ".", O_RDONLY), EACCES);
    REFUSED(mkdirat(way, "made", 0700), EACCES);
    CHECK(chdir("/data/user/0") == 0, "it changes into the shared folder");
    REFUSED(open(".", O_RDONLY), EACCES);
    REFUSED(mkdir("made", 0700), EACCES);
    CHECK((fd = open("own/files/there", O_CREAT | O_RDWR, 0600)) >= 0 && unlink("own/files/there") == 0, "and reaches its own from there");
    CHECK(entries("/") > 2 && entries("/data/local/tmp") >= 2 && entries("/data/system") >= 2, "the rest lists as before");

    // ── its installed code belongs to the system: read, never changed (Asgard's BIFROST_ROOT_READONLY names /data/app) ──
    const char *apk = "/data/app/own-1/base.apk";
    char byte = 0;
    int code = open(apk, O_RDONLY);
    CHECK(code >= 0 && read(code, &byte, 1) == 1 && byte == 'a' && access(apk, R_OK) == 0, "it reads its package");
    REFUSED(open(apk, O_WRONLY), EACCES);
    REFUSED(open(apk, O_RDWR | O_CREAT, 0600), EACCES);
    REFUSED(open(apk, O_RDONLY | O_TRUNC), EACCES);
    REFUSED(open(apk, O_WRONLY | O_CREAT | O_EXCL, 0600), EEXIST);
    REFUSED(open("/data/app/own-1/made", O_WRONLY | O_CREAT, 0600), EACCES);
    REFUSED(open("/data/app/own-1", O_RDWR | O_TMPFILE, 0600), EACCES);
    REFUSED(access(apk, W_OK), EACCES);
    REFUSED(access("/data/app/own-1", W_OK), EACCES);
    REFUSED(truncate(apk, 0), EACCES);
    REFUSED(chmod(apk, 0666), EPERM);
    REFUSED(fchmod(code, 0666), EPERM);
    REFUSED(chmod("/data/app/own-1", 0777), EPERM);
    REFUSED(chown(apk, me, group), EPERM);
    REFUSED(utimensat(AT_FDCWD, apk, (struct timespec[2]){{1, 0}, {1, 0}}, 0), EPERM);
    REFUSED(utimensat(AT_FDCWD, apk, NULL, 0), EACCES);
    REFUSED(unlink(apk), EACCES);
    REFUSED(unlink("/data/app/own-1/made"), ENOENT);
    REFUSED(rename("/data/app/own-1/made", "/data/user/0/own/files/made"), ENOENT);
    REFUSED(rename(apk, "/data/user/0/own/files/made"), EACCES);
    REFUSED(rename("/data/user/0/own/files", "/data/app/own-1/made"), EACCES);
    REFUSED(link(apk, "/data/user/0/own/files/made"), EPERM);
    REFUSED(rename(apk, "/system/lib/made"), EXDEV);
    REFUSED(mkdir("/data/app/own-1/made", 0700), EACCES);
    REFUSED(mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_SHARED, code, 0) == MAP_FAILED ? -1 : 0, EACCES);
    close(code);

    // ── a child is held to the same ──
    pid_t child = fork();
    if (child == 0) _exit(access("/data/user/0", R_OK) == -1 && access("/data/user/0/own", R_OK) == 0 ? 0 : 1);
    int status = 1;
    CHECK(waitpid(child, &status, 0) == child && status == 0, "a child");
    printf(failures ? "test_android_owners: FAILED\n" : "test_android_owners: ALL PASS\n");
    return failures != 0;
}
