// PollPage.cpp — the attached poll pages of this process (PollPage.hpp).
#include "FrostJIT/Runtime/Dispatch/PollPage.hpp"
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <mutex>
namespace arm64emu {
namespace {
// One for each JIT that runs single-thread code. A JIT that finds no free slot compares the epoch.
constexpr size_t kMaxPages = 64;
PollPage::Slot slots[kMaxPages];
static_assert(std::atomic<PollPage*>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);
// Another thread's request never ends in a fork child.
void forget_requests_in_child() {
    for (auto& slot : slots) slot.requests.store(0, std::memory_order_relaxed);
}
} // namespace
bool PollPage::attach(uint8_t* page) {
    static std::once_flag atfork_once;
    std::call_once(atfork_once, [] { pthread_atfork(nullptr, nullptr, forget_requests_in_child); });
    if (::mprotect(page, kBytes, PROT_READ) != 0) return false;
    page_ = page;
    for (auto& slot : slots) {
        PollPage* expected = nullptr;
        if (slot.page.compare_exchange_strong(expected, this)) { slot_ = &slot; return true; }
    }
    page_ = nullptr;
    return false;
}
void PollPage::detach() {
    if (!slot_) return;
    slot_->page.store(nullptr);
    // A request that comes now passes the empty slot by, so this waits only for those that were already here.
    while (slot_->requests.load()) sched_yield();
    slot_ = nullptr;
    page_ = nullptr;
}
void PollPage::arm() {
    if (!page_ || held_.load(std::memory_order_relaxed)) return;
    armed_.store(true);
    ::mprotect(page_, kBytes, PROT_NONE);
}
void PollPage::disarm() {
    armed_.store(false);
    ::mprotect(page_, kBytes, PROT_READ);
}
void PollPage::hold() {
    arm();
    held_.store(true, std::memory_order_relaxed);
}
void PollPage::arm_all() {
    for (auto& slot : slots) {
        if (!slot.page.load(std::memory_order_relaxed)) continue;
        slot.requests.fetch_add(1);
        if (PollPage* page = slot.page.load()) page->arm();
        slot.requests.fetch_sub(1);
    }
}
} // namespace arm64emu
