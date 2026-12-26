// NativeLibc.cpp — see NativeLibc.hpp.
#include "System/Core/NativeLibc.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/MappedElf.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <cstring>
#include <iterator>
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
    remember(pc);
    const auto [it, inserted] = by_pc_.try_emplace(pc, Routine{kind, {}});
    // Bionic's memcpy and memmove are one function under two names; its overlap handling is the memmove one.
    if (!inserted && kind == NativeLibcKind::Memmove) it->second.kind = kind;
    count_.store(by_pc_.size(), std::memory_order_relaxed);
}

void NativeLibcRoutines::add(uint64_t pc, NativeLibcKind kind, const Code& code) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    remember(pc);
    by_pc_[pc] = {kind, code};
    count_.store(by_pc_.size(), std::memory_order_relaxed);
}

NativeLibcKind NativeLibcRoutines::find(uint64_t pc, const Memory& mem) const {
    if (!may_contain(pc)) return NativeLibcKind::None;
    std::shared_lock<std::shared_mutex> lock(mu_);
    const auto it = by_pc_.find(pc);
    if (it == by_pc_.end()) return NativeLibcKind::None;
    if (const auto& code = it->second.code) {
        const uint8_t* const live = mem.guest_to_host_ptr(pc, Memory::GUEST_PROT_READ, code->size());
        if (!live || std::memcmp(live, code->data(), code->size()) != 0) return NativeLibcKind::None;
    }
    return it->second.kind;
}

void NativeLibcRoutines::clear() {
    std::unique_lock<std::shared_mutex> lock(mu_);
    by_pc_.clear();
    for (auto& word : filter_) word.store(0, std::memory_order_relaxed);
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
    case NativeLibcKind::MutexLock:
    case NativeLibcKind::MutexUnlock:
    case NativeLibcKind::SinCosF:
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

// A hash of a function's code without what depends on where the linker put things: the targets of calls and of jumps that leave the
// function, and the addresses that ADR and ADRP make.
uint64_t code_fingerprint(const std::vector<uint8_t>& elf, uint64_t offset, uint64_t size) {
    const uint64_t count = size / 4;
    uint64_t hash = 0xcbf29ce484222325;
    uint32_t before = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t word;
        std::memcpy(&word, elf.data() + offset + i * 4, sizeof(word));
        uint32_t kept = word;
        if ((word & 0xfc000000) == 0x94000000) {  // BL
            kept = 0x94000000;
        } else if ((word & 0xfc000000) == 0x14000000) {  // B
            const int64_t target = static_cast<int64_t>(i) + (static_cast<int32_t>(word << 6) >> 6);
            if (target < 0 || target >= static_cast<int64_t>(count)) kept = 0x14000000;
        } else if ((word & 0x1f000000) == 0x10000000) {  // ADR, ADRP
            kept = word & 0x9f00001f;
        } else if ((word & 0xff800000) == 0x91000000 && (before & 0x9f000000) == 0x90000000 && ((word >> 5) & 31) == (before & 31)) {
            kept = word & ~0x003ffc00u;  // the ADD that completes an ADRP
        }
        for (int shift = 0; shift < 32; shift += 8) hash = (hash ^ ((kept >> shift) & 0xff)) * 0x100000001b3;
        before = word;
    }
    return hash;
}

// The builds of Bionic whose mutex functions we have read, and which keep a mutex as NativeMutex.cpp expects. Another build runs its own
// code: read it (objdump of both functions, against libc/bionic/pthread_mutex.cpp), then add what `-v` prints for it.
struct MutexBuild { uint64_t lock, unlock; };
constexpr MutexBuild kMutexBuilds[] = {
    {0x20e531ac57ac537a, 0x7af92c8a9655df0f},  // LineageOS 22.2, and Bifrost's build with the fast time conversion
    {0x5d14d619ee6a0bbb, 0xd0155f13902acffc},  // Android 15 r1, the runtime the Bionic tests fetch
};

void register_mutexes(NativeLibcRoutines& table, const std::vector<uint8_t>& elf, const MappedElf& image) {
    uint64_t at[2] = {}, print[2] = {};
    NativeLibcRoutines::Code code[2];
    for (const ElfFunction& f : image.functions()) {
        const int which = f.name == "pthread_mutex_lock" ? 0 : f.name == "pthread_mutex_unlock" ? 1 : -1;
        if (which < 0 || f.ifunc || f.size < code[0].size() || f.size > 4096 || !image.live(f)) continue;
        const auto offset = image.file_offset(f.value, f.size);
        if (!offset) continue;
        at[which] = image.address(f.value);
        print[which] = code_fingerprint(elf, *offset, f.size);
        std::memcpy(code[which].data(), elf.data() + *offset, code[which].size());
    }
    if (!at[0] || !at[1]) return;
    for (const MutexBuild& build : kMutexBuilds) {
        if (build.lock != print[0] || build.unlock != print[1]) continue;
        table.add(at[0], NativeLibcKind::MutexLock, code[0]);
        table.add(at[1], NativeLibcKind::MutexUnlock, code[1]);
        return;
    }
    table.unknown_mutexes(print[0], print[1]);
}

// The builds of Bionic's sincosf we have read, whose operations are in NativeSinCos.cpp's order. Which of them are fused is the compiler's
// choice, and it decides the last bit. Another build runs its own code: read it, then add what `-v` prints for it.
constexpr uint64_t kSinCosBuilds[] = {
    0xef59f88b07480426,  // LineageOS 22.2
    0x9d7ad021cd6c6811,  // Android 15 r1, the runtime the Bionic tests fetch
};

void register_sincosf(NativeLibcRoutines& table, const std::vector<uint8_t>& elf, const MappedElf& image) {
    for (const ElfFunction& f : image.functions()) {
        NativeLibcRoutines::Code code;
        if (f.name != "sincosf" || f.ifunc || f.size < code.size() || f.size > 4096 || !image.live(f)) continue;
        const auto offset = image.file_offset(f.value, f.size);
        if (!offset || !image.find(&kBionicSinCos, sizeof(kBionicSinCos), alignof(double))) return;
        const uint64_t print = code_fingerprint(elf, *offset, f.size);
        if (std::find(std::begin(kSinCosBuilds), std::end(kSinCosBuilds), print) == std::end(kSinCosBuilds)) {
            table.unknown_sincosf(print);
            return;
        }
        std::memcpy(code.data(), elf.data() + *offset, code.size());
        table.add(image.address(f.value), NativeLibcKind::SinCosF, code);
        return;
    }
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
    if (!sys_dbg().no_native_mutex) register_mutexes(table, elf, image);
}

void NativeLibcRoutines::on_exec_mapping(Memory& mem, uint64_t addr, uint64_t size, int fd, uint64_t offset) {
    if (size == 0 || dbg().no_native_libc) return;
    const std::string path = mapped_file_path(fd);
    const std::string name = path.substr(path.find_last_of('/') + 1);
    if (name == "libm.so") {  // Bionic's; glibc's is libm.so.6, and its code is another
        const std::vector<uint8_t> elf = read_library(path);
        if (const MappedElf image(mem, elf, addr, size, offset); image) register_sincosf(*this, elf, image);
        return;
    }
    // A libc: Bionic's and glibc's libc.so[.6], musl's libc and its loader (musl's libc is the loader).
    if (name != "libc.so" && name.rfind("libc.so.", 0) != 0 && name.rfind("libc.musl-", 0) != 0 &&
        name.rfind("ld-musl-", 0) != 0)
        return;
    const std::vector<uint8_t> elf = read_library(path);
    register_mapped_routines(*this, mem, elf, addr, size, offset);
}

}  // namespace arm64emu
