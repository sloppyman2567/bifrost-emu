// CpuProfile.hpp — which code a profile's CPU time went to (FrameTrace.hpp), for all frames and for the slow ones.
//
// The samples are host addresses. They are turned into names once, when the recording ends: looking up the translated blocks
// holds the JIT's table for a moment, which must not show up as a stutter in what is being recorded.
#pragma once
#include "System/Core/CpuSamples.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace arm64emu {

// What the emulator knows about guest code. Set once it runs a program; unset, translated code stays unnamed.
struct GuestCode {
    struct Block { uint64_t host, size, pc; };
    struct Mapping { uint64_t start, end, offset; std::string path; };  // path: on the host; empty for memory without a file
    std::function<std::vector<Block>()> blocks;                         // every translated block there is now
    std::function<std::vector<std::pair<uint64_t, uint64_t>>()> buffers;  // host ranges that hold translated code
    std::function<std::vector<Mapping>()> mappings;                     // the guest's executable memory
};
void set_guest_code(GuestCode code);

class CpuProfile {
public:
    struct Row {
        int tid = 0;
        std::string where;     // a guest library, "Bifrost" or a host library
        std::string function;  // may be empty
        bool guest = false;    // translated code
        uint64_t samples = 0, slow = 0;
    };
    void begin();
    void collect() { sampler_.collect(waiting_); }
    // The frames up to `until` are known: the samples before it are counted, those inside `slow` as slow ones too. `slow` is in order.
    // Those inside `start`, the program's start until its first picture, are kept apart.
    void settle(uint64_t until, const std::vector<std::pair<uint64_t, uint64_t>>& slow, std::pair<uint64_t, uint64_t> start = {});
    // Names what was counted, most samples first, and stops sampling.
    std::vector<Row> end();
    // After end(): what ran in the slow frame that began at `from`, if it was among the longest.
    std::vector<Row> in_frame(uint64_t from) const;
    const std::vector<Row>& start() const { return start_rows_; }  // after end()
    const std::string& unavailable() const { return unavailable_; }  // why there are no samples; empty when there are
    uint64_t lost() const { return sampler_.lost(); }

private:
    struct Count { uint64_t samples = 0, slow = 0; };
    CpuSampler sampler_;
    std::vector<CpuSample> waiting_;
    using Counts = std::map<std::pair<int, uint64_t>, Count>;  // by thread and address
    struct Frame { uint64_t from, length; Counts counts; std::vector<Row> rows; };
    Counts counts_, start_;
    std::vector<Row> start_rows_;
    std::vector<Frame> frames_;  // the longest slow ones, the longest first
    std::string unavailable_;
};

}  // namespace arm64emu
