// CpuSamples.hpp — where this process's threads spend their CPU time, sampled by the kernel (perf_event_open) while asked to.
//
// Nothing is added to the threads that are sampled: one collector opens an event for each of them and reads what the kernel
// wrote. Only the user side is sampled, which a process may do to itself up to perf_event_paranoid 2, the kernel's default.
// Debian and Ubuntu set it higher; begin() then says why there are no samples.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace arm64emu {

struct CpuSample {
    uint64_t time;     // CLOCK_MONOTONIC, ns
    uint64_t address;  // the host instruction
    int tid;
};

class CpuSampler {
public:
    static constexpr unsigned kRate = 997;  // a second of CPU time; prime, so that it doesn't run in step with a game's frames
    CpuSampler() = default;
    ~CpuSampler() { end(); }
    CpuSampler(const CpuSampler&) = delete;
    CpuSampler& operator=(const CpuSampler&) = delete;

    // Starts with the threads there are. Empty when it works, else the reason in words.
    std::string begin();
    // Appends the samples since the last call, one thread after the other, and takes in threads that are new since then.
    void collect(std::vector<CpuSample>& out);
    void end();
    uint64_t lost() const { return lost_; }  // samples the kernel had no room for

private:
    struct Event { int fd = -1; void* ring = nullptr; };
    int open(int tid);  // 0 or an errno
    void read(Event& event, std::vector<CpuSample>& out);
    static void close(Event& event);
    void add_new_threads();

    std::map<int, Event> events_;
    bool on_ = false;
    uint64_t lost_ = 0;
};

}  // namespace arm64emu
