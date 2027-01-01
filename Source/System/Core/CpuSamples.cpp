// CpuSamples.cpp — see CpuSamples.hpp.
#include "System/Core/CpuSamples.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <linux/perf_event.h>
#include <set>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace arm64emu {
namespace {
constexpr size_t kPages = 8;  // of data, a power of two: about a second of one busy thread

size_t page_size() {
    static const auto size = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    return size;
}
std::set<int> threads() {
    std::set<int> found;
    std::error_code error;
    for (std::filesystem::directory_iterator it("/proc/self/task", error), end; !error && it != end; it.increment(error))
        if (const int tid = std::atoi(it->path().filename().c_str()); tid > 0) found.insert(tid);
    return found;
}
// What the kernel writes for PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_TIME, in this order.
struct SampleRecord { uint64_t ip; uint32_t pid, tid; uint64_t time; };
}  // namespace

int CpuSampler::open(int tid) {
    perf_event_attr attr{};
    attr.size = sizeof(attr);
    attr.freq = 1;
    attr.sample_freq = kRate;
    attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_TIME;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    attr.use_clockid = 1;
    attr.clockid = CLOCK_MONOTONIC;
    // By time, not by cycles: a virtual machine often has no cycle counter, and shares of time are what is asked for.
    attr.type = PERF_TYPE_SOFTWARE;
    attr.config = PERF_COUNT_SW_TASK_CLOCK;
    Event event;
    event.fd = static_cast<int>(::syscall(SYS_perf_event_open, &attr, tid, -1, -1, PERF_FLAG_FD_CLOEXEC));
    if (event.fd < 0) return errno;
    void* ring = ::mmap(nullptr, (kPages + 1) * page_size(), PROT_READ | PROT_WRITE, MAP_SHARED, event.fd, 0);
    if (ring == MAP_FAILED) {
        const int error = errno;
        ::close(event.fd);
        return error;
    }
    event.ring = ring;
    events_[tid] = event;
    return 0;
}

void CpuSampler::close(Event& event) {
    if (event.ring) ::munmap(event.ring, (kPages + 1) * page_size());
    if (event.fd >= 0) ::close(event.fd);
    event = {};
}

void CpuSampler::read(Event& event, std::vector<CpuSample>& out) {
    auto* page = static_cast<perf_event_mmap_page*>(event.ring);
    const auto* data = static_cast<const uint8_t*>(event.ring) + page_size();
    const uint64_t size = kPages * page_size();
    const uint64_t head = __atomic_load_n(&page->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = page->data_tail;
    const auto copy = [&](uint64_t at, void* to, size_t bytes) {  // a record may go around the end of the ring
        const size_t offset = at % size, first = std::min<size_t>(bytes, size - offset);
        std::memcpy(to, data + offset, first);
        std::memcpy(static_cast<uint8_t*>(to) + first, data, bytes - first);
    };
    while (head - tail >= sizeof(perf_event_header)) {
        perf_event_header header;
        copy(tail, &header, sizeof(header));
        if (header.size < sizeof(header) || header.size > head - tail) break;
        if (header.type == PERF_RECORD_SAMPLE && header.size >= sizeof(header) + sizeof(SampleRecord)) {
            SampleRecord record;
            copy(tail + sizeof(header), &record, sizeof(record));
            out.push_back({record.time, record.ip, static_cast<int>(record.tid)});
        } else if (header.type == PERF_RECORD_LOST) {
            uint64_t record[2];  // the event's id, and how many
            copy(tail + sizeof(header), record, sizeof(record));
            lost_ += record[1];
        }
        tail += header.size;
    }
    __atomic_store_n(&page->data_tail, head, __ATOMIC_RELEASE);
}

void CpuSampler::add_new_threads() {
    const std::set<int> now = threads();
    for (auto it = events_.begin(); it != events_.end();) {  // read one last time before this, by collect()
        if (now.count(it->first)) { ++it; continue; }
        close(it->second);
        it = events_.erase(it);
    }
    for (const int tid : now)
        if (!events_.count(tid)) open(tid);  // one that ended meanwhile, or is over a limit, goes without
}

std::string CpuSampler::begin() {
    if (on_) return {};
    lost_ = 0;
    if (const int error = open(static_cast<int>(::gettid()))) {
        if (error == EACCES || error == EPERM) return "the kernel doesn't allow it (kernel.perf_event_paranoid is above 2)";
        return std::string("perf_event_open: ") + std::strerror(error);
    }
    on_ = true;
    add_new_threads();
    return {};
}

void CpuSampler::collect(std::vector<CpuSample>& out) {
    if (!on_) return;
    for (auto& [tid, event] : events_) read(event, out);
    add_new_threads();
}

void CpuSampler::end() {
    for (auto& [tid, event] : events_) close(event);
    events_.clear();
    on_ = false;
}

}  // namespace arm64emu
