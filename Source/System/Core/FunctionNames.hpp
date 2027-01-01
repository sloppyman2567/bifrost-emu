// FunctionNames.hpp — which function of an ELF file an address belongs to, for profiles.
//
// Reads the symbol tables and the table of function starts kept for unwinding (.eh_frame_hdr), not the file: a game's library
// can be half a gigabyte. A name is given only to an address inside that function. Most game libraries name next to nothing, and
// the nearest name before an address would nearly always be another function's.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace arm64emu {

class FunctionNames {
public:
    // AArch64 and x86-64 files. Empty when the file can't be read or is neither.
    explicit FunctionNames(const std::string& path);
    // For the byte at `offset` in the file: the function's name, "function 0x..." (its start, as the file's tools print it) where
    // it has none, or an empty string when the file doesn't say where functions begin.
    std::string at(uint64_t file_offset) const;
    size_t named() const { return functions_.size(); }

private:
    struct Segment { uint64_t offset, address, size; };
    struct Function { uint64_t start, size; uint32_t name; };
    std::vector<Segment> segments_;
    std::vector<Function> functions_;  // by start
    std::vector<uint64_t> starts_;     // sorted, of every function
    std::string names_;                // each ends with a NUL
};

}  // namespace arm64emu
