// ProcMemoryUsage.cpp — /proc/self/{maps,smaps,smaps_rollup,statm}: the guest's mappings, and how much memory they use.
//
// Guest pages are host pages inside the guest window, so the host's smaps knows what each mapping occupies. Everything
// else in the host's file (the emulator, its libraries, its translated code) is not the guest's to see.
#include "System/VFS/VFS.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/sysmacros.h>
#include <vector>
namespace arm64emu::yggdrasil {
namespace {
// The kB fields of one smaps entry, in the host kernel's order.
struct Usage {
    std::vector<std::pair<std::string, double>> fields;
    void add(const Usage& other, double share) {
        if (fields.empty()) for (const auto& field : other.fields) fields.emplace_back(field.first, 0);
        for (size_t i = 0; i < fields.size() && i < other.fields.size(); ++i) fields[i].second += other.fields[i].second * share;
    }
    void print(std::string& out) const {
        for (const auto& [name, kb] : fields) append(out, name, static_cast<unsigned long long>(kb + 0.5));
    }
    static void append(std::string& out, const std::string& name, unsigned long long kb) {
        char line[96];
        snprintf(line, sizeof(line), "%-16s%8llu kB\n", (name + ":").c_str(), kb);
        out += line;
    }
};
struct HostMapping {
    uint64_t start = 0, end = 0;  // guest addresses
    Usage usage;
};
std::vector<HostMapping> host_usage(uint64_t window, uint64_t window_size) {
    std::vector<HostMapping> mappings;
    FILE* file = fopen("/proc/self/smaps", "re");
    if (!file) return mappings;
    char line[4352];
    bool inside = false;
    while (fgets(line, sizeof(line), file)) {
        unsigned long long start, end, kb;
        char name[64];
        if (sscanf(line, "%llx-%llx ", &start, &end) == 2) {
            inside = end > window && start < window + window_size;
            if (inside) mappings.push_back({std::max<uint64_t>(start, window) - window, std::min<uint64_t>(end, window + window_size) - window, {}});
        } else if (inside && sscanf(line, "%63[^:]: %llu kB", name, &kb) == 2 && strstr(line, " kB") &&
                   strcmp(name, "Size") && strcmp(name, "KernelPageSize") && strcmp(name, "MMUPageSize")) {
            mappings.back().usage.fields.emplace_back(name, static_cast<double>(kb));
        }
    }
    fclose(file);
    return mappings;
}
}  // namespace

void Yggdrasil::append_maps_line(std::string& out, const MapEntry& e) {
    // fs/proc/task_mmu.c show_map_vma: the header ends with a
    // space; a name is padded to column 73 (64-bit seq_setwidth).
    constexpr size_t NAME_COLUMN = 25 + sizeof(uint64_t) * 6 - 1;
    char line[160];
    const int n = snprintf(line, sizeof(line),
        "%08llx-%08llx %s %08llx %02x:%02x %llu ",
        static_cast<unsigned long long>(e.start),
        static_cast<unsigned long long>(e.end),
        e.perms, static_cast<unsigned long long>(e.offset),
        major(static_cast<dev_t>(e.dev)), minor(static_cast<dev_t>(e.dev)),
        static_cast<unsigned long long>(e.inode));
    if (n < 0 || static_cast<size_t>(n) >= sizeof(line)) return;
    out.append(line, static_cast<size_t>(n));
    if (!e.label.empty()) {
        if (static_cast<size_t>(n) < NAME_COLUMN)
            out.append(NAME_COLUMN - static_cast<size_t>(n), ' ');
        out += ' ';
        out += e.label;
    }
    out += '\n';
}

std::string Yggdrasil::proc_smaps_text(bool rollup) const {
    if (!maps_provider_) return {};
    const MapList list = maps_provider_();
    if (list.begin() == list.end()) return {};
    const std::vector<HostMapping> host = host_usage(guest_window_, guest_window_size_);
    std::string out;
    Usage total;
    size_t first = 0;
    for (const auto& e : list) {
        while (first < host.size() && host[first].end <= e.start) ++first;
        Usage usage;
        // The host can join neighbouring guest mappings: each gets its share by size.
        for (size_t i = first; i < host.size() && host[i].start < e.end; ++i) {
            const uint64_t from = std::max(e.start, host[i].start), to = std::min(e.end, host[i].end);
            usage.add(host[i].usage, static_cast<double>(to - from) / static_cast<double>(host[i].end - host[i].start));
        }
        if (rollup) { total.add(usage, 1); continue; }
        append_maps_line(out, e);
        Usage::append(out, "Size", (e.end - e.start) / 1024);
        Usage::append(out, "KernelPageSize", 4);
        Usage::append(out, "MMUPageSize", 4);
        usage.print(out);
        out += "THPeligible:           0\nVmFlags: ";
        if (e.perms[0] == 'r') out += "rd ";
        if (e.perms[1] == 'w') out += "wr ";
        if (e.perms[2] == 'x') out += "ex ";
        if (e.perms[3] == 's') out += "sh ";
        out += "mr mw me \n";
    }
    if (rollup) {
        MapEntry all{list.begin()->start, 0, "---p"};
        for (const auto& e : list) all.end = e.end;
        all.label = "[rollup]";
        append_maps_line(out, all);
        total.print(out);
    }
    return out;
}

// The host's own count for this process, the emulator included.
static Yggdrasil::ResidentPages host_resident_pages() {
    unsigned long long size = 0, resident = 0, shared = 0;
    if (FILE* host = fopen("/proc/self/statm", "re")) {
        if (fscanf(host, "%llu %llu %llu", &size, &resident, &shared) != 3) resident = shared = 0;
        fclose(host);
    }
    return {resident, std::min(shared, resident)};
}
void Yggdrasil::note_emulator_pages() { emulator_file_pages_ = host_resident_pages().shared; }
Yggdrasil::ResidentPages Yggdrasil::resident_pages() const {
    // Programs ask every frame, so this is a sum, not a walk over the guest's pages (smaps has those). It leaves out the libraries
    // the emulator came with: the host counts 25 to 77 MB for the graphics driver's alone, depending on how the page cache holds
    // the files. The emulator's private memory (translated code, tables) stays in: it is what running this program costs.
    const ResidentPages host = host_resident_pages();
    const uint64_t shared = host.shared - std::min(host.shared, emulator_file_pages_);
    const uint64_t size = map_totals_provider_ ? map_totals_provider_().pages : 0;
    const uint64_t all = std::min(host.all - host.shared + shared, size);
    return {all, std::min(shared, all)};
}
std::string Yggdrasil::proc_statm_text() const {
    // size, resident, shared, text, lib (always 0), data, dirty (always 0), in pages.
    const MapTotals totals = map_totals_provider_ ? map_totals_provider_() : MapTotals{};
    const ResidentPages resident = resident_pages();
    char line[160];
    snprintf(line, sizeof(line), "%llu %llu %llu %llu 0 %llu 0\n", static_cast<unsigned long long>(totals.pages),
             static_cast<unsigned long long>(resident.all), static_cast<unsigned long long>(resident.shared),
             static_cast<unsigned long long>(totals.text), static_cast<unsigned long long>(totals.data));
    return line;
}
}  // namespace arm64emu::yggdrasil
