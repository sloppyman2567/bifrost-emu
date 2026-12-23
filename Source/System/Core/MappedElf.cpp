// MappedElf.cpp — see MappedElf.hpp.
#include "System/Core/MappedElf.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unistd.h>

namespace arm64emu {
namespace {

// Every offset below comes from the file, so each read is bounds-checked against the buffer.
bool in_range(const std::vector<uint8_t>& elf, uint64_t off, uint64_t len) {
    return off <= elf.size() && len <= elf.size() - off;
}

bool read_header(const std::vector<uint8_t>& elf, Elf64_Ehdr& eh) {
    if (!in_range(elf, 0, sizeof(Elf64_Ehdr))) return false;
    std::memcpy(&eh, elf.data(), sizeof(eh));
    return std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 && eh.e_ident[EI_CLASS] == ELFCLASS64 &&
           eh.e_ident[EI_DATA] == ELFDATA2LSB && eh.e_machine == EM_AARCH64;
}

}  // namespace

std::vector<ElfFunction> elf_functions(const std::vector<uint8_t>& elf) {
    std::vector<ElfFunction> out;
    Elf64_Ehdr eh;
    if (!read_header(elf, eh) || eh.e_shentsize != sizeof(Elf64_Shdr) || eh.e_shnum == 0 || eh.e_shnum > 4096 ||
        !in_range(elf, eh.e_shoff, uint64_t(eh.e_shnum) * sizeof(Elf64_Shdr)))
        return out;
    const auto section = [&](unsigned i) {
        Elf64_Shdr sh;
        std::memcpy(&sh, elf.data() + eh.e_shoff + uint64_t(i) * sizeof(sh), sizeof(sh));
        return sh;
    };
    for (unsigned i = 0; i < eh.e_shnum; i++) {
        const Elf64_Shdr symtab = section(i);
        if ((symtab.sh_type != SHT_SYMTAB && symtab.sh_type != SHT_DYNSYM) || symtab.sh_entsize != sizeof(Elf64_Sym) ||
            symtab.sh_link >= eh.e_shnum || !in_range(elf, symtab.sh_offset, symtab.sh_size))
            continue;
        const Elf64_Shdr strtab = section(symtab.sh_link);
        if (strtab.sh_type != SHT_STRTAB || !in_range(elf, strtab.sh_offset, strtab.sh_size)) continue;
        const uint64_t count = symtab.sh_size / sizeof(Elf64_Sym);
        for (uint64_t k = 0; k < count; k++) {
            Elf64_Sym sym;
            std::memcpy(&sym, elf.data() + symtab.sh_offset + k * sizeof(sym), sizeof(sym));
            const uint8_t type = ELF64_ST_TYPE(sym.st_info);
            if ((type != STT_FUNC && type != STT_GNU_IFUNC) || sym.st_shndx == SHN_UNDEF || sym.st_value == 0 ||
                sym.st_name >= strtab.sh_size)
                continue;
            const char* name = reinterpret_cast<const char*>(elf.data() + strtab.sh_offset + sym.st_name);
            const size_t max_len = static_cast<size_t>(strtab.sh_size - sym.st_name);
            const size_t len = strnlen(name, max_len);
            if (len == max_len) continue;  // not terminated inside the table
            out.push_back({std::string(name, len), sym.st_value, sym.st_size, type == STT_GNU_IFUNC});
        }
    }
    return out;
}

std::string mapped_file_path(int fd) {
    char link[64], target[4096];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    const ssize_t n = ::readlink(link, target, sizeof(target));
    return n > 0 && n < static_cast<ssize_t>(sizeof(target)) ? std::string(target, static_cast<size_t>(n)) : std::string();
}

std::vector<uint8_t> read_library(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const std::streamoff length = file.tellg();
    if (length <= 0 || length > (64 << 20)) return {};
    std::vector<uint8_t> elf(static_cast<size_t>(length));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(elf.data()), length)) return {};
    return elf;
}

MappedElf::MappedElf(Memory& mem, const std::vector<uint8_t>& elf, uint64_t map_addr, uint64_t map_size, uint64_t map_offset)
    : mem_(mem), elf_(elf), map_addr_(map_addr), map_size_(map_size) {
    Elf64_Ehdr eh;
    if (!read_header(elf, eh) || eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 || eh.e_phnum > 256 ||
        !in_range(elf, eh.e_phoff, uint64_t(eh.e_phnum) * sizeof(Elf64_Phdr)))
        return;
    // The program header this mapping starts in, and from it the library's load base.
    constexpr uint64_t kPage = 4096;
    for (unsigned i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        std::memcpy(&ph, elf.data() + eh.e_phoff + uint64_t(i) * sizeof(ph), sizeof(ph));
        if (ph.p_type != PT_LOAD) continue;
        loads_.push_back(ph);
        const uint64_t lo = ph.p_offset & ~(kPage - 1), hi = (ph.p_offset + ph.p_filesz + kPage - 1) & ~(kPage - 1);
        if (!found_ && map_offset >= lo && map_offset < hi) { segment_ = ph; found_ = true; }
    }
    if (!found_) return;
    const uint64_t vaddr_at_map = (segment_.p_vaddr & ~(kPage - 1)) + (map_offset - (segment_.p_offset & ~(kPage - 1)));
    found_ = map_addr >= vaddr_at_map;
    base_ = map_addr - vaddr_at_map;
}

std::optional<uint64_t> MappedElf::file_offset(uint64_t vaddr, uint64_t size) const {
    if (vaddr < segment_.p_vaddr || vaddr - segment_.p_vaddr > segment_.p_filesz ||
        segment_.p_filesz - (vaddr - segment_.p_vaddr) < size)
        return std::nullopt;
    const uint64_t offset = segment_.p_offset + (vaddr - segment_.p_vaddr);
    if (!in_range(elf_, offset, size)) return std::nullopt;
    return offset;
}

bool MappedElf::live(const ElfFunction& f) const {
    uint8_t live[32];
    const std::optional<uint64_t> offset = file_offset(f.value, sizeof(live));
    const uint64_t guest = address(f.value);
    if (!offset || guest < map_addr_ || guest - map_addr_ > map_size_ || map_size_ - (guest - map_addr_) < sizeof(live))
        return false;
    try {
        mem_.read(guest, live, sizeof(live));
    } catch (...) {
        return false;
    }
    return std::memcmp(live, elf_.data() + *offset, sizeof(live)) == 0;
}

std::optional<uint64_t> MappedElf::find(const void* bytes, size_t size, size_t align) const {
    const auto* const want = static_cast<const uint8_t*>(bytes);
    for (const Elf64_Phdr& ph : loads_) {
        if (!in_range(elf_, ph.p_offset, ph.p_filesz)) continue;
        const auto begin = elf_.begin() + static_cast<std::ptrdiff_t>(ph.p_offset);
        const auto end = begin + static_cast<std::ptrdiff_t>(ph.p_filesz);
        for (auto at = begin; (at = std::search(at, end, want, want + size)) != end; ++at) {
            const uint64_t vaddr = ph.p_vaddr + static_cast<uint64_t>(at - begin);
            if (vaddr % align == 0) return address(vaddr);
        }
    }
    return std::nullopt;
}

}  // namespace arm64emu
