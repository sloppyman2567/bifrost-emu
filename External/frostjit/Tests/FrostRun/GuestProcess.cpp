// GuestProcess.cpp — frost-run: guest threads, the pause that host memory changes need, and the Linux syscalls.
//
// frost::CPU maps, unmaps, protects and creates vCPUs only while no sibling executes, so every such syscall stops
// the running threads first (paused()). Threads waiting in a futex or handling a syscall are not executing and
// are not waited for. A fixture's mprotect or munmap therefore never races translated code here; bifrost-emu
// still covers that.
#include "GuestProcess.hpp"
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <memory>
#include <mutex>
#include <sched.h>
#include <string>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

namespace frost_run {
namespace {

// AArch64 Linux syscall numbers (asm-generic/unistd.h).
enum : uint64_t {
    kSysIoctl = 29, kSysRead = 63, kSysWrite = 64, kSysWritev = 66, kSysExit = 93, kSysExitGroup = 94,
    kSysSetTidAddress = 96, kSysFutex = 98, kSysNanosleep = 101, kSysClockGettime = 113, kSysSchedYield = 124,
    kSysRtSigaction = 134, kSysRtSigprocmask = 135, kSysGetpid = 172, kSysGettid = 178, kSysBrk = 214,
    kSysMunmap = 215, kSysClone = 220, kSysMmap = 222, kSysMprotect = 226, kSysGetrandom = 278,
};

// Guest ABI flag values (the same on every Linux architecture).
constexpr uint64_t kMapShared = 0x1, kMapPrivate = 0x2, kMapFixed = 0x10, kMapAnonymous = 0x20,
                   kMapFixedNoreplace = 0x100000;
constexpr uint64_t kCloneVm = 0x100, kCloneSighand = 0x800, kCloneThread = 0x10000, kCloneSettls = 0x80000,
                   kCloneParentSettid = 0x100000, kCloneChildCleartid = 0x200000, kCloneChildSettid = 0x1000000;
constexpr int kSigIll = 4, kSigTrap = 5, kSigKill = 9, kSigSegv = 11, kSigStop = 19, kMaxSignal = 64;

constexpr uint64_t kMmapBase = 0x10000000;           // Bifrost's MMAP_BASE_MIN
constexpr uint64_t kInterpreterSlice = 1ULL << 20;   // instructions per run(budget) call

struct GuestTimespec { int64_t sec, nsec; };
struct GuestIovec { uint64_t base, len; };
struct GuestSigaction { uint64_t handler, flags, restorer, mask; };

struct Thread {
    frost::CPU* cpu = nullptr;
    std::unique_ptr<frost::CPU> owned;  // null for the main thread, whose CPU outlives the process
    uint64_t tid = 0;
    uint64_t clear_tid = 0;
    uint64_t sigmask = 0;
};

class Process {
public:
    Process(frost::CPU& main_cpu, AddressMap map, const Image& image, bool use_jit)
        : main_(main_cpu), map_(std::move(map)), brk_start_(image.brk_start), brk_(image.brk_start),
          jit_(use_jit), pid_(uint64_t(getpid())), next_tid_(pid_ + 1) {}

    [[noreturn]] void run_main() {
        Thread main_thread;
        main_thread.cpu = &main_;
        main_thread.tid = pid_;
        run_thread(main_thread);
        thread_finished();
        // The main thread called exit() while others live; the last one to finish ends the process.
        std::unique_lock lk(run_mu_);
        run_cv_.wait(lk, [] { return false; });
        __builtin_unreachable();
    }

private:
    frost::CPU& main_;
    AddressMap map_;           // guarded by run_mu_ (changed only inside paused())
    const uint64_t brk_start_;
    uint64_t brk_;             // guarded by run_mu_
    const bool jit_;
    const uint64_t pid_;
    uint64_t next_tid_;        // guarded by run_mu_

    std::mutex run_mu_;
    std::condition_variable run_cv_;
    bool pausing_ = false;
    std::vector<frost::CPU*> running_;
    int live_ = 1;

    std::mutex sig_mu_;
    GuestSigaction actions_[kMaxSignal + 1] = {};

    // ── Execution and the pause ─────────────────────────────────────────
    void run_thread(Thread& t) {
        for (;;) {
            const frost::ExitReason reason = execute(t);
            if (reason == frost::ExitReason::Stopped) continue;  // paused for a memory change
            if (reason != frost::ExitReason::SupervisorCall) fatal_signal(t, reason);
            if (!syscall(t)) return;
        }
    }

    frost::ExitReason execute(Thread& t) {
        {
            std::unique_lock lk(run_mu_);
            run_cv_.wait(lk, [&] { return !pausing_; });
            running_.push_back(t.cpu);
        }
        frost::ExitReason reason;
        if (jit_) {
            reason = t.cpu->run();
        } else {
            do reason = t.cpu->run(kInterpreterSlice);
            while (reason == frost::ExitReason::BudgetExpired);
        }
        std::lock_guard lk(run_mu_);
        std::erase(running_, t.cpu);
        run_cv_.notify_all();
        return reason;
    }

    // Run f with no thread executing guest code. A stop() that lands before run() starts is dropped, so it
    // is repeated until every executing thread has left run().
    template <class F>
    auto paused(F&& f) {
        std::unique_lock lk(run_mu_);
        run_cv_.wait(lk, [&] { return !pausing_; });
        pausing_ = true;
        while (!running_.empty()) {
            for (frost::CPU* cpu : running_) cpu->stop();
            run_cv_.wait_for(lk, std::chrono::milliseconds(1));
        }
        auto result = f();
        pausing_ = false;
        run_cv_.notify_all();
        return result;
    }

    void thread_finished() {
        std::lock_guard lk(run_mu_);
        if (--live_ == 0) exit_process(0);
    }

    [[noreturn]] static void exit_process(int status) {
        std::fflush(nullptr);
        _exit(status);
    }

    [[noreturn]] void unsupported(const Thread& t, const std::string& what) {
        std::fprintf(stderr, "frost-run: the program needs %s (pc 0x%llx), which frost-run doesn't provide\n",
                     what.c_str(), (unsigned long long)t.cpu->get_pc());
        exit_process(kUnsupportedExit);
    }

    [[noreturn]] void fatal_signal(const Thread& t, frost::ExitReason reason) {
        int sig = kSigIll;
        const char* what = "illegal instruction";
        if (reason == frost::ExitReason::MemoryFault) { sig = kSigSegv; what = "memory fault"; }
        if (reason == frost::ExitReason::Breakpoint) { sig = kSigTrap; what = "breakpoint"; }
        {
            std::lock_guard lk(sig_mu_);
            if (actions_[sig].handler > 1)
                unsupported(t, "signal " + std::to_string(sig) + " delivered to its handler (" + what + ")");
        }
        std::fprintf(stderr, "frost-run: %s at pc 0x%llx (address 0x%llx); the program dies with signal %d\n", what,
                     (unsigned long long)t.cpu->get_pc(), (unsigned long long)t.cpu->fault_address(), sig);
        exit_process(128 + sig);
    }

    // ── Guest memory access (any sibling's view; no lock needed for data) ─
    template <class T>
    bool load(uint64_t addr, T& out) const {
        const void* p = main_.host_read_ptr(addr, sizeof(T));
        if (p) std::memcpy(&out, p, sizeof(T));
        return p != nullptr;
    }
    template <class T>
    bool store(uint64_t addr, const T& value) {
        void* p = main_.host_write_ptr(addr, sizeof(T));
        if (p) std::memcpy(p, &value, sizeof(T));
        return p != nullptr;
    }

    // ── Syscalls ────────────────────────────────────────────────────────
    // Returns false when the calling thread ended.
    bool syscall(Thread& t) {
        frost::CPU& c = *t.cpu;
        const uint64_t nr = c.get_x(8);
        uint64_t a[6];
        for (unsigned i = 0; i < 6; ++i) a[i] = c.get_x(i);
        int64_t r;
        switch (nr) {
            case kSysExit: thread_exit(t); return false;
            case kSysExitGroup: exit_process(int(a[0] & 0xff));
            case kSysRead: r = sys_read(int(a[0]), a[1], a[2]); break;
            case kSysWrite: {
                const GuestIovec one{a[1], a[2]};
                r = write_iovecs(int(a[0]), &one, 1);
                break;
            }
            case kSysWritev: r = sys_writev(int(a[0]), a[1], a[2]); break;
            case kSysIoctl: r = -ENOTTY; break;  // no terminal: stdio stays fully buffered
            case kSysSetTidAddress: t.clear_tid = a[0]; r = int64_t(t.tid); break;
            case kSysGettid: r = int64_t(t.tid); break;
            case kSysGetpid: r = int64_t(pid_); break;
            case kSysSchedYield: sched_yield(); r = 0; break;
            case kSysFutex: r = sys_futex(t, a[0], a[1], a[2], a[3], a[4], a[5]); break;
            case kSysNanosleep: r = sys_nanosleep(a[0], a[1]); break;
            case kSysClockGettime: r = sys_clock_gettime(a[0], a[1]); break;
            case kSysGetrandom: r = sys_getrandom(a[0], a[1], a[2]); break;
            case kSysRtSigaction: r = sys_rt_sigaction(a[0], a[1], a[2], a[3]); break;
            case kSysRtSigprocmask: r = sys_rt_sigprocmask(t, a[0], a[1], a[2], a[3]); break;
            case kSysMmap: r = sys_mmap(t, a[0], a[1], a[2], a[3]); break;
            case kSysMunmap: r = sys_munmap(a[0], a[1]); break;
            case kSysMprotect: r = sys_mprotect(a[0], a[1], a[2]); break;
            case kSysBrk: r = sys_brk(a[0]); break;
            case kSysClone: r = sys_clone(t, a[0], a[1], a[2], a[3], a[4]); break;
            default: unsupported(t, "syscall " + std::to_string(nr));
        }
        c.set_x(0, uint64_t(r));
        return true;
    }

    void thread_exit(Thread& t) {
        // As the kernel does for CLONE_CHILD_CLEARTID: clear the word, then a (shared) futex wake for joiners.
        if (t.clear_tid && store<uint32_t>(t.clear_tid, 0))
            ::syscall(SYS_futex, main_.host_write_ptr(t.clear_tid, 4), FUTEX_WAKE, 1, nullptr, nullptr, 0);
    }

    // Guest fds 0, 1 and 2 are the runner's own.
    static bool console_fd(int fd) { return fd >= 0 && fd <= 2; }

    int64_t sys_read(int fd, uint64_t buf, uint64_t len) {
        if (!console_fd(fd)) return -EBADF;
        if (!len) return 0;
        void* p = main_.host_write_ptr(buf, len);
        if (!p) return -EFAULT;
        const ssize_t n = ::read(fd, p, len);
        return n < 0 ? -errno : n;
    }

    int64_t write_iovecs(int fd, const GuestIovec* iov, size_t count) {
        if (!console_fd(fd)) return -EBADF;
        std::vector<iovec> host(count);
        for (size_t i = 0; i < count; ++i) {
            if (!iov[i].len) continue;
            const void* p = main_.host_read_ptr(iov[i].base, iov[i].len);
            if (!p) return -EFAULT;
            host[i] = {const_cast<void*>(p), iov[i].len};
        }
        const ssize_t n = ::writev(fd, host.data(), int(count));
        return n < 0 ? -errno : n;
    }

    int64_t sys_writev(int fd, uint64_t iov_addr, uint64_t count) {
        if (count > 1024) return -EINVAL;
        std::vector<GuestIovec> iov(count);
        for (size_t i = 0; i < count; ++i)
            if (!load(iov_addr + i * sizeof(GuestIovec), iov[i])) return -EFAULT;
        return write_iovecs(fd, iov.data(), count);
    }

    // Futex words are keyed by their host addresses, which is what the guest's sharing needs within one process.
    int64_t sys_futex(const Thread& t, uint64_t uaddr, uint64_t op, uint64_t val, uint64_t arg4, uint64_t uaddr2,
                      uint64_t val3) {
        if (uaddr & 3) return -EINVAL;
        void* word = const_cast<void*>(main_.host_read_ptr(uaddr, 4));
        if (!word) return -EFAULT;
        long r;
        switch (op & FUTEX_CMD_MASK) {
            case FUTEX_WAIT:
            case FUTEX_WAIT_BITSET: {
                timespec ts{}, *timeout = nullptr;
                if (arg4) {
                    GuestTimespec g;
                    if (!load(arg4, g)) return -EFAULT;
                    ts = {time_t(g.sec), long(g.nsec)};
                    timeout = &ts;
                }
                r = ::syscall(SYS_futex, word, int(op), uint32_t(val), timeout, nullptr, uint32_t(val3));
                break;
            }
            case FUTEX_WAKE:
            case FUTEX_WAKE_BITSET:
                r = ::syscall(SYS_futex, word, int(op), uint32_t(val), nullptr, nullptr, uint32_t(val3));
                break;
            case FUTEX_REQUEUE:
            case FUTEX_CMP_REQUEUE: {
                if (uaddr2 & 3) return -EINVAL;
                void* word2 = const_cast<void*>(main_.host_read_ptr(uaddr2, 4));
                if (!word2) return -EFAULT;
                r = ::syscall(SYS_futex, word, int(op), uint32_t(val), uintptr_t(arg4), word2, uint32_t(val3));
                break;
            }
            default: unsupported(t, "futex operation " + std::to_string(op & FUTEX_CMD_MASK));
        }
        return r < 0 ? -errno : r;
    }

    int64_t sys_nanosleep(uint64_t req, uint64_t rem) {
        GuestTimespec g;
        if (!load(req, g)) return -EFAULT;
        timespec ts{time_t(g.sec), long(g.nsec)}, left{};
        if (::nanosleep(&ts, &left) == 0) return 0;
        const int e = errno;
        if (e == EINTR && rem && !store(rem, GuestTimespec{left.tv_sec, left.tv_nsec})) return -EFAULT;
        return -e;
    }

    int64_t sys_clock_gettime(uint64_t clock, uint64_t out) {
        timespec ts;
        if (::clock_gettime(clockid_t(clock), &ts) != 0) return -errno;
        return store(out, GuestTimespec{ts.tv_sec, ts.tv_nsec}) ? 0 : -EFAULT;
    }

    int64_t sys_getrandom(uint64_t buf, uint64_t len, uint64_t flags) {
        if (!len) return 0;
        void* p = main_.host_write_ptr(buf, len);
        if (!p) return -EFAULT;
        const ssize_t n = ::getrandom(p, len, unsigned(flags));
        return n < 0 ? -errno : n;
    }

    // Handlers are recorded so a program can install and query them; none is ever run (see fatal_signal).
    int64_t sys_rt_sigaction(uint64_t sig, uint64_t act, uint64_t oldact, uint64_t setsize) {
        if (setsize != 8 || sig < 1 || sig > kMaxSignal || (act && (sig == kSigKill || sig == kSigStop)))
            return -EINVAL;
        GuestSigaction next;
        if (act && !load(act, next)) return -EFAULT;
        std::lock_guard lk(sig_mu_);
        if (oldact && !store(oldact, actions_[sig])) return -EFAULT;
        if (act) actions_[sig] = next;
        return 0;
    }

    int64_t sys_rt_sigprocmask(Thread& t, uint64_t how, uint64_t set, uint64_t oldset, uint64_t setsize) {
        if (setsize != 8) return -EINVAL;
        const uint64_t old = t.sigmask;
        if (set) {
            uint64_t mask;
            if (!load(set, mask)) return -EFAULT;
            if (how == 0) t.sigmask |= mask;
            else if (how == 1) t.sigmask &= ~mask;
            else if (how == 2) t.sigmask = mask;
            else return -EINVAL;
            t.sigmask &= ~((1ULL << (kSigKill - 1)) | (1ULL << (kSigStop - 1)));
        }
        if (oldset && !store(oldset, old)) return -EFAULT;
        return 0;
    }

    int64_t sys_mmap(const Thread& t, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags) {
        if (!(flags & kMapAnonymous)) unsupported(t, "a file mapping");
        const uint64_t size = page_up(len);
        if (!len || size < len || (prot & ~uint64_t(7)) || !(flags & (kMapShared | kMapPrivate))) return -EINVAL;
        const bool fixed = flags & (kMapFixed | kMapFixedNoreplace);
        if (fixed && (addr & (kPageSize - 1))) return -EINVAL;
        // A shared anonymous mapping behaves as a private one: there is no fork to share it with.
        return paused([&]() -> int64_t {
            uint64_t at = 0;
            if (fixed) {
                if (addr >= kAddressLimit || size > kAddressLimit - addr) return -ENOMEM;
                if (map_.overlaps(addr, addr + size)) {
                    if (flags & kMapFixedNoreplace) return -EEXIST;  // wins over MAP_FIXED, as in Linux
                    if (!main_.unmap(addr, size)) return -ENOMEM;
                    map_.remove(addr, addr + size);
                }
                at = addr;
            } else {
                if (addr && !(addr & (kPageSize - 1)) && addr < kAddressLimit && size <= kAddressLimit - addr &&
                    !map_.overlaps(addr, addr + size))
                    at = addr;
                if (!at) at = map_.find_free(size, kMmapBase);
                if (!at) return -ENOMEM;
            }
            if (!main_.map(at, size, uint8_t(prot))) return -ENOMEM;
            map_.add(at, at + size);
            return int64_t(at);
        });
    }

    int64_t sys_munmap(uint64_t addr, uint64_t len) {
        const uint64_t size = page_up(len);
        if ((addr & (kPageSize - 1)) || !len || size < len || addr >= kAddressLimit || size > kAddressLimit - addr)
            return -EINVAL;
        return paused([&]() -> int64_t {
            if (!main_.unmap(addr, size)) return -EINVAL;
            map_.remove(addr, addr + size);
            return 0;
        });
    }

    int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot) {
        if ((addr & (kPageSize - 1)) || (prot & ~uint64_t(7))) return -EINVAL;
        if (!len) return 0;
        const uint64_t size = page_up(len);
        if (size < len || addr >= kAddressLimit || size > kAddressLimit - addr) return -ENOMEM;
        return paused([&]() -> int64_t { return main_.protect(addr, size, uint8_t(prot)) ? 0 : -ENOMEM; });
    }

    int64_t sys_brk(uint64_t want) {
        return paused([&]() -> int64_t {
            if (want < brk_start_ || want >= kAddressLimit) return int64_t(brk_);
            const uint64_t old_end = page_up(brk_), new_end = page_up(want);
            if (new_end > old_end) {
                if (map_.overlaps(old_end, new_end) || !main_.map(old_end, new_end - old_end, frost::ReadWrite))
                    return int64_t(brk_);
                map_.add(old_end, new_end);
            } else if (new_end < old_end) {
                main_.unmap(new_end, old_end - new_end);
                map_.remove(new_end, old_end);
            }
            brk_ = want;
            return int64_t(brk_);
        });
    }

    // Threads only (musl's pthread_create): a new vCPU on its own host thread, starting after the SVC with x0 = 0.
    int64_t sys_clone(Thread& t, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t tls, uint64_t ctid) {
        constexpr uint64_t kThreadFlags = kCloneVm | kCloneSighand | kCloneThread;
        if ((flags & kThreadFlags) != kThreadFlags) unsupported(t, "clone without CLONE_THREAD (a new process)");
        auto child = std::make_unique<Thread>();
        uint64_t tid = 0;
        child->owned = paused([&] {
            tid = next_tid_++;
            return main_.create_vcpu();
        });
        if (!child->owned) return -EAGAIN;
        frost::CpuState state;
        t.cpu->get_state(state);
        state.x[0] = 0;
        if (stack) state.sp = stack;
        if (flags & kCloneSettls) state.tpidr_el0 = tls;
        child->cpu = child->owned.get();
        child->cpu->set_state(state);
        child->tid = tid;
        child->sigmask = t.sigmask;
        if (flags & kCloneChildCleartid) child->clear_tid = ctid;
        if ((flags & kCloneParentSettid) && !store<uint32_t>(ptid, uint32_t(tid))) return -EFAULT;
        if ((flags & kCloneChildSettid) && !store<uint32_t>(ctid, uint32_t(tid))) return -EFAULT;
        {
            std::lock_guard lk(run_mu_);
            ++live_;
        }
        std::thread([this, owned = std::move(child)]() mutable {
            run_thread(*owned);
            owned.reset();
            thread_finished();
        }).detach();
        return int64_t(tid);
    }
};

}  // namespace

void run_process(frost::CPU& main_cpu, AddressMap map, const Image& image, bool use_jit) {
    // Never destroyed: threads may still run when the main thread exits, and the process ends with _exit.
    auto* process = new Process(main_cpu, std::move(map), image, use_jit);
    process->run_main();
}

}  // namespace frost_run
