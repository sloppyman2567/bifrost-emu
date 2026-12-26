// NativeLibc.hpp — host-native versions of the guest libc's bulk memory routines, and the table of where they start.
//
// A guest memset or memcpy of tens of kilobytes is a loop of vector stores that the JIT guards one by one; the host's
// own routine does the same work several times faster. The loader records where the guest's memcpy, memmove and memset
// start (NativeLibcRoutines::add, from the dynamic linker's symbol table and from a static executable's .symtab), the
// JIT puts a size check and a call to `run` at the top of the block that starts there, and `run` either performs the
// whole routine and returns as the guest's `ret` would, or declines and leaves the guest's own routine to run.
//
// `run` declines (returns false) whenever it cannot prove the exact guest behaviour: a size below kNativeLibcMinBytes,
// a range that is not entirely mapped with the right access (so every fault, userfaultfd page and protection error
// happens in the guest routine, at the guest's address), and a memcpy whose ranges overlap. Nothing is written before
// the checks finish.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace arm64emu {

class CPU;
class Memory;

// The memory routines take a size in x2. Inflate is libz's inflate(x0 = stream, w1 = flush): the host adds it to the table and
// runs it itself (ExecutionContext::run_native_libc), and `NativeLibcRoutines::run` declines it. MutexLock and MutexUnlock are
// Bionic's pthread_mutex_lock and _unlock, whose simple case FrostJIT emits (CodeGen/Native/NativeMutex.cpp), and SinCosF its sincosf
// for ordinary angles (NativeSinCos.cpp); `run` never sees those three.
enum class NativeLibcKind : uint8_t { None = 0, Memcpy = 1, Memmove = 2, Memset = 3, Inflate = 4, MutexLock = 5, MutexUnlock = 6, SinCosF = 7 };
constexpr bool native_libc_takes_size(NativeLibcKind kind) { return kind >= NativeLibcKind::Memcpy && kind <= NativeLibcKind::Memset; }

// Below this the guest's own routine is as fast as leaving generated code for the host's: the exit and the call cost
// about 33 ns, and the guest routine ties them at 512 bytes (memmove loses a little) and loses from 1 KiB up
// (measured 2026-11-17 on a Ryzen 7 5800X3D, docs/archive/JIT-history.md). A size, not a ratio.
constexpr uint64_t kNativeLibcMinBytes = 1024;

// The constants of Bionic's sincosf (__sincosf_table, Arm Optimized Routines' sincosf_data.c): for quadrants 0 and 1, and for 2 and 3, the
// signs of the four quadrants, 2/pi, pi/2, five coefficients of the cosine and three of the sine. A library's sincosf is SinCosF only
// when it holds these.
struct BionicSinCosTable { double value[2][14]; };
inline constexpr BionicSinCosTable kBionicSinCos = {{
    {1, -1, -1, 1, 0x1.45F306DC9C883p-1, 0x1.921FB54442D18p0, 1, -0x1.ffffffd0c621cp-2, 0x1.55553e1068f19p-5, -0x1.6c087e89a359dp-10,
     0x1.99343027bf8c3p-16, -0x1.555545995a603p-3, 0x1.1107605230bc4p-7, -0x1.994eb3774cf24p-13},
    {1, -1, -1, 1, 0x1.45F306DC9C883p-1, 0x1.921FB54442D18p0, -1, 0x1.ffffffd0c621cp-2, -0x1.55553e1068f19p-5, 0x1.6c087e89a359dp-10,
     -0x1.99343027bf8c3p-16, -0x1.555545995a603p-3, 0x1.1107605230bc4p-7, -0x1.994eb3774cf24p-13},
}};

class NativeLibcRoutines {
public:
    // memcpy, memmove, memset by exact name; None for anything else.
    static NativeLibcKind kind_of(const std::string& name);
    // Remember that the guest routine of `kind` starts at `pc`. Safe from any thread.
    void add(uint64_t pc, NativeLibcKind kind);
    // The same for a routine that counts only while guest memory at `pc` holds `code`: a program can put a hook there.
    using Code = std::array<uint8_t, 32>;
    void add(uint64_t pc, NativeLibcKind kind, const Code& code);
    NativeLibcKind find(uint64_t pc, const Memory& mem) const;
    // An execve replaces the image: every address recorded for the old one is meaningless.
    void clear();
    // Memory's exec-map hook: the guest mapped `size` bytes of file descriptor `fd` (from `offset`) executable. When
    // the file is a libc (libc.so, libc.so.*, musl's libc and loader) or Bionic's libm.so, reads its symbols (register_mapped_routines).
    void on_exec_mapping(Memory& mem, uint64_t addr, uint64_t size, int fd, uint64_t offset);
    bool empty() const { return count_.load(std::memory_order_relaxed) == 0; }
    // The routine the guest just entered (arguments in x0-x2, return address in x30). True when it ran and the CPU
    // looks as if the guest's `ret` had executed (x0 = the destination, pc = x30); false leaves the CPU untouched.
    bool run(Memory& mem, CPU& cpu, NativeLibcKind kind);
    // Fingerprints of a Bionic's lock and unlock that the host does not know, for its statistics; 0 when there was none.
    void unknown_mutexes(uint64_t lock, uint64_t unlock) { unknown_lock_ = lock; unknown_unlock_ = unlock; }
    uint64_t unknown_mutex_lock() const { return unknown_lock_; }
    uint64_t unknown_mutex_unlock() const { return unknown_unlock_; }
    // The same for a Bionic's sincosf.
    void unknown_sincosf(uint64_t code) { unknown_sincosf_ = code; }
    uint64_t unknown_sincosf() const { return unknown_sincosf_; }
    uint64_t calls() const { return calls_.load(std::memory_order_relaxed); }
    uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

private:
    mutable std::shared_mutex mu_;
    struct Routine {
        NativeLibcKind kind;
        std::optional<Code> code;
    };
    std::unordered_map<uint64_t, Routine> by_pc_;
    std::atomic<size_t> count_{0};
    // One bit for each pc in by_pc_, shared by others: a clear one answers find() without the lock. Every new block asks.
    std::array<std::atomic<uint64_t>, 16> filter_{};
    static unsigned filter_bit(uint64_t pc) { return static_cast<unsigned>(((pc >> 2) * 0x9E3779B97F4A7C15ull) >> 54); }
    void remember(uint64_t pc) { filter_[filter_bit(pc) / 64].fetch_or(uint64_t{1} << filter_bit(pc) % 64, std::memory_order_relaxed); }
    bool may_contain(uint64_t pc) const { return filter_[filter_bit(pc) / 64].load(std::memory_order_relaxed) >> filter_bit(pc) % 64 & 1; }
    std::atomic<uint64_t> calls_{0}, bytes_{0};
    std::atomic<uint64_t> unknown_lock_{0}, unknown_unlock_{0}, unknown_sincosf_{0};
};

// Record the memcpy/memmove/memset functions in an ELF image's .symtab (an unstripped static executable has no
// dynamic symbols for them). `load_base` is where the image was mapped. IFUNC symbols are skipped: their value is
// the resolver, not the routine.
void register_symtab_routines(NativeLibcRoutines& table, const std::vector<uint8_t>& elf, uint64_t load_base);

// A libc the guest's own linker loaded (Android's Bionic) is invisible to the DynamicLinker. `elf` is that library's file;
// guest memory [map_addr, map_addr + map_size) is its executable segment's mapping of the file from `map_offset`. The
// load base follows from the program header that segment belongs to. Records the routines in .symtab and .dynsym that
// lie in the segment: memcpy, memmove and memset by name, and Bionic's ifunc targets (`__memcpy_aarch64`,
// `__memmove_aarch64_simd`, ...), which only the symbol table names. Each address is first checked: the 32 bytes at it in
// guest memory must equal the file's, so a wrong base or another build of the library records nothing. Also Bionic's
// pthread_mutex_lock and pthread_mutex_unlock, when both are builds whose code we have read.
void register_mapped_routines(NativeLibcRoutines& table, Memory& mem, const std::vector<uint8_t>& elf,
                              uint64_t map_addr, uint64_t map_size, uint64_t map_offset);

}  // namespace arm64emu
