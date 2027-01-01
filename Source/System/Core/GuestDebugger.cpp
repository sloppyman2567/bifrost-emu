#include "System/Core/GuestDebugger.hpp"
#include "System/Core/BlockingSyscall.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/Signals.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace arm64emu {
namespace {
constexpr unsigned kTasks = 1024;
constexpr unsigned kPacket = 1024;
constexpr unsigned kRunning = 1, kStopRequested = 2, kStopped = 3, kExited = 4;
constexpr uint32_t kStopWork = 1, kStepWork = 2;
constexpr uint64_t kExitKill = 0x00100000, kSysgood = 1;
struct Task {
    GuestDebugControl control;
    // Futex words, so that a stop wakes the one thread that waits for it: `bell` is where the task's own thread sleeps, stopped
    // or waiting for an answer from its tracee, and `events` where a wait for this task does.
    std::atomic<uint32_t> bell{0}, events{0};
    int pid = 0, tid = 0, host_pid = 0, host_tid = 0, parent = 0, pgid = 0;
    uint32_t uid = 0, gid = 0;
    int dumpable = 1, tracer = 0, tracer_tid = 0, tracer_pid = 0;
    int tracer_slot = -1;
    unsigned state = 0, stepping = 0;
    // resume_signal is what a stopped thread goes on with, as Linux's exit_code: the signal it stopped with, nothing once the
    // tracer has waited for the stop, then what PTRACE_CONT says. A tracer that exits leaves it as it is.
    int stop_signal = 0, resume_signal = 0, wait_status = 0;
    uint64_t affinity = 0;
    bool executed = false;
    bool robust = false;           // has a robust list that it has not walked (RobustList.cpp)
    int requested_signal = SIGSTOP;
    bool seized = false, interrupt = false;
    bool stop_again = false;       // PTRACE_INTERRUPT of a stopped task: it stops once more when it goes on
    bool group_stopped = false;    // this stop is the group stop of a SIGSTOP that the tracer passed on: it has no siginfo
    bool siginfo_set = false;      // PTRACE_SETSIGINFO
    bool pending = false, bypass_signal = false;
    bool child_notification = false;
    int child_pid = 0, child_code = 0, child_status = 0;
    uint32_t child_uid = 0;
    uint64_t options = 0;
    unsigned command = 0, request = 0, reply = 0, count = 0;
    uint64_t address = 0;
    int result = 0;
    uint8_t packet[kPacket]{};
    uint8_t siginfo[128]{};
    char name[16]{};
};
// One process's question for another one's /proc file. An unanswered one ends at `expires`, whoever asked.
struct FileQuestion {
    int pid = 0;             // who is asked; 0: free
    uint32_t serial = 0;     // tells the questions apart
    int64_t expires = 0;     // steady_clock, in ms: the host's processes share it
    bool answered = false;
    char file[16]{};
    unsigned size = 0;
    char text[4096];
};
struct Shared {
    pthread_mutex_t mutex;
    std::atomic<unsigned> count{0};
    std::atomic<uint32_t> epoch{0};
    std::atomic<bool> forked{false};
    std::atomic<bool> affinity_used{false};
    Task tasks[kTasks];
    FileQuestion question;
    // The latest threads that ended without walking their robust list and whose entry in `tasks` is used again.
    struct DeadOwner { int tid, host_pid; };
    std::array<DeadOwner, 256> dead_owners{};
    unsigned dead_owner_count = 0;
};
struct Lock {
    pthread_mutex_t* mutex;
    bool held = true;
    // A lock the pre-fork window takes: created once, unlocked, so that
    // before_fork() never allocates.
    struct Unlocked {};
    Lock(Shared* s, Unlocked) : mutex(&s->mutex), held(false) {}
    explicit Lock(Shared* s) : mutex(&s->mutex) { acquire(); }
    void acquire() {
        int r = pthread_mutex_lock(mutex);
        if (r == EOWNERDEAD) pthread_mutex_consistent(mutex);
        held = true;
    }
    void release() {
        if (!held) return;
        pthread_mutex_unlock(mutex);
        held = false;
    }
    ~Lock() { release(); }
};
void wake(Shared* shared) {
    shared->epoch.fetch_add(1, std::memory_order_release);
    ::syscall(SYS_futex, &shared->epoch, 1 /* FUTEX_WAKE, process-shared */, INT32_MAX, nullptr, nullptr, 0);
}
void ring(std::atomic<uint32_t>& word) {
    word.fetch_add(1, std::memory_order_acq_rel);
    ::syscall(SYS_futex, &word, 1 /* FUTEX_WAKE, process-shared */, INT32_MAX, nullptr, nullptr, 0);
}
constexpr timespec kPause{0, 10 * 1000 * 1000};
constexpr int64_t kAnswerTime = 200;  // ms a process has to answer a FileQuestion
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// False if nothing happened for the length of kPause.
bool pause(std::atomic<uint32_t>& word, uint32_t seen) {
    return ::syscall(SYS_futex, &word, 0 /* FUTEX_WAIT */, seen, &kPause, nullptr, 0) == 0 || errno != ETIMEDOUT;
}
void pause(Shared* shared, uint32_t epoch) { pause(shared->epoch, epoch); }
bool dead_process(int pid) {
    // A zombie still answers kill(pid, 0). Check its state as well so a
    // tracee whose tracer was killed can resume before reaping that child.
    char path[64], buf[1024];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE* file = fopen(path, "r");
    if (!file) return errno == ENOENT;
    bool dead = false;
    if (fgets(buf, sizeof(buf), file)) {
        char* end = strrchr(buf, ')');
        dead = end && end[1] == ' ' && (end[2] == 'Z' || end[2] == 'X');
    }
    fclose(file);
    return dead;
}
void notify_tracer(Shared* shared, const Task& t) {
    if (t.tracer_slot < 0) return;
    auto& tracer = shared->tasks[t.tracer_slot];
    if (tracer.state == kExited || tracer.child_notification) return;
    tracer.child_notification = true;
    tracer.child_pid = t.tid; tracer.child_uid = t.uid;
    tracer.child_code = WIFSTOPPED(t.wait_status) ? CLD_TRAPPED : WIFEXITED(t.wait_status) ? CLD_EXITED : CLD_KILLED;
    tracer.child_status = WIFSTOPPED(t.wait_status) ? t.wait_status >> 8 : WIFEXITED(t.wait_status) ? WEXITSTATUS(t.wait_status) : WTERMSIG(t.wait_status);
}
// Whether the host kernel reports this task's end to its tracer: only a child process. It doesn't know the guest's worker threads.
bool host_reports_exit(const Task& t) { return t.parent == t.tracer && t.tid == t.pid; }
bool is_stop_signal(int signo) { return signo == SIGSTOP || signo == SIGTSTP || signo == SIGTTIN || signo == SIGTTOU; }
void stop_event(Shared* shared, Task& t, int signo, const uint8_t (&siginfo)[128]) {
    t.state = kStopped;
    t.stop_signal = signo;
    t.wait_status = (signo << 8) | 0x7f;
    t.pending = true;
    memcpy(t.siginfo, siginfo, sizeof(t.siginfo));
    t.siginfo_set = false;
    if (t.group_stopped && t.seized) t.wait_status |= 128 << 16;
    if (t.interrupt) {
        t.wait_status |= 128 << 16; // PTRACE_EVENT_STOP
        int event = SIGTRAP | (128 << 8);
        memcpy(t.siginfo + 8, &event, 4);
        t.interrupt = false;
    }
    notify_tracer(shared, t);
}
// Commands are executed by the stopped guest CPU, so register and mapping
// changes are serialized with its interpreter/JIT state.
enum Command { ReadMemory = 1, WriteMemory, ReadRegs, WriteRegs, ReadFP, WriteFP, ReadTLS, WriteTLS, ReadMask, WriteMask };
}

struct GuestDebugger::Impl {
    Emulator& emu;
    Shared* shared;
    std::atomic<bool> shutdown{false};
    std::unique_ptr<std::thread> service;
    std::unique_ptr<Lock> fork_lock;
    std::array<CPU*, kTasks> local_cpus{};
    explicit Impl(Emulator& e) : emu(e) {
        void* mapping = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) throw std::bad_alloc();
        shared = new (mapping) Shared;
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
        pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
        pthread_mutex_init(&shared->mutex, &attr);
        pthread_mutexattr_destroy(&attr);
        fork_lock = std::make_unique<Lock>(shared, Lock::Unlocked{});
    }
    ~Impl() { ::munmap(shared, sizeof(Shared)); }
    Task* own(CPU& cpu) {
        if (cpu.debug_slot < 0 || static_cast<unsigned>(cpu.debug_slot) >= shared->count) return nullptr;
        auto& t = shared->tasks[cpu.debug_slot];
        return t.tid == cpu.tid && t.host_pid == ::getpid() ? &t : nullptr;
    }
    // An empty entry, with the lock held; -1 if there is no room.
    int fresh_slot() {
        unsigned index = shared->count;
        for (unsigned i = 0; i < shared->count; ++i) {
            auto& candidate = shared->tasks[i];
            if (candidate.state != kExited || candidate.tracer) continue;
            bool referenced = false;
            for (unsigned j = 0; j < shared->count; ++j)
                if (shared->tasks[j].tracer_slot == static_cast<int>(i)) { referenced = true; break; }
            if (!referenced) { index = i; break; }
        }
        if (index == kTasks) return -1;
        if (index == shared->count) ++shared->count;
        auto& t = shared->tasks[index];
        if (t.robust) shared->dead_owners[shared->dead_owner_count++ % shared->dead_owners.size()] = {t.tid, t.host_pid};
        // A finished CPU can still hold its fast-poll pointer until destruction.
        // Keep that atomic alive while reinitializing the mutex-protected payload.
        Task fresh;
        t.control.work.store(0, std::memory_order_release);
        memcpy(&t.pid, &fresh.pid, sizeof(Task) - offsetof(Task, pid));
        return static_cast<int>(index);
    }
    // A task by its id, which is the kernel's for a worker too (spawn_thread). One that ended only if there is no other.
    Task* find(int tid) {
        Task* dead = nullptr;
        for (unsigned i = 0; i < shared->count; ++i) {
            auto& t = shared->tasks[i];
            if (!t.state || t.tid != tid) continue;
            if (t.state != kExited) return &t;
            dead = &t;
        }
        return dead;
    }
    bool selected(const Task& t, int selector) const {
        if (selector > 0) return t.tid == selector;
        if (selector == -1) return true;
        int group = selector == 0 ? emu.vfs().process_ids().pgid : -selector;
        return emu.vfs().process_ids().pid == 1 ? t.pgid == group : ::getpgid(t.host_pid) == group;  // it can change
    }
    // Another process of the family wants to read one of this process's /proc files.
    void answer_question(int self) {
        std::string file;
        uint32_t serial;
        {
            Lock lock(shared);
            const auto& q = shared->question;
            if (q.pid != self || q.answered) return;
            file = q.file; serial = q.serial;
        }
        const std::string text = emu.vfs().own_process_file(file);
        Lock lock(shared);
        auto& q = shared->question;
        if (q.pid != self || q.serial != serial) return;  // too late: the asker left
        q.size = static_cast<unsigned>(std::min(text.size(), sizeof(q.text)));
        memcpy(q.text, text.data(), q.size);
        q.answered = true;
        wake(shared);
    }
    void start_service() {
        if (service) return;
        // A signal sent to the process is for the guest's threads, so this thread never takes one. Passed on from here, a SIGCHLD could
        // come after the wait for its child had returned.
        struct SignalsBlocked {
            sigset_t previous;
            SignalsBlocked() { sigset_t all; sigfillset(&all); pthread_sigmask(SIG_SETMASK, &all, &previous); }
            ~SignalsBlocked() { pthread_sigmask(SIG_SETMASK, &previous, nullptr); }
        } while_it_starts;
        service = std::make_unique<std::thread>([this] {
            int64_t looked = 0;
            while (!shutdown.load(std::memory_order_acquire)) {
                // A process keeps one pid for its lifetime, so read it once per pass instead of
                // once per task slot: glibc has not cached getpid since 2.25, and three syscalls
                // per slot on every pass was about 8% of the process. after_fork() restarts this
                // service in a fork child, so the read happens again there (the header is
                // per-process; Task::host_pid is what differs between parent and child).
                const pid_t self = ::getpid();
                uint32_t epoch = shared->epoch.load(std::memory_order_acquire);
                std::vector<int> kicks;
                // Reading /proc for each traced thread at each wake-up made a stop take longer the more of them there are. A tracer that
                // exits by itself marks its task; only a killed one has to be looked for, once for all its tasks.
                const int64_t now = steady_ms();
                const bool look = now - looked >= 10;
                if (look) looked = now;
                std::vector<std::pair<int, bool>> found;
                const auto dead = [&](int pid) {
                    if (!look) return false;
                    for (const auto& [known, gone] : found) if (known == pid) return gone;
                    return found.emplace_back(pid, dead_process(pid)).second;
                };
                {
                    Lock lock(shared);
                    for (unsigned i = 0; i < shared->count; ++i) {
                        auto& t = shared->tasks[i];
                        if (t.host_pid == self && t.state != kExited && t.child_notification && local_cpus[i]) {
                            t.child_notification = false;
                            auto act = emu.signals().lookup(SIGCHLD);
                            CPU* tracer = local_cpus[i];
                            if ((!act || act->handler != 1) &&
                                ((act && act->handler > 1) || (tracer->sigmask.load() & (1ULL << (SIGCHLD - 1))))) {
                                if (!tracer->push_pending(SIGCHLD, t.child_code, 0, t.child_pid, t.child_uid, t.child_status))
                                    tracer->sigpending.fetch_or(1ULL << (SIGCHLD - 1));
                                if (t.host_tid) kicks.push_back(t.host_tid);
                            }
                        }
                        if (t.host_pid == self && t.tracer && t.state != kExited) {
                            bool gone = t.tracer_slot < 0 || shared->tasks[t.tracer_slot].state == kExited || dead(t.tracer);
                            if (gone) {
                                if ((t.options & kExitKill) && local_cpus[i]) {
                                    if (!local_cpus[i]->push_pending(SIGKILL, 0, 0))
                                        local_cpus[i]->sigpending.fetch_or(1ULL << (SIGKILL - 1));
                                    if (t.host_tid) kicks.push_back(t.host_tid);
                                }
                                t.tracer = t.tracer_tid = t.tracer_pid = 0; t.tracer_slot = -1;
                                t.pending = false; t.command = 0; t.stepping = 0;
                                t.state = kRunning; t.control.work.store(0, std::memory_order_release);
                                ring(t.bell);
                            }
                        }
                        // A traced process that was killed couldn't say so itself, and the kernel tells only its parent.
                        if (t.tracer == self && t.state != kExited && !host_reports_exit(t) && dead(t.host_pid)) {
                            t.state = kExited; t.wait_status = SIGKILL; t.pending = true; t.command = 0;
                            notify_tracer(shared, t);
                            ring(t.events);
                            wake(shared);
                        }
                        if (t.host_pid == self && t.state == kStopRequested && t.host_tid)
                            kicks.push_back(t.host_tid);
                    }
                }
                if (!kicks.empty()) {
                    emu.wake_all_futexes();
                    for (int tid : kicks) ::syscall(SYS_tgkill, self, tid, Emulator::KICK_SIGNAL);
                }
                answer_question(self);
                pause(shared, epoch);
            }
        });
    }
    void command(CPU& cpu, Task& t) {
        t.result = 0;
        try {
            switch (t.command) {
                case ReadMemory: case WriteMemory: {
                    if (t.address >= emu.mem().window_size() || t.count > emu.mem().window_size() - t.address ||
                        !emu.mem().is_mapped(t.address, t.count)) { t.result = -EIO; break; }
                    // /proc/self/mem supplies Linux FOLL_FORCE semantics for
                    // RX/PROT_NONE guest pages without changing their mapping
                    // permissions or exposing an address outside the guest.
                    int fd = ::open("/proc/self/mem", O_RDWR | O_CLOEXEC);
                    if (fd < 0) { t.result = -EIO; break; }
                    off_t host = reinterpret_cast<uintptr_t>(emu.mem().direct_window()) + t.address;
                    ssize_t n = t.command == ReadMemory ? ::pread(fd, t.packet, t.count, host)
                        : ::pwrite(fd, t.packet, t.count, host);
                    ::close(fd);
                    if (n != static_cast<ssize_t>(t.count)) t.result = -EIO;
                    if (t.command == WriteMemory && n > 0)
                        emu.invalidate_jit_range(t.address, static_cast<uint64_t>(n), CodeInvalidation::CacheMaintenance);
                    break;
                }
                case ReadRegs: {
                    uint64_t regs[34];
                    for (int i = 0; i < 31; ++i) regs[i] = cpu.regs[i];
                    regs[31] = cpu.sp; regs[32] = cpu.pc; regs[33] = cpu.nzcv();
                    memcpy(t.packet, regs, t.count);
                    break;
                }
                case WriteRegs: {
                    uint64_t regs[34];
                    for (int i = 0; i < 31; ++i) regs[i] = cpu.regs[i];
                    regs[31] = cpu.sp; regs[32] = cpu.pc; regs[33] = cpu.nzcv();
                    memcpy(regs, t.packet, t.count);
                    // Linux validates EL0t and unmasked DAIF here; reserved
                    // PSTATE bits are sanitized. PC alignment faults when
                    // executed, rather than rejecting SETREGSET itself.
                    if (regs[33] & 0x3df) { t.result = -EINVAL; break; }
                    for (int i = 0; i < 31; ++i) cpu.regs[i] = regs[i];
                    cpu.sp = regs[31]; cpu.pc = regs[32]; cpu.set_nzcv(static_cast<uint32_t>(regs[33]) & 0xf0000000U);
                    cpu.excl_tag_valid = false;
                    cpu.jit_dispatch_requested = true;
                    break;
                }
                case ReadFP: case WriteFP: {
                    uint8_t fp[528]{};
                    for (unsigned i = 0; i < 32; ++i) {
                        memcpy(fp + i * 16, &cpu.v[i].lo, 8);
                        memcpy(fp + i * 16 + 8, &cpu.v[i].hi, 8);
                    }
                    memcpy(fp + 512, &cpu.fpsr, 4); memcpy(fp + 516, &cpu.fpcr, 4);
                    if (t.command == ReadFP) memcpy(t.packet, fp, t.count);
                    else {
                        memcpy(fp, t.packet, t.count);
                        for (unsigned i = 0; i < 32; ++i) {
                            memcpy(&cpu.v[i].lo, fp + i * 16, 8);
                            memcpy(&cpu.v[i].hi, fp + i * 16 + 8, 8);
                        }
                        memcpy(&cpu.fpsr, fp + 512, 4); memcpy(&cpu.fpcr, fp + 516, 4);
                    }
                    break;
                }
                case ReadTLS: memcpy(t.packet, &cpu.tpidr_el0, t.count); break;
                case WriteTLS: memcpy(&cpu.tpidr_el0, t.packet, t.count); break;
                case ReadMask: { const uint64_t mask = cpu.sigmask; memcpy(t.packet, &mask, t.count); break; }
                case WriteMask: {
                    uint64_t mask;
                    memcpy(&mask, t.packet, sizeof(mask));
                    cpu.sigmask = mask & ~(1ULL << (SIGKILL - 1) | 1ULL << (SIGSTOP - 1));
                    break;
                }
                default: t.result = -EIO; break;
            }
        } catch (const EmuError&) { t.result = -EIO; }
        t.command = 0;
        t.reply = t.request;
    }
    // Returns the signal the thread goes on with. `own_signal` is false for a stop that no signal caused (a request or a single step).
    int stopped_loop(CPU& cpu, int signo, int code, uint64_t address, bool own_signal) {
        uint8_t siginfo[128];
        // A stop that no signal caused has the thread itself as its sender (Linux ptrace_do_notify).
        const CPU::PendingSig self{signo, code, 0, emu.vfs().process_ids().pid, emu.vfs().process_uid()};
        fill_siginfo(siginfo, signo, code, address, own_signal ? cpu.active_siginfo : code ? nullptr : &self);
        Task* t = nullptr;
        {
            Lock lock(shared);
            t = own(cpu);
            if (!t || !t->tracer) return signo;
            stop_event(shared, *t, signo, siginfo);
            t->resume_signal = own_signal ? signo : 0;
            cpu.excl_tag_valid = false;
        }
        ring(t->events);
        wake(shared);  // for a wait that names no task, and the tracer's service thread (SIGCHLD)
        for (bool quiet = false;;) {
            const uint32_t seen = t->bell.load(std::memory_order_acquire);
            int tracer = 0;
            {
                Lock lock(shared);
                auto& t = *own(cpu);
                tracer = t.tracer;
                if (shutdown.load() || emu.group_exit_requested() || !cpu.running || t.state == kExited) return 0;
                if (!tracer || t.state != kStopped) {
                    cpu.jit_dispatch_requested = true;
                    return t.resume_signal;
                }
                if (t.command) {
                    command(cpu, t);
                    if (t.tracer_slot >= 0) ring(shared->tasks[t.tracer_slot].bell);
                }
            }
            if (quiet && dead_process(tracer)) {
                bool kill = false;
                {
                    Lock lock(shared);
                    auto& t = *own(cpu);
                    if (t.tracer != tracer) continue;
                    kill = (t.options & kExitKill) != 0;
                    t.tracer = t.tracer_tid = t.tracer_pid = 0; t.tracer_slot = -1;
                    t.state = kRunning; t.pending = false; t.command = 0; t.stepping = 0; t.control.work.store(0);
                }
                if (kill) emu.signal_exit(cpu, SIGKILL);
                continue;
            }
            quiet = !pause(t->bell, seen);
        }
    }
};

GuestDebugger::GuestDebugger(Emulator& emu) : impl_(std::make_unique<Impl>(emu)) {}
GuestDebugger::~GuestDebugger() { shutdown(); }
void GuestDebugger::shutdown() {
    auto& d = *impl_;
    d.shutdown.store(true, std::memory_order_release); wake(d.shared);
    if (d.service && d.service->joinable()) d.service->join();
    d.service.reset();
}
bool GuestDebugger::register_task(CPU& cpu, CPU* creator) {
    auto& d = *impl_;
    Lock lock(d.shared);
    if (auto* own = d.own(cpu)) { own->host_tid = static_cast<int>(::syscall(SYS_gettid)); return true; }
    const auto claim = [&](unsigned index) {
        cpu.debug_slot = index;
        d.local_cpus[index] = &cpu;
        cpu.debug_control = &d.shared->tasks[index].control;
        return true;
    };
    if (!creator && cpu.tid == ::getpid()) {
        // A forked child: its parent made the entry (fork_return), and a tracer may have used it since.
        for (unsigned i = 0; i < d.shared->count; ++i) {
            const auto& t = d.shared->tasks[i];
            if (t.host_pid == cpu.tid && t.tid == cpu.tid && t.state != kExited && !d.local_cpus[i]) return claim(i);
        }
    }
    const int index = d.fresh_slot();
    if (index < 0) return false;
    auto& t = d.shared->tasks[index];
    const auto ids = d.emu.vfs().process_ids();
    t.pid = ids.pid; t.tid = cpu.tid; t.host_pid = ::getpid();
    t.host_tid = cpu.tid == ids.pid ? static_cast<int>(::syscall(SYS_gettid)) : 0; t.parent = ::getppid(); t.pgid = ids.pgid;
    t.uid = d.emu.vfs().process_uid(); t.gid = d.emu.vfs().process_gid();
    t.dumpable = d.emu.guest_dumpable.load();
    const std::string name = d.emu.task_comm(cpu.tid);
    snprintf(t.name, sizeof(t.name), "%s", name.c_str());
    if (const Task* from = creator ? d.own(*creator) : nullptr) t.affinity = from->affinity;
    t.state = kRunning;
    return claim(index);
}
void GuestDebugger::before_fork() {
    // Nothing here may throw: the caller is the guest's fork, and an escape reaches
    // std::terminate and takes the process with it. The debugger is optional; the guest's
    // fork is not, so catch at the boundary and say what happened.
    try {
        impl_->shared->forked.store(true);
        // Take the fork lock before starting the service. Several threads can fork at once
        // (Bionic's and musl's vfork skip the atfork lock that serializes libc fork, and
        // libcore's Runtime.exec uses vfork), and start_service() checks and sets `service`
        // without a lock: two callers each started a thread, and the second store destroyed
        // the first while it was joinable, which is std::terminate (Solar Smash's abort).
        // Held until fork_return(), the lock also keeps the service, a new one included, out
        // of the process-private signal-table/pending locks while fork copies them.
        if (impl_->fork_lock) impl_->fork_lock->acquire();
        impl_->start_service();
    } catch (const std::exception& e) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            fprintf(stderr, "[bifrost-emu] guest debugger before_fork: %s; forking without it\n", e.what());
        }
    } catch (...) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            fprintf(stderr, "[bifrost-emu] guest debugger before_fork: non-std exception; forking without it\n");
        }
    }
}
void GuestDebugger::fork_return(int child_pid, const CPU& forking) {
    if (!impl_->fork_lock) return;
    if (child_pid > 0) {
        auto& d = *impl_;
        for (unsigned i = 0; i < d.shared->count; ++i)  // a killed process that had this pid before
            if (d.shared->tasks[i].host_pid == child_pid) d.shared->tasks[i].state = kExited;
        if (const int index = d.fresh_slot(); index >= 0) {
            auto& t = d.shared->tasks[index];
            t.pid = t.tid = t.host_pid = t.host_tid = child_pid;
            t.parent = ::getpid(); t.pgid = d.emu.vfs().process_ids().pgid;
            t.uid = d.emu.vfs().process_uid(); t.gid = d.emu.vfs().process_gid();
            t.dumpable = d.emu.guest_dumpable.load();
            if (forking.debug_slot >= 0) {
                t.affinity = d.shared->tasks[forking.debug_slot].affinity;
                memcpy(t.name, d.shared->tasks[forking.debug_slot].name, sizeof(t.name));
            }
            t.state = kRunning;
        }
    }
    if (child_pid == 0) impl_->fork_lock->held = false;  // the parent holds and unlocks it; the child's own forks take it anew
    else impl_->fork_lock->release();            // unlock, keep the slot for the next fork
}
void GuestDebugger::after_fork(CPU& cpu) {
    auto& d = *impl_;
    // No inherited host thread survived fork. Its std::thread handle must
    // not be joined or destroyed in this CoW child.
    (void)d.service.release();
    d.local_cpus.fill(nullptr);
    d.shutdown.store(false);
    cpu.debug_slot = -1; cpu.debug_control = nullptr; cpu.debug_skip_poll = false;
    register_task(cpu);
    d.start_service();
}
bool GuestDebugger::poll(CPU& cpu) {
    auto& d = *impl_;
    Task* task = d.own(cpu);
    if (!task) return false;
    bool stop = false;
    int signo = SIGSTOP, code = 0;
    {
        Lock lock(d.shared);
        task->host_tid = static_cast<int>(::syscall(SYS_gettid));
        if (task->state == kStopRequested) { stop = true; signo = task->requested_signal; }
        else if (task->stepping == 2) { stop = true; signo = SIGTRAP; code = 2 /* TRAP_TRACE */; task->stepping = 0; }
    }
    if (stop) {
        int injected = d.stopped_loop(cpu, signo, code, signo == SIGTRAP ? cpu.pc : 0, false);
        if (injected && cpu.running) {
            CPU::PendingSig passed{injected, SI_USER_EMU, 0};
            { Lock lock(d.shared); task->bypass_signal = true; passed.sender_pid = task->tracer_pid; passed.sender_uid = task->uid; }
            const CPU::PendingSig* previous = cpu.active_siginfo;
            cpu.active_siginfo = &passed;
            deliver_signal(d.emu, cpu, d.emu.signals(), injected);
            cpu.active_siginfo = previous;
            Lock lock(d.shared);
            task->bypass_signal = false;  // still set if the thread blocks the signal: it was queued without asking here
        }
    }
    Lock lock(d.shared);
    if (task->stepping == 1) {
        if (cpu.jit_call_depth) { cpu.jit_dispatch_requested = true; return false; }
        task->stepping = 2;
        cpu.debug_skip_poll = true;
        return true;
    }
    if (task->state == kRunning) task->control.work.store(0, std::memory_order_release);
    return false;
}
GuestDebugger::Signal GuestDebugger::signal(CPU& cpu, int signo, int code, uint64_t address, CPU::PendingSig& passed) {
    if (signo == SIGKILL) return Signal::Unchanged;
    auto& d = *impl_;
    Task* t = nullptr;
    int tracer_pid = 0;
    {
        Lock lock(d.shared);
        t = d.own(cpu);
        if (!t || !t->tracer) return Signal::Unchanged;
        if (t->bypass_signal) { t->bypass_signal = false; return Signal::Unchanged; }
        tracer_pid = t->tracer_pid;
    }
    const int raised = signo;
    signo = d.stopped_loop(cpu, signo, code, address, true);
    if (!signo) return Signal::Dropped;
    const std::optional<SigAction> act = d.emu.signals().lookup(signo);
    if (is_stop_signal(signo) && (signo == SIGSTOP || !act || act->handler == 0)) {
        // The group stop that the signal starts, which the tracer sees as a stop of its own and ends like any other. The
        // process's other threads go on: Linux stops them too.
        { Lock lock(d.shared); t->group_stopped = true; }
        d.stopped_loop(cpu, signo, 0, 0, false);
        Lock lock(d.shared);
        t->group_stopped = false;
        return Signal::Dropped;
    }
    Lock lock(d.shared);
    if (t->siginfo_set) {
        memcpy(&passed.child_status, t->siginfo + 4, 4); memcpy(&passed.si_code, t->siginfo + 8, 4);
        memcpy(&passed.fault_addr, t->siginfo + 16, 8); memcpy(&passed.sender_pid, t->siginfo + 24, 4);
        memcpy(&passed.sender_uid, t->siginfo + 28, 4);
        passed.signo = signo; passed.caller_siginfo = true;
        t->siginfo_set = false;
        return Signal::Changed;
    }
    if (signo == raised) return Signal::Unchanged;
    // Without this line a crash report blames the program for a signal that its debugger chose.
    fprintf(stderr, "[%s] signal %d at pc=0x%llx became signal %d: the process debugging tid %d changed it\n", CODENAME, raised,
            static_cast<unsigned long long>(cpu.pc), signo, cpu.tid);
    passed = CPU::PendingSig{signo, SI_USER_EMU, 0, tracer_pid, t->uid};  // Linux ptrace_signal
    return Signal::Changed;
}
int64_t GuestDebugger::ptrace(CPU& cpu, uint64_t request, int tid, uint64_t addr, uint64_t data) {
    auto& d = *impl_;
    register_task(cpu);
    Task* t = nullptr;
    {
        Lock lock(d.shared);
        if (request == 0 /* TRACEME */) {
            auto* self = d.own(cpu); Task* parent = nullptr;
            for (unsigned i = 0; i < d.shared->count; ++i)
                if (d.shared->tasks[i].host_pid == self->parent && d.shared->tasks[i].tid == d.shared->tasks[i].pid)
                    parent = &d.shared->tasks[i];
            if (!parent || self->tracer || parent->state == kExited) return -EPERM;
            self->tracer = parent->host_pid; self->tracer_pid = parent->pid; self->tracer_tid = parent->tid;
            self->tracer_slot = static_cast<int>(parent - d.shared->tasks);
            self->stop_again = self->siginfo_set = false;
            return 0;
        }
        const bool attach = request == 16 /* ATTACH */ || request == 0x4206 /* SEIZE */;
        t = d.find(tid);
        if (!t) return -ESRCH;
        // A zombie can't be attached to.
        if (t->state == kExited) return attach && t->tid == t->pid && ::kill(t->host_pid, 0) == 0 ? -EPERM : -ESRCH;
        if (!attach && (t->tracer != ::getpid() || t->tracer_slot != cpu.debug_slot)) return -ESRCH;
        if (attach) {
            auto* self = d.own(cpu);
            if (t->host_pid == ::getpid() || t->tracer || !t->dumpable || t->uid != self->uid || t->gid != self->gid)
                return -EPERM;
            if (request == 0x4206 && (addr || (data & ~(kExitKill | kSysgood)))) return -EINVAL;
            t->tracer = ::getpid(); t->tracer_tid = cpu.tid; t->tracer_pid = self->pid;
            t->tracer_slot = cpu.debug_slot;
            t->options = request == 0x4206 ? data : 0;
            t->seized = request == 0x4206;
            t->stop_again = t->siginfo_set = false;  // from a tracer before
            if (request == 16) {
                t->requested_signal = SIGSTOP; t->state = kStopRequested;
                t->control.work.store(kStopWork, std::memory_order_release);
            }
            wake(d.shared);
            return 0;
        }
        if (request == 0x4207 /* INTERRUPT */) {
            if (!t->seized) return -EIO;
            if (t->state == kStopped) t->stop_again = true;
            if (t->state != kRunning) return 0;  // asked already
            t->requested_signal = SIGTRAP; t->interrupt = true;
            t->state = kStopRequested; t->control.work.store(kStopWork, std::memory_order_release);
            wake(d.shared); return 0;
        }
        if (request == 8 /* KILL */) {  // in any state
            ::kill(t->host_pid, SIGKILL);
            return 0;
        }
        if (t->state != kStopped) return -ESRCH;
        if (request == 7 || request == 9 || request == 17 /* CONT, SINGLESTEP, DETACH */) {
            if (data > 64) return -EIO;
            t->resume_signal = data; t->pending = false; t->state = kRunning;
            t->stepping = request == 9 ? 1 : 0;
            t->control.work.store(t->stepping ? kStepWork : 0, std::memory_order_release);
            if (request == 17) { t->tracer = t->tracer_tid = t->tracer_pid = 0; t->tracer_slot = -1; }
            else if (t->stop_again) {
                t->requested_signal = SIGTRAP; t->interrupt = true; t->stepping = 0;
                t->state = kStopRequested; t->control.work.store(kStopWork, std::memory_order_release);
            }
            t->stop_again = false;
            ring(t->bell); return 0;
        }
        if (request == 0x4200 /* SETOPTIONS */) {
            if (data & ~(kExitKill | kSysgood)) return -EINVAL;
            t->options = data; return 0;
        }
        if (request == 0x4202 /* GETSIGINFO */ || request == 0x4203 /* SETSIGINFO */) {
            if (t->group_stopped) return -EINVAL;
            try {
                if (request == 0x4202) d.emu.mem().write(data, t->siginfo, sizeof(t->siginfo));
                else { d.emu.mem().read(data, t->siginfo, 48); t->siginfo_set = true; }
            }
            catch (const EmuError&) { return -EFAULT; }
            return 0;
        }
    }
    unsigned command = 0, count = 0;
    uint64_t output = data, iov = 0;
    bool writing = false;
    try {
        if (request == 1 || request == 2) { command = ReadMemory; count = 8; }
        else if (request == 4 || request == 5) { command = WriteMemory; count = 8; writing = true; }
        else if (request == 0x4204 || request == 0x4205) {
            writing = request == 0x4205;
            iov = data; output = d.emu.mem().load<uint64_t>(iov);
            uint64_t length = d.emu.mem().load<uint64_t>(iov + 8);
            unsigned size = 0, align = 0;
            if (addr == 1) { command = writing ? WriteRegs : ReadRegs; size = 272; align = 8; }
            else if (addr == 2) { command = writing ? WriteFP : ReadFP; size = 528; align = 16; }
            else if (addr == 0x401) { command = writing ? WriteTLS : ReadTLS; size = 8; align = 8; }
            else return -EINVAL;
            count = std::min<uint64_t>(length, size);
            if (count % align) return -EINVAL;
        } else if (request == 0x420a /* GETSIGMASK */ || request == 0x420b /* SETSIGMASK */) {
            if (addr != 8) return -EINVAL;
            writing = request == 0x420b;
            command = writing ? WriteMask : ReadMask; count = 8;
        } else return -EIO;
        std::array<uint8_t, kPacket> packet{};
        if (writing) {
            if (command == WriteMemory) memcpy(packet.data(), &data, 8);
            else d.emu.mem().read(output, packet.data(), count);
        }
        unsigned sequence;
        {
            Lock lock(d.shared);
            if (t->tracer != ::getpid() || t->tracer_slot != cpu.debug_slot || t->state != kStopped) return -ESRCH;
            if (t->command) return -EBUSY;
            t->address = addr; t->count = count; t->command = command;
            if (writing) memcpy(t->packet, packet.data(), count);
            sequence = ++t->request;
        }
        ring(t->bell);
        auto& bell = d.shared->tasks[cpu.debug_slot].bell;
        for (bool quiet = false;;) {
            const uint32_t seen = bell.load(std::memory_order_acquire);
            {
                Lock lock(d.shared);
                if (t->reply == sequence) {
                    if (t->result) return t->result;
                    if (!writing) d.emu.mem().write(output, t->packet, count);
                    if (iov) d.emu.mem().store<uint64_t>(iov + 8, count);
                    return 0;
                }
                if (t->state == kExited || t->tracer != ::getpid() || d.emu.group_exit_requested()) return -ESRCH;
            }
            if (quiet && dead_process(t->host_pid)) return -ESRCH;
            quiet = !pause(bell, seen);
        }
    } catch (const EmuError&) { return -EFAULT; }
}
void GuestDebugger::exited(CPU& cpu, int code, int signo, bool group) {
    auto& d = *impl_;
    Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.host_pid != ::getpid() || (!group && t.tid != cpu.tid)) continue;
        if (t.state == kExited) continue;
        t.state = kExited; t.wait_status = signo ? signo & 0x7f : (code & 255) << 8;
        t.pending = t.tracer != 0; t.control.work.store(0); t.command = 0;
        if (t.pending && !host_reports_exit(t)) notify_tracer(d.shared, t);
        ring(t.events);
        if (t.tracer_slot >= 0) ring(d.shared->tasks[t.tracer_slot].bell);  // it may wait for an answer
    }
    wake(d.shared);
}
void GuestDebugger::exec(CPU& cpu) {
    if (cpu.debug_slot < 0) return;
    auto& d = *impl_;
    Lock lock(d.shared);
    auto* t = d.own(cpu);
    if (t) t->executed = true;
    if (t && t->tracer) {
        t->requested_signal = SIGTRAP; t->state = kStopRequested;
        t->control.work.store(kStopWork, std::memory_order_release);
        wake(d.shared);
    }
}
void GuestDebugger::set_dumpable(int value) {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i)
        if (d.shared->tasks[i].host_pid == ::getpid()) d.shared->tasks[i].dumpable = value;
}
bool GuestDebugger::traced(const CPU& cpu) const {
    if (cpu.debug_slot < 0) return false;
    Lock lock(impl_->shared);
    return impl_->shared->tasks[cpu.debug_slot].tracer != 0;
}
// The family reads a task's name here, so a rename after registration has to reach it.
void GuestDebugger::renamed(int tid, const std::string& name) {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.host_pid == ::getpid() && t.tid == tid && t.state != kExited) snprintf(t.name, sizeof(t.name), "%s", name.c_str());
    }
}
bool GuestDebugger::has_tracees(int selector) const {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.tracer == ::getpid() && d.selected(t, selector)) return true;
    }
    return false;
}
std::vector<int> GuestDebugger::group_members(int pgid) const {
    std::vector<int> pids;
    {
        auto& d = *impl_; Lock lock(d.shared);
        for (unsigned i = 0; i < d.shared->count; ++i) {
            const auto& t = d.shared->tasks[i];
            if (t.host_pid > 0 && t.state != kExited && std::find(pids.begin(), pids.end(), t.host_pid) == pids.end())
                pids.push_back(t.host_pid);
        }
    }
    // A process that was killed leaves its entry, and the host may have given its pid to another program.
    auto executable = [](int pid) {
        char link[64], path[PATH_MAX];
        snprintf(link, sizeof(link), "/proc/%d/exe", pid);
        const ssize_t n = ::readlink(link, path, sizeof(path));
        return std::string(path, n > 0 ? static_cast<size_t>(n) : 0);
    };
    const std::string own = executable(::getpid());
    pids.erase(std::remove_if(pids.begin(), pids.end(), [&](int pid) {
        if (pid != ::getpid() && executable(pid) != own) return true;
        return pgid != -1 && ::getpgid(pid) != pgid;
    }), pids.end());
    return pids;
}
int GuestDebugger::host_thread(int tid) const {
    // The creator can ask about a thread that has yet to start and register itself.
    for (int attempt = 0; attempt < 10000; ++attempt) {
        bool starting = false;
        {
            auto& d = *impl_; Lock lock(d.shared);
            for (unsigned i = 0; i < d.shared->count; ++i) {
                const auto& t = d.shared->tasks[i];
                if (t.tid != tid || t.state == kExited) continue;
                if (t.host_tid) return t.host_tid;
                starting = true;
            }
        }
        if (!starting) return 0;
        ::usleep(100);
    }
    return 0;
}
std::vector<int> GuestDebugger::host_threads(int pgid) const {
    const auto pids = group_members(pgid);
    std::vector<int> threads;
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        const auto& t = d.shared->tasks[i];
        if (t.state != kExited && t.host_tid && std::find(pids.begin(), pids.end(), t.host_pid) != pids.end())
            threads.push_back(t.host_tid);
    }
    return threads;
}
uint64_t GuestDebugger::affinity(const CPU& caller, int tid) const {
    auto& d = *impl_;
    if (!d.shared->affinity_used.load(std::memory_order_relaxed)) return 0;
    Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        const auto& t = d.shared->tasks[i];
        if (t.state != kExited && t.tid == (tid ? tid : caller.tid)) return t.affinity;
    }
    return 0;
}
bool GuestDebugger::set_affinity(const CPU& caller, int tid, uint64_t mask) {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.state == kExited || t.tid != (tid ? tid : caller.tid)) continue;
        t.affinity = mask;
        d.shared->affinity_used.store(true);
        return true;
    }
    return false;
}
bool GuestDebugger::is_guest_process(int pid) const {
    const auto all = group_members(-1);
    return std::find(all.begin(), all.end(), pid) != all.end();
}
bool GuestDebugger::has_executed(int pid) const {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        const auto& t = d.shared->tasks[i];
        if (t.host_pid == pid && t.pid == t.tid && t.state != kExited) return t.executed;
    }
    return false;
}
bool GuestDebugger::wait_polling() const { return impl_->shared->forked.load(std::memory_order_acquire); }
bool GuestDebugger::take_wait(int selector, bool stopped, bool exited, bool consume, int& tid, int& status) {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.tracer != ::getpid() || !d.selected(t, selector) || !t.pending) continue;
        if (t.state == kStopped ? !stopped : !exited) continue;
        // Let the host kernel reap real child exits. Non-child tracees have
        // their own parent, so only their tracer's notification is synthetic.
        if (t.state == kExited && host_reports_exit(t)) continue;
        tid = t.tid; status = t.wait_status;
        if (consume) {
            t.pending = false;
            if (t.state == kStopped) t.resume_signal = 0;
            if (t.state == kExited) { t.tracer = t.tracer_tid = t.tracer_pid = 0; t.tracer_slot = -1; }
        }
        return true;
    }
    return false;
}
void GuestDebugger::reaped(int tid) {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.tid == tid && t.tracer == ::getpid()) {
            t.pending = false; t.tracer = t.tracer_tid = t.tracer_pid = 0; t.tracer_slot = -1;
        }
        if (t.host_pid == tid && !t.tracer) t.state = kExited;  // killed: it couldn't say so itself
    }
}
void GuestDebugger::set_robust(const CPU& cpu, bool robust) {
    if (cpu.debug_slot < 0) return;
    Lock lock(impl_->shared);
    impl_->shared->tasks[cpu.debug_slot].robust = robust;
}
GuestDebugger::Owner GuestDebugger::robust_owner(int tid) const {
    const Shared& shared = *impl_->shared;
    int process = 0;
    {
        Lock lock(impl_->shared);
        for (unsigned i = 0; i < shared.count; ++i) {
            const auto& t = shared.tasks[i];
            if (!t.state || t.tid != tid || !t.robust) continue;
            process = t.host_pid;
            if (t.state != kExited) break;
        }
        for (const auto& owner : shared.dead_owners)
            if (!process && owner.tid == tid) process = owner.host_pid;
    }
    if (!process) return Owner::Unknown;
    // A process that is ending can still have threads that run, and they may hold the lock until it is gone.
    return dead_process(process) ? Owner::Dead : Owner::Alive;
}
GuestDebugger::WaitPoint GuestDebugger::wait_point(int selector) const {
    auto& d = *impl_;
    std::atomic<uint32_t>* word = &d.shared->epoch;
    if (selector > 0) {
        Lock lock(d.shared);
        for (unsigned i = 0; i < d.shared->count; ++i)
            if (auto& t = d.shared->tasks[i]; t.tid == selector && t.tracer == ::getpid()) { word = &t.events; break; }
    }
    return {word, word->load(std::memory_order_acquire)};
}
void GuestDebugger::wait_change(const WaitPoint& point) {
    blocking_syscall(SYS_futex, point.word, 0 /* FUTEX_WAIT */, point.seen, &kPause, nullptr, 0);
}
std::vector<int> GuestDebugger::process_tasks(int pid) const {
    // A killed process leaves its entries, and the host may have given its pid to another program.
    if (pid <= 0 || dead_process(pid) || !is_guest_process(pid)) return {};
    std::vector<int> tids;
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        const auto& t = d.shared->tasks[i];
        if (t.pid == pid && t.host_pid == pid && t.state && t.state != kExited) tids.push_back(t.tid);
    }
    std::sort(tids.begin(), tids.end(), [pid](int a, int b) { return (a == pid) != (b == pid) ? a == pid : a < b; });
    return tids;
}
std::vector<int> GuestDebugger::visible_processes() const {
    auto pids = group_members(-1);
    if (impl_->emu.android_runtime()) {
        auto& d = *impl_; Lock lock(d.shared);
        pids.erase(std::remove_if(pids.begin(), pids.end(), [&](int pid) {
            for (unsigned i = 0; i < d.shared->count; ++i) {
                const auto& t = d.shared->tasks[i];
                if (t.host_pid == pid && t.state != kExited) return t.uid != d.emu.vfs().process_uid();
            }
            return true;
        }), pids.end());
    }
    std::sort(pids.begin(), pids.end());
    return pids;
}
bool GuestDebugger::process_file(int pid, const std::string& file, std::string& text) const {
    const auto pids = visible_processes();
    if (std::find(pids.begin(), pids.end(), pid) == pids.end() || dead_process(pid)) return false;
    auto& shared = *impl_->shared;
    auto& q = shared.question;
    uint32_t serial = 0;
    for (const int64_t give_up = steady_ms() + 2 * kAnswerTime;;) {
        const uint32_t epoch = shared.epoch.load(std::memory_order_acquire);
        {
            Lock lock(&shared);
            const int64_t now = steady_ms();
            if (serial && q.serial != serial) return false;  // expired, and someone else asked since
            if (serial && q.answered) {
                text.assign(q.text, q.size);
                q.pid = 0;
                wake(&shared);
                return true;
            }
            if (serial ? now >= q.expires : now >= give_up) {
                if (serial) q.pid = 0;
                return false;
            }
            if (!serial && (!q.pid || now >= q.expires)) {
                serial = ++q.serial ? q.serial : ++q.serial;
                q.pid = pid; q.answered = false; q.expires = now + kAnswerTime;
                snprintf(q.file, sizeof(q.file), "%s", file.c_str());
                wake(&shared);
                continue;
            }
        }
        pause(&shared, epoch);
    }
}
void GuestDebugger::set_credentials() {
    auto& d = *impl_; Lock lock(d.shared);
    for (unsigned i = 0; i < d.shared->count; ++i) {
        auto& t = d.shared->tasks[i];
        if (t.host_pid != ::getpid()) continue;
        t.uid = d.emu.vfs().process_uid(); t.gid = d.emu.vfs().process_gid();
    }
}
bool GuestDebugger::status(int tid, std::string& text, int pid) const {
    auto& d = *impl_; Lock lock(d.shared);
    const Task* t = nullptr;
    if (pid) {
        for (unsigned i = 0; i < d.shared->count && !t; ++i) {
            const auto& candidate = d.shared->tasks[i];
            if (candidate.pid == pid && candidate.tid == tid && candidate.state && candidate.state != kExited) t = &candidate;
        }
    } else {
        t = d.find(tid);
    }
    if (!t || t->state == kExited) return false;
    text = "Name:\t" + std::string(t->name) + "\nState:\t" + (t->state == kStopped ? "t (tracing stop)" : "R (running)") +
        "\nTgid:\t" + std::to_string(t->pid) + "\nPid:\t" + std::to_string(t->tid) +
        "\nPPid:\t" + std::to_string(t->parent) + "\nTracerPid:\t" + std::to_string(t->tracer_tid) + "\n";
    if (t->host_pid != ::getpid()) {  // the caller fills in its own count
        unsigned threads = 0;
        for (unsigned i = 0; i < d.shared->count; ++i) {
            const auto& other = d.shared->tasks[i];
            threads += other.host_pid == t->host_pid && other.state && other.state != kExited;
        }
        text += "Threads:\t" + std::to_string(threads) + "\n";
    }
    text += "Uid:\t" + std::to_string(t->uid) + "\t" + std::to_string(t->uid) + "\t" + std::to_string(t->uid) + "\t" + std::to_string(t->uid) + "\n";
    text += "Gid:\t" + std::to_string(t->gid) + "\t" + std::to_string(t->gid) + "\t" + std::to_string(t->gid) + "\t" + std::to_string(t->gid) + "\n";
    return true;
}
} // namespace arm64emu
