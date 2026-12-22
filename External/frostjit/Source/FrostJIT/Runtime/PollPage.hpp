// PollPage.hpp — how a request stops single-thread code that is looping.
//
// Each backward edge of single-thread code reads a page next to the code and ignores the value. A request (Preemption.hpp) takes the
// page's read permission away: the next read faults, and the fault handler goes on at the edge's own exit, to the dispatcher. An
// iteration then pays for one load; comparing the epoch, as multithreaded code does, costs a load, a compare and a branch.
//
// The dispatcher gives the permission back before it looks for requests, so one that arrives in between is either seen there or faults
// the next read. A request that loses that race can leave the page protected while armed() is false: the fault itself sets it again.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
namespace arm64emu {
class PollPage {
public:
    static constexpr size_t kBytes = 4096;
    PollPage() = default;
    PollPage(const PollPage&) = delete;
    PollPage& operator=(const PollPage&) = delete;
    ~PollPage() { detach(); }
    // `page` becomes readable and requests reach it. False: the code has to compare the epoch instead.
    bool attach(uint8_t* page);
    // No request touches the page after this returns, so it can be unmapped.
    void detach();
    const uint8_t* address() const { return page_; }
    bool contains(uintptr_t at) const { return page_ && at - reinterpret_cast<uintptr_t>(page_) < kBytes; }
    bool armed() const { return armed_.load(std::memory_order_relaxed); }
    void arm();     // async-signal-safe
    void disarm();  // the thread that runs the code, outside of it
    // For good: every loop of single-thread code that is still on a stack leaves at its next backward edge.
    void hold();
    void note_fault() { armed_.store(true, std::memory_order_relaxed); }
    static void arm_all();  // every attached page; async-signal-safe
    struct Slot {
        std::atomic<PollPage*> page{nullptr};
        std::atomic<unsigned> requests{0};  // that may be using `page`
    };
private:
    uint8_t* page_ = nullptr;
    Slot* slot_ = nullptr;
    std::atomic<bool> armed_{false}, held_{false};
};
} // namespace arm64emu
