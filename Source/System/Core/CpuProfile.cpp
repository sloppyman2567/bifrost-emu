// CpuProfile.cpp — see CpuProfile.hpp.
#include "System/Core/CpuProfile.hpp"
#include "System/Core/FunctionNames.hpp"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <tuple>
#include <unistd.h>

namespace arm64emu {
namespace {
// Never destroyed: a recording can end during exit.
std::mutex& guest_mutex() { static auto* m = new std::mutex; return *m; }
GuestCode& guest_code() { static auto* code = new GuestCode; return *code; }

std::string base_name(const std::string& path) {
    const std::string name = path.substr(path.find_last_of('/') + 1);
    const auto deleted = name.find(" (deleted)");  // memory with a name, as the code ART compiles while it runs
    return deleted == std::string::npos ? name : name.substr(0, deleted);
}

class Names {
public:
    std::string function(const std::string& path, uint64_t offset) {
        auto& file = files_[path];
        if (!file) file = std::make_unique<FunctionNames>(path);
        return file->at(offset);
    }
private:
    std::map<std::string, std::unique_ptr<FunctionNames>> files_;
};

// This process's executable mappings, for host code.
std::vector<GuestCode::Mapping> host_mappings() {
    std::vector<GuestCode::Mapping> found;
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        unsigned long long start, end, offset;
        char protection[5];
        int path = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %4s %llx %*s %*s %n", &start, &end, protection, &offset, &path) < 4 || protection[2] != 'x') continue;
        found.push_back({start, end, offset, path && static_cast<size_t>(path) < line.size() ? line.substr(static_cast<size_t>(path)) : std::string()});
    }
    return found;
}
template <class List> auto find_range(const List& sorted, uint64_t address) {
    auto it = std::upper_bound(sorted.begin(), sorted.end(), address, [](uint64_t a, const GuestCode::Mapping& m) { return a < m.start; });
    if (it == sorted.begin() || address >= std::prev(it)->end) return sorted.end();
    return std::prev(it);
}
}  // namespace

void set_guest_code(GuestCode code) {
    std::lock_guard<std::mutex> lock(guest_mutex());
    guest_code() = std::move(code);
}

void CpuProfile::begin() {
    waiting_.clear();
    counts_.clear();
    start_.clear();
    start_rows_.clear();
    frames_.clear();
    unavailable_ = sampler_.begin();
}

void CpuProfile::settle(uint64_t until, const std::vector<std::pair<uint64_t, uint64_t>>& slow, std::pair<uint64_t, uint64_t> start) {
    constexpr size_t kFrames = 20;
    for (const auto& [from, to] : slow) {
        const auto place = std::find_if(frames_.begin(), frames_.end(), [&](const Frame& f) { return f.length < to - from; });
        if (place == frames_.end() && frames_.size() == kFrames) continue;
        frames_.insert(place, {from, to - from, {}, {}});
        if (frames_.size() > kFrames) frames_.pop_back();
    }
    std::erase_if(waiting_, [&](const CpuSample& s) {
        if (s.time > until) return false;
        if (s.time >= start.first && s.time < start.second) { ++start_[{s.tid, s.address}].samples; return true; }
        Count& count = counts_[{s.tid, s.address}];
        ++count.samples;
        const auto next = std::upper_bound(slow.begin(), slow.end(), s.time, [](uint64_t t, const auto& frame) { return t < frame.first; });
        if (next != slow.begin() && s.time <= std::prev(next)->second) {
            ++count.slow;
            for (Frame& frame : frames_)
                if (frame.from == std::prev(next)->first) ++frame.counts[{s.tid, s.address}].samples;
        }
        return true;
    });
}

std::vector<CpuProfile::Row> CpuProfile::end() {
    sampler_.end();
    waiting_.clear();
    GuestCode guest;
    { std::lock_guard<std::mutex> lock(guest_mutex()); guest = guest_code(); }
    std::vector<GuestCode::Block> blocks;
    std::vector<GuestCode::Mapping> mappings;
    std::vector<std::pair<uint64_t, uint64_t>> buffers;
    if ((!counts_.empty() || !start_.empty()) && guest.blocks) {
        blocks = guest.blocks();
        mappings = guest.mappings();
        buffers = guest.buffers();
        std::sort(blocks.begin(), blocks.end(), [](const auto& a, const auto& b) { return a.host < b.host; });
        std::sort(mappings.begin(), mappings.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
    }
    const auto host = host_mappings();
    Names names;
    const auto name_all = [&](const Counts& counts) {
        std::map<std::tuple<int, bool, std::string, std::string>, Count> sums;
        for (const auto& [key, count] : counts) {
            const uint64_t address = key.second;
            std::string where, function;
            const bool translated = std::any_of(buffers.begin(), buffers.end(), [&](const auto& b) { return address >= b.first && address < b.second; });
            if (translated) {
                const auto next = std::upper_bound(blocks.begin(), blocks.end(), address, [](uint64_t a, const auto& b) { return a < b.host; });
                if (next == blocks.begin() || address - std::prev(next)->host >= std::prev(next)->size) {
                    where = "translated code";
                    function = "shared, or replaced since";
                } else {
                    const uint64_t pc = std::prev(next)->pc;
                    const auto mapping = find_range(mappings, pc);
                    if (mapping == mappings.end() || mapping->path.empty()) where = "code made at run time";
                    else {
                        where = base_name(mapping->path);
                        if (where == "memfd:jit-cache") where = "Java code";  // compiled by ART while the app runs
                        function = names.function(mapping->path, mapping->offset + (pc - mapping->start));
                    }
                }
            } else if (const auto mapping = find_range(host, address); mapping == host.end() || mapping->path.empty()) {
                where = "unknown";
            } else {
                static const std::string self = [] {
                    std::string path(4096, '\0');
                    const ssize_t n = ::readlink("/proc/self/exe", path.data(), path.size());
                    path.resize(n > 0 ? static_cast<size_t>(n) : 0);
                    return path;
                }();
                where = mapping->path == self ? "Bifrost" : base_name(mapping->path);
                if (mapping->path[0] == '/') function = names.function(mapping->path, mapping->offset + (address - mapping->start));
            }
            Count& sum = sums[{key.first, translated, std::move(where), std::move(function)}];
            sum.samples += count.samples;
            sum.slow += count.slow;
        }
        std::vector<Row> rows;
        for (const auto& [key, count] : sums)
            rows.push_back({std::get<0>(key), std::get<2>(key), std::get<3>(key), std::get<1>(key), count.samples, count.slow});
        std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.samples > b.samples; });
        return rows;
    };
    std::vector<Row> all = name_all(counts_);
    start_rows_ = name_all(start_);
    start_.clear();
    for (Frame& frame : frames_) { frame.rows = name_all(frame.counts); frame.counts.clear(); }
    counts_.clear();
    return all;
}

std::vector<CpuProfile::Row> CpuProfile::in_frame(uint64_t from) const {
    for (const Frame& frame : frames_) if (frame.from == from) return frame.rows;
    return {};
}

}  // namespace arm64emu
