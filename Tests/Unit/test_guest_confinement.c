// test_guest_confinement.c — a guest with BIFROST_ROOT stays in its root, whatever the spelling of a path; an Android app also reaches
// none of the host's devices, sockets and processes. Scripts/Testing/test_guest_confinement.sh makes the targets and runs it.
// Arguments: app or linux, a host file, a host socket, a host abstract socket's name, a host process.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(x, ...) do { if (!(x)) { failures++; printf("FAIL line %d errno %d: ", __LINE__, errno); printf(__VA_ARGS__); puts(""); } } while (0)

static int reads(const char *path, const char *want) {
    char b[32] = {0};
    int f = open(path, O_RDONLY);
    if (f < 0) return 0;
    int n = read(f, b, sizeof b - 1);
    close(f);
    return n > 0 && !strncmp(b, want, strlen(want));
}
static socklen_t address(struct sockaddr_un *a, const char *name, int abstract) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path + abstract, name);
    return offsetof(struct sockaddr_un, sun_path) + abstract + strlen(name) + !abstract;
}
static int reached(const char *name, int abstract) {
    struct sockaddr_un a;
    socklen_t n = address(&a, name, abstract);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    int r = connect(s, (void *)&a, n);
    close(s);
    return r == 0;
}

static void outside(const char *file) {
    char path[PATH_MAX], own[64], depth[] = "/../../../../../../../../../../../../..";
    snprintf(own, sizeof own, "/proc/self/task/%ld", (long)syscall(SYS_gettid));
    int folder = open("/folder", O_RDONLY | O_DIRECTORY), dev = open("/dev/pts", O_RDONLY | O_DIRECTORY);
    CHECK(folder >= 0, "open a folder");
    char below[64], device[64];
    snprintf(below, sizeof below, "/proc/self/fd/%d%s", folder, depth);
    snprintf(device, sizeof device, "/proc/self/fd/%d%s", dev, depth);
    const char *ways[] = {"", "/proc/self/root", "/proc/self/./root/", "/proc//self/root", "/proc/thread-self/root", "/proc/self/root/proc/self/root",
                          "/proc/self/cwd", "/proc/..", "/dev/..", "/dev/shm/../..", "/dev/fd/../root", "/dev/pts/../..", below, device};
    for (unsigned i = 0; i < sizeof ways / sizeof *ways; ++i) {
        struct stat st;
        snprintf(path, sizeof path, "%s%s%s", ways[i], !strcmp(ways[i], "/proc/self/cwd") ? depth : "", file);
        int f = open(path, O_RDONLY);
        CHECK(f < 0, "%s opens a host file", path);
        CHECK(stat(path, &st) < 0 && access(path, F_OK) < 0, "%s shows a host file", path);
        CHECK(chmod(path, 0600) < 0 && truncate(path, 0) < 0 && unlink(path) < 0 && chdir(path) < 0, "%s changes a host file", path);
        CHECK(syscall(SYS_execve, path, NULL, NULL) < 0, "%s runs a host file", path);
        strcat(path, ".made");
        CHECK(open(path, O_WRONLY | O_CREAT, 0600) < 0 && mkdir(path, 0700) < 0 && symlink("x", path) < 0, "%s makes a host file", path);
    }
    snprintf(path, sizeof path, "%s/root%s", own, file);
    CHECK(open(path, O_RDONLY) < 0, "%s", path);
    snprintf(path, sizeof path, "%s/mem", own);
    CHECK(open(path, O_RDONLY) < 0, "%s is the emulator's memory", path);
    CHECK(open("/proc/thread-self/mem", O_RDONLY) < 0, "thread-self/mem is the emulator's memory");
    // Relative to a folder of the host's.
    const char *folders[] = {"/dev/pts", "/dev/shm", "/proc/self/task", "/proc/self/ns", "/proc/sys"};
    for (unsigned i = 0; i < sizeof folders / sizeof *folders; ++i) {
        int d = open(folders[i], O_RDONLY | O_DIRECTORY);
        if (d < 0) continue;
        struct stat st;
        snprintf(path, sizeof path, "%s%s", depth + 1, file);
        CHECK(openat(d, path, O_RDONLY) < 0 && fstatat(d, path, &st, 0) < 0 && faccessat(d, path, F_OK, 0) < 0, "out of %s", folders[i]);
        CHECK(unlinkat(d, path, 0) < 0 && fchmodat(d, path, 0600, 0) < 0, "a change out of %s", folders[i]);
        CHECK(fchdir(d) < 0, "%s as the working folder", folders[i]);
        close(d);
    }
    // A link that anyone may leave in shared memory.
    char link[64];
    snprintf(link, sizeof link, "/dev/shm/bifrost-confinement-%d", getpid());
    if (symlink(file, link) == 0) {
        CHECK(open(link, O_RDONLY) < 0 && chmod(link, 0600) < 0 && truncate(link, 0) < 0, "a link in /dev/shm leads out");
        unlink(link);
    }
}

// What has to go on working.
static void inside(int app) {
    char path[64], target[PATH_MAX] = {0};
    struct stat st, same;
    CHECK(reads("/folder/file", "inside") && reads("/proc/self/root/folder/file", "inside") && reads("/dev/../folder/file", "inside"), "files in the root");
    CHECK(chdir("/folder") == 0 && reads("/proc/self/cwd/file", "inside"), "the working folder's link");
    CHECK(readlink("/proc/self/cwd", target, sizeof target) == 7 && !strncmp(target, "/folder", 7), "its name: %s", target);
    CHECK(readlink("/proc/self/root", target, sizeof target) == 1 && target[0] == '/', "the root's link");
    CHECK(chdir("/") == 0, "chdir /");
    int f = open("/folder/file", O_RDWR), high = fcntl(f, F_DUPFD, 200);
    snprintf(path, sizeof path, "/proc/self/fd/%d", high);
    CHECK(reads(path, "inside") && fstat(high, &same) == 0 && stat(path, &st) == 0 && st.st_ino == same.st_ino, "a descriptor's link names the guest's own");
    CHECK(chmod(path, 0640) == 0 && stat("/folder/file", &st) == 0 && (st.st_mode & 0777) == 0640, "chmod through it");
    snprintf(path, sizeof path, "/dev/fd/%d", high);
    CHECK(reads(path, "inside"), "/dev/fd");
    CHECK(access("/dev/null", W_OK) == 0 && stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode) && open("/dev/null", O_RDWR) >= 0, "/dev/null");
    f = open("/dev/urandom", O_RDONLY);
    CHECK(read(f, target, 8) == 8, "/dev/urandom");
    CHECK(access("/proc/self/status", R_OK) == 0 && access("/proc/version", R_OK) == 0, "/proc");
    if (!app) {
        f = shm_open("/bifrost-confinement", O_RDWR | O_CREAT, 0600);
        CHECK(f >= 0 && ftruncate(f, 1) == 0, "shared memory of a Linux program");
        shm_unlink("/bifrost-confinement");
    }
}

static void sockets(int app, const char *host_path, const char *host_name) {
    CHECK(reached(host_path, 0) == !app, "a host socket by its path");
    CHECK(reached(host_name, 1) == !app, "a host socket by its name");
    struct sockaddr_un a, got;
    socklen_t n = address(&a, host_path, 0), size;
    char byte = 'x';
    struct iovec v = {&byte, 1};
    struct mmsghdr m = {.msg_hdr = {.msg_name = &a, .msg_namelen = n, .msg_iov = &v, .msg_iovlen = 1}};
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (app) {
        CHECK(sendto(s, &byte, 1, 0, (void *)&a, n) < 0 && errno == ENOENT, "sendto");
        CHECK(sendmsg(s, &m.msg_hdr, 0) < 0 && errno == ENOENT, "sendmsg");
        CHECK(syscall(SYS_sendmmsg, s, &m, 1, 0) < 0 && errno == ENOENT, "sendmmsg");
    }
    // The guest's own: by path, by name and without one. Each keeps the address the guest gave.
    for (int kind = 0; kind < 3; ++kind) {
        int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
        n = kind == 0 ? address(&a, "/folder/socket", 0) : kind == 1 ? address(&a, "a name of the guest", 1) : sizeof(sa_family_t);
        CHECK(bind(server, (void *)&a, n) == 0 && listen(server, 1) == 0, "bind %d", kind);
        size = sizeof got;
        CHECK(getsockname(server, (void *)&got, &size) == 0, "getsockname");
        if (kind < 2) CHECK(size == n && !memcmp(&got, &a, n), "the name of %d changed: %u for %u", kind, size, n);
        else CHECK(size == sizeof(sa_family_t) + 6 && !got.sun_path[0], "a picked name: %u", size);
        CHECK(connect(client, (void *)&got, size) == 0, "connect %d", kind);
        int peer = accept4(server, NULL, NULL, 0);
        CHECK(peer >= 0 && write(peer, "y", 1) == 1 && read(client, &byte, 1) == 1 && byte == 'y', "talk %d", kind);
        if (kind == 1) {
            size = sizeof got;
            CHECK(getpeername(client, (void *)&got, &size) == 0 && size == n && !memcmp(&got, &a, n), "the peer's name");
        }
        close(server); close(client); close(peer);
    }
    unlink("/folder/socket");
    // Messages between two names, and who sent them.
    int from = socket(AF_UNIX, SOCK_DGRAM, 0), to = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un sender;
    socklen_t sender_size = address(&sender, "the sender", 1);
    n = address(&a, "the receiver", 1);
    CHECK(bind(from, (void *)&sender, sender_size) == 0 && bind(to, (void *)&a, n) == 0, "bind for messages");
    m.msg_hdr.msg_namelen = n;
    CHECK(sendto(from, "1", 1, 0, (void *)&a, n) == 1 && sendmsg(from, &m.msg_hdr, 0) == 1 && syscall(SYS_sendmmsg, from, &m, 1, 0) == 1, "send by name");
    size = sizeof got;
    CHECK(recvfrom(to, &byte, 1, 0, (void *)&got, &size) == 1 && size == sender_size && !memcmp(&got, &sender, size), "recvfrom's sender");
    m.msg_hdr.msg_name = &got; m.msg_hdr.msg_namelen = sizeof got;
    CHECK(recvmsg(to, &m.msg_hdr, 0) == 1 && m.msg_hdr.msg_namelen == sender_size && !memcmp(&got, &sender, sender_size), "recvmsg's sender");
    m.msg_hdr.msg_namelen = sizeof got;
    CHECK(syscall(SYS_recvmmsg, to, &m, 1, 0, NULL) == 1 && m.msg_hdr.msg_namelen == sender_size && !memcmp(&got, &sender, sender_size), "recvmmsg's sender");
}

static void app_only(int host_pid) {
    const char *nodes[] = {"/dev/shm", "/dev/uinput", "/dev/snd/seq", "/dev/dri", "/dev/hidraw0", "/dev/video0", "/dev/input/event1", "/dev/mem", "/dev/disk"};
    struct stat st;
    for (unsigned i = 0; i < sizeof nodes / sizeof *nodes; ++i)
        CHECK(stat(nodes[i], &st) < 0 && errno == ENOENT && open(nodes[i], O_RDONLY) < 0, "%s is there", nodes[i]);
    // A terminal of its own, and none of the user's.
    int own = -1;
    char name[32] = {0};
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0 && ptsname_r(master, name, sizeof name) == 0, "a terminal");
    CHECK(stat(name, &st) == 0 && S_ISCHR(st.st_mode), "its other side is there: %s", name);
    own = atoi(name + strlen("/dev/pts/"));
    for (int i = 0; i < 64; ++i) {
        snprintf(name, sizeof name, "/dev/pts/%d", i);
        int f = open(name, O_RDWR | O_NOCTTY);
        CHECK((f >= 0) == (i == own), "terminal %d opens: %d", i, f);
        if (f >= 0) close(f);
    }
    siginfo_t info = {.si_signo = SIGTERM, .si_code = SI_QUEUE};
    const int signals[] = {0, SIGTERM};
    for (int i = 0; i < 2; ++i) {
        CHECK(kill(host_pid, signals[i]) < 0 && errno == ESRCH, "kill");
        CHECK(syscall(SYS_tkill, host_pid, signals[i]) < 0 && errno == ESRCH, "tkill");
        CHECK(syscall(SYS_tgkill, host_pid, host_pid, signals[i]) < 0 && errno == ESRCH, "tgkill");
        CHECK(syscall(SYS_rt_sigqueueinfo, host_pid, signals[i], &info) < 0 && errno == ESRCH, "sigqueue");
        CHECK(syscall(SYS_rt_tgsigqueueinfo, host_pid, host_pid, signals[i], &info) < 0 && errno == ESRCH, "tgsigqueue");
    }
    int p[2];
    CHECK(pipe(p) == 0 && fcntl(p[0], F_SETOWN, host_pid) < 0, "F_SETOWN");
}

int main(int argc, char **argv) {
    if (argc != 6) return 2;
    const int app = !strcmp(argv[1], "app");
    outside(argv[2]);
    inside(app);
    sockets(app, argv[3], argv[4]);
    if (app) app_only(atoi(argv[5]));
    // Its own child stays in reach.
    pid_t child = fork();
    if (!child) { pause(); _exit(0); }
    int status = 0;
    CHECK(kill(child, 0) == 0 && kill(child, SIGTERM) == 0 && waitpid(child, &status, 0) == child && WIFSIGNALED(status), "a signal to the own child");
    puts(failures ? "test_guest_confinement: failed" : "test_guest_confinement: ALL PASS");
    return failures != 0;
}
