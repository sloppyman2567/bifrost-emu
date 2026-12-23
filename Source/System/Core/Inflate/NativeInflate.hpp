// NativeInflate.hpp — host-native inflate() for Android's libz.so.
//
// Unity and Java read compressed files through libz's inflate(), a loop that the JIT runs about three times slower than the
// host can. When the guest's linker maps libz.so, its `inflate` joins the NativeLibcRoutines table, and the block that starts
// there calls `run`.
//
// `run` works on the guest's own stream state, with Android's zlib source compiled for the host (ThirdParty/zlib). The state is
// complete after every call, so the guest's code can continue a stream that native code began and the other way round, and
// everything else in libz (inflateInit2_, inflateReset, inflateCopy, inflateEnd, deflate, ...) stays the guest's.
//
// Every call gives the guest's results, bytes and messages. One thing can differ: what inflateMark says about a stream that has
// already failed, because zlib's fast loop does not keep that count and the two fast loops stop at different places.
//
// `run` declines, and the guest's own inflate() runs, for a library whose state has another layout, a stream it does not
// recognize, a gzip header the caller wants to read, memory without the right access, and input that overlaps the output.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

namespace arm64emu {

class CPU;
class Memory;
class NativeLibcRoutines;

class NativeInflate {
public:
    // Calls the guest function zalloc(opaque, items, size) and returns its result.
    using Allocate = std::function<uint64_t(uint64_t zalloc, uint64_t opaque, uint32_t items, uint32_t size)>;

    // Memory's exec-map hook, as for NativeLibcRoutines: adds a libz.so that passes the checks to `table`.
    void on_exec_mapping(Memory& mem, NativeLibcRoutines& table, uint64_t addr, uint64_t size, int fd, uint64_t offset);
    // The inflate(x0, w1) the guest just entered. True when it ran and the CPU looks as if the guest's `ret` had executed;
    // false leaves the registers as they are, with the stream where a call of the guest's inflate() continues it.
    bool run(Memory& mem, CPU& cpu, const Allocate& allocate);
    // An execve replaces the image.
    void clear() {
        for (Slot& slot : slots_) slot.ready.store(false, std::memory_order_relaxed);
        used_.store(0, std::memory_order_release);
    }
    uint64_t calls() const { return calls_.load(std::memory_order_relaxed); }
    uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t kMessages = 18;
    struct Library {
        uint64_t entry = 0;
        std::array<uint8_t, 32> code{};              // at the entry, in case the library is unmapped and another takes its place
        uint64_t fixed_lengths = 0, fixed_distances = 0;  // the tables of a block with fixed codes
        std::array<uint64_t, kMessages> messages{};  // the strings z_stream::msg can point to
    };
    static const std::array<const char*, kMessages> kMessageText;

    const Library* library_at(Memory& mem, uint64_t pc) const;

    // Each slot is filled once and then never changes. No lock: a fork in another thread would leave it held in the child.
    struct Slot {
        Library library;
        std::atomic<bool> ready{false};
    };
    std::array<Slot, 8> slots_;
    std::atomic<size_t> used_{0};
    std::atomic<uint64_t> calls_{0}, bytes_{0};
};

}  // namespace arm64emu
