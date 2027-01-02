// FrameTrace.hpp — what each frame of a profile (Shift and F9, Graphics/Display/Benchmark.hpp) was held up by, and with
// CpuProfile.hpp which code ran.
//
// While a recording runs, every guest thread notes its waits, the threads it woke and its translations in a ring of its own.
// A background thread follows each frame back from its present: what the presenting thread did last, and where it waited for
// another thread, what that one did until it woke it, and so on to the present before. Where the other thread had nothing to do
// until it was asked, the trail goes back to the one that asked. The parts add up to the frame's time.
// They are summed for normal and for slow frames apart: what slow frames have more of is what made them slow.
//
// Without a recording a guest call costs one flag test. Nothing here reads guest memory.
#pragma once
#include "System/Core/TranslationTimes.hpp"
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace arm64emu::frame_trace {

extern std::atomic<bool> g_active;
inline bool active() { return g_active.load(std::memory_order_relaxed); }

// Around a guest syscall or thunk call. `regs` are the thread's registers x0 to x5: the arguments now, the result in x0 at the end.
class Call {
public:
    Call(uint64_t number, const uint64_t* regs) { if (active()) enter(number, regs); }
    ~Call() { if (regs_) leave(); }
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;
private:
    void enter(uint64_t number, const uint64_t* regs);
    void leave();
    const uint64_t* regs_ = nullptr;
    uint64_t number_ = 0, start_ = 0, address_ = 0, operation_ = 0, second_address_ = 0;
};
// Names the thunk call the thread is in. `name` must stay valid while the process runs.
void name_call(const char* name);
// The thread just made guest thread `tid`, which doesn't run yet.
void started(int tid);
// The thread just translated a block; `times` says where the time went.
void translated(const TranslationTimes& times);

void begin();
// The same with the program's start (BIFROST_BENCHMARK_START). The thread that shows the first picture then calls first_picture, which
// returns how long that took in ns; 0: not such a profile, or not the first. It is reported apart from the frames.
void begin_with_program();
uint64_t first_picture(uint64_t to);
// Ends the recording and explains the frames that are left.
void end();
// The calling thread presented a frame that took from `from` to `to` (CLOCK_MONOTONIC, ns).
void frame(uint64_t from, uint64_t to);
// The recording so far as a JSON object; empty when no frame was explained.
std::string report();
// In the child of a host fork: it has none of the parent's other threads, and may have inherited a lock held.
void fork_child();

namespace detail {
constexpr uint64_t kBinderCall = 0x10000;  // a Wait's number for the ioctl that sends and waits for Binder messages
struct Wait {
    uint64_t start = 0, end = 0, number = 0, address = 0;
    const char* name = nullptr;  // a thunk's
    uint64_t cpu = 0;            // the thread's CPU time at its end; 0: not read
    bool timed_out = false;
};
struct Wake { uint64_t start = 0, end = 0, address = 0, moved_to = 0; int tid = 0; };
struct Start { uint64_t time = 0; int by = 0; };
struct Translation { uint64_t end = 0; TranslationPart part{}; uint64_t ns = 0; };
struct Thread { std::vector<Wait> waits; std::vector<Translation> translations; };  // both in the order they ended
struct History {
    std::map<int, Thread> threads;                         // by host thread id
    std::unordered_map<uint64_t, std::vector<Wake>> wakes;  // by futex address
    std::map<int, Start> starts;                            // by the new thread's id
};
struct Part { int tid = 0; std::string what; uint64_t ns = 0; };
// The frame's parts, the last first. A thread's parts between two changes of thread are added up by kind.
std::vector<Part> explain(const History& history, int presenter, uint64_t from, uint64_t to);
}  // namespace detail
}  // namespace arm64emu::frame_trace
