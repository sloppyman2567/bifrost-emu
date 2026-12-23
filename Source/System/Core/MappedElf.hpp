// MappedElf.hpp — the functions of an AArch64 ELF library that the guest's own linker mapped.
//
// Android's linker64 loads libraries without the DynamicLinker, so Memory's exec-map hook is the only news of them. These
// read the mapped file and say where its functions are in guest memory, for the host-native routines (NativeLibc.hpp,
// Inflate/NativeInflate.hpp).
#pragma once
#include <cstdint>
#include <elf.h>
#include <optional>
#include <string>
#include <vector>

namespace arm64emu {

class Memory;

struct ElfFunction {
    std::string name;
    uint64_t value;
    uint64_t size;
    bool ifunc;  // `value` is the resolver
};

// The defined functions of .symtab and .dynsym; none for a file that is not an AArch64 ELF.
std::vector<ElfFunction> elf_functions(const std::vector<uint8_t>& elf);

// The path of host descriptor `fd`, empty when it has none.
std::string mapped_file_path(int fd);
// The whole file, or nothing when it cannot be read or is larger than any library here (64 MiB).
std::vector<uint8_t> read_library(const std::string& path);

// `elf` is a library's file; guest memory [map_addr, map_addr + map_size) maps it executable from `map_offset`.
// The load base follows from the program header that mapping belongs to. False when there is none.
class MappedElf {
public:
    MappedElf(Memory& mem, const std::vector<uint8_t>& elf, uint64_t map_addr, uint64_t map_size, uint64_t map_offset);
    explicit operator bool() const { return found_; }
    std::vector<ElfFunction> functions() const { return elf_functions(elf_); }
    uint64_t address(uint64_t vaddr) const { return base_ + vaddr; }
    // Whether `f` starts in this mapping with the 32 bytes that the file has there: a wrong base or another build fails.
    bool live(const ElfFunction& f) const;
    // The file offset of an address in the mapped segment.
    std::optional<uint64_t> file_offset(uint64_t vaddr, uint64_t size) const;
    // The guest address of the first copy of `size` bytes at a multiple of `align` in any loaded segment.
    std::optional<uint64_t> find(const void* bytes, size_t size, size_t align = 1) const;

private:
    Memory& mem_;
    const std::vector<uint8_t>& elf_;
    uint64_t map_addr_, map_size_, base_ = 0;
    Elf64_Phdr segment_{};
    std::vector<Elf64_Phdr> loads_;
    bool found_ = false;
};

}  // namespace arm64emu
