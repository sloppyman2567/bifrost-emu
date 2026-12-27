// FrostCPU.cpp — standalone ARM64 CPU on FrostJIT, with shared guest memory
// and OS-independent exit reasons (the ExecutionContext implementation).
#include "FrostJIT/FrostCPU.hpp"
#include "Bifrost/Types.hpp"
#include "FrostJIT/Runtime/DiskCache/CacheRecorder.hpp"
#include "FrostJIT/Runtime/CodeCache/CodeInvalidation.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/Runtime/Dispatch/Preemption.hpp"
#include "Interpreter/Core/Interpreter.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/ExclusiveMonitor.hpp"
#include "System/Core/HostFloat.hpp"
#include "System/Core/NativeLibc.hpp"
#include "System/Core/SignalAbi.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>

namespace frost {
namespace {
constexpr uint64_t kPageSize = 4096;

uint8_t to_guest_prot(uint8_t prot) {
    uint8_t g = 0;
    if (prot & Read) g |= arm64emu::Memory::GUEST_PROT_READ;
    if (prot & Write) g |= arm64emu::Memory::GUEST_PROT_WRITE;
    if (prot & Exec) g |= arm64emu::Memory::GUEST_PROT_EXEC;
    return g;
}

bool page_range(uint64_t limit, uint64_t addr, uint64_t size, uint64_t& rounded) {
    if (!size || (addr & (kPageSize - 1))) return false;
    if (size > UINT64_MAX - (kPageSize - 1)) return false;
    rounded = (size + kPageSize - 1) & ~(kPageSize - 1);
    return rounded <= limit && addr <= limit - rounded;
}

struct AddressSpace {
    // One lock per host entry, never per translated block. Exclusive changes
    // fail fast so a guest waiting on its host cannot deadlock the host.
    std::shared_mutex execution;
    arm64emu::Memory memory{false};
    arm64emu::FrostJITPtr jit = arm64emu::make_standalone_jit(memory);
    uint64_t reservation_generation = 0;

    void invalidate(uint64_t addr, uint64_t size) {
        if (!size || size > UINT64_MAX - addr) {
            arm64emu::frost_invalidate_all(*jit);
            return;
        }
        using arm64emu::CodeInvalidation;
        arm64emu::frost_invalidate_range(*jit, addr, size, CodeInvalidation::CacheMaintenance);
        for (auto [alias, length] : memory.executable_aliases(addr, size))
            arm64emu::frost_invalidate_range(*jit, alias, length, CodeInvalidation::CacheMaintenance);
    }

    // The locks a fork child must not inherit from another thread, all or none. Running siblings keep `execution`
    // shared for as long as they run, so it is shared here too: that keeps host memory changes out.
    bool try_lock_for_fork() {
        if (!execution.try_lock_shared()) return false;
        if (memory.mutex_for_fork().try_lock()) {
            if (arm64emu::frost_try_lock_for_fork(*jit)) return true;
            memory.mutex_for_fork().unlock();
        }
        execution.unlock_shared();
        return false;
    }
    void unlock_after_fork() {
        arm64emu::frost_unlock_after_fork(*jit);
        memory.mutex_for_fork().unlock();
        execution.unlock_shared();
    }
    void reset_after_fork_child() {
        arm64emu::frost_reset_after_fork_child(*jit);
        memory.reset_mutex_in_fork_child();
        new (&execution) std::shared_mutex();  // it counts the parent's running vCPUs
        arm64emu::g_exclusive_monitor.unlock_all_in_fork_child();
    }
};
// The core expects the default MXCSR. The calling program may round or flush its own way, and gets that back.
class CallerFloatScope {
public:
    CallerFloatScope() : saved_(arm64emu::read_mxcsr()) {
        if (custom()) arm64emu::write_mxcsr(arm64emu::kMxcsrDefault);
    }
    ~CallerFloatScope() { if (custom()) arm64emu::write_mxcsr(saved_); }
    CallerFloatScope(const CallerFloatScope&) = delete;
    CallerFloatScope& operator=(const CallerFloatScope&) = delete;
private:
    bool custom() const { return (saved_ & ~arm64emu::kMxcsrStatus) != arm64emu::kMxcsrDefault; }
    const unsigned saved_;
};
} // namespace

struct CPU::Impl : arm64emu::ExecutionContext {
    std::shared_ptr<AddressSpace> space;
    arm64emu::CPU core;
    uint64_t seen_reservation_generation = 0;
    ExitReason reason = ExitReason::None;
    uint64_t fault_addr = 0;
    uint16_t immediate = 0;
    std::atomic<bool> stop_requested{false};  // set by stop() from any thread
    uint32_t umask = 022;
    std::string elf_name;

    explicit Impl(std::shared_ptr<AddressSpace> shared) : space(std::move(shared)) {}
    ~Impl() override { arm64emu::CacheRecorder::detach(*this); }

    void begin_run() {
        // Host writes and remaps can replace data between LDXR and STXR.
        if (seen_reservation_generation != space->reservation_generation) {
            core.excl_clear();
            seen_reservation_generation = space->reservation_generation;
        }
        reason = ExitReason::None;
        fault_addr = 0;
        immediate = 0;
        stop_requested = false;
        core.running = true;
    }

    void set_reason(ExitReason r) {
        if (reason == ExitReason::None) reason = r;
    }

    void execute_one(arm64emu::CPU& cpu) {
        if (!cpu.running || take_stop(cpu)) return;
        try {
            uint32_t inst = space->memory.fetch_inst(cpu.pc);
            uint64_t next_pc = cpu.pc + 4;
            arm64emu::interp_execute(*this, inst, next_pc, cpu);
            // These traps all use bits 20:5. Capture the executed word before
            // the host can change mappings or resume at a different PC.
            if (reason == ExitReason::SupervisorCall || reason == ExitReason::Breakpoint ||
                reason == ExitReason::Halt)
                immediate = static_cast<uint16_t>(inst >> 5);
            cpu.pc = next_pc;
        } catch (arm64emu::UnmappedMemory& e) {
            fault_addr = e.addr;
            set_reason(ExitReason::MemoryFault);
            cpu.running = false;
        } catch (arm64emu::DecodeError&) {
            set_reason(ExitReason::IllegalInstruction);
            cpu.running = false;
        }
    }

    // ── ExecutionContext ────────────────────────────────────────────────
    arm64emu::Memory& mem() override { return space->memory; }

    void step(arm64emu::CPU& cpu) override { execute_one(cpu); }

    void syscall(arm64emu::CPU& cpu) override {
        set_reason(ExitReason::SupervisorCall);
        cpu.running = false;
    }

    void thunk_syscall(arm64emu::CPU& cpu, uint32_t) override { syscall(cpu); }

    bool raise_signal(arm64emu::CPU& cpu, int signo, int, uint64_t addr) override {
        fault_addr = addr;
        switch (signo) {
            case arm64emu::BIFROST_SIGTRAP: set_reason(ExitReason::Breakpoint); break;
            case arm64emu::BIFROST_SIGSEGV:
            case arm64emu::BIFROST_SIGBUS: set_reason(ExitReason::MemoryFault); break;
            default: set_reason(ExitReason::IllegalInstruction); break;
        }
        cpu.running = false;
        return false;  // no guest signal handler in the standalone CPU
    }

    bool brk_verbose() const override { return false; }

    void halt(arm64emu::CPU& cpu, uint16_t) override {
        set_reason(ExitReason::Halt);
        cpu.running = false;
    }

    void invalidate_code(uint64_t addr, uint64_t size, bool all) override {
        space->invalidate(addr, all ? 0 : size);
    }

    bool in_vdso_range(uint64_t) const override { return false; }
    bool vdso_clock(arm64emu::CPU&, uint64_t) override { return false; }
    arm64emu::NativeLibcKind native_libc_kind(uint64_t) override { return arm64emu::NativeLibcKind::None; }
    bool run_native_libc(arm64emu::CPU&, arm64emu::NativeLibcKind) override { return false; }
    uint64_t libc_object_relative_offset(uint64_t) override { return ~uint64_t(0); }
    bool take_stop(arm64emu::CPU& cpu) {
        if (!stop_requested.load(std::memory_order_acquire)) return false;
        set_reason(ExitReason::Stopped);
        cpu.running = false;
        return true;
    }

    bool debugger_poll(arm64emu::CPU& cpu) override {
        take_stop(cpu);  // Includes dispatch inside a translated BL callee.
        return false;
    }
    uint32_t guest_umask() const override { return umask; }
    void set_guest_umask(uint32_t v) override { umask = v; }
    const std::string& elf_path() const override { return elf_name; }
    arm64emu::FrostJIT* current_jit() override { return space->jit.get(); }
    bool renew_jit(arm64emu::FrostJIT*, const char*) override { return false; }
};

CPU::CPU() : impl_(std::make_unique<Impl>(std::make_shared<AddressSpace>())) {}
CPU::CPU(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::unique_ptr<CPU> CPU::create_vcpu() {
    auto& space = *impl_->space;
    std::unique_lock lock(space.execution, std::try_to_lock);
    if (!lock) return nullptr;
    auto sibling = std::unique_ptr<CPU>(new CPU(std::make_unique<Impl>(impl_->space)));
    // Before either CPU can run, retire patched ST code and switch to MT publication.
    arm64emu::frost_enter_multithreaded(*space.jit);
    return sibling;
}

CPU::~CPU() = default;

bool CPU::before_fork() {
    // Trying, not waiting: a thread that holds one of the locks may need another.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto pause = std::chrono::microseconds(20);
    while (!impl_->space->try_lock_for_fork()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(pause);
        pause = std::min(pause * 2, std::chrono::microseconds(2000));
    }
    return true;
}
void CPU::after_fork_parent() { impl_->space->unlock_after_fork(); }
void CPU::after_fork_child() { impl_->space->reset_after_fork_child(); }

bool CPU::map(uint64_t addr, uint64_t size, uint8_t prot) {
    auto& space = *impl_->space;
    std::unique_lock lock(space.execution, std::try_to_lock);
    uint64_t rounded;
    if (!lock || (prot & ~7) || !page_range(space.memory.window_size(), addr, size, rounded) ||
        !space.memory.map_fresh(addr, rounded, to_guest_prot(prot))) return false;
    ++space.reservation_generation;
    arm64emu::frost_invalidate_range(*space.jit, addr, rounded, arm64emu::CodeInvalidation::Map);
    return true;
}

bool CPU::map_shared(uint64_t addr, uint64_t size, int fd, uint64_t offset, uint8_t prot) {
    auto& space = *impl_->space;
    std::unique_lock lock(space.execution, std::try_to_lock);
    uint64_t rounded;
    if (!lock || (prot & ~7) || !page_range(space.memory.window_size(), addr, size, rounded) ||
        !space.memory.map_fresh_shared(addr, rounded, fd, offset, to_guest_prot(prot))) return false;
    ++space.reservation_generation;
    arm64emu::frost_invalidate_range(*space.jit, addr, rounded, arm64emu::CodeInvalidation::Map);
    return true;
}

const void* CPU::host_read_ptr(uint64_t addr, size_t len) const {
    return impl_->space->memory.guest_to_host_ptr(addr, arm64emu::Memory::GUEST_PROT_READ, len);
}

void* CPU::host_write_ptr(uint64_t addr, size_t len) {
    return impl_->space->memory.guest_to_host_ptr(addr, arm64emu::Memory::GUEST_PROT_WRITE, len);
}

bool CPU::unmap(uint64_t addr, uint64_t size) {
    std::unique_lock lock(impl_->space->execution, std::try_to_lock);
    if (!lock) return false;
    uint64_t rounded = 0;
    if (!page_range(impl_->space->memory.window_size(), addr, size, rounded)) return false;
    impl_->space->memory.untrack_allocation(addr, rounded);
    ++impl_->space->reservation_generation;
    arm64emu::frost_invalidate_range(*impl_->space->jit, addr, rounded, arm64emu::CodeInvalidation::Unmap);
    return true;
}

bool CPU::protect(uint64_t addr, uint64_t size, uint8_t prot) {
    std::unique_lock lock(impl_->space->execution, std::try_to_lock);
    if (!lock) return false;
    if (prot & ~uint8_t(7)) return false;
    uint64_t rounded = 0;
    if (!page_range(impl_->space->memory.window_size(), addr, size, rounded)) return false;
    if (!impl_->space->memory.mprotect_guest(addr, rounded, to_guest_prot(prot))) return false;
    ++impl_->space->reservation_generation;
    arm64emu::frost_invalidate_range(*impl_->space->jit, addr, rounded, arm64emu::CodeInvalidation::Protect);
    return true;
}

bool CPU::write(uint64_t addr, const void* data, size_t len) {
    std::unique_lock lock(impl_->space->execution, std::try_to_lock);
    if (!lock) return false;
    if (!len) return true;
    if (!data) return false;
    bool stored = true;
    try {
        impl_->space->memory.write(addr, data, len);
    } catch (const arm64emu::UnmappedMemory& e) {
        if (!e.uffd) return false;
        stored = false;  // a mapped file got shorter: the bytes before the lost page may have changed
    }
    ++impl_->space->reservation_generation;
    impl_->space->invalidate(impl_->space->memory.data_address(addr), len);
    return stored;
}

bool CPU::read(uint64_t addr, void* out, size_t len) const {
    if (!len) return true;
    if (!out) return false;
    std::shared_lock lock(impl_->space->execution);
    try {
        impl_->space->memory.read(addr, out, len);
    } catch (const arm64emu::UnmappedMemory&) {
        return false;
    }
    return true;
}

void CPU::invalidate(uint64_t addr, uint64_t size) {
    impl_->space->invalidate(addr, size);
}

void CPU::reset() {
    Impl& s = *impl_;
    std::shared_lock lock(s.space->execution);
    arm64emu::CPU& c = s.core;
    c.regs = {};
    c.sp = 0;
    c.pc = 0;
    c.nzcv_host = arm64emu::kHostC;
    c.exit_code = 0;
    std::memset(c.v, 0, sizeof(c.v));
    c.fpcr = 0;
    c.fpsr = 0;
    c.dit = c.ssbs = false;
    c.tpidr_el0 = 0;
    c.tpidrro_el0 = 0;
    c.excl_clear();
    c.jit_stop_pc = 0;
    c.jit_call_depth = 0;
    c.jit_dispatch_requested = false;
    c.jit_svc_pc = 0;
    c.jit_chain_budget = 0;
    for (uint64_t& v : c.jit_stat_instr) v = 0;
    for (uint64_t& v : c.jit_stat_blocks) v = 0;
    c.last_svc_num = 0;
    c.last_svc_pc = 0;
    c.last_thunk_sym = 0;
    c.has_last_svc = false;
    c.debug_skip_poll = false;
    c.debug_control = nullptr;
    c.decode_cache.clear();
    s.begin_run();
}

ExitReason CPU::run() {
    Impl& s = *impl_;
    std::shared_lock lock(s.space->execution);
    const CallerFloatScope caller_float;
    s.begin_run();
    while (s.core.running) {
        if (s.stop_requested) { s.reason = ExitReason::Stopped; break; }
        try {
            arm64emu::frost_run_block(*s.space->jit, s.core, s);
        } catch (arm64emu::UnmappedMemory& e) {
            s.fault_addr = e.addr;
            s.set_reason(ExitReason::MemoryFault);
            s.core.running = false;
        } catch (arm64emu::DecodeError&) {
            s.set_reason(ExitReason::IllegalInstruction);
            s.core.running = false;
        }
        if (s.reason != ExitReason::None) break;
        if (s.stop_requested) { s.reason = ExitReason::Stopped; break; }
    }
    if (s.reason == ExitReason::None)
        s.reason = s.stop_requested ? ExitReason::Stopped : ExitReason::Halt;
    return s.reason;
}

ExitReason CPU::run(uint64_t budget) {
    if (budget == 0) return run();
    Impl& s = *impl_;
    std::shared_lock lock(s.space->execution);
    const CallerFloatScope caller_float;
    s.begin_run();
    uint64_t done = 0;
    while (done < budget && s.core.running && s.reason == ExitReason::None) {
        if (s.stop_requested) { s.reason = ExitReason::Stopped; break; }
        s.execute_one(s.core);
        ++done;
    }
    if (s.reason == ExitReason::None) {
        if (s.stop_requested) s.reason = ExitReason::Stopped;
        else if (!s.core.running) s.reason = ExitReason::Halt;
        else s.reason = ExitReason::BudgetExpired;
    }
    return s.reason;
}

ExitReason CPU::step() {
    Impl& s = *impl_;
    std::shared_lock lock(s.space->execution);
    s.begin_run();
    s.execute_one(s.core);
    if (s.reason == ExitReason::None && !s.core.running) s.reason = ExitReason::Halt;
    return s.reason;
}

// Only the execution thread writes core.running. Wake generated loops so the
// dispatcher can consume the atomic request, including inside a nested call.
void CPU::stop() {
    impl_->stop_requested.store(true, std::memory_order_release);
    arm64emu::jit_request_preemption();
}

ExitReason CPU::exit_reason() const { return impl_->reason; }
uint16_t CPU::trap_immediate() const { return impl_->immediate; }
uint64_t CPU::fault_address() const { return impl_->fault_addr; }

void CPU::set_pc(uint64_t pc) { impl_->core.pc = pc; }
uint64_t CPU::get_pc() const { return impl_->core.pc; }
void CPU::set_sp(uint64_t sp) { impl_->core.sp = sp; }
uint64_t CPU::get_sp() const { return impl_->core.sp; }

void CPU::set_x(unsigned reg, uint64_t value) {
    if (reg < 31) impl_->core.regs[reg] = value;
}

uint64_t CPU::get_x(unsigned reg) const {
    return reg < 31 ? impl_->core.regs[reg] : 0;
}

void CPU::set_nzcv(uint32_t nzcv) { impl_->core.set_nzcv(nzcv); }
uint32_t CPU::get_nzcv() const { return impl_->core.nzcv(); }

void CPU::get_state(CpuState& state) const {
    const arm64emu::CPU& c = impl_->core;
    c.regs.copy_to(state.x);
    state.sp = c.sp;
    state.pc = c.pc;
    state.nzcv = c.nzcv();
    for (int i = 0; i < 32; ++i) {
        state.v[i][0] = c.v[i].lo;
        state.v[i][1] = c.v[i].hi;
    }
    state.fpcr = c.fpcr;
    state.fpsr = c.fpsr;
    state.tpidrro_el0 = c.tpidrro_el0;
    state.tpidr_el0 = c.tpidr_el0;
}

void CPU::set_state(const CpuState& state) {
    arm64emu::CPU& c = impl_->core;
    c.regs.copy_from(state.x);
    c.regs[31] = 0;
    c.excl_clear();  // A restored register snapshot carries no exclusive reservation.
    c.sp = state.sp;
    c.pc = state.pc;
    c.set_nzcv(state.nzcv);
    for (int i = 0; i < 32; ++i) {
        c.v[i].lo = state.v[i][0];
        c.v[i].hi = state.v[i][1];
    }
    c.fpcr = state.fpcr;
    c.fpsr = state.fpsr;
    c.tpidrro_el0 = state.tpidrro_el0;
    c.tpidr_el0 = state.tpidr_el0;
}

} // namespace frost
