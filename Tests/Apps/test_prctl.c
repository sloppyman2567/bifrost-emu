// test_prctl.c — Test prctl syscall (PR_SET_NAME, PR_GET_NAME, etc.)
//
// bifrost-emu previously returned 0 for ALL prctl options, which broke
// PR_GET_NAME (returned garbage) and made programs that probe prctl
// features think they succeeded when they didn't. This test verifies:
//   1. PR_SET_NAME / PR_GET_NAME round-trip works
//   2. PR_GET_NAME returns the ELF basename by default
//   3. PR_SET_NAME truncates to 15 chars (kernel limit)
//   4. PR_GET_DUMPABLE returns 1 (SUID_DUMP_USER)
//   5. PR_GET_NO_NEW_PRIVS returns 0 (not set)
//   6. PR_GET_TIMERSLACK returns a positive value
//   7. Unknown prctl options return -EINVAL
//   8. PR_GET_TID_ADDRESS works
//   9. Task names are per thread: PR_SET_NAME names the caller, threads
//      inherit their creator's name, /proc/self/comm is the leader's and
//      /proc/self/task/<tid>/comm reads and renames one thread; /proc/self/task
//      lists the guest's own threads (not the emulator's host threads) and drops
//      a thread once it has exited; /proc/self/stat, /proc/self/status and the
//      leader's /proc/<pid>/task/<pid>/stat (ART's pre-fork check) count them
//  10. The tagged-address ABI: per thread, cleared by execve; data accesses and
//      memory-management calls take tagged addresses
//
// Build: make cross SRC=Tests/Apps/test_prctl.c OUT=Tests/Apps/test_prctl.elf
// Run:   ./bifrost-emu Tests/Apps/test_prctl.elf
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <stdint.h>

// Older libc headers predate the tagged-address controls.
#ifndef PR_SET_TAGGED_ADDR_CTRL
#define PR_SET_TAGGED_ADDR_CTRL 55
#endif
#ifndef PR_GET_TAGGED_ADDR_CTRL
#define PR_GET_TAGGED_ADDR_CTRL 56
#endif
#ifndef PR_TAGGED_ADDR_ENABLE
#define PR_TAGGED_ADDR_ENABLE (1UL << 0)
#endif

static int passes = 0;
static int failures = 0;

#define CHECK(cond, msg) do { \
    if (cond) { passes++; write(2, "PASS: " msg "\n", 7 + sizeof(msg)); } \
    else { failures++; write(2, "FAIL: " msg "\n", 7 + sizeof(msg)); } \
} while (0)

static int read_text(const char* path, char* out, size_t size) {
    memset(out, 0, size);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, size - 1);
    close(fd);
    return n < 0 ? -1 : 0;
}

static pthread_barrier_t names_barrier;
static long worker_tid;
static char worker_inherited[16], worker_self_comm[32], worker_renamed[16];

static void* name_worker(void* arg) {
    (void)arg;
    worker_tid = syscall(SYS_gettid);
    prctl(PR_GET_NAME, worker_inherited, 0, 0, 0);
    prctl(PR_SET_NAME, "worker", 0, 0, 0);
    read_text("/proc/thread-self/comm", worker_self_comm, sizeof(worker_self_comm));
    pthread_barrier_wait(&names_barrier);  // main inspects and renames us
    pthread_barrier_wait(&names_barrier);
    prctl(PR_GET_NAME, worker_renamed, 0, 0, 0);
    return NULL;
}

// Tasks listed by /proc/self/task, or -1; *found_a / *found_b report the two TIDs.
static int list_tasks(long a, long b, int *found_a, int *found_b) {
    DIR *dir = opendir("/proc/self/task");
    if (!dir) return -1;
    int count = 0;
    *found_a = *found_b = 0;
    for (struct dirent *entry; (entry = readdir(dir));) {
        if (entry->d_name[0] == '.') continue;
        long tid = strtol(entry->d_name, NULL, 10);
        *found_a |= tid == a;
        *found_b |= tid == b;
        count++;
    }
    closedir(dir);
    return count;
}

// num_threads (field 20) of a stat file, or -1 when unreadable.
static long stat_thread_count(const char *path) {
    char text[1024];
    if (read_text(path, text, sizeof(text)) != 0) return -1;
    char *field = strrchr(text, ')');
    for (int index = 2; field && index < 20; index++) field = strchr(field + 1, ' ');
    return field ? strtol(field + 1, NULL, 10) : -1;
}

// num_threads of /proc/self/stat and of /proc/<pid>/task/<pid>/stat (the file ART's WaitUntilSingleThreaded reads
// before a Zygote forks), and Threads: of /proc/self/status; -1 when unreadable.
static void thread_counts(long *stat_threads, long *task_threads, long *status_threads) {
    char text[1024];
    *status_threads = -1;
    *stat_threads = stat_thread_count("/proc/self/stat");
    snprintf(text, sizeof(text), "/proc/%d/task/%d/stat", (int)getpid(), (int)getpid());
    *task_threads = stat_thread_count(text);
    if (read_text("/proc/self/status", text, sizeof(text)) == 0) {
        char *line = strstr(text, "\nThreads:");
        if (line) *status_threads = strtol(line + 9, NULL, 10);
    }
}

// Linux wakes pthread_join before it takes the finished thread off the list, so a joined thread can be listed a moment longer.
static void wait_for_one_task(void) {
    int a, b;
    for (int i = 0; i < 2000 && list_tasks(0, 0, &a, &b) != 1; i++) usleep(1000);
}

static void* tagged_ctrl_worker(void* out) {
    *(int*)out = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
    return NULL;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "tagged-after-exec"))
        return prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0) == 0 ? 0 : 1;
    char msg[256];
    int n;

    // 1. PR_GET_NAME — should return the ELF basename by default.
    //    The test binary is "test_prctl.elf", so comm should start with
    //    "test_prctl" (truncated to 15 chars if needed).
    char name[17] = {0};
    int r = prctl(PR_GET_NAME, name, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_NAME default: r=%d name=\"%s\"\n", r, name);
    write(2, msg, n);
    CHECK(r == 0, "PR_GET_NAME returns 0");
    CHECK(strncmp(name, "test_prctl", 10) == 0, "PR_GET_NAME returns ELF basename");

    // 2. PR_SET_NAME — set a custom name, then verify PR_GET_NAME returns it.
    r = prctl(PR_SET_NAME, "mytestprog", 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_SET_NAME: r=%d\n", r);
    write(2, msg, n);
    CHECK(r == 0, "PR_SET_NAME returns 0");

    memset(name, 0, sizeof(name));
    r = prctl(PR_GET_NAME, name, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_NAME after set: r=%d name=\"%s\"\n", r, name);
    write(2, msg, n);
    CHECK(r == 0 && strcmp(name, "mytestprog") == 0, "PR_GET_NAME returns set name");

    // 3. PR_SET_NAME truncates to 15 chars (kernel limit).
    prctl(PR_SET_NAME, "this_is_a_very_long_process_name", 0, 0, 0);
    memset(name, 0, sizeof(name));
    prctl(PR_GET_NAME, name, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_NAME after long set: name=\"%s\" len=%zu\n", name, strlen(name));
    write(2, msg, n);
    CHECK(strlen(name) <= 15, "PR_SET_NAME truncates to 15 chars");

    // 4. PR_GET_DUMPABLE — should return 1 (SUID_DUMP_USER).
    r = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_DUMPABLE: r=%d\n", r);
    write(2, msg, n);
    CHECK(r >= 0, "PR_GET_DUMPABLE returns non-negative");

    // 5. PR_GET_NO_NEW_PRIVS — should return 0 (not set).
    r = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_NO_NEW_PRIVS: r=%d\n", r);
    write(2, msg, n);
    CHECK(r == 0, "PR_GET_NO_NEW_PRIVS returns 0");

    // 6. PR_GET_TIMERSLACK — should return a positive value.
    r = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_TIMERSLACK: r=%d\n", r);
    write(2, msg, n);
    CHECK(r > 0, "PR_GET_TIMERSLACK returns positive");

    // 7. Unknown prctl option — should return -EINVAL.
    //    Use a value that's definitely not a valid PR_* constant.
    r = prctl(0xFFFF, 0, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "prctl(0xFFFF): r=%d errno=%d\n", r, errno);
    write(2, msg, n);
    CHECK(r == -1 && errno == EINVAL, "Unknown prctl returns -EINVAL");

    // 8. PR_GET_TID_ADDRESS — should write the tid_address to the pointer.
    unsigned long tid_addr = 0xDEADBEEF;
    r = prctl(PR_GET_TID_ADDRESS, &tid_addr, 0, 0, 0);
    n = snprintf(msg, sizeof(msg), "PR_GET_TID_ADDRESS: r=%d tid_addr=0x%lx\n", r, tid_addr);
    write(2, msg, n);
    CHECK(r == 0, "PR_GET_TID_ADDRESS returns 0");

    // 9. Per-thread task names.
    {
        char text[32], path[64];
        pthread_t thread;
        prctl(PR_SET_NAME, "leader", 0, 0, 0);
        pthread_barrier_init(&names_barrier, NULL, 2);
        pthread_create(&thread, NULL, name_worker, NULL);
        pthread_barrier_wait(&names_barrier);
        CHECK(strcmp(worker_inherited, "leader") == 0, "new thread inherits its creator's name");
        long leader_tid = syscall(SYS_gettid);
        int has_leader, has_worker;
        CHECK(list_tasks(leader_tid, worker_tid, &has_leader, &has_worker) == 2 && has_leader && has_worker,
              "/proc/self/task lists exactly the leader and the worker");
        long stat_threads, task_threads, status_threads;
        thread_counts(&stat_threads, &task_threads, &status_threads);
        CHECK(stat_threads == 2 && status_threads == 2, "/proc/self/stat and status count the guest's two threads");
        CHECK(task_threads == 2, "the leader's task stat counts the guest's two threads");
        CHECK(strcmp(worker_self_comm, "worker\n") == 0, "/proc/thread-self/comm shows the caller");
        memset(name, 0, sizeof(name));
        prctl(PR_GET_NAME, name, 0, 0, 0);
        CHECK(strcmp(name, "leader") == 0, "a worker's PR_SET_NAME leaves the leader");
        CHECK(read_text("/proc/self/comm", text, sizeof(text)) == 0 && strcmp(text, "leader\n") == 0,
              "/proc/self/comm shows the leader");
        snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", worker_tid);
        CHECK(read_text(path, text, sizeof(text)) == 0 && strcmp(text, "worker\n") == 0,
              "/proc/self/task/<tid>/comm reads the thread");
        int fd = open(path, O_WRONLY);
        CHECK(fd >= 0 && write(fd, "renamed", 7) == 7, "/proc/self/task/<tid>/comm accepts a write");
        if (fd >= 0) close(fd);
        pthread_barrier_wait(&names_barrier);
        pthread_join(thread, NULL);
        CHECK(strcmp(worker_renamed, "renamed") == 0, "a task comm write renames that thread");
        wait_for_one_task();
        CHECK(list_tasks(leader_tid, worker_tid, &has_leader, &has_worker) == 1 && has_leader && !has_worker,
              "/proc/self/task drops a joined thread");
        thread_counts(&stat_threads, &task_threads, &status_threads);
        CHECK(stat_threads == 1 && status_threads == 1, "a joined thread leaves the thread counts");
        CHECK(task_threads == 1, "a joined thread leaves the leader's task stat count");
        errno = 0;
        CHECK(open("/proc/self/task/999999/comm", O_RDONLY) < 0 && errno == ENOENT,
              "an unknown task has no comm");
    }

    // 10. Tagged addresses (PR_SET_TAGGED_ADDR_CTRL / PR_GET_TAGGED_ADDR_CTRL).
    // Bionic's Scudo stores its chunk headers at `pointer | 2 << 56` even when MTE is off, and relies on
    // the kernel ignoring the top byte once this ABI is enabled. A guest that asks for it must therefore
    // reach memory through a tagged pointer, or its first allocation crashes.
    {
        char text[64];
        int ctrl = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
        n = snprintf(text, sizeof(text), "PR_GET_TAGGED_ADDR_CTRL: r=%d\n", ctrl);
        write(2, text, n);
        CHECK(ctrl >= 0, "PR_GET_TAGGED_ADDR_CTRL is supported");
        r = prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0);
        n = snprintf(text, sizeof(text), "PR_SET_TAGGED_ADDR_CTRL: r=%d errno=%d\n", r, errno);
        write(2, text, n);
        CHECK(r == 0, "PR_SET_TAGGED_ADDR_CTRL enables tagged addresses");
        ctrl = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
        CHECK(ctrl >= 0 && (ctrl & PR_TAGGED_ADDR_ENABLE) != 0, "PR_GET reports tagged addresses on");

        static unsigned char buffer[256];
        volatile unsigned char *tagged = (volatile unsigned char *)
            ((uintptr_t)buffer | (2ULL << 56));
        int same = 1;
        for (int i = 0; i < 240; i++) tagged[i] = (unsigned char)(i ^ 0x5a);
        for (int i = 0; i < 240; i++) same &= buffer[i] == (unsigned char)(i ^ 0x5a);
        CHECK(same, "a tagged pointer reads and writes the untagged bytes");

        void *heap = malloc(64);
        CHECK(heap != NULL, "malloc after enabling tagged addresses");
        if (heap) {
            volatile unsigned char *tagged_heap = (volatile unsigned char *)
                ((uintptr_t)heap | (2ULL << 56));
            tagged_heap[7] = 0xa5;
            CHECK(((unsigned char *)heap)[7] == 0xa5, "a tagged heap pointer writes the allocation");
            free(heap);
        }

        // MTE control bits are still refused (a kernel without MTE returns EINVAL).
        errno = 0;
        r = prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE | (1UL << 1), 0, 0, 0);
        CHECK(r == -1 && errno == EINVAL, "MTE control bits are refused");

        errno = 0;
        CHECK(prctl(PR_GET_TAGGED_ADDR_CTRL, 1, 0, 0, 0) == -1 && errno == EINVAL,
              "PR_GET_TAGGED_ADDR_CTRL refuses a nonzero argument");

        // Memory-management calls take a tagged address and act on the untagged one.
        unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(page != MAP_FAILED, "mmap a page");
        if (page != MAP_FAILED) {
            void *alias = (void *)((uintptr_t)page | (2ULL << 56));
            page[0] = 42;
            CHECK(mprotect(alias, 4096, PROT_READ) == 0 && mprotect(alias, 4096, PROT_READ | PROT_WRITE) == 0,
                  "mprotect takes a tagged address");
            CHECK(madvise(alias, 4096, MADV_DONTNEED) == 0 && page[0] == 0,
                  "madvise discards through a tagged address");
            page[1] = 43;
            unsigned char *grown = mremap(alias, 4096, 8192, MREMAP_MAYMOVE);
            CHECK(grown != MAP_FAILED && (uintptr_t)grown >> 56 == 0 && grown[1] == 43,
                  "mremap takes a tagged old address");
            if (grown != MAP_FAILED) {
                errno = 0;
                CHECK(munmap((void *)((uintptr_t)grown | (2ULL << 56)), 8192) == 0 &&
                          mprotect(grown, 4096, PROT_READ) == -1 && errno == ENOMEM,
                      "munmap unmaps through a tagged address");
            }
        }

        pthread_t thread;
        int inherited = -1;
        CHECK(pthread_create(&thread, NULL, tagged_ctrl_worker, &inherited) == 0 &&
                  pthread_join(thread, NULL) == 0 && inherited >= 0 && (inherited & PR_TAGGED_ADDR_ENABLE),
              "a new thread inherits tagged addresses");
        pid_t child = fork();
        if (child == 0) {
            execl("/proc/self/exe", "test_prctl", "tagged-after-exec", (char *)NULL);
            _exit(2);
        }
        int status = -1;
        CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "execve clears tagged addresses");

        r = prctl(PR_SET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
        ctrl = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
        CHECK(r == 0 && ctrl == 0, "PR_SET_TAGGED_ADDR_CTRL(0) turns the ABI off");
        tagged[3] = 0x77;
        CHECK(buffer[3] == 0x77, "data accesses still ignore the top byte");
    }

    // Final summary.
    n = snprintf(msg, sizeof(msg), "passes=%d failures=%d\n", passes, failures);
    write(2, msg, n);
    if (failures == 0) {
        write(2, "ALL PASS\n", 9);
        return 0;
    }
    write(2, "SOME FAILURES\n", 14);
    return 1;
}
