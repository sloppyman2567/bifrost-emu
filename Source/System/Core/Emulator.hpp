// Emulator.hpp — Emulator class definition (private header).
//
// The Emulator ties everything together: it owns a Memory, a pool of vCPUs
// (one main + N cloned via clone()), a futex table, signal table, graphics
// backend, and (optionally) a FrostJIT instance.
//
// Two headers expose Emulator:
//   - Include/Bifrost/Emulator.hpp   — public API surface (lifecycle + run)
//   - Source/System/Core/Emulator.hpp            — full class definition (private members)
//
// Translation units inside Source/ include this private header. External
// consumers (libbifrost users, the JIT glue layer) include the public one.
#pragma once
#include "Bifrost/Types.hpp"
#include "Bifrost/Version.hpp"
#include "FrostJIT/FrostCPU.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/GuestDebugger.hpp"
#include "System/Core/NativeLibc.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/Emulator/GuestTimers.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/Signals.hpp"
#include "System/Graphics/Display/Graphics.hpp"
#include "System/Audio/Audio.hpp"
#include "System/VFS/VFS.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
// Bring Yggdrasil and FdTable into the arm64emu namespace so existing
// callers (Emulator::vfs(), Emulator::fds(), syscall handlers) can refer
// to them unqualified. The yggdrasil:: prefix is still required in the
// .cpp files that #include the node headers directly.
namespace arm64emu {
    using yggdrasil::Yggdrasil;
    using yggdrasil::FdTable;
    using yggdrasil::Node;
}
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/types.h>  // mode_t
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
// Forward-declare FrostJIT: code outside the CPU core holds it by pointer and uses it
// through FrostJIT/Runtime/Host/EmulatorBridge.hpp, never FrostJIT.hpp.
namespace arm64emu { class FrostJIT; }
// Forward-declare syscall handlers (defined in Source/System/Syscalls/*.cpp) so
// they can be declared as friends of Emulator below.
namespace arm64emu {
    int64_t syscall_mem(Emulator&, CPU&, uint64_t);
    int64_t syscall_threads(Emulator&, CPU&, uint64_t);
    int64_t syscall_time(Emulator&, CPU&, uint64_t);
    int64_t syscall_ioctls(Emulator&, CPU&, uint64_t);
    int64_t syscall_exit(Emulator&, CPU&, uint64_t);
}
namespace arm64emu {
namespace yggdrasil { class SignalFdNode; }
// ── ELF loader (definition lives in Source/System/Loader/ElfLoader.cpp) ──────
class ElfLoader {
public:
    struct Options {
        // A guest dynamic linker owns all relocations, including its own.
        bool apply_relocations = true;
        // A program with PT_INTERP is left unrelocated for its guest linker.
        bool defer_relocations_to_interp = false;
        // Reserve an aligned ET_DYN image in the mmap arena (for PT_INTERP).
        bool reserve_image = false;
    };
    struct Loaded {
        uint64_t entry;
        uint64_t phdr_addr;
        uint64_t phnum;
        uint64_t phent;
        uint64_t start_addr; // lowest PT_LOAD page (0 if none)
        uint64_t end_addr;   // highest mapped addr (for brk baseline)
        uint64_t base_addr;  // load bias (0 for ET_EXEC, randomized pie_base() for ET_DYN)
        bool     has_lse;    // ELF declared AArch64 LSE atomic feature
        std::string interp;  // PT_INTERP path (dynamic linker), empty if static
        // File-backed span of each PT_LOAD, as the kernel maps it: pages
        // [addr, file_end) hold file bytes from page-aligned `offset`.
        struct Segment { uint64_t addr, file_end, offset; };
        std::vector<Segment> segments;
    };
    // Read/validate before execve replaces the previous image.
    static std::string interpreter(const std::vector<uint8_t>& data);
    static void validate_executable(const std::vector<uint8_t>& data);
    static void validate_interpreter(const std::vector<uint8_t>& data);
    static Loaded load(Memory& mem, const std::vector<uint8_t>& data);
    static Loaded load(Memory& mem, const std::vector<uint8_t>& data,
                       const Options& options);
};
// Forward-declare DynamicLinker (defined in Source/System/Loader/DynamicLinker.hpp).
class DynamicLinker;
// shared crash path: one short [crash] line always, detail behind flags.
void dump_decode_error(const CPU& cpu, const Memory& mem, uint32_t inst);
// ── Emulator ──────────────────────────────────────────────────────────
struct SimdDpFields;
// Every FrostJIT an emulator has created. The last one added is current; earlier ones were
// retired by Emulator::renew_jit (their code cache filled up and could not recycle) and live as long as the process,
// because generated code still addresses their members (see FrostJIT/Runtime/CodeCache/Generations.hpp).
bool jit_released(const FrostJIT* jit);  // FrostJIT::released(), for JitSet's templates
class JitSet {
public:
    JitSet() = default;
    ~JitSet();
    JitSet(const JitSet&) = delete;
    JitSet& operator=(const JitSet&) = delete;
    FrostJIT* get() const { return current_.load(std::memory_order_acquire); }
    FrostJIT* operator->() const { return get(); }
    explicit operator bool() const { return get() != nullptr; }
    // Makes `fresh` current and keeps the previous one.
    FrostJIT* add(FrostJITPtr fresh);
    // Calls `fn` on every instance whose generated code may still run: the current one and
    // retired ones not yet released. Cheap enough for every cache-maintenance invalidation.
    template <class Fn> void for_each_live(Fn&& fn) const {
        FrostJIT* live[kMaxLive];
        const size_t n = live_snapshot(live);
        for (size_t i = 0; i < n; ++i) fn(live[i]);
    }
    // for_each_live for a caller that already holds mutex_for_fork() (fork_guest): the lock is not recursive.
    template <class Fn> void for_each_live_held(Fn&& fn) const {
        for (FrostJIT* jit : live_) if (!jit_released(jit)) fn(jit);
    }
    std::vector<FrostJIT*> all() const;
    // Leaks every instance: the caller (a fork child, an exec) is still inside one's code.
    void abandon();
    // fork_guest holds this across a host fork: abandon() in the child needs it, and invalidations take it constantly.
    std::mutex& mutex_for_fork() { return mu_; }
private:
    static constexpr size_t kMaxLive = 8;  // current + retired-unreleased is at most 2
    size_t live_snapshot(FrostJIT** out) const;
    mutable std::mutex mu_;
    std::vector<FrostJITPtr> owned_;
    mutable std::vector<FrostJIT*> live_;
    std::atomic<FrostJIT*> current_{nullptr};
};

class Emulator : public ExecutionContext {
public:
    // guest_window_max caps the guest address space (see Memory::Memory).
    explicit Emulator(uint64_t guest_window_max = Memory::WINDOW_SIZE_MAX);
    ~Emulator();
    Emulator(const Emulator&) = delete;
    Emulator& operator=(const Emulator&) = delete;
    // ── Lifecycle (public) ────────────────────────────────────────────
    void load_elf_file(const std::string& path, std::vector<std::string>& argv);
    // The outer CLI may present a desktop identity; library starts and guest
    // execve never publish host desktop metadata.
    void load_initial_elf(const std::string& path, std::vector<std::string>& argv,
                          bool linux_desktop_event);
    // Bootstrap profile: Bionic's linker owns relocation and TLS setup.
    void set_android_runtime(bool enabled) {
        android_runtime_ = enabled;
        set_data_top_byte_ignore(enabled);
        mem_.set_low_hints_reserved(enabled);
        if (!enabled) return;
        vfs_.enable_android_properties();
        // Android FIRST_APPLICATION_UID, user 0. Host IDs (often system UID
        // 1000 on Android) must not select privileged framework code paths.
        vfs_.set_process_identity(10000, 10000);
    }
    bool android_runtime() const { return android_runtime_; }
    // Data TBI: every data address has its top byte ignored. The Android profile has it from the start;
    // a Linux guest gets it with its first PR_SET_TAGGED_ADDR_CTRL enable. A change retires the JIT's
    // translations, because data_tbi() decides at translation time whether each data access untags (and
    // whether Linux accesses may skip their guards).
    void set_data_top_byte_ignore(bool enabled);
    // Run dynamic glibc/musl programs under their own guest ld.so, as a
    // kernel exec does, instead of the in-emulator DynamicLinker.
    void set_guest_linker(bool enabled) { prefer_guest_linker_ = enabled; }
    bool guest_linker() const { return guest_linker_; }
    // Symbols (name, trampoline address) the initialized thunks provide for
    // library `lib`; empty if no thunk claims it.
    std::vector<std::pair<std::string, uint64_t>> thunk_symbols(const std::string& lib);
    // A guest linker's open of a thunked library that is not in the rootfs:
    // an in-memory shared object whose functions branch to the thunk
    // trampolines. Null when `path` does not name a thunked library.
    std::unique_ptr<yggdrasil::Node> open_thunk_stub(const std::string& path);
    void enable_android_services() { vfs_.enable_android_services(); }
    std::atomic<uint32_t> guest_membarrier_registrations{0};
    std::atomic<int> guest_dumpable{1};
    std::atomic<bool> guest_thp_disabled{false};
    int  run();
    // Load the embedded AArch64 vDSO into guest memory and return its
    // base address (for AT_SYSINFO_EHDR). Returns 0 on failure. The vDSO
    // provides gettimeofday/clock_gettime/clock_getres/rt_sigreturn
    // stubs that trap to the emulator's syscall handler. Called from
    // load_elf_file before build_initial_stack.
    uint64_t load_vdso();
    // True if pc falls within the mapped vDSO (used by the syscall
    // dispatcher and JIT vDSO clock fast path).
    bool in_vdso_range(uint64_t pc) const override {
        return vdso_base_ != 0 && pc >= vdso_base_ && pc < vdso_base_ + vdso_size_;
    }
    // Execute one instruction on the given CPU. Used by the interpreter,
    // JIT CALL_INTERP fallback and thread manager.
    void step(CPU& cpu) override;
    // Execute a syscall on the given CPU (reads x8 for number, x0-x5 for
    // args, writes return to x0).
    void syscall(CPU& cpu) override;
    // SVC hook: invoked at the top of syscall() for EVERY guest syscall
    // (interpreter + JIT native svc both funnel through Emulator::syscall;
    // the JIT thunk fast path for num==0x1000 bypasses it). Returns 1 to
    // handle the syscall: *result is written back to x0 and normal dispatch
    // is skipped. Returns 0 to let the emulator handle it normally.
    int (*svc_hook_)(void* ud, uint64_t num, const uint64_t* args,
                     uint64_t* result) = nullptr;
    void* svc_hook_ud_ = nullptr;
    void set_svc_hook(int (*fn)(void*, uint64_t, const uint64_t*, uint64_t*),
                      void* ud) {
        svc_hook_ = fn;
        svc_hook_ud_ = ud;
    }
    // Borrow-CPU guest function call: save/restore ALL architectural state,
    // set x0..xN from iargs and d0..dN from fargs, pc = fn, LR = sentinel,
    // run step() until the callee RETs, then restore and return x0. If
    // fp_result is non-null, the callee's d0 (FP return value) is written
    // there too. Mirrors the dynamic linker's guest_call_args_ / GLFW
    // callback runner pattern. Used by libbifrost's bifrost_call().
    uint64_t call_guest_function(CPU& cpu, uint64_t fn,
                                  const int64_t* iargs, size_t n_iargs,
                                  const double* fargs, size_t n_fargs,
                                  double* fp_result = nullptr);
    // Android --android driver (2026-08): load a bare .so exporting
    // ANativeActivity_onCreate and drive its lifecycle via the
    // AndroidSurfaceManager. argv[0] is the .so path; the rest are guest
    // argv for diagnostics.
    void load_android_activity(const std::string& path,
                               std::vector<std::string>& argv);
    int run_android();
    // Drain any host-forwarded signals (SIGINT/SIGTERM/SIGCHLD) to the
    // guest. Called by spawned threads at syscall boundaries.
    bool drain_host_signals(CPU& cpu);
    // Drain any per-CPU pending signals queued by cross-thread tgkill/
    // tkill/kill and by rt_tgsigqueueinfo. Called by every CPU's run loop
    // at the same 4K-instr boundary as drain_host_signals(), and by the
    // signal syscalls that can unblock a queued signal. This is the fix
    // for the cross-thread CPU-mutation race.
    bool drain_pending_signals(CPU& cpu);
    // Process-directed signal (a host kill, or kill() of this process), as
    // Linux complete_signal: `current` takes it unless it blocks it, then any
    // thread that does not. If every thread blocks it, it stays pending for
    // the process until a thread unblocks it or sigwaits for it. Returns true
    // when a handler frame was set up on `current`. `info` (rt_sigqueueinfo)
    // carries the siginfo to deliver; the process-wide pending set keeps none.
    bool send_process_signal(CPU& current, int signo, const CPU::PendingSig* info = nullptr);
    // A POSIX timer's expiry, from its service thread. Returns the overrun it left on the queued signal.
    int send_timer_signal(const GuestTimers::Event& event, int id, int overrun);
    GuestTimers& timers() { return timers_; }
    // Process-wide pending set (Linux signal->shared_pending), bit signo-1.
    uint64_t shared_sigpending() const {
        return shared_sigpending_.load(std::memory_order_acquire);
    }
    // Claims `signo` from the process-wide set; false if another thread did. `info` receives the siginfo a
    // rt_sigqueueinfo left with it (caller_siginfo set), or SI_USER without details.
    bool take_shared_signal(int signo, CPU::PendingSig* info = nullptr);
    void discard_pending_signal(int signo);
    bool has_linux_signalfds() const { return linux_signalfds_active_.load(std::memory_order_acquire); }
    void register_signalfd(const std::shared_ptr<yggdrasil::SignalFdNode>& node);
    void refresh_signalfds();
    bool take_signalfd_signal(CPU& cpu, uint64_t mask, CPU::PendingSig& out);
    // Guest child policy, without changing the host process's SIGCHLD disposition.
    int install_guest_sigaction(int signo, uint64_t action, uint64_t old_action);
    bool finish_linux_child_wait(pid_t pid, bool reaped);
    bool linux_child_wait_preserves_output(pid_t pid);
    void begin_linux_child_observation(pid_t pid);
    void end_linux_child_observation(pid_t pid);
    // Install host signal handlers for forwarding to the guest.
    void install_host_signal_handlers();
    // Helper for blocking syscalls that returned -EINTR. Delivers pending
    // guest signals; true when a handler will run or the CPU has been told
    // to stop, and the caller must then return at once (Signals.cpp has
    // the contract).
    bool handle_eintr(CPU& cpu);
    // For wait, interrupted pipe reads and signalfd reads: a caught SA_RESTART handler
    // saves the original syscall in its guest signal frame, not a hidden retry.
    bool handle_restartable_eintr(CPU& cpu, uint64_t original_arg0);
    // After a call that ended with -EINTR in x0 for a signal the guest never saw (an ignored one, a kick): make the guest
    // issue it again, as Linux does. Not for calls with a timeout, which must only wait for the rest of it.
    void restart_unless_signalled(CPU& cpu, uint64_t original_arg0);
    // ── Configuration (public) ────────────────────────────────────────
    void set_verbose(bool v);
    void set_trace(bool v)   { trace_  = v; }
    void set_brk_verbose(bool v) { brk_verbose_ = v; }
    void set_jit_enabled(bool v) { jit_enabled_ = v; }
    bool jit_enabled() const { return jit_enabled_; }
    // Set the JIT warmup threshold: use the interpreter for the first
    // `n` instructions, then switch to JIT. This avoids JIT compilation
    // overhead for short programs (e.g., `toybox seq 1 10`). Set to 0
    // (default) to use the JIT from the start.
    void set_jit_threshold(uint64_t n) { jit_threshold_ = n; }
    uint64_t jit_threshold() const { return jit_threshold_; }
    // ── Guest environment ─────────────────────────────────────────────
    // Replace the guest's environment with `envs` (each string "KEY=VALUE").
    // If never called, build_initial_stack() uses a sensible default
    // environment that propagates a curated set of host env vars (TZ,
    // LANG, LC_*, etc.) so locale-aware programs (toybox uptime, date,
    // ls, etc.) display correct local time and language conventions.
    void set_guest_env(const std::vector<std::string>& envs) {
        guest_env_ = envs;
    }
    const std::vector<std::string>& guest_env() const { return guest_env_; }
    // Task names (comm, at most 15 bytes) are per thread, as in Linux:
    // prctl(PR_SET_NAME/PR_GET_NAME) and /proc/self/task/<tid>/comm act
    // on one thread; /proc/self/{comm,stat,status} report the leader
    // (the task whose TID is the process PID). A new thread starts with
    // its creator's name (copy_process). Renames also name the host
    // thread so host profilers and debuggers tell guest threads apart.
    // set_guest_comm resets the leader to its exec name and forgets
    // the other tasks (begin_new_exec).
    void set_guest_comm(const std::string& name);
    std::string guest_comm() const { return task_comm(vfs_.self_pid()); }
    // Name of `tid`; false (and the leader's name) when `tid` is not a
    // task of this process.
    bool find_task_comm(int tid, std::string& name) const;
    std::string task_comm(int tid) const {
        std::string name;
        find_task_comm(tid, name);
        return name;
    }
    // False when `tid` is not a task of this process.
    bool set_task_comm(int tid, const std::string& name);
    void inherit_task_comm(int parent_tid, int child_tid);
    // The leader and every guest thread that has not finished (/proc/self/task).
    std::vector<int> task_ids();
    // Guest umask (tracked separately from host for sandbox isolation
    // and JIT verify-mode correctness).
    // Linux do_group_exit: exit_group or a fatal default signal on ANY
    // guest thread ends the whole process with `code` (first request
    // wins). Stops the caller, the main CPU and every guest thread, wakes
    // futex sleepers and kicks blocked host threads. run() then joins
    // everything and returns the code. Callable from any guest thread.
    void group_exit(CPU& caller, int code) { group_exit(caller, code, 0); }
    // A fatal default signal ends the process. SIGKILL is not cooperative
    // in Linux: no guest or host thread gets to run again, so it flushes
    // host stdio and leaves through quick_exit(137) (at_quick_exit
    // handlers restore host state such as the terminal). Other signals
    // use group_exit with code 128 + signo. Either way the signal is
    // recorded for exit_by_guest_signal.
    void signal_exit(CPU& caller, int signo);
    // atexit/at_quick_exit hook for the bifrost-emu binary: when a fatal
    // guest signal ended the process, the host process dies by the same
    // signal so a waiting parent sees WIFSIGNALED instead of exit(128+n)
    // (QEMU linux-user die_with_signal). Register it before any other
    // exit handler so it runs last. Embedders that skip it keep run()'s
    // 128+n code.
    static void exit_by_guest_signal();
    bool group_exit_requested() const {
        return group_exit_.load(std::memory_order_acquire);
    }
    uint32_t guest_umask() const override { return guest_umask_; }
    // Guest resource limits (getrlimit/setrlimit/prlimit64): seeded from the host's real limits, held
    // per guest process (a fork child copies them, execve keeps them) and changed only here, never on
    // the host, whose own descriptor and stack limits the emulator needs. RLIMIT_NOFILE is enforced on
    // guest descriptors. `resource` is below RLIM_NLIMITS (16).
    struct Rlimit64 { uint64_t cur, max; };
    static constexpr int GUEST_RLIM_NLIMITS = 16;
    bool get_rlimit(int resource, Rlimit64& out);
    int set_rlimit(int resource, const Rlimit64& value);  // 0 or -errno
    void set_guest_umask(uint32_t m) override { guest_umask_ = static_cast<mode_t>(m & 0777); }
    // Build the default guest environment, propagating locale/timezone-
    // related host env vars. Used by build_initial_stack when set_guest_env
    // was not called. Also used by execve to give the new process image
    // a consistent environment.
    static std::vector<std::string> build_default_guest_env();
    // ── Accessors (public) ────────────────────────────────────────────
    Memory&         mem()      override { return mem_; }
    DynamicLinker* dyn_linker(){ return dyn_linker_.get(); }
    NativeLibcRoutines& native_libc() { return native_libc_; }
    FrostGraphics& graphics() { return graphics_; }
    Audio&          audio()    { return audio_; }
    SignalTable&    signals()  { return signals_; }
    Yggdrasil&      vfs()      { return vfs_; }
    FdTable&        fds()      { return fds_; }
    const std::string& elf_path() const override { return elf_path_; }
    CPU&            main_cpu() { return main_cpu_; }
    GuestDebugger& debugger() { return *debugger_; }
    bool debugger_poll(CPU& cpu) override {
        if (__builtin_expect(cpu.debug_control && cpu.debug_control->work.load(std::memory_order_acquire), 0))
            return debugger_->poll(cpu);
        return false;
    }
    // Async-signal-safe access to the active emulator (the guard-fault
    // reporter in Signals.cpp runs in a host signal context and cannot use
    // instance globals directly). Single active emulator per host process.
    static Emulator* active_emulator() { return g_active_emu_; }
    FrostJIT*       jit() { return jit_.get(); }
    FrostJIT*       current_jit() override { return jit_.get(); }
    // ── ExecutionContext: host services called by FrostJIT ───────────
    bool            raise_signal(CPU& cpu, int signo, int si_code, uint64_t fault_addr) override;
    bool            brk_verbose() const override { return brk_verbose_; }
    void            invalidate_code(uint64_t addr, uint64_t size, bool all) override {
        if (all) invalidate_jit_all();
        else invalidate_jit_range(addr, size, CodeInvalidation::CacheMaintenance);
    }
    void            thunk_syscall(CPU& cpu, uint32_t sym_id) override;
    bool            vdso_clock(CPU& cpu, uint64_t num) override;
    NativeLibcKind  native_libc_kind(uint64_t pc) override { return native_libc_.find(pc); }
    bool            run_native_libc(CPU& cpu, NativeLibcKind kind) override { return native_libc_.run(mem_, cpu, kind); }
    uint64_t        libc_object_relative_offset(uint64_t pc) override;
    void            enable_jit();
    // A JIT whose code budget ran out asks for a successor (FrostJIT::translate_entry). Makes a
    // fresh instance current and retires `full`; false when too many retired instances are
    // still unreleased, and `full` then stays the current (interpreter-falling-back) one.
    bool            renew_jit(FrostJIT* full, const char* reason = "code cache full") override;
    // The host cannot fault on missing userfaultfd pages: replace a JIT that compiled unguarded accesses (FrostJIT::access_unguarded).
    void            require_jit_guards();
    // After execve: give the new image a fresh JIT. A fork child inherits the parent's FrostJIT
    // copy-on-write with the JIT switched off (its code buffer and locks belong to threads that
    // do not exist here), and an exec in the same process leaves the old one stopped; either way
    // the new program would run in the interpreter, about 70 times slower. A no-op when the JIT
    // was never enabled (--no-jit).
    void            restart_jit_for_exec();
    // SMC / mapping invalidation (see FrostJIT::invalidate_range/all):
    // drops JIT translations overlapping [addr, addr+size) (or everything)
    // on the main JIT and every per-thread JIT. Collects JIT pointers
    // under threads_mu_ first, then invalidates without holding it (each
    // FrostJIT takes its own blocks_mutex_). No-op when the JIT is off.
    // Defined in Source/System/Core/Threads.cpp. The reason selects whether
    // translations with unchanged executable bytes survive (cache
    // maintenance, mprotect) or every overlap is retired (mapping changes).
    void invalidate_jit_range(uint64_t addr, uint64_t size, CodeInvalidation reason);
    void invalidate_jit_all();
    // Defined in Source/System/Core/Emulator/JitBridge.cpp so the FrostJIT definition is visible.
    void jit_step(CPU& cpu);
    void print_jit_stats();
    // Guest instructions retired so far (run-loop interpreter steps plus generated-code counters); the dispatch
    // count is not usable for this while the guest stays in chained blocks.
    uint64_t guest_instruction_total();
    // One "[mem]" line: where this process's resident memory is (guest pages, JIT code, heap, ...).
    void dump_memory_breakdown();
    void dump_prof_snapshot();
    void dump_wait_profile();  // BIFROST_PROF: per-thread time in syscalls (WaitProfile.hpp); also under --no-jit
    // Periodic real-guest-throughput + block-structure reporter. Uses real
    // instructions_executed (not the run-loop dispatch counter) and prints
    // block-end reasons so the codegen-quality levers stay visible mid-run.
    void dump_periodic_stats(double dt);
    // BIFROST_STATS_PERIOD reporter thread (2026-08-21). The old check sat
    // in run()'s outer loop, which STOPS ITERATING once a game's frame loop
    // parks inside jit_call_helper's callee-dispatch loop — the reporter
    // never evaluated during exactly the mid-run phases it exists for (and
    // dump_periodic_stats silently no-oped under --no-jit). A detached-free
    // background thread ticks on wall time regardless of which loop is hot.
    std::thread stats_reporter_thread_;
    std::atomic<bool> stats_reporter_stop_{false};
    // ── vCPU management ───────────────────────────────────────────────
    // Futex table: maps a guest address → (mutex, condvar, waiter count).
    // Used by clone-spawned threads for synchronization.
    //
    // std::unordered_map for the whole table. Every FUTEX_WAIT/WAKE/REQUEUE
    // took the same lock, serializing all futex ops across all vCPUs.
    // Real games have dozens to hundreds of distinct futex words (one per
    // pthread mutex/cond/barrier); each op contended on the same lock.
    //
    // New design: 64 shards keyed by (addr >> 3) & 63 (mirror the exclusive
    // monitor's design, but with 4x more shards for better scalability on
    // 8+ vCPU guests). Two futex ops only contend if their addresses map
    // to the same shard — unlikely for unrelated mutexes.
    //
    // A waiter can hold a slot pointer after releasing the shard lock,
    // so live slots are not reclaimed at zero waiters. Do not create
    // one just to wake an address that has never had a waiter.
    struct FutexSlot {
        std::mutex mu;
        std::condition_variable cv;
        int waiters = 0;
        // Wakes so far. A waiter was woken if this moved since its wait began: a timed wait on `cv` reports a timeout even
        // when a wake ended it, if the time had run out by then.
        uint64_t wakes = 0;
        // Both need `mu`. Every wake goes through them, never straight to `cv`.
        void wake(int count) {
            if (count <= 0) return;
            if (count >= waiters) { wake_all(); return; }
            ++wakes;
            while (count-- > 0) cv.notify_one();
        }
        void wake_all() { ++wakes; cv.notify_all(); }
    };
    static constexpr size_t FUTEX_SHARDS = 64;
    struct FutexShard {
        std::mutex mu;
        std::unordered_map<uint64_t, std::unique_ptr<FutexSlot>> slots;
    };
    FutexShard futex_shards_[FUTEX_SHARDS];
    static size_t futex_shard_idx(uint64_t addr) {
        return (addr >> 3) & (FUTEX_SHARDS - 1);
    }
    // Look up (or create) the FutexSlot for `addr`. Returns a pointer
    // owned by the shard. The caller MUST NOT hold the shard mutex when
    // calling wait/wake on the slot.
    FutexSlot* get_futex(uint64_t addr) {
        return lookup_futex(addr, false);
    }
    // Quiescent addresses only: the caller must exclude every active slot
    // user, not just parked waiters. Do not use this for live WAIT/WAKE.
    void release_futex_if_empty(uint64_t addr) {
        size_t idx = futex_shard_idx(addr);
        std::lock_guard<std::mutex> g(futex_shards_[idx].mu);
        auto& shard = futex_shards_[idx].slots;
        auto it = shard.find(addr);
        if (it == shard.end()) return;
        if (it->second->waiters == 0) {
            shard.erase(it);
        }
    }
    void decrement_alive_threads() { alive_threads_.fetch_sub(1); }
    // True when no thread other than the caller exists in this process: no
    // guest pthread (alive_threads_ counts those the guest created) and no
    // SDL thread. In a fork child this is the forking thread until the guest
    // creates another, so exit(2) from it ends the process.
    bool has_only_calling_thread() {
        if (alive_threads_.load(std::memory_order_relaxed) != 0) return false;
        std::lock_guard<std::mutex> g(sdl_threads_mu_);
        return sdl_threads_.empty();
    }
    // Per-thread lookup (for tgkill, etc.)
    // Return a shared_ptr to the target CPU so a concurrent
    // kill_other_threads()/reap cannot free it while the caller uses it.
    // For the main thread the pointer aliases main_cpu_ (no-op deleter).
    std::shared_ptr<CPU> find_cpu_by_tid(int tid);
    // Interrupt a target's host I/O and its published futex wait after
    // queuing an unblocked guest signal. Delivery remains on the target CPU.
    void kick_cpu_wait(CPU& target);
    // Guest masks must not block the emulator's private host wakeup.
    static void unblock_host_wakeup(sigset_t& mask);
    // ── Fork support (clone without CLONE_VM) ────────────────────────
    // Fork the guest: snapshot the current memory + CPU state and
    // create a child "process" that runs in a host thread with its own
    // Memory. The child gets a new TID (PID). The parent returns the
    // child's PID; the child returns 0.
    //
    // The child runs independently until it calls exit/exit_group, at
    // which point its exit code is stored in the fork_children_ table
    // for the parent's wait4() to retrieve.
    struct ForkChild {
        std::unique_ptr<Memory> mem;
        CPU cpu;
        int pid = 0;
        int exit_code = 0;
        bool exited = false;
        bool waited = false;
        std::thread host_thread;
        std::mutex mu;
        std::condition_variable cv;
        // wait4's rusage can report accurate per-guest user/sys time
        // instead of the host emulator process's CPU time (which includes
        // JIT compilation, memory management, etc. — useless to the guest).
        // Measured in guest instructions executed. Converted to seconds
        // via the guest MIPS estimate at wait4 time.
        uint64_t guest_instructions = 0;
        // Wall-clock time the child spent running (for "real" time in
        // `toybox time`). Recorded as a steady_clock time_point pair.
        std::chrono::steady_clock::time_point start_time;
        std::chrono::steady_clock::time_point end_time;
        bool timed = false;
    };
    int fork_guest(CPU& parent_cpu, uint64_t child_stack, uint64_t flags,
                   uint64_t ptid_ptr, uint64_t ctid_ptr, uint64_t tls);
    bool host_fork_child() const { return host_fork_child_; }
    bool is_linux_guest_child(pid_t pid);  // forked by this process
    // Look up a forked child by PID. Returns nullptr if not found.
    // The caller should hold fork_children_mu_ while accessing the
    // returned pointer.
    ForkChild* find_fork_child(int pid);
    // Reap a forked child (called by wait4). Returns the exit code,
    // or -ECHILD if the PID doesn't exist.
    int reap_fork_child(int pid, int options, bool& found);
private:
    friend class GuestDebugger;
    // A wake-only request can return null, meaning nobody could be woken.
    FutexSlot* lookup_futex(uint64_t addr, bool wake_only) {
        size_t idx = futex_shard_idx(addr);
        std::lock_guard<std::mutex> g(futex_shards_[idx].mu);
        auto& shard = futex_shards_[idx].slots;
        auto it = shard.find(addr);
        if (it == shard.end()) {
            // The shard lock serializes this miss with slot publication. A
            // later WAIT still has to check the guest word under its slot
            // lock. Keep the ordinary locked path if a lone timed waiter
            // could be parked on the host futex without a slot.
            if (wake_only && !private_host_waiters_.load()) return nullptr;
            auto slot = std::make_unique<FutexSlot>();
            FutexSlot* raw = slot.get();
            shard.emplace(addr, std::move(slot));
            return raw;
        }
        return it->second.get();
    }

    // ── Owned state ───────────────────────────────────────────────────
    Memory mem_;
    CPU    main_cpu_;          // main thread's CPU state
    uint64_t entry_ = 0;
    uint64_t end_addr_ = 0;
    uint64_t brk_ = 0;
    uint64_t brk_start_ = 0;   // initial brk (set at ELF load time)
    std::mutex brk_mu_;        // serializes concurrent brk() calls
    uint64_t phdr_addr_ = 0;
    uint64_t phnum_ = 0;
    uint64_t phent_ = 0;
    uint64_t interp_base_ = 0;  // dynamic linker load address (0 if static)
    uint64_t prog_entry_ = 0;   // original program entry (for AT_ENTRY)
    uint64_t vdso_base_ = 0;    // vDSO ELF load address (for AT_SYSINFO_EHDR)
    uint64_t vdso_size_ = 0;    // vDSO mapped size (page-rounded), for fast-path PC checks
    bool     has_lse_ = false;  // ELF declared LSE feature; affects LDUR/LSE decode
    bool verbose_ = false;
    bool android_runtime_ = false;
    bool prefer_guest_linker_ = true;  // Linux policy, inherited across execve
    bool guest_linker_ = false;       // Effective for this image only; not Android or static ELF
    bool trace_ = false;
    bool brk_verbose_ = true; // controlled by cfg.log_brk_verbose / -q flag
    std::string elf_path_;
    // Guest address of the envp array on the initial stack. Captured by
    // build_initial_stack and used to point glibc's __environ at it (the
    // native dynlink path never runs ld.so to do this itself).
    uint64_t guest_envp_addr_ = 0;
    // Guest argv string block, [arg_start_, arg_end_), for /proc/self/cmdline.
    uint64_t arg_start_ = 0, arg_end_ = 0;
    // Initial environment string block, independent of later libc setenv().
    uint64_t env_start_ = 0, env_end_ = 0;
    // Guest-side current working directory. Decoupled from the host cwd
    // because BIFROST_ROOT sandboxing remaps guest paths. Updated by
    // chdir/fchdir; returned by getcwd. Defaults to "/".
    std::string guest_cwd_ = "/";
    // Guest environment (each string "KEY=VALUE"). Populated by
    // set_guest_env() or by build_initial_stack() using
    // build_default_guest_env() when empty.
    std::vector<std::string> guest_env_;
    // Leader's task name (/proc/self/comm). Max 16 bytes (15 + NUL) per
    // Linux kernel. Defaults to the ELF basename.
    std::string guest_comm_ = "bifrost";
    // Names of non-leader tasks, keyed by guest TID; guarded by comm_mu_
    // together with guest_comm_.
    std::unordered_map<int, std::string> task_comms_;
    mutable std::mutex comm_mu_;
    // Guest umask (tracked separately from host so JIT verify mode
    // doesn't see false-positive divergences from the host umask being
    // changed twice). Also provides sandbox isolation.
    mode_t guest_umask_ = 0022;  // default: rwxr-xr-x → rw-r--r--
    std::atomic<bool> rlimits_seeded_{false};
    std::atomic<uint64_t> rlimit_cur_[GUEST_RLIM_NLIMITS], rlimit_max_[GUEST_RLIM_NLIMITS];
    std::atomic<bool> group_exit_{false};
    std::atomic<int> group_exit_code_{0};
    void group_exit(CPU& caller, int code, int signo);
    // Host thread running run()'s main loop, kicked by a worker's
    // group_exit. Unset in a fork child created from a worker thread.
    pthread_t main_host_thread_{};
    std::atomic<bool> main_host_thread_set_{false};
    // Decode cache type alias (constants + CacheEntry type live on CPU).
    using CacheEntry = CPU::CacheEntry;
    // ── Thread management (for clone()) ───────────────────────────────
    struct GuestThread {
        CPU cpu;
        std::thread host_thread;
        // Per-thread FrostJIT instance (only with BIFROST_NO_SHARED_JIT=1;
        // default shares the main JIT to save 64 MiB/thread, serializing
        // run_block via blocks_mutex_). nullptr if JIT is disabled
        // (thread uses interpreter only).
        FrostJITPtr jit;
        uint64_t stack_top = 0;
        uint64_t stack_size = 0;
        uint64_t tls_base = 0;
        int tid = 0;
        // Set by thread_entry as its final action. reap_finished_threads()
        // joins + erases finished threads. Because threads are owned via
        // shared_ptr, an in-flight user (find_cpu_by_tid / invalidate_jit_*)
        // keeps the object alive until it releases, so reaping cannot
        // free state another vCPU is still touching.
        std::atomic<bool> finished{false};
    };
    std::vector<std::shared_ptr<GuestThread>> threads_;
    GuestTimers timers_{*this};
    std::mutex threads_mu_;
    std::atomic<int> next_tid_{2};
    std::atomic<int> alive_threads_{0};
    // Timed waits of a lone guest thread parked on a private word's host futex; a wake must reach them there.
    std::atomic<int> private_host_waiters_{0};
    // ── SDL thunk threads (SDL_CreateThread / SDL_WaitThread) ──────────
    // The game spawns worker threads (timer/music/event) via
    // SDL_CreateThread and joins them with SDL_WaitThread. These are real
    // concurrent guest threads: each gets its own GuestThread (own CPU +
    // host thread + optional per-thread JIT), a fresh guest stack, and a
    // per-thread glibc TLS block (via DynamicLinker::allocate_thread_tls).
    // The guest SDL_Thread* handle is a small guest-addressable struct
    // (guest handle_addr) that stores the thread's done flag + exit code;
    // SDL_WaitThread futex-waits on it. Resources (stack + TLS + handle)
    // live until the thread is joined, so a concurrently-running thread
    // never touches freed guest memory. A handle != 0 returned by
    // SDL_CreateThread means success; the game cbz-checks it (fatal error
    // path on NULL, e.g. "Error: Unable to start timer thread").
    struct SdlThread {
        CPU cpu;
        std::thread host_thread;
        uint64_t stack_top = 0;
        uint64_t stack_size = 0;
        uint64_t tls = 0;        // per-thread TLS block base (TPIDR_EL0)
        uint64_t handle_addr = 0;  // guest VA of the SDL_Thread* handle
        uint64_t tid = 0;
        // Join + guest-resource-free coordination between SDL_WaitThread,
        // a detached thread's reaper, and stop_sdl_threads(). Lock order:
        // finish_mu is a leaf (never held while taking sdl_threads_mu_).
        std::mutex finish_mu;
        bool reaped = false;                 // guarded by finish_mu
        std::atomic<bool> finished{false};   // set at sdl_thread_entry exit
    };
    // shared_ptr so wait/detach/stop can each pin the record instead of
    // holding a raw pointer across an unlock (the old double-join/UAF).
    std::unordered_map<uint64_t, std::shared_ptr<SdlThread>> sdl_threads_;
    // Detached threads: no waiter will ever join them, so they move here and
    // reap_retired_sdl_threads() joins them once `finished` and frees their
    // guest stack/handle. (Previously detach leaked the record AND left the
    // guest stack live while the detached host thread ran on it.)
    std::vector<std::shared_ptr<SdlThread>> retired_sdl_threads_;
    std::mutex sdl_threads_mu_;
    uint64_t spawn_sdl_thread(uint64_t fn, uint64_t data);
    int64_t wait_sdl_thread(uint64_t handle, uint64_t status_ptr);
    void reap_retired_sdl_threads();
    // SDL_DetachThread: the guest promises never to wait on `handle`. The
    // record moves to retired_sdl_threads_; reap_retired_sdl_threads()
    // joins it once it finishes and frees its guest stack/handle (and
    // stop_sdl_threads covers shutdown), so nothing leaks and the guest
    // stack stays valid while the detached thread runs.
    void detach_sdl_thread(uint64_t handle);
    void wire_thunk_sdl_thread_runner_();
    // Guest VA of libc's __libc_single_threaded BSS word (set by the
    // dynamic linker during link(); 0 for musl). spawn_thread flips it
    // to 0 when creating the first guest thread (glibc's pthread_create
    // does the same) so multi-threaded guests take the correct paths.
    uint64_t libc_single_threaded_addr_ = 0;
    // Tells glibc a second thread exists (clears __libc_single_threaded), as its pthread_create does,
    // for threads the emulator creates itself (SDL threads, audio and filter workers). Under
    // --guest-ld the symbol is found in the libc the guest ld.so mapped, on first use.
    void mark_guest_multithreaded_();
    std::atomic<bool> libc_single_threaded_looked_up_{false};
    // glibc TLS block (TPIDR_EL0) for a thread the emulator creates itself. The built-in linker lays it
    // out from its own objects; under --guest-ld the objects are the guest ld.so's, so it asks that
    // ld.so (_dl_allocate_tls) for a block with the real DTV and TLS images. Either way the block then
    // gets the libc setup glibc's start_thread would do. 0 on failure.
    uint64_t allocate_thread_tls_();
    uint64_t allocate_thread_block_();
    // Runs a guest function on the interpreter and a throwaway vCPU with this TLS block.
    uint64_t call_on_scratch_cpu_(uint64_t fn, uint64_t tls, const int64_t* args, size_t n_args);
    uint64_t guest_dl_allocate_tls_ = 0;
    bool guest_dl_allocate_tls_looked_up_ = false;
    uint64_t ctype_init_ = 0;
    bool ctype_init_looked_up_ = false;
    // ── Futex table ───────────────────────────────────────────────────
    // (sharded — see futex_shards_ above. The old single-mutex + single-map
    // design was)
    // ── Global exclusive monitor (LL/SC atomics) ──────────────────────
    // A process-wide version table (System/Core/ExclusiveMonitor.hpp), shared
    // by the interpreter, the JIT's C++ helpers and native JIT sequences.
    // ── Fork children (clone without CLONE_VM) ───────────────────────
    std::mutex fork_children_mu_;
    // Runtime ownership, distinct from CPU::is_fork_process (also used
    // for host PID identity by a freshly started Binder-realm app).
    bool host_fork_child_ = false;
    std::atomic<bool> fork_child_exec_done_{false};  // a fork child finished an execve (BIFROST_FORK_STUCK_SECONDS)
    void watch_fork_child(CPU& cpu);
    int fork_parent_pid_ = 0;  // host pid of the process that forked this one (set in the child)
    std::vector<std::unique_ptr<ForkChild>> fork_children_;
    // ── Guest CPU time tracking ──────────────────────────────
    // We track guest instructions executed to provide accurate rusage/
    // times values. The host's getrusage/wait4/times return the emulator
    // process's CPU time (including JIT compilation, memory management,
    // etc.) which is meaningless to the guest. Instead, we count guest
    // instructions and convert to seconds using the measured MIPS rate.
    //
    // guest_instructions_total_: atomic, incremented by every CPU's run
    //   loop (main + spawned threads + fork children). Represents the
    //   total guest CPU work done.
    // run_start_time_: when Emulator::run() was called. Used for the
    //   wall-clock "real" time in `toybox time`.
    // mips_estimate_: guest MIPS, updated periodically from the run loop.
    //   Used to convert guest_instructions → seconds. If 0 (before first
    //   measurement), we fall back to wall-clock time as the user/sys
    //   time estimate (better than zeros).
    std::atomic<uint64_t> guest_instructions_total_{0};
    std::chrono::steady_clock::time_point run_start_time_;
    std::atomic<double> mips_estimate_{0.0};
    // Convert guest instructions to seconds (user/sys CPU time).
    // If we have a MIPS estimate, use it; otherwise fall back to
    // wall-clock elapsed time (split 70/30 user/sys as a heuristic).
    double guest_instr_to_seconds(uint64_t instr) const {
        double mips = mips_estimate_.load(std::memory_order_relaxed);
        if (mips > 0.0 && instr > 0) {
            return static_cast<double>(instr) / (mips * 1e6);
        }
        return 0.0;
    }
    // Get the total guest instructions executed by this process (main +
    // spawned threads, NOT fork children — those are tracked separately
    // in ForkChild::guest_instructions).
    uint64_t get_guest_instructions() const {
        return guest_instructions_total_.load(std::memory_order_relaxed);
    }
    void add_guest_instructions(uint64_t n) {
        guest_instructions_total_.fetch_add(n, std::memory_order_relaxed);
    }
    // ── Graphics backend (virtual /dev/fb0) ───────────────────────────
    FrostGraphics graphics_;
    // ── Audio backend (virtual /dev/dsp, /dev/snd) ────────────────────
    Audio audio_;
    // ── Yggdrasil VFS + fd table ────────────────────────────────────
    // Yggdrasil (the world-tree) resolves guest paths to Nodes; FdTable
    // maps guest fds to Nodes. Owned by Emulator so all vCPUs share the
    // same view. (renamed from VFS/VNode to Yggdrasil/Node.)
    Yggdrasil vfs_;
    FdTable   fds_;
    // ── Signal delivery ───────────────────────────────────────────────
    SignalTable signals_;
    // ── Host-to-guest signal forwarding ───────────────────────────────
    // Producers are host signal handlers (async-signal context, so no
    // locks), and consumers are every vCPU's drain. A bounded lock-free
    // MPMC queue (Vyukov): each slot carries a sequence number, so a
    // producer only publishes after writing its slot and a consumer only
    // claims a slot after the producer released it. The previous
    // fetch_add(tail)-then-write-slot design published `tail` BEFORE the
    // slot store (consumer could read stale/torn data), and its
    // load+store on `head` let two consumers drain the same slot.
    static constexpr size_t HOST_SIGNAL_QUEUE_CAP = 64;  // power of two
    struct HostSignalQueue {
        struct Cell {
            std::atomic<size_t> seq;
            CPU::PendingSig signal{};
        };
        Cell cells[HOST_SIGNAL_QUEUE_CAP];
        HostSignalQueue() {
            for (size_t i = 0; i < HOST_SIGNAL_QUEUE_CAP; i++) {
                cells[i].seq.store(i, std::memory_order_relaxed);
            }
        }
        // Enqueue from a signal handler. Returns false if the queue is
        // full (signal dropped — POSIX allows loss on overflow).
        bool push(const CPU::PendingSig& signal) {
            size_t pos = tail_.load(std::memory_order_relaxed);
            for (;;) {
                Cell& c = cells[pos & (HOST_SIGNAL_QUEUE_CAP - 1)];
                const size_t seq = c.seq.load(std::memory_order_acquire);
                const long diff = static_cast<long>(seq) - static_cast<long>(pos);
                if (diff == 0) {
                    if (tail_.compare_exchange_weak(pos, pos + 1,
                            std::memory_order_relaxed)) {
                        c.signal = signal;
                        c.seq.store(pos + 1, std::memory_order_release);
                        return true;
                    }
                } else if (diff < 0) {
                    return false;
                } else {
                    pos = tail_.load(std::memory_order_relaxed);
                }
            }
        }
        // Dequeue one signal. Returns false if empty.
        bool pop(CPU::PendingSig& out) {
            size_t pos = head_.load(std::memory_order_relaxed);
            for (;;) {
                Cell& c = cells[pos & (HOST_SIGNAL_QUEUE_CAP - 1)];
                const size_t seq = c.seq.load(std::memory_order_acquire);
                const long diff =
                    static_cast<long>(seq) - static_cast<long>(pos + 1);
                if (diff == 0) {
                    if (head_.compare_exchange_weak(pos, pos + 1,
                            std::memory_order_relaxed)) {
                        out = c.signal;
                        c.seq.store(pos + HOST_SIGNAL_QUEUE_CAP,
                                    std::memory_order_release);
                        return true;
                    }
                } else if (diff < 0) {
                    return false;
                } else {
                    pos = head_.load(std::memory_order_relaxed);
                }
            }
        }
    private:
        std::atomic<size_t> head_{0};
        std::atomic<size_t> tail_{0};
    };
    HostSignalQueue host_signal_queue_;
    std::atomic<uint64_t> shared_sigpending_{0};
    std::vector<std::weak_ptr<yggdrasil::SignalFdNode>> linux_signalfds_;  // guarded by threads_mu_
    std::atomic<bool> linux_signalfds_active_{false};
    // The siginfo of a process-wide pending rt_sigqueueinfo signal, by signo; a bit in shared_siginfo_valid_
    // is set only with the same bit in shared_sigpending_. Both guarded by threads_mu_ (already in the fork set).
    // Ordinary signals coalesce by number. Realtime arrivals with metadata retain
    // separate entries in FIFO order per number; the same mask covers both forms.
    std::vector<CPU::PendingSig> shared_linux_realtime_;
    CPU::PendingSig shared_siginfo_[65] = {};
    uint64_t shared_siginfo_valid_ = 0;
    static Emulator* g_active_emu_;  // for host signal handler (single active emu)
    static void host_signal_handler(int signo);
    static void host_linux_signal_handler(int signo, siginfo_t* info, void* context);
    void queue_host_signal(const CPU::PendingSig& signal);
    // Only actual Linux guest forks belong to this map. true preserves a zombie that
    // was already waitable before changing the current guest SIGCHLD action.
    std::mutex linux_children_mu_;
    std::unordered_map<pid_t, bool> linux_children_;
    struct RetiredLinuxChild { pid_t pid = 0; bool discarded = false; };
    std::array<RetiredLinuxChild, HOST_SIGNAL_QUEUE_CAP> recently_reaped_linux_children_{};
    // WNOWAIT can see an exit just before another waiter or a SIGCHLD drain
    // retires it. Keep matching discarded outcomes for in-flight observers.
    std::unordered_map<pid_t, size_t> linux_child_observers_;
    std::unordered_set<pid_t> observed_discarded_linux_children_;
    size_t recently_reaped_linux_child_ = 0;
    std::atomic<bool> linux_child_exit_pending_{false};
    void sweep_linux_children_locked(bool autoreap);
    bool linux_autoreaps_children() const;
    void retire_linux_child_locked(pid_t pid, bool discarded);
    bool linux_child_discarded_locked(pid_t pid) const;
    // Internal host signal used ONLY to interrupt a vCPU blocked in a host
    // syscall (read/nanosleep/poll/wait/…) so it can observe
    // cpu.running==false and exit at shutdown. It is never forwarded to the
    // guest (QEMU solves the same problem with its per-vCPU "kick").
    // SIGPWR is chosen because it is not in the forwarded set; fall back to
    // the raw number if the header lacks it.
#ifdef SIGPWR
    static constexpr int KICK_SIGNAL = SIGPWR;
#else
    static constexpr int KICK_SIGNAL = 30;
#endif
    static void kick_signal_handler(int signo, siginfo_t* info, void* context);
    // ── frostJIT ──────────────────────────────────────────────────────
    JitSet jit_;
    std::mutex jit_renew_mu_;
    void configure_jit(FrostJIT& jit);
    bool jit_shared_mode_ = false;  // enable_jit(): threads share one instance, which alone is renewable
    bool jit_enabled_ = false;
    bool jit_wanted_ = false;  // enable_jit() ran: a fork child drops the inherited JIT, its exec'd image gets a new one
    uint64_t jit_threshold_ = 0;  // 0 = use JIT from start; N = interp for N instructions
    uint64_t interp_count_  = 0;  // instructions run under interpreter (for threshold)
    // ── Dynamic linker (for dynamically-linked binaries) ────────────
    // Owned via unique_ptr so we don't need the full DynamicLinker
    // definition in this header. Created on first load_elf_file() if
    // the binary has a PT_INTERP.
    std::unique_ptr<DynamicLinker> dyn_linker_;
    // Where the guest's memcpy/memmove/memset start (NativeLibc.hpp); cleared by execve, fed by the linker and loader.
    NativeLibcRoutines native_libc_;
    // Friend declaration must come AFTER GuestThread is defined.
    friend void thread_entry(Emulator* emu, GuestThread* gt);
    // SDL thunk threads (SDL_CreateThread): the entry trampoline that
    // runs the guest thread function until it returns to the sentinel LR.
    friend void sdl_thread_entry(Emulator* emu, Emulator::SdlThread* st);
    // ── Syscall layer friends (so handlers can access private state) ──
    // Memory.cpp, Process/Threads.cpp, Time.cpp, Files/Ioctl.cpp and Process/Exit.cpp
    // use brk_, brk_mu_, thread state, etc. directly. Other families use accessors.
    friend int64_t syscall_mem(Emulator&, CPU&, uint64_t);
    friend int64_t syscall_threads(Emulator&, CPU&, uint64_t);
    friend int64_t syscall_execve(Emulator&, CPU&);
    friend int64_t syscall_time(Emulator&, CPU&, uint64_t);
    friend int64_t syscall_ioctls(Emulator&, CPU&, uint64_t);
    friend int64_t syscall_exit(Emulator&, CPU&, uint64_t);  // exit_group: kill_other_threads
    // shared vDSO clock fast-path handler (Syscalls/Time.cpp),
    // also called from the syscall dispatcher and the JIT trampoline.
    friend bool syscall_vdso_clock(Emulator&, CPU&, uint64_t);
    // ── Internal helpers ──────────────────────────────────────────────
    // Lays out argv then env strings below stack_top (Linux order) and
    // records the argv block for /proc/self/cmdline; returns the lowest byte.
    uint64_t place_argument_strings(uint64_t stack_top,
                                    const std::vector<std::string>& argv,
                                    const std::vector<std::string>& env,
                                    std::vector<uint64_t>& argv_addrs,
                                    std::vector<uint64_t>& envp_addrs);
    std::vector<uint8_t> read_android_elf(const std::string& path);
    int read_guest_interpreter(const std::string& path, std::vector<uint8_t>& data);
    ElfLoader::Loaded load_linux_interpreter(const std::string& path, const std::vector<uint8_t>& data);
    void name_elf_segments(const ElfLoader::Loaded& image, const std::string& path);
    // Record the program at `path` for /proc/self/exe: its resolved absolute path (in the guest's
    // view under a sandbox) and the host file backing it. Returns that file, "" when unresolvable.
    std::string record_executable_path(const std::string& path);
    // The same for a program whose host file is already known (`host_file`: a canonical host path,
    // e.g. read back from an open descriptor, so "/proc/self/exe" and symlinks name the real file).
    // `guest_hint` is the path the program was named by, used when a sandboxed file is outside the root.
    void record_executable_host_file(const std::string& host_file, const std::string& guest_hint);
    // AT_HWCAP for every guest image (startup and execve): the CPU core's profile (frost::kLinuxHwcap).
    static constexpr uint64_t kGuestHwcap = frost::kLinuxHwcap;
    uint64_t build_initial_stack(uint64_t stack_top,
                                 std::vector<std::string>& argv,
                                 ElfLoader::Loaded& info,
                                 const std::vector<std::string>* exec_env = nullptr);
    int  spawn_thread(CPU& parent_cpu, uint64_t flags, uint64_t stack_top,
                      uint64_t entry_pc, uint64_t arg, uint64_t tls, uint64_t ptid_ptr);
    void join_threads();
    // Join + erase finished guest threads. Snapshots under threads_mu_,
    // joins OUTSIDE it (a finishing thread takes threads_mu_ on some exit
    // paths). Safe now that guest threads are shared_ptr-owned: any
    // in-flight find_cpu_by_tid/invalidate holder pins the object.
    void reap_finished_threads();
    // execve: stop + join every guest thread except the caller, mirroring
    // Linux (other threads die, caller survives as the new main). Each
    // victim runs the normal thread exit path (robust cleanup, alive
    // decrement), so no count fixups here. Futex sleepers are woken so
    // join can't hang on them; threads stuck in uninterruptible host
    // calls are a best-effort limitation (same as join_threads).
    void kill_other_threads(CPU& caller);
    // Wake every futex waiter in every shard (execve kill assist).
    void wake_all_futexes();
    // stop + join every SDL worker thread. Real Linux
    // exit_group kills ALL threads; group_exit() stops the guest threads
    // but not these. SDL threads spawned via
    // SDL_CreateThread run in REAL host std::threads and may be blocked
    // in host SDL calls (SDL_SemWait, SDL_Delay) at that point. This
    // sets each thread's cpu.running=false (so its interpreter loop
    // exits), wakes blocked host SDL semaphore waits via the thunk, then
    // joins each host thread. Without this, ~Emulator destroys joinable
    // std::threads → std::terminate ("terminate called without an active
    // exception"). Called at the end of run() and again defensively in
    // ~Emulator (idempotent).
    void stop_sdl_threads();
    // Set when stop_sdl_threads() had to detach a thread stuck in a host call;
    // run() then leaves via _exit instead of tearing the emulator down.
    std::atomic<bool> sdl_threads_abandoned_{false};
    // wire the GraphicThunk's GLFW-callback runner to a
    // borrow-CPU guest invocation (save/restore CPU, set x0..=iargs,
    // d0..=fargs, pc = callback, run step() to the sentinel LR).
    // Called after the thunk is initialized on both the dynamic-linker
    // and static-ELF paths.
    void wire_thunk_glfw_cb_runner_();
    void wire_thunk_wl_cb_runner_();
    void wire_thunk_wl_fd_publisher_();
    void wire_thunk_android_runner_();
    // AudioThunk engine + borrow-CPU callback runner wiring.
    void wire_thunk_audio_runner_(bool linux_elf = false);
    uint64_t call_guest_function_impl(CPU& cpu, uint64_t fn,
                                     const int64_t* iargs, size_t n_iargs,
                                     const double* fargs, size_t n_fargs,
                                     double* fp_result,
                                     const std::atomic<bool>* sdl_running,
                                     bool* completed);
    void ensure_thunk_linker_();
    uint64_t android_on_create_ = 0;
    std::unique_ptr<GuestDebugger> debugger_;
    static std::string to_hex(uint64_t v) {
        char b[32]; snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(v));
        return b;
    }
};
// Implemented in Source/System/Core/Threads.cpp — friend of Emulator.
void thread_entry(Emulator* emu, Emulator::GuestThread* gt);
} // namespace arm64emu
