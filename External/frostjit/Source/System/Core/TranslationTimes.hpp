// TranslationTimes.hpp — where the time of one translation goes: what the thread waited for, and what is left for the work.
//
// FrostJIT::TranslationClock points `translation_times` at its own table while a translation is timed (HostHooks.hpp says when).
// A place that can hold a translation up puts a TranslationWait around the wait, or takes its lock with lock_for_translation.
// Otherwise the pointer is null and each of them costs one test, on the path that waits.
#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace arm64emu {

enum class TranslationPart : uint8_t {
    Work,         // it translated, or loaded saved code
    Turn,         // waited for a compiler, for the thread that translates the same block, or to publish
    Table,        // for the table of translated blocks or the code cache's leases, in the middle of it
    GuestMemory,  // for the lock of the guest's memory map
    SavedCode,    // for a lock of the disk cache
    SavedFile,    // read the disk cache's file
    Kernel,       // the processor ran the kernel for it: page faults and system calls
    Unknown,      // the thread didn't run, and none of the above says why
    Count
};
using TranslationTimes = std::array<uint64_t, static_cast<size_t>(TranslationPart::Count)>;  // ns

inline constinit thread_local TranslationTimes* translation_times = nullptr;

// Only the outermost one counts, so no time is in two parts.
class TranslationWait {
public:
    explicit TranslationWait(TranslationPart part) : times_(std::exchange(translation_times, nullptr)), part_(part) {
        if (times_) start_ = std::chrono::steady_clock::now();
    }
    ~TranslationWait() {
        if (!times_) return;
        (*times_)[static_cast<size_t>(part_)] += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count());
        translation_times = times_;
    }
    TranslationWait(const TranslationWait&) = delete;
    TranslationWait& operator=(const TranslationWait&) = delete;
private:
    TranslationTimes* times_;
    TranslationPart part_;
    std::chrono::steady_clock::time_point start_;
};

// Lock is std::unique_lock or std::shared_lock.
template <class Lock> Lock lock_for_translation(typename Lock::mutex_type& mutex, TranslationPart part) {
    Lock lock(mutex, std::try_to_lock);
    if (!lock) {
        const TranslationWait wait(part);
        lock.lock();
    }
    return lock;
}

}  // namespace arm64emu
