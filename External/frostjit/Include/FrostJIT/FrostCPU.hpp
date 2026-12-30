// FrostCPU.hpp — standalone ARM64 CPU emulation API on FrostJIT.
//
// Each CPU has private registers. Sibling vCPUs share memory and FrostJIT.
// The library needs no Bifrost OS layer, Linux guest process or graphics/audio backend. Map
// guest pages, write ARM64 code, then run() (JIT) or run(budget) / step()
// (interpreter, exact instruction budget). Events stop execution and return
// an ExitReason: supervisor calls (SVC), breakpoints (BRK),
// memory faults, illegal instructions and HLT.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace frost {

enum class ExitReason : uint8_t {
    None = 0,            // step() or run(budget) ran normally (no event)
    Stopped,             // stop() was called
    BudgetExpired,       // run(budget) used its instruction budget
    SupervisorCall,      // SVC executed; pc is after the SVC, registers unchanged
    Breakpoint,          // BRK executed; pc is at the BRK
    MemoryFault,         // unmapped or protected access; see fault_address()
    IllegalInstruction,  // undefined instruction
    Halt,                // HLT executed; pc is after the HLT
};

// Linux AT_HWCAP bits (the kernel's HWCAP_* names).
enum LinuxHwcap : uint64_t {
    HwcapFp = 1 << 0,
    HwcapAsimd = 1 << 1,
    HwcapAes = 1 << 3,
    HwcapPmull = 1 << 4,
    HwcapSha1 = 1 << 5,
    HwcapSha2 = 1 << 6,
    HwcapCrc32 = 1 << 7,
    HwcapAtomics = 1 << 8,
};
// Linux AT_HWCAP for programs run on this CPU: FP, ASIMD, CRC32 and ATOMICS, and AES, PMULL, SHA1 and SHA2 when the host has
// instructions for them, because a program's own code beats an emulated one. The ID registers say the same. More features run:
// frost_cpu_features() in frost_cpu.h has the full list. AT_HWCAP2 is 0 (no BTI, no PAC).
uint64_t linux_hwcap();

// Guest page permissions; bit values match Memory's GUEST_PROT_*.
enum Prot : uint8_t {
    Read = 1,
    Write = 2,
    Exec = 4,
    ReadWrite = Read | Write,
    ReadExec = Read | Exec,
    ReadWriteExec = Read | Write | Exec,
};

struct CpuState {
    uint64_t x[31];      // x0..x30
    uint64_t sp;
    uint64_t pc;
    uint32_t nzcv;       // architectural NZCV, bits 31:28
    uint64_t v[32][2];   // v0..v31, [lo, hi]
    uint32_t fpcr;
    uint32_t fpsr;
    uint64_t tpidr_el0;
    uint64_t tpidrro_el0;
};

class CPU {
public:
    CPU();
    ~CPU();
    CPU(const CPU&) = delete;
    CPU& operator=(const CPU&) = delete;

    // A fresh vCPU (reset registers, independent events and stop request).
    // Siblings share memory and translations and may run on separate threads.
    // Returns null while the address space is busy. Any sibling can outlive its creator.
    std::unique_ptr<CPU> create_vcpu();

    // Around a host fork() that the child goes on from without exec. Other siblings may be running. Call these on the
    // forking thread, for one vCPU of each address space, outside its own runs, and nothing else on that address space
    // in between. before_fork returns false, with nothing held, if the address space stays busy for 3 seconds. After a
    // fork, also a failed one, the parent calls after_fork_parent; the child calls after_fork_child. The child keeps
    // memory (map_shared ranges stay shared) and translations. Destroy the siblings that other threads ran there, or
    // set their whole state before running them.
    bool before_fork();
    void after_fork_parent();
    void after_fork_child();

    // Guest memory: vacant page-aligned address, size rounded up to a page.
    // Stop all siblings before host memory changes. Map/protect/unmap/write
    // return false if execution is in progress.
    bool map(uint64_t addr, uint64_t size, uint8_t prot = ReadWrite);
    // MAP_SHARED alias of a regular file or memfd. Offset must be page aligned.
    // The fd can be closed on success. Pages lost to a shrinking file fault in the guest and fail read/write.
    bool map_shared(uint64_t addr, uint64_t size, int fd, uint64_t offset = 0, uint8_t prot = ReadWrite);
    // Borrow a checked range until protection, unmapping or last CPU destruction.
    // Synchronize access and invalidate executable bytes after external writes.
    const void* host_read_ptr(uint64_t addr, size_t len) const;
    void* host_write_ptr(uint64_t addr, size_t len);
    bool unmap(uint64_t addr, uint64_t size);
    bool protect(uint64_t addr, uint64_t size, uint8_t prot);
    bool write(uint64_t addr, const void* data, size_t len);
    bool read(uint64_t addr, void* out, size_t len) const;
    // Drop JIT translations for the range (zero size = all translations).
    void invalidate(uint64_t addr, uint64_t size);

    // Reset architectural state and event state (translations stay valid).
    void reset();

    // run(): execute through FrostJIT until an event or stop().
    ExitReason run();
    // run(budget): execute at most budget instructions in the reference
    // interpreter (exact count); budget == 0 is the same as run().
    ExitReason run(uint64_t budget);
    // Execute one instruction in the reference interpreter; returns None when
    // it completed without an event.
    ExitReason step();
    // Callable from another thread while run(), run(budget) or step() executes:
    // it returns Stopped soon after, also from a loop in translated code. A
    // stop() before run() starts is dropped (each run clears the request).
    void stop();
    ExitReason exit_reason() const;
    uint64_t fault_address() const;
    // imm16 for SupervisorCall, Breakpoint or Halt, otherwise zero.
    uint16_t trap_immediate() const;

    void set_pc(uint64_t pc);
    uint64_t get_pc() const;
    void set_sp(uint64_t sp);
    uint64_t get_sp() const;
    void set_x(unsigned reg, uint64_t value);  // reg 0..30
    uint64_t get_x(unsigned reg) const;
    void set_nzcv(uint32_t nzcv);
    uint32_t get_nzcv() const;
    void get_state(CpuState& state) const;
    void set_state(const CpuState& state);

    struct Impl;

private:
    explicit CPU(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace frost
