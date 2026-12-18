// Android execve error paths: a missing or unsupported ELF interpreter must fail with an errno
// before the old image is torn down, and a relative exec path must still give /proc/self/exe an
// absolute path.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, name) do { if (!(cond)) { failures++; printf("FAIL: %s (errno %d)\n", name, errno); } } while (0)

static void put16(unsigned char* p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(unsigned char* p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(unsigned char* p, uint64_t v) { memcpy(p, &v, 8); }

static size_t build_target(unsigned char* buf, size_t cap, const char* interp) {
    const size_t interp_off = 64 + 2 * 56;
    const size_t interp_len = strlen(interp) + 1;
    if (interp_off + interp_len > cap) return 0;
    memset(buf, 0, cap);
    buf[0] = 0x7f; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F'; buf[4] = 2; buf[5] = 1; buf[6] = 1;
    put16(buf + 16, 2);           // ET_EXEC
    put16(buf + 18, 183);         // EM_AARCH64
    put32(buf + 20, 1);
    put64(buf + 24, 0x400000);    // e_entry (not executed)
    put64(buf + 32, 64);          // e_phoff
    put16(buf + 54, 56);          // e_phentsize
    put16(buf + 56, 2);           // e_phnum
    unsigned char* load = buf + 64;
    put32(load + 0, 1);           // PT_LOAD
    put32(load + 4, 5);           // R|X
    put64(load + 8, 0);
    put64(load + 16, 0x400000);
    put64(load + 32, interp_off + interp_len);  // covers the program-header table
    put64(load + 40, 0x1000);     // p_memsz
    put64(load + 48, 0x1000);
    unsigned char* interp_ph = buf + 120;
    put32(interp_ph + 0, 3);      // PT_INTERP
    put32(interp_ph + 4, 4);
    put64(interp_ph + 8, interp_off);
    put64(interp_ph + 32, interp_len);
    put64(interp_ph + 40, interp_len);
    put64(interp_ph + 48, 1);
    memcpy(buf + interp_off, interp, interp_len);
    return interp_off + interp_len;
}

static int write_file(const char* path, const void* data, size_t size, mode_t mode) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd < 0) return -1;
    const unsigned char* p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n <= 0) { close(fd); return -1; }
        p += n; size -= (size_t)n;
    }
    close(fd);
    return chmod(path, mode);
}

static int copy_self(const char* dst) {
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) return -1;
    self[n] = 0;
    int in = open(self, O_RDONLY);
    if (in < 0) return -1;
    unsigned char buf[65536];
    int fd = open(dst, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    if (fd < 0) { close(in); return -1; }
    ssize_t r;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(fd, buf + off, (size_t)(r - off));
            if (w <= 0) { close(in); close(fd); return -1; }
            off += w;
        }
    }
    close(in); close(fd);
    if (r < 0) return -1;
    return chmod(dst, 0755);
}

// Run target in a child: returns the child's exit code (0 when execve returned and the child
// survived to write `err`) and puts execve's errno in *err, or -1 when execve succeeded.
static int try_exec(const char* path, const char* argv0, int* err, int* child_alive) {
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return -1;
    pid_t p = fork();
    if (p == 0) {
        char* av[] = {(char*)argv0, 0};
        char* ev[] = {0};
        execve(path, av, ev);
        int e = errno;
        (void)!write(pipefd[1], &e, sizeof(e));
        _exit(0);
    }
    close(pipefd[1]);
    int e = 0;
    ssize_t n = read(pipefd[0], &e, sizeof(e));
    close(pipefd[0]);
    int status = 0;
    waitpid(p, &status, 0);
    *err = n == (ssize_t)sizeof(e) ? e : 0;
    *child_alive = n == (ssize_t)sizeof(e) && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int check_exe_child(const char* expected) {
    char link[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", link, sizeof(link) - 1);
    if (n <= 0) return 1;
    link[n] = 0;
    return strcmp(link, expected) == 0 ? 0 : 2;
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--check-exe")) return check_exe_child(argv[2]);
    char dir[] = "/tmp/bifrost-exec-errors-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    char path[PATH_MAX], interp[PATH_MAX];
    unsigned char elf[512];
    size_t size;

    // Missing interpreter: ENOENT on Android (Linux returns ENOEXEC here unless its guest
    // linker override is on; either way, the program must survive the failed call).
    snprintf(path, sizeof(path), "%s/missing", dir);
    size = build_target(elf, sizeof(elf), "/nonexistent/ld-bifrost.so");
    CHECK(size && write_file(path, elf, size, 0755) == 0, "write missing-interpreter target");
    int err = 0, alive = 0;
    try_exec(path, path, &err, &alive);
    CHECK(alive, "failed exec leaves the program running");
    CHECK(err == ENOENT || err == ENOEXEC, "missing interpreter returns ENOENT or ENOEXEC");

    // Interpreter file exists but is not an ELF interpreter.
    snprintf(interp, sizeof(interp), "%s/interp", dir);
    CHECK(write_file(interp, "not an ELF interpreter\n", 22, 0755) == 0, "write bad interpreter file");
    snprintf(path, sizeof(path), "%s/unsupported", dir);
    size = build_target(elf, sizeof(elf), interp);
    CHECK(size && write_file(path, elf, size, 0755) == 0, "write unsupported-interpreter target");
    try_exec(path, path, &err, &alive);
    CHECK(alive, "failed unsupported exec leaves the program running");
    CHECK(err == ELIBBAD || err == ENOEXEC, "unsupported interpreter returns ELIBBAD or ENOEXEC");

    // A relative exec path still gives /proc/self/exe an absolute path.
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s/self-copy", dir);
    CHECK(copy_self(copy) == 0, "copy self for /proc/self/exe check");
    char absolute[PATH_MAX];
    if (chdir(dir) == 0) {
        char* av[] = {"./self-copy", "--check-exe", copy, 0};
        char* ev[] = {0};
        pid_t p = fork();
        if (p == 0) {
            execve("./self-copy", av, ev);
            _exit(127);
        }
        int status = 0;
        waitpid(p, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "relative exec gives absolute /proc/self/exe");
    } else {
        CHECK(0, "chdir for relative exec");
    }
    (void)absolute;

    unlink(path); unlink(interp); unlink(copy);
    // Remove the two earlier paths too.
    snprintf(path, sizeof(path), "%s/missing", dir); unlink(path);
    rmdir(dir);
    if (!failures) puts("android_execve_errors: ALL PASS");
    return failures != 0;
}
