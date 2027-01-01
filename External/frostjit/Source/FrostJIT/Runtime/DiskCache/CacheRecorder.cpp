// CacheRecorder.cpp — the thread that fills the persistent cache; see CacheRecorder.hpp.
#include "FrostJIT/Runtime/DiskCache/CacheRecorder.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/Runtime/DiskCache/PersistentCache.hpp"
#include "System/Core/TranslationTimes.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
namespace arm64emu {

CodeSnapshot::~CodeSnapshot() { if (fd_ >= 0) ::close(fd_); }

void CodeSnapshot::reopen() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    clear();
}

const CodeSnapshot::Page* CodeSnapshot::page(uintptr_t at) {
    if (!pages_) pages_.reset(new Page[kPages]());
    Page& p = pages_[(at / kBytes) % kPages];
    if (p.at != at) {
        // Both compiles of a block must see the same bytes: do not replace a page this block has read.
        if (p.block == block_) return nullptr;
        if (fd_ < 0 && (fd_ = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC)) < 0) return nullptr;
        p.at = 0;
        ssize_t n;
        do n = ::pread(fd_, p.bytes, kBytes, static_cast<off_t>(at)); while (n < 0 && errno == EINTR);
        if (n != static_cast<ssize_t>(kBytes)) return nullptr;
        p.at = at;
    }
    p.block = block_;
    return &p;
}

bool CodeSnapshot::read(const uint8_t* host, void* out, size_t bytes) {
    auto* to = static_cast<uint8_t*>(out);
    for (uintptr_t at = reinterpret_cast<uintptr_t>(host); bytes;) {
        const Page* p = page(at & ~uintptr_t{kBytes - 1});
        if (!p) return false;
        const size_t from = at & (kBytes - 1), n = std::min(bytes, kBytes - from);
        std::memcpy(to, p->bytes + from, n);
        to += n; at += n; bytes -= n;
    }
    return true;
}

namespace {
struct Task { uint64_t pc, file_key, file_offset; bool mt; };
constexpr size_t kMaxQueued = 1u << 20;
constexpr size_t kSeen = 1u << 18;  // a power of two
constexpr std::chrono::milliseconds kNap{20};

// Never destroyed: the thread may still wait on it while the process runs its static destructors.
struct State {
    std::mutex mu;  // everything but `unit` and what a unit uses
    std::condition_variable work, idle;
    std::deque<Task> queue;
    ExecutionContext* emu = nullptr;
    const Memory* memory = nullptr;
    PersistentCache* cache = nullptr;
    std::unique_ptr<FrostJIT> jit;  // replaced only while the queue is empty and nothing is being recorded
    bool started = false, busy = false, asleep = false, stopping = false;
    std::atomic<bool> cancel{false};  // drop the batch being recorded
    // Blocks this process queued before, by hash: chunk recycling and invalidation translate a block again, and one
    // record is enough. A slot remembers only the last block it was given.
    std::unique_ptr<uint32_t[]> seen;
    // Held while a block is compiled. A fork takes it, so a child never inherits a half-done compile. The compile takes
    // no lock of the guest's memory, which the forking thread may hold.
    std::mutex unit;
    CodeSnapshot snapshot;
};
State& state() { static State& s = *new State; return s; }

bool drains(const PersistentCache& cache) {
    static const bool asked = [] { const char* v = getenv("BIFROST_JIT_DISK_CACHE_DRAIN"); return v && *v == '1'; }();
    return asked || cache.mode() == PersistentCache::Mode::Verify;
}

void before_fork() { state().unit.lock(); state().mu.lock(); }
void after_fork_parent() { state().mu.unlock(); state().unit.unlock(); }
void after_fork_child() {
    State& s = state();
    new (&s.unit) std::mutex();
    new (&s.mu) std::mutex();
    new (&s.work) std::condition_variable();
    new (&s.idle) std::condition_variable();
    s.queue.clear();
    s.started = s.busy = s.asleep = s.stopping = false;
    s.cancel.store(false, std::memory_order_relaxed);
    s.snapshot.reopen();
}
} // namespace

// The recorder's loop and the only user of FrostJIT::record_block.
struct CacheRecorderThread {
    static bool still_there(const Memory& memory, uint64_t pc, const Task& t, uint64_t span) {
        Memory::CodeOrigin origin;
        return memory.code_origin(pc, origin) && origin.file_key == t.file_key && origin.file_offset == t.file_offset + span;
    }
    static void record(State& s, const Task& t, const Memory& memory, ExecutionContext& emu, PersistentCache& cache) {
        if (!still_there(memory, t.pc, t, 0)) return;
        std::vector<uint8_t> record;
        uint64_t span = 0;
        {
            std::lock_guard<std::mutex> unit(s.unit);
            s.snapshot.begin_block();
            if (!s.jit->record_block(emu, cache, s.snapshot, t.pc, t.file_key, t.file_offset, t.mt, record, span)) return;
        }
        // The whole block must lie in one contiguous run of the same file.
        if (still_there(memory, t.pc + span, t, span)) cache.submit(std::move(record));
    }
    static void loop() {
        State& s = state();
        ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 19);
        std::deque<Task> batch;
        std::unique_lock<std::mutex> lock(s.mu);
        for (;;) {
            // Waking a thread is a system call: while a program starts, blocks arrive one by one, so the recorder looks
            // again after a nap and only sleeps, to be woken by the next block, when that found nothing.
            const auto ready = [&] { return !s.queue.empty() && !s.stopping; };
            if (!ready()) {
                lock.unlock();
                std::this_thread::sleep_for(kNap);
                lock.lock();
                if (!ready()) {
                    s.asleep = true;
                    lock.unlock();
                    {
                        std::lock_guard<std::mutex> unit(s.unit);
                        s.snapshot.clear();
                    }
                    lock.lock();
                }
                s.work.wait(lock, ready);
                s.asleep = false;
            }
            // All of it at once: guest threads take this lock at every miss.
            batch.swap(s.queue);
            s.busy = true;
            s.cancel.store(false, std::memory_order_relaxed);
            const Memory& memory = *s.memory;
            ExecutionContext& emu = *s.emu;
            PersistentCache& cache = *s.cache;
            lock.unlock();
            for (const Task& t : batch) {
                if (s.cancel.load(std::memory_order_relaxed)) break;
                record(s, t, memory, emu, cache);
            }
            batch.clear();
            lock.lock();
            s.busy = false;
            s.idle.notify_all();
        }
    }
    // Under s.mu. False: this core's blocks are not recorded (another guest's are).
    static bool adopt(State& s, FrostJIT& core, ExecutionContext& emu, PersistentCache& cache) {
        if (s.memory == core.guest_memory_) return true;
        if (s.memory || s.busy) return false;
        s.jit.reset(new FrostJIT(core, FrostJIT::RecorderTag{}));
        if (!s.jit->code_buf_ || !s.jit->fault_sites_) { s.jit.reset(); return false; }
        s.memory = core.guest_memory_;
        s.emu = &emu;
        s.cache = &cache;
        return true;
    }
};

void CacheRecorder::want(FrostJIT& core, ExecutionContext& emu, PersistentCache& cache, uint64_t pc,
                         uint64_t file_key, uint64_t file_offset, bool mt) {
    State& s = state();
    const auto lock = lock_for_translation<std::unique_lock<std::mutex>>(s.mu, TranslationPart::SavedCode);
    if (s.stopping || s.queue.size() >= kMaxQueued || !CacheRecorderThread::adopt(s, core, emu, cache)) return;
    if (!s.seen) s.seen = std::make_unique<uint32_t[]>(kSeen);
    const uint64_t key = PersistentCache::index_key(file_key, file_offset, mt);
    uint32_t& slot = s.seen[key & (kSeen - 1)];
    const uint32_t tag = static_cast<uint32_t>(key >> 32) | 1;
    if (slot == tag) return;
    slot = tag;
    s.queue.push_back({pc, file_key, file_offset, mt});
    if (!s.started) {
        static std::once_flag once;
        std::call_once(once, [] { pthread_atfork(before_fork, after_fork_parent, after_fork_child); });
        // The host's signal handlers belong to guest threads.
        sigset_t all, old;
        sigfillset(&all);
        for (int fatal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT}) sigdelset(&all, fatal);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        try {
            std::thread(CacheRecorderThread::loop).detach();
            s.started = true;
        } catch (...) { s.queue.clear(); }
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
    }
    if (s.asleep && s.queue.size() == 1) s.work.notify_one();
}

// Records what is queued if this run asked for that.
static void drain(State& s, std::unique_lock<std::mutex>& lock) {
    if (s.started && s.cache && drains(*s.cache)) s.idle.wait(lock, [&] { return s.queue.empty() && !s.busy; });
}
static void let_go(State& s, std::unique_lock<std::mutex>& lock) {
    s.queue.clear();
    s.memory = nullptr;
    s.emu = nullptr;
    s.cancel.store(true, std::memory_order_relaxed);
    s.idle.wait(lock, [&] { return !s.busy; });
}
void CacheRecorder::detach(const ExecutionContext& emu) {
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mu);
    if (s.emu != &emu) return;
    drain(s, lock);
    let_go(s, lock);
}
void CacheRecorder::detach(const Memory* memory) {
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mu);
    if (memory && s.memory == memory) let_go(s, lock);
}

void CacheRecorder::finish() {
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mu);
    if (!s.started) return;
    drain(s, lock);
    s.stopping = true;
    s.cancel.store(true, std::memory_order_relaxed);
    s.queue.clear();
    s.idle.wait(lock, [&] { return !s.busy; });
}
} // namespace arm64emu
