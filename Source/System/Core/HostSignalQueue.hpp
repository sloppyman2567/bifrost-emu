// HostSignalQueue.hpp — signals the host sent this process, between the handler that receives them and the guest thread
// that takes them (Emulator::drain_host_signals).
#pragma once
#include "System/Core/CPU.hpp"
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace arm64emu {

struct HostSignal {
    CPU::PendingSig signal{};
    int thread = 0;  // tgkill(2) from another process: the thread it was sent to. 0: for the process
};

// Every host thread can be in a handler at once, and every guest thread takes signals. Handlers may not lock or allocate, so it is
// all atomics. As on Linux, an ordinary signal that already waits is not queued again (signal(7)), and so none is ever dropped.
class HostSignalQueue {
public:
    static constexpr size_t CAPACITY = 4096;  // power of two; a signal handler fills it, so it cannot grow
    // False when a real-time signal found no room. Linux has such a limit too (RLIMIT_SIGPENDING), a higher one.
    bool push(const HostSignal& sent) {
        const CPU::PendingSig& signal = sent.signal;
        // The children of a host library end with SIGCHLD as well, and the reader tells them apart by pid: keep each one.
        // With no room left, the guest finds one waiting anyway.
        if (signal.signo == CHILD) { (void)children_.push(sent); return true; }
        // One for a thread doesn't stand in for the same signal to another thread, so each gets a place, if there is one.
        if (signal.signo >= FIRST_REALTIME) return realtime_.push(sent);
        if (sent.thread && realtime_.push(sent)) return true;
        const uint32_t bit = 1u << signal.signo;
        if (taken_.fetch_or(bit, std::memory_order_acquire) & bit) return true;
        ordinary_[signal.signo] = sent;
        ready_.fetch_or(bit, std::memory_order_release);
        return true;
    }
    // Takes one signal, the ordinary ones first and by number, as Linux does. False when none waits.
    bool pop(HostSignal& out) {
        while (const uint32_t ready = ready_.load(std::memory_order_acquire)) {
            const uint32_t bit = ready & -ready;
            if (!(ready_.fetch_and(~bit, std::memory_order_acq_rel) & bit)) continue;  // another thread took it
            out = ordinary_[std::countr_zero(bit)];
            taken_.fetch_and(~bit, std::memory_order_release);
            return true;
        }
        return children_.pop(out) || realtime_.pop(out);
    }
    // For a forked child, which has none of its parent's signals waiting. Another thread's handler may have been halfway through a
    // push, so everything starts again. The caller blocks signals: one sent to the child already must wait in the kernel.
    void reset_in_fork_child() {
        taken_.store(0, std::memory_order_relaxed);
        ready_.store(0, std::memory_order_relaxed);
        children_.reset();
        realtime_.reset();
    }

private:
    static constexpr int CHILD = 17, FIRST_REALTIME = 32;
    // A bounded queue without locks (Vyukov). Each cell carries a sequence number: a writer publishes it after filling the
    // cell, and a reader takes only a published one.
    class Ring {
    public:
        Ring() { reset(); }
        void reset() {
            for (size_t i = 0; i < CAPACITY; ++i) cells_[i].seq.store(i, std::memory_order_relaxed);
            head_.store(0, std::memory_order_relaxed);
            tail_.store(0, std::memory_order_relaxed);
        }
        bool push(const HostSignal& signal) {
            size_t pos = tail_.load(std::memory_order_relaxed);
            for (;;) {
                Cell& cell = cells_[pos & (CAPACITY - 1)];
                const auto diff = static_cast<ptrdiff_t>(cell.seq.load(std::memory_order_acquire) - pos);
                if (diff < 0) return false;
                if (diff > 0) { pos = tail_.load(std::memory_order_relaxed); continue; }
                if (!tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) continue;
                cell.signal = signal;
                cell.seq.store(pos + 1, std::memory_order_release);
                return true;
            }
        }
        bool pop(HostSignal& out) {
            size_t pos = head_.load(std::memory_order_relaxed);
            for (;;) {
                Cell& cell = cells_[pos & (CAPACITY - 1)];
                const auto diff = static_cast<ptrdiff_t>(cell.seq.load(std::memory_order_acquire) - (pos + 1));
                if (diff < 0) return false;
                if (diff > 0) { pos = head_.load(std::memory_order_relaxed); continue; }
                if (!head_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) continue;
                out = cell.signal;
                cell.seq.store(pos + CAPACITY, std::memory_order_release);
                return true;
            }
        }

    private:
        struct Cell { std::atomic<size_t> seq{0}; HostSignal signal{}; };
        std::array<Cell, CAPACITY> cells_;
        std::atomic<size_t> head_{0}, tail_{0};
    };
    std::atomic<uint32_t> taken_{0}, ready_{0};  // bit N is signal N: its place is in use, and may be read
    std::array<HostSignal, FIRST_REALTIME> ordinary_{};
    Ring children_, realtime_;
};

}  // namespace arm64emu
