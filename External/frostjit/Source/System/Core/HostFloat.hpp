// HostFloat.hpp — the host FP environment (MXCSR) while guest code computes.
//
// Generated code and the C++ FP helpers compute with SSE, which rounds and flushes as MXCSR says. While they run, MXCSR
// holds the guest's FPCR.RMode and FPCR.FZ. Host code (syscalls, the dispatcher, the embedding program) runs with the
// default MXCSR. A guest that keeps the default FPCR pays one test for each scope and never writes MXCSR.
#pragma once
#include "System/Core/CPU.hpp"
#include <cstdint>
namespace arm64emu {
inline unsigned read_mxcsr() { unsigned v; __asm__ volatile("stmxcsr %0" : "=m"(v)); return v; }
inline void write_mxcsr(unsigned v) { __asm__ volatile("ldmxcsr %0" : : "m"(v)); }
constexpr unsigned kMxcsrDefault = 0x1F80u;  // round to nearest, no flushing, every exception masked
constexpr unsigned kMxcsrStatus = 0x3Fu;     // bits 0-5: invalid, denormal, div-zero, overflow, underflow, inexact
constexpr unsigned kMxcsrRound = 0x6000u;    // bits 13-14: rounding control
constexpr unsigned kMxcsrFlush = 0x8040u;    // bits 15 and 6: flush results (FTZ) and operands (DAZ) to zero
constexpr uint32_t kFpcrHostBits = 7u << 22;  // FPCR.FZ and RMode, the fields MXCSR mirrors

// FPCR.RMode {nearest, +inf, -inf, zero} → MXCSR.RC {nearest, down, up, zero}.
constexpr unsigned mxcsr_rounding(unsigned rmode) {
    return ((rmode & 1) << 14) | ((rmode & 2) << 12);
}
constexpr unsigned guest_mxcsr(uint32_t fpcr) {
    return kMxcsrDefault | mxcsr_rounding(fpcr >> 22) | (fpcr & (1u << 24) ? kMxcsrFlush : 0);
}
// Around guest arithmetic entered from host code. The guest may change FPCR inside; whoever changes it there
// (HostFloatCall) also updates MXCSR.
class GuestFloatScope {
public:
    explicit GuestFloatScope(const CPU& cpu) : cpu_(cpu) {
        if (__builtin_expect(cpu.fpcr & kFpcrHostBits, 0)) write_mxcsr(guest_mxcsr(cpu.fpcr));
    }
    ~GuestFloatScope() {
        if (__builtin_expect(cpu_.fpcr & kFpcrHostBits, 0)) write_mxcsr(kMxcsrDefault);
    }
    GuestFloatScope(const GuestFloatScope&) = delete;
    GuestFloatScope& operator=(const GuestFloatScope&) = delete;
private:
    const CPU& cpu_;
};
// Around host code that generated code calls and that may run syscalls, change FPCR or run more guest code. It returns
// with MXCSR matching FPCR as it is then.
class HostFloatCall {
public:
    explicit HostFloatCall(const CPU& cpu) : cpu_(cpu) {
        if (__builtin_expect(cpu.fpcr & kFpcrHostBits, 0)) write_mxcsr(kMxcsrDefault);
    }
    ~HostFloatCall() {
        if (__builtin_expect(cpu_.fpcr & kFpcrHostBits, 0)) write_mxcsr(guest_mxcsr(cpu_.fpcr));
    }
    HostFloatCall(const HostFloatCall&) = delete;
    HostFloatCall& operator=(const HostFloatCall&) = delete;
private:
    const CPU& cpu_;
};
} // namespace arm64emu
