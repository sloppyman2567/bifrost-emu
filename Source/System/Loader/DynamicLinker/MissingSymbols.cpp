// Imports that no loaded object defines: a stub that names the function if it is ever called.
#include "System/Loader/DynamicLinker.hpp"
#include "System/Memory/Memory.hpp"
#include "Bifrost/Types.hpp"
#include "Bifrost/Version.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include "System/Loader/DynamicLinker/LinkerInternal.hpp"
namespace arm64emu {
namespace {
constexpr uint32_t movz(unsigned reg, uint32_t imm16) { return 0xD2800000u | (imm16 << 5) | reg; }
// adr reg, #offset: a byte offset from the adr itself, forward and below 1 MiB here.
constexpr uint32_t adr(unsigned reg, uint32_t offset) {
    return 0x10000000u | ((offset & 3u) << 29) | ((offset >> 2) << 5) | reg;
}
constexpr uint32_t SVC_0 = 0xD4000001u;
constexpr uint32_t GUEST_SYS_WRITE = 64, GUEST_SYS_EXIT_GROUP = 94;
// ld.so's status for a failed symbol lookup.
constexpr uint32_t LOOKUP_ERROR_STATUS = 127;
}  // namespace

// What goes into a slot whose strong function import nothing defines. A call writes ld.so's "symbol lookup error" line to
// the guest's stderr and ends the process, where a zero slot crashed at pc 0 without a name. It reports at the call, not at
// load, so a program that never calls the function runs as before. 0 for everything else: a weak reference stays null
// because programs test it, and so does data.
uint64_t DynamicLinker::missing_function_stub_(const LoadedObject& obj, uint32_t sym_idx, bool plt_slot) {
    if (sym_idx == 0) return 0;
    std::string name, version;
    try {
        Elf64_Sym s;
        mem_.read(obj.symtab_addr + sym_idx * sizeof(s), &s, sizeof(s));
        if (s.st_shndx != SHN_UNDEF_ || ST_BIND_(s.st_info) != STB_GLOBAL_) return 0;
        const uint8_t type = ST_TYPE_(s.st_info);
        // Only a function is called through a PLT slot; any other word must say it holds one.
        if (!plt_slot && type != STT_FUNC_ && type != STT_GNU_IFUNC_) return 0;
        name = read_guest_cstr(mem_, obj.strtab_addr + s.st_name);
        if (name.empty()) return 0;
        if (obj.versym_addr != 0 && obj.verneed_addr != 0) {
            uint16_t index = 0;
            mem_.read(obj.versym_addr + sym_idx * 2, &index, sizeof(index));
            if ((index & 0x7FFF) >= 2) version = verneed_name_(obj, index & 0x7FFF);
        }
    } catch (...) {
        return 0;  // unreadable symbol tables: leave the slot as it was
    }
    // The names come from the file, so their length is bounded here; the whole line must fit movz.
    std::string line = std::string("[") + CODENAME + "] symbol lookup error: " +
        (obj.name.empty() ? std::string("program") : obj.name.substr(0, 1024)) + ": undefined symbol: " + name.substr(0, 1024);
    if (!version.empty()) line += ", version " + version.substr(0, 256);
    line += '\n';
    if (const auto known = missing_stubs_.find(line); known != missing_stubs_.end()) return known->second;

    const uint32_t code[] = {
        movz(0, 2),                                     // x0 = stderr
        adr(1, 7 * 4),                                  // x1 = the line, after the eight instructions
        movz(2, static_cast<uint32_t>(line.size())),    // x2 = its length
        movz(8, GUEST_SYS_WRITE), SVC_0,
        movz(0, LOOKUP_ERROR_STATUS), movz(8, GUEST_SYS_EXIT_GROUP), SVC_0,
    };
    const uint64_t size = (sizeof(code) + line.size() + 15) & ~uint64_t{15};
    if (missing_stub_next_ + size > missing_stub_end_) {
        const uint64_t bytes = (std::max<uint64_t>(size, 4096) + 4095) & ~uint64_t{4095};
        const uint64_t page = mem_.mmap_alloc(bytes);
        if (page == 0) return 0;
        missing_stub_next_ = page;
        missing_stub_end_ = page + bytes;
    }
    const uint64_t stub = missing_stub_next_;
    mem_.write(stub, code, sizeof(code));
    mem_.write(stub + sizeof(code), line.data(), line.size());
    missing_stub_next_ += size;
    if (dynlink_trace_enabled())
        fprintf(stderr, "[dynlink] no definition of '%s' for '%s': stub at 0x%llx\n", name.c_str(), obj.name.c_str(),
                static_cast<unsigned long long>(stub));
    missing_stubs_.emplace(std::move(line), stub);
    return stub;
}
}  // namespace arm64emu
