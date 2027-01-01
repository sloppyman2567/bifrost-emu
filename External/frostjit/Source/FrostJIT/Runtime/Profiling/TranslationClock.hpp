// TranslationClock.hpp — splits one translation into what it waited for and the work (TranslationTimes.hpp) and hands that to
// the host, when it wants them (wait_prof_times_translations and wait_prof_note_translation, HostHooks.hpp). Bifrost does for
// BIFROST_PROF's waiting report (System/Core/WaitProfile.hpp) and for a profile of a game (System/Core/FrameTrace.hpp).
#pragma once
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/TranslationTimes.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <sys/resource.h>

namespace arm64emu {

class FrostJIT::TranslationClock {
public:
    using Time = std::chrono::steady_clock::time_point;
    static uint64_t elapsed_ns(Time start) {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count());
    }
    TranslationClock() : on_(wait_prof_times_translations()) {
        if (!on_) return;
        before_ = translation_times;
        translation_times = &times_;
        used_ = Processor::now();
        start_ = std::chrono::steady_clock::now();
    }
    ~TranslationClock() {
        if (!on_) return;
        uint64_t left = elapsed_ns(start_);
        for (const uint64_t waited : times_) left -= std::min(left, waited);
        // The processor's share is known to the microsecond, and the kernel's part of it roughly: a short translation is all work.
        if (left >= kSplitFrom) {
            const Processor now = Processor::now();
            const uint64_t ran = std::min(left, now.all - used_.all), kernel = std::min(ran, now.kernel - used_.kernel);
            part(TranslationPart::Unknown) = left - ran;
            part(TranslationPart::Kernel) = kernel;
            left = ran - kernel;
        }
        part(TranslationPart::Work) = left;
        translation_times = before_;
        wait_prof_note_translation(times_);
    }
    template <class Lock> void wait(Lock&& lock) {
        const TranslationWait turn(TranslationPart::Turn);
        lock();
    }
private:
    static constexpr uint64_t kSplitFrom = 200000;  // ns
    struct Processor {  // the thread's processor time, ns
        uint64_t all = 0, kernel = 0;
        static Processor now() {
            rusage usage{};
            ::getrusage(RUSAGE_THREAD, &usage);
            const auto ns = [](const timeval& t) { return static_cast<uint64_t>(t.tv_sec) * 1000000000 + static_cast<uint64_t>(t.tv_usec) * 1000; };
            return {ns(usage.ru_utime) + ns(usage.ru_stime), ns(usage.ru_stime)};
        }
    };
    uint64_t& part(TranslationPart which) { return times_[static_cast<size_t>(which)]; }
    const bool on_;
    Time start_;
    Processor used_;
    TranslationTimes times_{};
    TranslationTimes* before_ = nullptr;
};

}  // namespace arm64emu
