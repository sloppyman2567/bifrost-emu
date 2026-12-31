// GuestDebugger — cooperative AArch64 ptrace within one fork family.
// Shared control lives outside guest memory; only guest tasks registered in
// this domain can be traced. Host ptrace/registers are never exposed.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
namespace arm64emu {
class CPU;
class Emulator;
struct GuestDebugControl { std::atomic<uint32_t> work{0}; };
class GuestDebugger {
public:
    explicit GuestDebugger(Emulator& emu);
    ~GuestDebugger();
    GuestDebugger(const GuestDebugger&) = delete;
    GuestDebugger& operator=(const GuestDebugger&) = delete;
    // `creator` passes on what a new thread inherits; null for a process's first task.
    bool register_task(CPU& cpu, CPU* creator = nullptr);
    void before_fork();
    // In both processes, with fork()'s result. The parent registers its child before anyone can look for it.
    void fork_return(int child_pid, const CPU& forking);
    void after_fork(CPU& cpu);
    void shutdown();
    bool poll(CPU& cpu);
    bool signal(CPU& cpu, int& signo, int& code, uint64_t& address);
    int64_t ptrace(CPU& cpu, uint64_t request, int tid, uint64_t addr, uint64_t data);
    void exited(CPU& cpu, int code, int signo = 0, bool group = false);
    void exec(CPU& cpu);
    void set_dumpable(int value);
    bool has_tracees(int selector) const;
    // Guest processes of this fork family by pid: those in process group `pgid`, or all of them for -1.
    std::vector<int> group_members(int pgid) const;
    bool is_guest_process(int pid) const;
    bool has_executed(int pid) const;  // execve since its fork
    // The host thread behind guest thread `tid` of this process, or behind the main thread of guest process `tid`; 0 if none.
    int host_thread(int tid) const;
    // Host threads of every guest process in group `pgid`, or of all of them for -1.
    std::vector<int> host_threads(int pgid) const;
    // The CPU mask sched_setaffinity left on a guest thread (0: never set). It is remembered, not enforced: the guest's
    // CPUs aren't the host's.
    uint64_t affinity(const CPU& caller, int tid) const;
    bool set_affinity(const CPU& caller, int tid, uint64_t mask);
    bool wait_polling() const;
    bool take_wait(int selector, bool stopped, bool exited, bool consume,
                   int& tid, int& status);
    void reaped(int tid);
    // Until something changed, a signal came (BlockingSyscall.hpp) or 10 ms are over.
    void wait_change();
    // The status fields of a guest thread; `pid` names its process, because worker thread ids can repeat between processes.
    bool status(int tid, std::string& text, int pid = 0) const;
    // The live guest threads of process `pid` of this fork family, its leader first; empty if it isn't one.
    std::vector<int> process_tasks(int pid) const;
    // The processes of this fork family that this one sees in /proc: all of them, or in an Android app those with its own
    // user id, as Android mounts /proc (hidepid=2).
    std::vector<int> visible_processes() const;
    // What process `pid` itself reads in /proc/self/<file> (Yggdrasil::own_process_file), up to 4 KiB of it. Its service
    // thread answers. False if the process isn't visible, or doesn't answer because it is stopped.
    bool process_file(int pid, const std::string& file, std::string& text) const;
    void set_credentials();  // after a Zygote's child took its user id
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace arm64emu
