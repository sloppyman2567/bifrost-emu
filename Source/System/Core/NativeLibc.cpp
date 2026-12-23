// NativeLibc.cpp — see NativeLibc.hpp.
#include "System/Core/NativeLibc.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/MappedElf.hpp"
#include "System/Memory/Memory.hpp"
#include <cstring>
#include <mutex>

namespace arm64emu {

NativeLibcKind NativeLibcRoutines::kind_of(const std::string& name) {
    if (name == "memcpy") return NativeLibcKind::Memcpy;
    if (name == "memmove") return NativeLibcKind::Memmove;
    if (name == "memset") return NativeLibcKind::Memset;
    return NativeLibcKind::None;
}

void NativeLibcRoutines::add(uint64_t pc, NativeLibcKind kind) {
    if (kind == NativeLibcKind::None || pc == 0) return;
    std::unique_lock<std::shared_mutex> lock(mu_);
    const auto [it, inserted] = by_pc_.try_emplace(pc, kind);
    // Bionic's memcpy and memmove are one function under two names; its overlap handling is the memmove one.
    if (!inserted && kind == NativeLibcKind::Memmove) it->second = kind;
    count_.store(by_pc_.size(), std::memory_order_relaxed);
}

NativeLibcKind NativeLibcRoutines::find(uint64_t pc) const {
    if (empty()) return NativeLibcKind::None;
    std::shared_lock<std::shared_mutex> lock(mu_);
    const auto it = by_pc_.find(pc);
    return it == by_pc_.end() ? NativeLibcKind::None : it->second;
}

void NativeLibcRoutines::clear() {
    std::unique_lock<std::shared_mutex> lock(mu_);
    by_pc_.clear();
    count_.store(0, std::memory_order_relaxed);
}

bool NativeLibcRoutines::run(Memory& mem, CPU& cpu, NativeLibcKind kind) {
    const uint64_t dst = cpu.regs[0], arg1 = cpu.regs[1], n = cpu.regs[2];
    if (!native_libc_takes_size(kind) || n < kNativeLibcMinBytes) return false;
    // Every byte of every range must be accessible with the right permission, or the guest routine runs and faults
    // (or is routed through a userfaultfd page) exactly as it always did. Nothing is written until all checks pass.
    uint8_t* d = mem.guest_to_host_ptr(dst, Memory::GUEST_PROT_WRITE, static_cast<size_t>(n));
    if (!d) return false;
    switch (kind) {
    case NativeLibcKind::Memset:
        std::memset(d, static_cast<int>(arg1 & 0xFF), static_cast<size_t>(n));
        break;
    case NativeLibcKind::Memcpy:
    case NativeLibcKind::Memmove: {
        const uint8_t* s = mem.guest_to_host_ptr(arg1, Memory::GUEST_PROT_READ, static_cast<size_t>(n));
        if (!s) return false;
        if (kind == NativeLibcKind::Memcpy) {
            // Overlapping memcpy is undefined; what the guest routine does with it (a forward copy in some
            // libcs, a backward one in others) is not ours to guess, so the guest routine keeps it.
            if (s < d + n && d < s + n) return false;
            std::memcpy(d, s, static_cast<size_t>(n));
        } else {
            std::memmove(d, s, static_cast<size_t>(n));
        }
        break;
    }
    case NativeLibcKind::None:
    case NativeLibcKind::Inflate:
        return false;
    }
    cpu.regs[0] = dst;       // all three return their destination
    cpu.pc = cpu.regs[30];   // as the routine's `ret` would
    calls_.fetch_add(1, std::memory_order_relaxed);
    bytes_.fetch_add(n, std::memory_order_relaxed);
    return true;
}

namespace {

// Bionic's ifunc targets, named only in its .symtab: __memcpy_aarch64, __memmove_aarch64_simd, __memset_aarch64_nt, ...
// The checked variants (__memcpy_chk) take another argument and are a different function.
NativeLibcKind implementation_kind(const std::string& name) {
    if (name.find("_chk") != std::string::npos) return NativeLibcKind::None;
    if (name.rfind("__memcpy_aarch64", 0) == 0) return NativeLibcKind::Memcpy;
    if (name.rfind("__memmove_aarch64", 0) == 0) return NativeLibcKind::Memmove;
    if (name.rfind("__memset_aarch64", 0) == 0) return NativeLibcKind::Memset;
    return NativeLibcKind::None;
}

}  // namespace

void register_symtab_routines(NativeLibcRoutines& table, const std::vector<uint8_t>& elf, uint64_t load_base) {
    for (const ElfFunction& f : elf_functions(elf)) {
        if (f.ifunc) continue;  // its value is the resolver, not the routine
        const NativeLibcKind kind = NativeLibcRoutines::kind_of(f.name);
        if (kind != NativeLibcKind::None) table.add(load_base + f.value, kind);
    }
}

void register_mapped_routines(NativeLibcRoutines& table, Memory& mem, const std::vector<uint8_t>& elf,
                              uint64_t map_addr, uint64_t map_size, uint64_t map_offset) {
    const MappedElf image(mem, elf, map_addr, map_size, map_offset);
    if (!image) return;
    for (const ElfFunction& f : image.functions()) {
        if (f.ifunc) continue;
        NativeLibcKind kind = NativeLibcRoutines::kind_of(f.name);
        if (kind == NativeLibcKind::None) kind = implementation_kind(f.name);
        if (kind != NativeLibcKind::None && image.live(f)) table.add(image.address(f.value), kind);
    }
}

void NativeLibcRoutines::on_exec_mapping(Memory& mem, uint64_t addr, uint64_t size, int fd, uint64_t offset) {
    if (size == 0 || dbg().no_native_libc) return;
    const std::string path = mapped_file_path(fd);
    const std::string name = path.substr(path.find_last_of('/') + 1);
    // A libc: Bionic's and glibc's libc.so[.6], musl's libc and its loader (musl's libc is the loader).
    if (name != "libc.so" && name.rfind("libc.so.", 0) != 0 && name.rfind("libc.musl-", 0) != 0 &&
        name.rfind("ld-musl-", 0) != 0)
        return;
    const std::vector<uint8_t> elf = read_library(path);
    register_mapped_routines(*this, mem, elf, addr, size, offset);
}

}  // namespace arm64emu
