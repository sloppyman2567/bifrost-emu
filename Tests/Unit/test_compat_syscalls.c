// test_compat_syscalls.c — regression coverage for the compatibility
// syscalls added to Source/System/Syscalls/Compatibility.cpp.
//
// Also checked: nothing is mapped at address 0, and personality(2) is kept.
// Three categories are checked:
//   - permissive no-ops that must report success (NUMA policy)
//   - privileged calls that are refused as for any ordinary user
//     (settimeofday, vhangup, swapoff)
//   - genuinely unsupported facilities that must report a specific error
//     (-ENOSYS / -EPERM) so callers can pick a fallback
//
// Numbers are the asm-generic/unistd.h values AArch64 uses. musl's
// syscall() takes the raw number, so no libc wrappers are needed.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/wait.h>

#ifndef SYS_mbind
#define SYS_mbind 235
#endif
#ifndef SYS_set_mempolicy
#define SYS_set_mempolicy 237
#endif
#ifndef SYS_get_mempolicy
#define SYS_get_mempolicy 236
#endif
#ifndef SYS_move_pages
#define SYS_move_pages 239
#endif
#ifndef SYS_migrate_pages
#define SYS_migrate_pages 238
#endif
#ifndef SYS_ioprio_set
#define SYS_ioprio_set 30
#endif
#ifndef SYS_ioprio_get
#define SYS_ioprio_get 31
#endif
#ifndef SYS_settimeofday
#define SYS_settimeofday 170
#endif
#ifndef SYS_adjtimex
#define SYS_adjtimex 171
#endif
#ifndef SYS_vhangup
#define SYS_vhangup 58
#endif
#ifndef SYS_swapoff
#define SYS_swapoff 225
#endif
#ifndef SYS_fanotify_init
#define SYS_fanotify_init 262
#endif
#ifndef SYS_bpf
#define SYS_bpf 280
#endif
#ifndef SYS_mq_unlink
#define SYS_mq_unlink 181
#endif
#ifndef SYS_quotactl
#define SYS_quotactl 60
#endif

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); failures++; } \
    else { printf("OK:   %s\n", msg); } \
} while(0)

static void test_numa(void) {
    unsigned long nodemask[4] = {~0UL, ~0UL, ~0UL, ~0UL};
    int policy = 123;
    long r;

    r = syscall(SYS_mbind, (void*)0x1000, 4096, 0, nodemask, 256, 0);
    CHECK(r == 0, "mbind accepted (no-op)");

    r = syscall(SYS_set_mempolicy, 0, nodemask, 256);
    CHECK(r == 0, "set_mempolicy accepted (no-op)");

    policy = 123;
    r = syscall(SYS_get_mempolicy, &policy, nodemask, 256, (void*)0, 0);
    CHECK(r == 0, "get_mempolicy succeeds");
    CHECK(policy == 0, "get_mempolicy reports MPOL_DEFAULT");
    CHECK(nodemask[0] == 0 && nodemask[1] == 0, "get_mempolicy zeroes nodemask");

    // These can't be done here, and a success nobody performed would mislead the caller.
    CHECK(syscall(SYS_migrate_pages, 0, 256, nodemask, nodemask) == -1 && errno == ENOSYS, "migrate_pages -> ENOSYS");
    CHECK(syscall(SYS_move_pages, 0, 0, (void**)0, (int*)0, (int*)0, 0) == -1 && errno == ENOSYS, "move_pages -> ENOSYS");
    CHECK(syscall(SYS_remap_file_pages, 0, 0, 0, 0, 0) == -1 && errno == ENOSYS, "remap_file_pages -> ENOSYS");
}

static sigjmp_buf fault_return;
static volatile uintptr_t fault_address;
static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)signal; (void)context;
    fault_address = (uintptr_t)info->si_addr;
    siglongjmp(fault_return, 1);
}

// Nothing is mapped at address 0: loads, stores and system calls through a NULL pointer fail.
static void test_null_page(void) {
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO}, old;
    sigaction(SIGSEGV, &action, &old);
    volatile char *volatile null = 0;
    volatile int faulted = 0;
    if (!sigsetjmp(fault_return, 1)) (void)null[8]; else faulted = fault_address == 8;
    CHECK(faulted, "a load near NULL faults at its address");
    faulted = 0;
    if (!sigsetjmp(fault_return, 1)) null[4095] = 1; else faulted = fault_address == 4095;
    CHECK(faulted, "a store near NULL faults at its address");
    sigaction(SIGSEGV, &old, 0);
    errno = 0;
    CHECK(syscall(SYS_write, 1, (void *)0, 4) == -1 && errno == EFAULT, "write from NULL -> EFAULT");
}

// personality(2) is kept, also by a child.
static void test_personality(void) {
    const unsigned long no_randomize = 0x0040000, ask = 0xffffffff;
    long first = syscall(SYS_personality, ask);
    CHECK(syscall(SYS_personality, first | no_randomize) == first, "personality returns the old value");
    CHECK(syscall(SYS_personality, ask) == (first | (long)no_randomize), "personality keeps the new value");
    pid_t child = fork();
    if (!child) _exit(syscall(SYS_personality, ask) == (first | (long)no_randomize) ? 0 : 1);
    int status = -1;
    CHECK(child > 0 && waitpid(child, &status, 0) == child && status == 0, "a child inherits the personality");
    syscall(SYS_personality, first);
}

static void test_permissive(void) {
    long r;

    r = syscall(SYS_ioprio_set, 1, 0, 0);
    CHECK(r == 0, "ioprio_set succeeds");
    r = syscall(SYS_ioprio_get, 1, 0);
    CHECK(r >= 0, "ioprio_get returns a priority");

    struct timeval tv;
    tv.tv_sec = 1000000000;
    tv.tv_usec = 0;
    r = syscall(SYS_settimeofday, &tv, (void*)0);
    CHECK(r == -1 && errno == EPERM, "settimeofday is refused");

    struct timex tx;
    memset(&tx, 0xAA, sizeof(tx));
    tx.modes = 0;
    r = syscall(SYS_adjtimex, &tx);
    CHECK(r >= 0 && tx.modes == 0 && tx.tick > 0, "adjtimex reads the clock's state");
    tx.modes = 1;  // ADJ_OFFSET
    CHECK(syscall(SYS_adjtimex, &tx) == -1 && errno == EPERM, "adjtimex may not change it");

    r = syscall(SYS_vhangup);
    CHECK(r == -1 && errno == EPERM, "vhangup is refused");

    r = syscall(SYS_swapoff, (void*)0);
    CHECK(r == -1 && errno == EPERM, "swapoff is refused");
}

static void test_unsupported(void) {
    long r;
    errno = 0;
    r = syscall(SYS_fanotify_init, 0, 0);
    CHECK(r == -1 && errno == ENOSYS, "fanotify_init -> ENOSYS (262)");

    errno = 0;
    r = syscall(SYS_bpf, 0, (void*)0, 0);
    CHECK(r == -1 && errno == ENOSYS, "bpf -> ENOSYS");

    errno = 0;
    r = syscall(SYS_mq_unlink, "/nonexistent");
    CHECK(r == -1 && errno == ENOSYS, "mq_unlink -> ENOSYS");

    errno = 0;
    r = syscall(SYS_quotactl, 0, (void*)0, 0, (void*)0);
    CHECK(r == -1 && errno == ENOSYS, "quotactl -> ENOSYS");
}

// Every way of asking who the process is gives one answer, and an unprivileged process has no capabilities.
static void test_identity(void) {
    unsigned ruid = -1, euid = -1, suid = -1, rgid = -1, egid = -1, sgid = -1, status_uid = -1, status_gid = -1;
    unsigned long long cap_eff = -1;
    char line[128];
    CHECK(syscall(SYS_getresuid, &ruid, &euid, &suid) == 0, "getresuid");
    CHECK(syscall(SYS_getresgid, &rgid, &egid, &sgid) == 0, "getresgid");
    errno = 0;
    CHECK(syscall(SYS_getresuid, (void*)0, &euid, &suid) == -1 && errno == EFAULT,
          "getresuid NULL result pointer is EFAULT");
    errno = 0;
    CHECK(syscall(SYS_getresgid, &rgid, (void*)0, &sgid) == -1 && errno == EFAULT,
          "getresgid NULL result pointer is EFAULT");
    ruid = 0xffffffff;
    errno = 0;
    CHECK(syscall(SYS_getresuid, &ruid, (void*)0, &suid) == -1 && errno == EFAULT && ruid == getuid(),
          "getresuid writes an earlier pointer before EFAULT");
    CHECK(ruid == getuid() && euid == geteuid() && suid == geteuid(), "getresuid agrees with getuid");
    CHECK(rgid == getgid() && egid == getegid() && sgid == getegid(), "getresgid agrees with getgid");
    CHECK(getauxval(AT_UID) == getuid() && getauxval(AT_EUID) == geteuid(), "AT_UID agrees with getuid");
    CHECK(getauxval(AT_GID) == getgid() && getauxval(AT_EGID) == getegid(), "AT_GID agrees with getgid");
    FILE* status = fopen("/proc/self/status", "r");
    CHECK(status != NULL, "open /proc/self/status");
    while (status && fgets(line, sizeof line, status)) {
        sscanf(line, "Uid: %u", &status_uid);
        sscanf(line, "Gid: %u", &status_gid);
        sscanf(line, "CapEff: %llx", &cap_eff);
    }
    if (status) fclose(status);
    CHECK(status_uid == getuid() && status_gid == getgid(), "/proc/self/status agrees with getuid");
    struct { uint32_t version; int pid; } header = {0x20080522, 0};
    struct { uint32_t effective, permitted, inheritable; } caps[2];
    memset(caps, 0xff, sizeof caps);
    CHECK(syscall(SYS_capget, &header, caps) == 0, "capget");
    CHECK(caps[0].effective == (uint32_t)cap_eff && caps[1].effective == (uint32_t)(cap_eff >> 32),
          "capget agrees with /proc/self/status");
    if (geteuid()) {
        CHECK(cap_eff == 0, "an unprivileged process has no capabilities");
        uint32_t raise[6] = {1};
        CHECK(syscall(SYS_capset, &header, raise) == -1 && errno == EPERM, "capset cannot raise them");
    }
}

int main(void) {
    test_numa();
    test_null_page();
    test_personality();
    test_permissive();
    test_unsupported();
    test_identity();
    if (failures == 0) {
        printf("test_compat_syscalls: ALL TESTS PASSED (%d checks)\n", checks);
        return 0;
    }
    printf("test_compat_syscalls: %d/%d FAILED\n", failures, checks);
    return 1;
}
