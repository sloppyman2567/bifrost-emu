// GuestImage.cpp — frost-run: guest address bookkeeping, the static ELF loader and the Linux initial stack.
#include "GuestProcess.hpp"
#include <algorithm>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <iterator>
#include <random>
#include <unistd.h>

namespace frost_run {
namespace {
// The same low layout as Bifrost: a static-PIE image near the bottom, the 8 MiB main stack ending at 1008 MiB.
constexpr uint64_t kPieBase = 0x400000;
constexpr uint64_t kStackTop = 0x3F000000;
constexpr uint64_t kStackSize = 8ULL << 20;

uint8_t segment_prot(uint32_t flags) {
    return uint8_t((flags & PF_R ? frost::Read : 0) | (flags & PF_W ? frost::Write : 0) |
                   (flags & PF_X ? frost::Exec : 0));
}
}  // namespace

void AddressMap::add(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    auto it = ranges_.upper_bound(lo);
    if (it != ranges_.begin() && std::prev(it)->second >= lo) {
        --it;
        lo = it->first;
    }
    while (it != ranges_.end() && it->first <= hi) {
        hi = std::max(hi, it->second);
        it = ranges_.erase(it);
    }
    ranges_[lo] = hi;
}

void AddressMap::remove(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    auto it = ranges_.upper_bound(lo);
    if (it != ranges_.begin()) --it;
    while (it != ranges_.end() && it->first < hi) {
        const uint64_t start = it->first, end = it->second;
        if (end <= lo) { ++it; continue; }
        it = ranges_.erase(it);
        if (start < lo) ranges_[start] = lo;
        if (end > hi) ranges_[hi] = end;
    }
}

bool AddressMap::overlaps(uint64_t lo, uint64_t hi) const {
    auto it = ranges_.upper_bound(lo);
    if (it != ranges_.begin() && std::prev(it)->second > lo) return true;
    return it != ranges_.end() && it->first < hi;
}

uint64_t AddressMap::find_free(uint64_t size, uint64_t from) const {
    uint64_t candidate = page_up(from);
    for (auto it = ranges_.upper_bound(candidate); ; ++it) {
        if (it != ranges_.begin() && std::prev(it)->second > candidate) candidate = std::prev(it)->second;
        const uint64_t next = it == ranges_.end() ? kAddressLimit : it->first;
        if (candidate < next && next - candidate >= size) return candidate;
        if (it == ranges_.end()) return 0;
    }
}

bool load_image(frost::CPU& cpu, AddressMap& map, const std::string& path, Image& image, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { error = "cannot open " + path; return false; }
    const std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Elf64_Ehdr eh;
    if (file.size() < sizeof(eh)) { error = "not an ELF file"; return false; }
    std::memcpy(&eh, file.data(), sizeof(eh));
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_machine != EM_AARCH64 ||
        (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) || eh.e_phentsize != sizeof(Elf64_Phdr)) {
        error = "not a little-endian AArch64 executable";
        return false;
    }
    if (eh.e_phoff > file.size() || eh.e_phnum > (file.size() - eh.e_phoff) / sizeof(Elf64_Phdr)) {
        error = "program headers lie outside the file";
        return false;
    }
    std::vector<Elf64_Phdr> phdrs(eh.e_phnum);
    std::memcpy(phdrs.data(), file.data() + eh.e_phoff, phdrs.size() * sizeof(Elf64_Phdr));

    image.base = eh.e_type == ET_DYN ? kPieBase : 0;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (const auto& ph : phdrs) {
        if (ph.p_type == PT_INTERP) { error = "dynamically linked (frost-run runs static programs only)"; return false; }
        if (ph.p_type != PT_LOAD || !ph.p_memsz) continue;
        if (ph.p_filesz > ph.p_memsz || ph.p_offset > file.size() || ph.p_filesz > file.size() - ph.p_offset ||
            ph.p_vaddr > kAddressLimit - image.base || ph.p_memsz > kAddressLimit - image.base - ph.p_vaddr) {
            error = "a PT_LOAD segment is out of range";
            return false;
        }
        lo = std::min(lo, page_down(image.base + ph.p_vaddr));
        hi = std::max(hi, page_up(image.base + ph.p_vaddr + ph.p_memsz));
    }
    if (lo >= hi) { error = "no PT_LOAD segment"; return false; }

    // Map the span writable, copy the file bytes (the rest reads as zero), then give each page the union of
    // its segments' permissions and unmap the pages no segment covers.
    if (!cpu.map(lo, hi - lo, frost::ReadWrite)) { error = "cannot map the image"; return false; }
    map.add(lo, hi);
    std::vector<uint8_t> page_prot((hi - lo) / kPageSize, 0);
    std::vector<bool> covered(page_prot.size(), false);
    for (const auto& ph : phdrs) {
        if (ph.p_type != PT_LOAD || !ph.p_memsz) continue;
        const uint64_t start = image.base + ph.p_vaddr;
        if (ph.p_filesz && !cpu.write(start, file.data() + ph.p_offset, ph.p_filesz)) {
            error = "cannot write a segment";
            return false;
        }
        for (uint64_t p = page_down(start); p < page_up(start + ph.p_memsz); p += kPageSize) {
            page_prot[(p - lo) / kPageSize] |= segment_prot(ph.p_flags);
            covered[(p - lo) / kPageSize] = true;
        }
    }
    for (size_t i = 0; i < page_prot.size();) {
        size_t j = i + 1;
        while (j < page_prot.size() && page_prot[j] == page_prot[i] && covered[j] == covered[i]) ++j;
        const uint64_t a = lo + i * kPageSize, len = (j - i) * kPageSize;
        const bool ok = covered[i] ? cpu.protect(a, len, page_prot[i]) : cpu.unmap(a, len);
        if (!ok) { error = "cannot set segment permissions"; return false; }
        if (!covered[i]) map.remove(a, a + len);
        i = j;
    }

    image.entry = image.base + eh.e_entry;
    image.phent = eh.e_phentsize;
    image.phnum = eh.e_phnum;
    image.brk_start = hi;
    for (const auto& ph : phdrs)
        if (ph.p_type == PT_PHDR) image.phdr = image.base + ph.p_vaddr;
    for (const auto& ph : phdrs)
        if (!image.phdr && ph.p_type == PT_LOAD && eh.e_phoff >= ph.p_offset &&
            eh.e_phoff - ph.p_offset < ph.p_filesz)
            image.phdr = image.base + ph.p_vaddr + (eh.e_phoff - ph.p_offset);
    return true;
}

uint64_t build_stack(frost::CPU& cpu, AddressMap& map, const Image& image, const std::vector<std::string>& argv,
                     const std::vector<std::string>& envp, std::string& error) {
    const uint64_t bottom = kStackTop - kStackSize;
    if (!cpu.map(bottom, kStackSize, frost::ReadWrite)) { error = "cannot map the stack"; return 0; }
    map.add(bottom, kStackTop);

    uint64_t top = kStackTop;
    bool ok = true;
    auto push_bytes = [&](const void* data, size_t len) {
        top -= len;
        ok = ok && cpu.write(top, data, len);
        return top;
    };
    auto push_string = [&](const std::string& s) { return push_bytes(s.c_str(), s.size() + 1); };

    const uint64_t execfn = push_string(argv[0]);
    const uint64_t platform = push_string("aarch64");
    std::vector<uint64_t> arg_ptrs, env_ptrs;
    for (const auto& a : argv) arg_ptrs.push_back(push_string(a));
    for (const auto& e : envp) env_ptrs.push_back(push_string(e));
    uint8_t random_bytes[16];
    std::random_device rd;
    for (auto& b : random_bytes) b = uint8_t(rd());
    top &= ~uint64_t(15);
    const uint64_t random = push_bytes(random_bytes, sizeof(random_bytes));

    const uint64_t auxv[][2] = {
        {AT_PHDR, image.phdr}, {AT_PHENT, image.phent}, {AT_PHNUM, image.phnum}, {AT_PAGESZ, kPageSize},
        {AT_BASE, 0}, {AT_FLAGS, 0}, {AT_ENTRY, image.entry}, {AT_UID, getuid()}, {AT_EUID, geteuid()},
        {AT_GID, getgid()}, {AT_EGID, getegid()}, {AT_HWCAP, frost::linux_hwcap()}, {AT_HWCAP2, 0},
        {AT_CLKTCK, 100}, {AT_SECURE, 0}, {AT_RANDOM, random}, {AT_EXECFN, execfn}, {AT_PLATFORM, platform},
        {AT_NULL, 0},
    };
    std::vector<uint64_t> words{arg_ptrs.size()};
    words.insert(words.end(), arg_ptrs.begin(), arg_ptrs.end());
    words.push_back(0);
    words.insert(words.end(), env_ptrs.begin(), env_ptrs.end());
    words.push_back(0);
    for (const auto& kv : auxv) words.insert(words.end(), {kv[0], kv[1]});
    top = (top - words.size() * sizeof(uint64_t)) & ~uint64_t(15);
    ok = ok && cpu.write(top, words.data(), words.size() * sizeof(uint64_t));
    if (!ok || top < bottom + kPageSize) { error = "the arguments and environment do not fit on the stack"; return 0; }
    return top;
}

}  // namespace frost_run
