// WaitMask.hpp — the signal mask a waiting call brings along (rt_sigsuspend, ppoll, pselect6, epoll_pwait).
//
// It is in force until the call returns. A handler that ends the wait runs under it (with its own sa_mask), and the
// handler's return restores the mask from before the call (Linux set_user_sigmask, sigmask_to_save).
#pragma once
#include "System/Core/CPU.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Core/Signals.hpp"
#include "System/Memory/Memory.hpp"
#include <cerrno>
namespace arm64emu {
// A pending signal that may have just become deliverable (rt_sigreturn, rt_sigprocmask, a WaitMask) is
// delivered now, as Linux does on the way back to user space: first this thread's queue, which keeps the
// siginfo of a rt_tgsigqueueinfo or a cross-thread tgkill, then its bitmask and the process-wide set.
inline bool deliver_unblocked_pending(Emulator& emu, CPU& cpu) {
    if (cpu.has_pending_signals() && emu.drain_pending_signals(cpu)) return true;
    return (cpu.sigpending.load() | emu.shared_sigpending()) != 0 &&
           deliver_pending_signals(emu, cpu, emu.signals()) > 0;
}
class WaitMask {
public:
    explicit WaitMask(CPU& cpu) : cpu_(cpu) {}
    ~WaitMask() {
        if (!set_ || !cpu_.sigsuspend_active) return;  // a handler runs: its frame has the old mask
        cpu_.sigsuspend_active = false;
        cpu_.sigmask = cpu_.sigsuspend_saved_mask;
    }
    WaitMask(const WaitMask&) = delete;
    WaitMask& operator=(const WaitMask&) = delete;
    void set(uint64_t mask) {
        set_ = true;
        cpu_.sigsuspend_saved_mask = cpu_.sigmask;
        cpu_.sigsuspend_active = true;
        cpu_.sigmask = mask & ~((1ULL << (BIFROST_SIGKILL - 1)) | (1ULL << (BIFROST_SIGSTOP - 1)));
    }
    // The mask argument of a call: none when `address` is 0. Returns 0 or an errno value.
    int set_from(Memory& mem, uint64_t address, uint64_t size) {
        if (!address) return 0;
        if (size != 8) return EINVAL;
        try { set(mem.load<uint64_t>(address)); } catch (...) { return EFAULT; }
        return 0;
    }
    // Whether the mask lets in a signal that was already pending. It ends a wait that would find nothing ready.
    bool lets_in(Emulator& emu) const {
        return set_ && (cpu_.has_unblocked_pending_signals() || (emu.shared_sigpending() & ~cpu_.sigmask.load()));
    }
private:
    CPU& cpu_;
    bool set_ = false;
};
} // namespace arm64emu
