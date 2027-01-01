// FunctionNames.cpp — see FunctionNames.hpp.
#include "System/Core/FunctionNames.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cxxabi.h>
#include <cstdlib>
#include <elf.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace arm64emu {
namespace {
constexpr uint64_t kLargestTable = 256u << 20;

// Reads parts of a file. Every offset and size comes from the file itself, so each is checked against its length.
class Parts {
public:
    explicit Parts(const std::string& path) : fd_(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
        struct stat info{};
        if (fd_ >= 0 && ::fstat(fd_, &info) == 0 && S_ISREG(info.st_mode)) length_ = static_cast<uint64_t>(info.st_size);
    }
    ~Parts() { if (fd_ >= 0) ::close(fd_); }
    Parts(const Parts&) = delete;
    Parts& operator=(const Parts&) = delete;
    bool read(uint64_t offset, void* to, uint64_t size) const {
        if (offset > length_ || size > length_ - offset) return false;
        for (auto* out = static_cast<char*>(to); size;) {
            const ssize_t got = ::pread(fd_, out, size, static_cast<off_t>(offset));
            if (got <= 0) return false;
            out += got; offset += static_cast<uint64_t>(got); size -= static_cast<uint64_t>(got);
        }
        return true;
    }
    template <class T> std::vector<T> table(uint64_t offset, uint64_t bytes) const {
        if (offset > length_ || bytes > length_ - offset || bytes > kLargestTable) return {};
        std::vector<T> out(bytes / sizeof(T));
        if (!read(offset, out.data(), out.size() * sizeof(T))) out.clear();
        return out;
    }
private:
    int fd_;
    uint64_t length_ = 0;
};

std::string readable(const char* name) {
    int status = 0;
    const std::unique_ptr<char, void (*)(void*)> plain(abi::__cxa_demangle(name, nullptr, nullptr, &status), std::free);
    return status == 0 && plain ? plain.get() : name;
}
}  // namespace

FunctionNames::FunctionNames(const std::string& path) {
    const Parts file(path);
    Elf64_Ehdr header;
    if (!file.read(0, &header, sizeof(header)) || std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 ||
        header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
        (header.e_machine != EM_AARCH64 && header.e_machine != EM_X86_64) || header.e_phentsize != sizeof(Elf64_Phdr))
        return;
    Elf64_Phdr unwind{};
    for (const Elf64_Phdr& part : file.table<Elf64_Phdr>(header.e_phoff, uint64_t(header.e_phnum) * sizeof(Elf64_Phdr))) {
        if (part.p_type == PT_LOAD) segments_.push_back({part.p_offset, part.p_vaddr, part.p_filesz});
        if (part.p_type == PT_GNU_EH_FRAME) unwind = part;
    }
    if (header.e_shentsize == sizeof(Elf64_Shdr)) {
        const auto sections = file.table<Elf64_Shdr>(header.e_shoff, uint64_t(header.e_shnum) * sizeof(Elf64_Shdr));
        for (const Elf64_Shdr& section : sections) {
            if ((section.sh_type != SHT_SYMTAB && section.sh_type != SHT_DYNSYM) || section.sh_link >= sections.size()) continue;
            const auto names = file.table<char>(sections[section.sh_link].sh_offset, sections[section.sh_link].sh_size);
            for (const Elf64_Sym& symbol : file.table<Elf64_Sym>(section.sh_offset, section.sh_size)) {
                const unsigned type = ELF64_ST_TYPE(symbol.st_info);
                if ((type != STT_FUNC && type != STT_GNU_IFUNC) || symbol.st_shndx == SHN_UNDEF || !symbol.st_value ||
                    symbol.st_name >= names.size())
                    continue;
                const char* name = names.data() + symbol.st_name;
                const size_t length = ::strnlen(name, names.size() - symbol.st_name);
                if (!length || length == names.size() - symbol.st_name || names_.size() + length >= UINT32_MAX) continue;
                starts_.push_back(symbol.st_value);
                if (!symbol.st_size) continue;  // it doesn't say how far it goes
                functions_.push_back({symbol.st_value, symbol.st_size, static_cast<uint32_t>(names_.size())});
                names_.append(name, length + 1);
            }
        }
    }
    // .eh_frame_hdr: four bytes saying how the rest is written, where .eh_frame is, a count, then pairs of (function, its entry),
    // both as 32-bit distances from the header. Linkers write no other form (LSB, "Exception Frame Header").
    struct { uint8_t version, frame, count, table; int32_t frame_at; uint32_t entries; } head;
    if (unwind.p_filesz >= sizeof(head) && file.read(unwind.p_offset, &head, sizeof(head)) && head.version == 1 && head.frame == 0x1b &&
        head.count == 0x03 && head.table == 0x3b && head.entries <= (unwind.p_filesz - sizeof(head)) / 8) {
        const auto pairs = file.table<int32_t>(unwind.p_offset + sizeof(head), uint64_t(head.entries) * 8);
        starts_.reserve(starts_.size() + pairs.size() / 2);
        for (size_t i = 0; i < pairs.size(); i += 2) starts_.push_back(unwind.p_vaddr + static_cast<uint64_t>(int64_t{pairs[i]}));
    }
    std::sort(starts_.begin(), starts_.end());
    starts_.erase(std::unique(starts_.begin(), starts_.end()), starts_.end());
    std::stable_sort(functions_.begin(), functions_.end(), [](const Function& a, const Function& b) { return a.start < b.start; });
}

std::string FunctionNames::at(uint64_t offset) const {
    uint64_t address = 0;
    for (const Segment& s : segments_)
        if (offset >= s.offset && offset - s.offset < s.size) address = s.address + (offset - s.offset);
    if (!address) return {};
    const auto after = std::upper_bound(functions_.begin(), functions_.end(), address, [](uint64_t a, const Function& f) { return a < f.start; });
    // Several names can share a start; the first is as good as any.
    for (auto it = after; it != functions_.begin();) {
        const uint64_t start = (--it)->start;
        if (address - start < it->size) {
            while (it != functions_.begin() && std::prev(it)->start == start && address - start < std::prev(it)->size) --it;
            return readable(names_.c_str() + it->name);
        }
        if (it == functions_.begin() || std::prev(it)->start != start) break;
    }
    const auto next = std::upper_bound(starts_.begin(), starts_.end(), address);
    if (next == starts_.begin()) return {};
    char text[40];
    std::snprintf(text, sizeof(text), "function 0x%llx", static_cast<unsigned long long>(*std::prev(next)));
    return text;
}

}  // namespace arm64emu
