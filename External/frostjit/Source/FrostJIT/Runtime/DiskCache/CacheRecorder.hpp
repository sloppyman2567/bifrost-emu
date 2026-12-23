// CacheRecorder.hpp — makes the persistent cache's records on a thread of its own.
//
// A thread that finds no record for a block compiles the block as if there were no cache and leaves its address here
// (want). The recorder thread, at the lowest priority, compiles such blocks again in recordable form with a FrostJIT
// that owns a small buffer nothing ever runs, and submits the records. It reads guest code through /proc/self/mem, so
// code that another thread unmaps meanwhile is a failed read, not a fault. A record holds the words it was made from
// and every install compares them, so code that changed meanwhile only makes a record that is never used.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
namespace arm64emu {
class ExecutionContext;
class FrostJIT;
class Memory;
class PersistentCache;

// Copies of guest code pages. Each read of /proc/self/mem takes the process's memory-map lock, which a starting program
// needs all the time, so a page is read once and kept until the recorder runs out of work. A copy may be out of date:
// that costs a record, as above.
class CodeSnapshot {
public:
    CodeSnapshot() = default;
    ~CodeSnapshot();
    CodeSnapshot(const CodeSnapshot&) = delete;
    CodeSnapshot& operator=(const CodeSnapshot&) = delete;
    bool read(const uint8_t* host, void* out, size_t bytes);
    void begin_block() { ++block_; }
    void clear() { pages_.reset(); }
    void reopen();  // a fork child must not read its parent's memory
private:
    static constexpr size_t kBytes = 4096, kPages = 1024;
    struct Page { uintptr_t at; uint64_t block; uint8_t bytes[kBytes]; };
    const Page* page(uintptr_t at);
    std::unique_ptr<Page[]> pages_;  // direct-mapped
    uint64_t block_ = 1;
    int fd_ = -1;
};

class CacheRecorder {
public:
    // `core` has just missed file code at pc. Cheap: queues it, or drops it when the queue is full or the block was
    // already recorded by this process.
    static void want(FrostJIT& core, ExecutionContext& emu, PersistentCache& cache, uint64_t pc,
                     uint64_t file_key, uint64_t file_offset, bool mt);
    // The guest is about to go away: forget what is queued for it (first record it, where finish would) and wait for the
    // block being recorded. A recording
    // asks the context questions (native_libc_kind), so the context's owner calls this before it destroys any part of
    // itself; the JIT's destructor is too late for that and only covers a JIT that goes away on its own.
    static void detach(const ExecutionContext& emu);
    static void detach(const Memory* memory);
    // The process is exiting. Records what is queued first in verify mode and with BIFROST_JIT_DISK_CACHE_DRAIN=1 (tests).
    static void finish();
};
} // namespace arm64emu
