// FrameTrace.cpp — see FrameTrace.hpp.
#include "System/Core/FrameTrace.hpp"
#include "System/Core/CpuProfile.hpp"
#include "System/Syscalls/SyscallNames.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <csignal>
#include <ctime>
#include <fstream>
#include <mutex>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace arm64emu::frame_trace {
std::atomic<bool> g_active{false};

namespace {
using namespace detail;
constexpr uint64_t kFutex = 98, kIoctl = 29, kThunk = 0x1000;
constexpr uint32_t kBinderWriteRead = 0xc0306201;  // BINDER_WRITE_READ
constexpr uint64_t kShortest = 20000;      // ns: a shorter wait counts as running
constexpr uint64_t kCpuClockFrom = 50000;  // the thread's CPU clock takes half a microsecond to read, so only after a wait this long
constexpr uint64_t kSettled = 250000000;   // a frame is explained this long after its present, when the calls around it have ended
constexpr auto kInterval = std::chrono::milliseconds(200);
constexpr auto kStartInterval = std::chrono::milliseconds(50);  // until the first picture: new threads are sampled from the next round on
constexpr uint64_t kSlowAtFirst = 100000000;  // ns: slow while there are too few frames to compare with
constexpr size_t kMostEvents = 1000000;  // kept for frames not explained yet: a long freeze must not grow without end
constexpr size_t kSlowestKept = 20;

uint64_t clock_ns(clockid_t clock) {
    timespec t{};
    ::clock_gettime(clock, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}
uint64_t now_ns() { return clock_ns(CLOCK_MONOTONIC); }

enum class Kind : uint64_t { Wait, TimedOut, Wake, Translation, Start };
constexpr size_t kWords = 7;
using Event = std::array<uint64_t, kWords>;  // kind, start, end, then by kind

// One thread writes, the collector reads. A slot that was overwritten while it was read is thrown away.
struct Ring {
    static constexpr uint64_t kSlots = 4096;
    std::atomic<uint64_t> head{0};
    std::atomic<bool> ended{false};  // its thread is gone
    int tid = 0;
    uint64_t taken = 0;  // the collector's
    std::array<std::array<std::atomic<uint64_t>, kWords>, kSlots> slots{};

    void push(const Event& event) {
        const uint64_t at = head.load(std::memory_order_relaxed);
        auto& slot = slots[at % kSlots];
        std::atomic_thread_fence(std::memory_order_release);
        for (size_t i = 0; i < kWords; ++i) slot[i].store(event[i], std::memory_order_relaxed);
        head.store(at + 1, std::memory_order_release);
    }
    template <class Take> uint64_t collect(Take&& take) {  // returns how many were lost
        const uint64_t end = head.load(std::memory_order_acquire);
        uint64_t from = std::max(taken, end > kSlots ? end - kSlots : 0);
        std::vector<Event> copy(end - from);
        for (uint64_t at = from; at < end; ++at)
            for (size_t i = 0; i < kWords; ++i) copy[at - from][i] = slots[at % kSlots][i].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t written = head.load(std::memory_order_relaxed);  // slot `written` may be half written by now
        const uint64_t whole = std::min(end, std::max(from, written + 1 > kSlots ? written + 1 - kSlots : 0));
        for (uint64_t at = whole; at < end; ++at) take(copy[at - from]);
        const uint64_t lost = whole - taken;
        taken = end;
        return lost;
    }
};

struct Frame { int tid; uint64_t from, to; bool first_picture = false; };
struct Sum { uint64_t normal = 0, slow = 0; };
struct Slow { uint64_t from, at, length; std::vector<std::pair<std::string, Part>> parts; };

struct Recorder {
    std::mutex rings_mutex;  // the lists of rings
    std::vector<Ring*> rings, spare;
    std::mutex frames_mutex;
    std::vector<Frame> frames;  // not explained yet
    std::mutex mutex;           // everything below; taken before the other two
    History history;
    std::map<int, std::string> names;
    std::map<std::pair<std::string, std::string>, Sum> sums;  // by thread name and part
    std::vector<Slow> slowest;
    Slow start{};  // the program's start until the first picture; length 0: not recorded
    std::vector<uint64_t> recent;  // the latest frames' lengths, a ring
    size_t recent_next = 0;
    CpuProfile cpu;
    std::vector<CpuProfile::Row> code;  // filled in when the recording ends
    uint64_t begun = 0, normal_frames = 0, slow_frames = 0, lost = 0;
    // The collector's thread. `control` is held while it starts or ends.
    std::mutex control, wake_mutex;
    std::condition_variable wake;
    bool stop = false;
    std::atomic<uint64_t> program_start{0};  // until the first picture, in a profile that began with the program
    std::thread collector;
};
// Never destroyed: guest threads can outlive the statics at exit.
std::atomic<Recorder*> g_recorder{nullptr};
Recorder& recorder() {
    Recorder* r = g_recorder.load(std::memory_order_acquire);
    if (r) return *r;
    auto* fresh = new Recorder;
    if (g_recorder.compare_exchange_strong(r, fresh, std::memory_order_acq_rel)) return *fresh;
    delete fresh;
    return *r;
}

struct Local {
    Ring* ring = nullptr;
    unsigned depth = 0;
    const char* name = nullptr;
    TranslationTimes translation{};  // short ones, added up
    ~Local() { if (ring) ring->ended.store(true, std::memory_order_release); }
};
Local& local() {
    thread_local Local l;
    return l;
}
void push(Local& l, const Event& event) {
    if (!l.ring) {
        Recorder& r = recorder();
        std::lock_guard<std::mutex> lock(r.rings_mutex);
        if (r.spare.empty()) l.ring = new Ring;
        else { l.ring = r.spare.back(); r.spare.pop_back(); }
        l.ring->tid = static_cast<int>(::gettid());
        r.rings.push_back(l.ring);
    }
    l.ring->push(event);
}

bool blocks(const Wait& wait) {  // no CPU time passes in it; any other call may work, wait or both
    switch (wait.number) {
        case kBinderCall: case kFutex: case 73: case 72: case 22: case 441: case 260: case 95: case 137: case 101: case 115: return true;
        default: return false;
    }
}
std::string describe(const Wait& wait) {
    if (wait.number == kThunk) return std::string("in ") + (wait.name ? wait.name : "a graphics or sound call");
    if (wait.number == kFutex) return wait.timed_out ? "waiting until a set time" : "waiting, not seen for whom";
    if (wait.number == 101 || wait.number == 115) return "sleeping";
    if (wait.number == kBinderCall) return "waiting for a Binder message";
    const char* name = aarch64_syscall_name(wait.number);
    return std::string(blocks(wait) ? "waiting in " : "in ") + (name ? name : "syscall " + std::to_string(wait.number));
}

// The share of the time between `wait` number `next` and the one before it that its thread ran nothing, though it was in no call
// that explains it: another program had the processor, or memory came from the disk. Calls that may have waited count as if they
// used no CPU, so this is the least it can be.
double off_processor(const Thread& thread, size_t next) {
    size_t last = next;
    while (last < thread.waits.size() && !thread.waits[last].cpu) ++last;
    if (last == thread.waits.size()) return 0;
    size_t first = next;
    while (first > 0 && !thread.waits[first - 1].cpu) --first;
    if (first == 0) return 0;
    const Wait& before = thread.waits[first - 1];
    uint64_t in_calls = 0;
    for (size_t i = first; i <= last; ++i) in_calls += thread.waits[i].end - thread.waits[i].start;
    const double outside = static_cast<double>(thread.waits[last].end - before.end) - static_cast<double>(in_calls);
    const double used = static_cast<double>(thread.waits[last].cpu - before.cpu);
    return outside > 0 ? std::clamp((outside - used) / outside, 0.0, 1.0) : 0;
}

constexpr std::array<const char*, static_cast<size_t>(TranslationPart::Count)> kTranslationNames = {
    "translating code", "waiting to translate code", "translating: waiting for the code table", "translating: waiting for the memory map",
    "translating: waiting for the saved code", "translating: reading the saved code", "translating: in the kernel",
    "translating: stopped, not seen why"};

void add(std::vector<Part>& parts, int tid, std::string what, uint64_t ns) {
    if (!ns) return;
    for (size_t i = parts.size(); i > 0 && parts[i - 1].tid == tid; --i)  // the thread's stretch: its kinds are added up
        if (parts[i - 1].what == what) { parts[i - 1].ns += ns; return; }
    parts.push_back({tid, std::move(what), ns});
}
void add_running(std::vector<Part>& parts, int tid, const Thread* thread, size_t next, uint64_t from, uint64_t to) {
    uint64_t left = to - from;
    TranslationTimes translation{};
    if (thread) {
        const auto& all = thread->translations;
        for (auto it = std::upper_bound(all.begin(), all.end(), from, [](uint64_t t, const Translation& x) { return t < x.end; });
             it != all.end() && it->end <= to; ++it) {
            translation[static_cast<size_t>(it->part)] += it->ns;
        }
        uint64_t stopped = 0;
        for (size_t i = 0; i < translation.size(); ++i) {
            translation[i] = std::min(translation[i], left);
            left -= translation[i];
            const auto part = static_cast<TranslationPart>(i);
            if (part != TranslationPart::Work && part != TranslationPart::Kernel) stopped += translation[i];
        }
        const auto off = static_cast<uint64_t>(off_processor(*thread, next) * static_cast<double>(to - from));
        const uint64_t idle = std::min(off > stopped ? off - stopped : 0, left);
        left -= idle;
        add(parts, tid, "off the processor", idle);
    }
    add(parts, tid, "running", left);
    for (size_t i = 0; i < translation.size(); ++i) add(parts, tid, kTranslationNames[i], translation[i]);
}

// The wake that ended `wait`: the latest one on its address, or on the one its waiters were moved to.
const Wake* waker(const History& history, const Wait& wait, int tid) {
    const Wake* found = nullptr;
    const auto look = [&](uint64_t address, uint64_t after, auto& self, int moves) -> void {
        const auto at = history.wakes.find(address);
        if (at == history.wakes.end()) return;
        for (const Wake& wake : at->second) {
            if (wake.tid == tid || wake.start >= wait.end || wake.end < after) continue;
            if (!found || wake.start > found->start) found = &wake;
            if (wake.moved_to && moves) self(wake.moved_to, wake.start, self, moves - 1);
        }
    };
    look(wait.address, wait.start, look, 1);
    return found;
}
}  // namespace

std::vector<Part> detail::explain(const History& history, int tid, uint64_t from, uint64_t to) {
    std::vector<Part> parts;
    struct Waiting { int tid; uint64_t since; };
    std::vector<Waiting> waiting;  // the threads the trail left for the one that woke them
    for (unsigned steps = 0; to > from && steps < 100000; ++steps) {
        const auto found = history.threads.find(tid);
        const Thread* thread = found == history.threads.end() ? nullptr : &found->second;
        size_t next = 0;  // the first wait that starts at `to` or later
        if (thread)
            next = static_cast<size_t>(std::lower_bound(thread->waits.begin(), thread->waits.end(), to,
                                                        [](const Wait& w, uint64_t t) { return w.start < t; }) - thread->waits.begin());
        if (!next) {
            const auto start = history.starts.find(tid);
            if (start == history.starts.end() || start->second.time <= from || start->second.time >= to) {
                add_running(parts, tid, thread, next, from, to);
                break;
            }
            add_running(parts, tid, thread, next, start->second.time, to);
            to = start->second.time;  // before it there was no such thread: on with the one that made it
            tid = start->second.by;
            continue;
        }
        const Wait& wait = thread->waits[next - 1];
        if (wait.end < to) {
            const uint64_t start = std::max(wait.end, from);
            add_running(parts, tid, thread, next, start, to);
            to = start;
            continue;
        }
        const Wake* wake = wait.number == kFutex && !wait.timed_out ? waker(history, wait, tid) : nullptr;
        if (wake && wake->start < to) {
            add(parts, tid, "waking up", to - std::max(wake->start, from));
            to = wake->start;
            waiting.push_back({tid, wait.start});
            tid = wake->tid;
            continue;
        }
        // Nobody was seen ending this wait. Before the other thread began to wait for this one, this one's idle time held nothing
        // up: a pool's thread can have slept for seconds. What the other did until then did.
        const bool back = !waiting.empty() && blocks(wait) && waiting.back().since > wait.start;
        const uint64_t start = back ? std::min(waiting.back().since, to) : wait.start;
        add(parts, tid, describe(wait), to - std::max(start, from));
        to = start;
        if (back) {
            tid = waiting.back().tid;
            waiting.pop_back();
        }
    }
    return parts;
}

namespace {
const std::string& thread_name(Recorder& r, int tid) {
    std::string& name = r.names[tid];
    if (name.empty()) {
        std::ifstream file("/proc/self/task/" + std::to_string(tid) + "/comm");
        if (!std::getline(file, name) || name.empty()) name = "a thread that ended";
    }
    return name;
}
// A new thread has its maker's name until it takes its own.
void read_name_again(Recorder& r, int tid) {
    std::ifstream file("/proc/self/task/" + std::to_string(tid) + "/comm");
    if (std::string name; std::getline(file, name) && !name.empty()) r.names[tid] = std::move(name);
}

void collect(Recorder& r) {
    std::vector<Ring*> rings;
    { std::lock_guard<std::mutex> lock(r.rings_mutex); rings = r.rings; }
    const bool starting = r.program_start.load(std::memory_order_relaxed);
    for (Ring* ring : rings) {
        const bool ended = ring->ended.load(std::memory_order_acquire);
        Thread* thread = nullptr;
        r.lost += ring->collect([&](const Event& e) {
            if (e[2] < r.begun) return;
            if (!thread) {
                thread = &r.history.threads[ring->tid];
                if (starting) read_name_again(r, ring->tid);
                thread_name(r, ring->tid);
            }
            switch (static_cast<Kind>(e[0])) {
                case Kind::Wait: case Kind::TimedOut:
                    thread->waits.push_back({e[1], e[2], e[3], e[4], reinterpret_cast<const char*>(e[5]), e[6],
                                             static_cast<Kind>(e[0]) == Kind::TimedOut});
                    break;
                case Kind::Wake: r.history.wakes[e[3]].push_back({e[1], e[2], e[3], e[4], ring->tid}); break;
                case Kind::Translation: thread->translations.push_back({e[2], static_cast<TranslationPart>(e[3]), e[4]}); break;
                case Kind::Start: r.history.starts[static_cast<int>(e[3])] = {e[1], ring->tid}; break;
            }
        });
        if (!ended) continue;
        std::lock_guard<std::mutex> lock(r.rings_mutex);
        std::erase(r.rings, ring);
        ring->head = 0; ring->taken = 0; ring->ended = false;
        r.spare.push_back(ring);
    }
}

// Forgets what ended before `time`; the last wait before it stays, for the CPU time it was read with.
void forget_before(History& history, uint64_t time) {
    for (auto& [tid, thread] : history.threads) {
        auto& waits = thread.waits;
        auto keep = std::find_if(waits.begin(), waits.end(), [&](const Wait& w) { return w.end >= time; });
        while (keep != waits.begin()) if ((--keep)->cpu) break;
        waits.erase(waits.begin(), keep);
        std::erase_if(thread.translations, [&](const Translation& t) { return t.end < time; });
    }
    for (auto it = history.wakes.begin(); it != history.wakes.end();) {
        std::erase_if(it->second, [&](const Wake& w) { return w.end < time; });
        it = it->second.empty() ? history.wakes.erase(it) : std::next(it);
    }
    std::erase_if(history.starts, [&](const auto& s) { return s.second.time < time; });
}
size_t events(const History& history) {
    size_t count = 0;
    for (const auto& [tid, thread] : history.threads) count += thread.waits.size() + thread.translations.size();
    for (const auto& [address, wakes] : history.wakes) count += wakes.size();
    return count;
}

// Half as long again as the middle one of the latest 120 frames: a game at 30 FPS has no slow frame just for being at 30.
bool is_slow(Recorder& r, uint64_t length) {
    constexpr size_t kRecent = 120, kEnough = 10;
    bool slow = length > kSlowAtFirst;
    if (r.recent.size() >= kEnough) {
        std::vector<uint64_t> sorted = r.recent;
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<long>(sorted.size() / 2), sorted.end());
        slow = length * 2 > sorted[sorted.size() / 2] * 3;
    }
    if (r.recent.size() < kRecent) r.recent.push_back(length);
    else r.recent[r.recent_next++ % kRecent] = length;
    return slow;
}

// With `mutex` held.
void explain_frames(Recorder& r, bool all) {
    collect(r);
    r.cpu.collect();
    const uint64_t settled = now_ns() - kSettled;
    std::vector<Frame> ready;
    uint64_t oldest = settled;
    {
        std::lock_guard<std::mutex> lock(r.frames_mutex);
        const auto later = std::find_if(r.frames.begin(), r.frames.end(), [&](const Frame& f) { return !all && f.to > settled; });
        ready.assign(r.frames.begin(), later);
        r.frames.erase(r.frames.begin(), later);
        if (!r.frames.empty()) oldest = std::min(oldest, r.frames.front().from);
        else if (!ready.empty()) oldest = std::min(oldest, ready.back().to);
        else return;  // no frame since the last one: the next may have begun long ago
    }
    std::vector<std::pair<uint64_t, uint64_t>> slow_ones;
    std::pair<uint64_t, uint64_t> start{};
    for (const Frame& f : ready) {
        const uint64_t length = f.to - f.from;
        if (f.first_picture) {
            start = {f.from, f.to};
            r.start = {f.from, 0, length, {}};
            for (Part& part : explain(r.history, f.tid, f.from, f.to)) r.start.parts.emplace_back(thread_name(r, part.tid), std::move(part));
            continue;
        }
        const bool slow = is_slow(r, length);
        ++(slow ? r.slow_frames : r.normal_frames);
        if (slow) slow_ones.emplace_back(f.from, f.to);
        std::vector<Part> parts = explain(r.history, f.tid, f.from, f.to);
        for (const Part& part : parts) {
            Sum& sum = r.sums[{thread_name(r, part.tid), part.what}];
            (slow ? sum.slow : sum.normal) += part.ns;
        }
        if (!slow || (r.slowest.size() == kSlowestKept && r.slowest.back().length >= length)) continue;
        Slow entry{f.from, f.to > r.begun ? f.to - r.begun : 0, length, {}};
        for (Part& part : parts) entry.parts.emplace_back(thread_name(r, part.tid), std::move(part));
        r.slowest.insert(std::find_if(r.slowest.begin(), r.slowest.end(), [&](const Slow& s) { return s.length < length; }), std::move(entry));
        if (r.slowest.size() > kSlowestKept) r.slowest.pop_back();
    }
    forget_before(r.history, oldest);
    if (!ready.empty()) r.cpu.settle(ready.back().to, slow_ones, start);
}

void run_collector(Recorder& r) {
    std::unique_lock<std::mutex> waiting(r.wake_mutex);
    while (!r.wake.wait_for(waiting, r.program_start.load(std::memory_order_relaxed) ? kStartInterval : kInterval, [&] { return r.stop; })) {
        std::lock_guard<std::mutex> lock(r.mutex);
        explain_frames(r, false);
        if (const size_t count = events(r.history); count > kMostEvents) {
            forget_before(r.history, now_ns() - 1000000000ull);
            r.lost += count - events(r.history);
        }
    }
}

std::string json_quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return out + '"';
}
std::string ms(uint64_t ns, uint64_t over = 1) {
    char text[48];
    std::snprintf(text, sizeof(text), "%.3f", over ? static_cast<double>(ns) / 1e6 / static_cast<double>(over) : 0.0);
    return text;
}
}  // namespace

void Call::enter(uint64_t number, const uint64_t* regs) {
    Local& l = local();
    if (l.depth++ == 0) l.name = nullptr;
    regs_ = regs;
    number_ = number;
    address_ = regs[0];
    operation_ = regs[1];
    second_address_ = regs[4];
    start_ = now_ns();
}
void Call::leave() {
    Local& l = local();
    const uint64_t end = now_ns();
    const auto result = static_cast<int64_t>(regs_[0]);
    const bool outermost = --l.depth == 0;
    if (number_ == kFutex) {
        // Without FUTEX_PRIVATE_FLAG and FUTEX_CLOCK_REALTIME: WAKE, REQUEUE, CMP_REQUEUE, WAKE_OP and WAKE_BITSET.
        const uint64_t operation = operation_ & 0x7f;
        const bool moves = operation == 3 || operation == 4;
        if (moves || operation == 1 || operation == 5 || operation == 10) {
            if (result > 0 && result <= INT_MAX)
                push(l, {static_cast<uint64_t>(Kind::Wake), start_, end, address_, moves ? second_address_ : 0, 0, 0});
            return;
        }
    }
    if (!outermost || end - start_ < kShortest) return;
    const bool timed_out = number_ == kFutex && result == -ETIMEDOUT;
    const uint64_t number = number_ == kIoctl && static_cast<uint32_t>(operation_) == kBinderWriteRead ? detail::kBinderCall : number_;
    push(l, {static_cast<uint64_t>(timed_out ? Kind::TimedOut : Kind::Wait), start_, end, number, address_,
             number_ == kThunk ? reinterpret_cast<uint64_t>(l.name) : 0, end - start_ >= kCpuClockFrom ? clock_ns(CLOCK_THREAD_CPUTIME_ID) : 0});
}
void name_call(const char* name) {
    if (!active()) return;
    Local& l = local();
    if (l.depth == 1) l.name = name;
}
void translated(const TranslationTimes& times) {
    if (!active()) return;
    Local& l = local();
    uint64_t all = 0;
    for (size_t i = 0; i < times.size(); ++i) all += l.translation[i] += times[i];
    if (all < kShortest) return;
    const uint64_t now = now_ns();
    for (size_t i = 0; i < times.size(); ++i)
        if (l.translation[i]) push(l, {static_cast<uint64_t>(Kind::Translation), now, now, i, l.translation[i], 0, 0});
    l.translation = {};
}

void started(int tid) {
    if (!active()) return;
    const uint64_t now = now_ns();
    push(local(), {static_cast<uint64_t>(Kind::Start), now, now, static_cast<uint64_t>(tid), 0, 0, 0});
}

namespace {
void begin(bool with_program) {
    Recorder& r = recorder();
    std::lock_guard<std::mutex> control(r.control);
    if (r.collector.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(r.mutex);
        { std::lock_guard<std::mutex> frames(r.frames_mutex); r.frames.clear(); }
        r.history = {};
        r.names.clear(); r.sums.clear(); r.slowest.clear(); r.recent.clear();
        r.start = {};
        r.recent_next = 0;
        r.begun = now_ns();
        collect(r);  // drops what an earlier recording left in the rings
        r.normal_frames = r.slow_frames = r.lost = 0;
        r.code.clear();
        r.cpu.begin();
        r.program_start.store(with_program ? r.begun : 0, std::memory_order_relaxed);
    }
    r.stop = false;
    // Signals sent to the process are for the guest's threads.
    sigset_t every, previous;
    sigfillset(&every);
    ::pthread_sigmask(SIG_SETMASK, &every, &previous);
    try {
        r.collector = std::thread([&r] { ::pthread_setname_np(::pthread_self(), "frame-trace"); run_collector(r); });
        g_active.store(true, std::memory_order_release);
    } catch (const std::system_error&) {
        // No thread to spare: the recording goes without this.
    }
    ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}
}  // namespace
void begin() { begin(false); }
void begin_with_program() { begin(true); }
void end() {
    Recorder& r = recorder();
    std::lock_guard<std::mutex> control(r.control);
    if (!r.collector.joinable()) return;
    g_active.store(false, std::memory_order_release);
    { std::lock_guard<std::mutex> lock(r.wake_mutex); r.stop = true; }
    r.wake.notify_all();
    r.collector.join();
    std::lock_guard<std::mutex> lock(r.mutex);
    explain_frames(r, true);
    r.history = {};
    r.code = r.cpu.end();
    r.program_start.store(0, std::memory_order_relaxed);
    for (const CpuProfile::Row& row : r.code) thread_name(r, row.tid);
}
void frame(uint64_t from, uint64_t to) {
    if (!active() || to <= from) return;
    Recorder& r = recorder();
    std::lock_guard<std::mutex> lock(r.frames_mutex);
    r.frames.push_back({static_cast<int>(::gettid()), from, to});
}

uint64_t first_picture(uint64_t to) {
    if (!active()) return 0;
    Recorder& r = recorder();
    const uint64_t from = r.program_start.exchange(0, std::memory_order_relaxed);
    if (!from || to <= from) return 0;
    std::lock_guard<std::mutex> lock(r.frames_mutex);
    r.frames.push_back({static_cast<int>(::gettid()), from, to, true});
    return to - from;
}

namespace {
// In the order they happened.
std::string parts_json(const std::vector<std::pair<std::string, Part>>& parts) {
    std::string out = "[";
    for (auto part = parts.rbegin(); part != parts.rend(); ++part) {
        if (part->second.ns < 100000) continue;
        out += std::string(out.size() > 1 ? ", " : "") + "[" + json_quoted(part->first) + ", " + json_quoted(part->second.what) + ", " + ms(part->second.ns) + "]";
    }
    return out + "]";
}
std::string code_json(Recorder& r, const std::vector<CpuProfile::Row>& ran, size_t most) {
    std::string out = "[";
    for (size_t i = 0; i < ran.size() && i < most; ++i)
        out += std::string(i ? ", [" : "[") + json_quoted(thread_name(r, ran[i].tid)) + ", " + json_quoted(ran[i].where) + ", " + json_quoted(ran[i].function) + ", " +
               std::to_string(ran[i].samples) + "]";
    return out + "]";
}
}  // namespace

std::string report() {
    Recorder& r = recorder();
    std::lock_guard<std::mutex> lock(r.mutex);
    if (!r.normal_frames && !r.slow_frames && !r.start.length) return {};
    std::vector<std::pair<std::pair<std::string, std::string>, Sum>> sums(r.sums.begin(), r.sums.end());
    const auto weight = [&](const Sum& s) {
        return std::max(r.normal_frames ? s.normal / r.normal_frames : 0, r.slow_frames ? s.slow / r.slow_frames : 0);
    };
    std::sort(sums.begin(), sums.end(), [&](const auto& a, const auto& b) { return weight(a.second) > weight(b.second); });
    std::string out = "{\"normal_frames\": " + std::to_string(r.normal_frames) + ", \"slow_frames\": " + std::to_string(r.slow_frames) +
                      ", \"events_lost\": " + std::to_string(r.lost) + ",\n    \"parts\": [";
    bool first = true;
    for (const auto& [key, sum] : sums) {
        if (weight(sum) < 10000) break;  // under 0.01 ms a frame
        out += std::string(first ? "" : ",") + "\n      {\"thread\": " + json_quoted(key.first) + ", \"what\": " + json_quoted(key.second) +
               ", \"normal_ms\": " + ms(sum.normal, r.normal_frames) + ", \"slow_ms\": " + ms(sum.slow, r.slow_frames) + "}";
        first = false;
    }
    out += "],\n    \"slowest\": [";
    first = true;
    for (const Slow& slow : r.slowest) {
        out += std::string(first ? "" : ",") + "\n      {\"at_ms\": " + ms(slow.at) + ", \"ms\": " + ms(slow.length) + ", \"parts\": " + parts_json(slow.parts);
        first = false;
        const std::vector<CpuProfile::Row> ran = r.cpu.in_frame(slow.from);
        constexpr size_t kInFrame = 8;
        if (!ran.empty()) out += ", \"code\": " + code_json(r, ran, kInFrame);
        out += "}";
    }
    out += "]";
    if (r.start.length) {
        constexpr size_t kInStart = 300;
        out += ",\n    \"start\": {\"ms\": " + ms(r.start.length) + ", \"parts\": " + parts_json(r.start.parts) + ", \"code\": " +
               code_json(r, r.cpu.start(), kInStart) + "}";
    }
    if (!r.cpu.unavailable().empty()) out += ",\n    \"cpu\": {\"unavailable\": " + json_quoted(r.cpu.unavailable()) + "}";
    else if (!r.code.empty()) {
        constexpr size_t kRows = 200;
        uint64_t samples = 0, slow = 0;
        for (const CpuProfile::Row& row : r.code) { samples += row.samples; slow += row.slow; }
        out += ",\n    \"cpu\": {\"rate\": " + std::to_string(CpuSampler::kRate) + ", \"samples\": " + std::to_string(samples) +
               ", \"slow_samples\": " + std::to_string(slow) + ", \"lost\": " + std::to_string(r.cpu.lost()) + ", \"libraries\": [";
        std::map<std::string, Sum> libraries;  // over every row: the list of functions below is cut
        for (const CpuProfile::Row& row : r.code) { libraries[row.where].normal += row.samples; libraries[row.where].slow += row.slow; }
        bool first_library = true;
        for (const auto& [where, sum] : libraries) {
            out += std::string(first_library ? "[" : ", [") + json_quoted(where) + ", " + std::to_string(sum.normal) + ", " + std::to_string(sum.slow) + "]";
            first_library = false;
        }
        out += "], \"code\": [";
        for (size_t i = 0; i < r.code.size() && i < kRows; ++i) {
            const CpuProfile::Row& row = r.code[i];
            out += std::string(i ? "," : "") + "\n      {\"thread\": " + json_quoted(r.names[row.tid]) + ", \"where\": " + json_quoted(row.where) +
                   ", \"function\": " + json_quoted(row.function) + ", \"guest\": " + (row.guest ? "true" : "false") + ", \"samples\": " +
                   std::to_string(row.samples) + ", \"slow\": " + std::to_string(row.slow) + "}";
        }
        out += "]}";
    }
    return out + "}";
}

void fork_child() {
    g_active.store(false, std::memory_order_release);
    if (g_recorder.load(std::memory_order_acquire)) g_recorder.store(new Recorder, std::memory_order_release);
    local().ring = nullptr;
}
}  // namespace arm64emu::frame_trace
