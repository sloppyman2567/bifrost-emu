// Memory.hpp — guest memory as one host reservation (thread-safe).
//
// The guest address space is a single host mapping reserved at startup:
// guest VA x lives at host address window + x (the QEMU guest_base / FEX
// layout). Host mmap(MAP_FIXED), mprotect, madvise and munmap on that
// reservation do the real work: anonymous memory, private/shared file mappings,
// page permissions and freeing. The JIT and interpreter access guest memory
// as `[window + addr]`.
//
// The reservation is as large as the host allows, from 64 TiB down to
// 512 GiB (the emulator's own fixed guest addresses reach 448 GiB). Guest
// addresses beyond it cannot be mapped: MAP_FIXED fails with ENOMEM and
// hints fall back to normal placement.
//
// Bookkeeping (taken under mu_): `vmas_` is the coalesced mapping index
// (start → end + prot), `allocations_` the mmap'd regions for munmap/
// mremap and /proc/self/maps, `free_ranges_` the reusable address ranges.
// `direct_page_flags_` mirrors the mapping state per page, lock-free, for
// the interpreter's access check and the JIT memory guard; it is a lazily
// committed host mapping, so only pages near guest mappings use memory.
//
// The guest heap and the main stack stay in the low 4 GiB (MMAP_BASE_MIN,
// STACK_TOP). Above LOW_REGION_SIZE, freed memory is returned to the host;
// in the low region it stays resident and is zeroed on reuse, which is
// faster for guests that churn buffers every frame. Only ranges up to 16 MiB
// are zeroed eagerly: a larger one (ART's 512 MiB heap) is discarded lazily,
// or it would be fully resident the moment it was mapped.
#pragma once
#include "Bifrost/Types.hpp"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace arm64emu {
class Memory {
public:
    static constexpr uint64_t PAGE_SIZE = 4096;
    static constexpr uint64_t PAGE_MASK = PAGE_SIZE - 1;
    // MAX_MMAP_LENGTH: per-allocation cap for reserving mappings (4 GiB).
    // MAP_NORESERVE reservations are exempt, as on Linux they cost nothing
    // until touched.
    // NULL_PAGE_LIMIT: addresses below this are never mapped (Linux
    // /proc/sys/vm/mmap_min_addr).
    static constexpr uint64_t MAX_MMAP_LENGTH = 4ULL * 1024 * 1024 * 1024;
    static constexpr uint64_t NULL_PAGE_LIMIT = PAGE_SIZE;
    static constexpr uint8_t GUEST_PROT_READ = 1;
    static constexpr uint8_t GUEST_PROT_WRITE = 2;
    static constexpr uint8_t GUEST_PROT_EXEC = 4;
    static constexpr uint8_t GUEST_PAGE_MAPPED = 0x80;
    // userfaultfd (SIGBUS mode) per-page state in direct_page_flags_.
    // MISSING: no content since MADV_DONTNEED or an MREMAP_DONTUNMAP move
    // (tracked once a userfaultfd exists). Exact on registered pages; native JIT
    // code may populate an unregistered one without clearing it, so registering
    // refreshes the bit from the host page table. REGISTERED: covered by a
    // UFFDIO_REGISTER_MODE_MISSING range. Touching MISSING|REGISTERED is
    // SIGBUS BUS_ADRERR; touching an unregistered MISSING page populates it.
    static constexpr uint8_t GUEST_PAGE_UFFD_MISSING = 0x10;
    static constexpr uint8_t GUEST_PAGE_UFFD_REGISTERED = 0x20;
    static constexpr uint8_t GUEST_PAGE_UFFD_BITS =
        GUEST_PAGE_UFFD_MISSING | GUEST_PAGE_UFFD_REGISTERED;
    // The low 4 GiB holds the ELF image, brk, the mmap heap (256..768 MiB)
    // and the main stack (944..1008 MiB). Allocations that do not fit there
    // continue above LOW_REGION_SIZE. Android (set_low_hints_reserved)
    // sends large unhinted maps above it, keeping low hints free for ART.
    static constexpr uint64_t LOW_REGION_SIZE = 4ULL * 1024 * 1024 * 1024;
    static constexpr uint64_t MMAP_BASE_MIN = 0x10000000ULL;     // 256 MiB
    static constexpr uint64_t MMAP_BASE_MAX = 0x30000000ULL;     // 768 MiB
    static constexpr uint64_t STACK_TOP = 0x3F000000ULL;         // 1008 MiB
    static constexpr uint64_t STACK_SIZE = 64 * 1024 * 1024;   // 64 MiB
    // Reservation sizes tried at startup, largest first.
    static constexpr uint64_t WINDOW_SIZE_MAX = 1ULL << 46;  // 64 TiB
    static constexpr uint64_t WINDOW_SIZE_MIN = 1ULL << 39;  // 512 GiB
    // Every process of a shared Binder realm, and the broker's mirror of
    // each one, uses the 39-bit user address space of Android 15's GKI
    // kernel (4 KiB pages, ARM64_VA_BITS_39 by default). The broker holds
    // up to 128 mirrors in one host process; a
    // full-size window each would exhaust x86-64's 47-bit user space.
    static constexpr uint64_t BINDER_REALM_WINDOW_SIZE = WINDOW_SIZE_MIN;
    // ASLR: per-process randomized load bias for ET_DYN executables and
    // jittered stack top. The PIE band ends well below MMAP_BASE_MIN so the
    // brk arena keeps ≥124 MiB of headroom. ET_EXEC loads at its preferred
    // vaddr (bias 0), matching kernel behavior.
    static constexpr uint64_t PIE_BASE_MIN = 0x400000ULL;
    static constexpr uint64_t PIE_JITTER = 128ull * 1024 * 1024;
    static constexpr uint64_t STACK_JITTER = 16ull * 1024 * 1024;
    explicit Memory(bool start_reporter = true, uint64_t window_max = WINDOW_SIZE_MAX);
    ~Memory();
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;
    // Effective (possibly randomized) ET_DYN load bias and main-stack
    // top. Constant across execve within one process (we reload the ELF
    // into the same Memory); BIFROST_NO_ASLR=1 pins both.
    uint64_t pie_base() const { return pie_base_; }
    uint64_t stack_top() const { return stack_top_; }
    static bool aslr_disabled();
    // Top-byte-ignore on data accesses. Android/Bionic uses tags for internal
    // allocator pointers even without MTE (a Scudo chunk header sits at
    // `pointer | 2 << 56`), so its profile has it from the start. A Linux
    // program gets it when it first enables the tagged-address ABI
    // (prctl(PR_SET_TAGGED_ADDR_CTRL)) and loses it at execve. The JIT reads it
    // while translating (data_tbi()), so a change while code runs goes through
    // Emulator::set_data_top_byte_ignore.
    void set_data_top_byte_ignore(bool enabled) {
        data_top_byte_ignore_.store(enabled, std::memory_order_relaxed);
    }
    // The host expects few tagged addresses under top-byte-ignore: the JIT strips a tag after its bound compare fails
    // instead of before every compare (FrostJIT::lazy_tags). Results are the same either way. Code already translated
    // keeps the order it was built with.
    void set_late_tag_strip(bool enabled) { late_tag_strip_.store(enabled, std::memory_order_relaxed); }
    bool late_tag_strip() const { return late_tag_strip_.load(std::memory_order_relaxed); }
    bool data_top_byte_ignore() const {
        return data_top_byte_ignore_.load(std::memory_order_relaxed);
    }
    // Android profile: unhinted mappings that do not fit below the main
    // stack go above LOW_REGION_SIZE instead of filling the low 4 GiB.
    // Linux places them top-down, high; ART and Bionic then expect low
    // hints (the boot image near 0x70000000, low-4GB heap) to be free.
    void set_low_hints_reserved(bool enabled) { low_hints_reserved_ = enabled; }
    // The address bits a data access uses under top-byte-ignore; the JIT reads this word from the window's
    // header page (JIT_UNTAG_MASK_OFF) to untag an address with one `and`.
    static constexpr uint64_t DATA_ADDRESS_MASK = 0x00FFFFFFFFFFFFFFULL;
    uint64_t data_address(uint64_t addr) const {
        return data_top_byte_ignore_ ? addr & DATA_ADDRESS_MASK : addr;
    }
    // arm64's untagged_addr(), for the address of a memory-management syscall:
    // the top byte of a user address (bit 55 clear) is a tag. A branch or an exception return drops it as well: a PC has no tag.
    static constexpr uint64_t untagged_address(uint64_t addr) {
        return (addr >> 55) & 1 ? addr : addr & DATA_ADDRESS_MASK;
    }
    // ── Mapping ───────────────────────────────────────────────────────
    // Map [addr, addr+size) read/write (ELF segments, brk, stacks).
    // Overlapping pages receive the union of their permissions.
    bool map_range(uint64_t addr, uint64_t size);
    // Standalone CPUs have no Linux null-page or stack reservation. Claim
    // only vacant pages (including address zero), never merge permissions.
    bool map_fresh(uint64_t addr, uint64_t size, uint8_t prot);
    bool map_fresh_shared(uint64_t addr, uint64_t size, int fd, uint64_t offset, uint8_t prot);
    bool is_mapped(uint64_t addr, uint64_t size) const;
    // Publish guest permissions only after the host accepts the whole range.
    bool mprotect_guest(uint64_t addr, uint64_t size, uint8_t prot,
                        int* error = nullptr);
    // Install a read-only shared device backing over an existing mapping.
    bool map_device_readonly(uint64_t addr, uint64_t size, int host_fd);
    // Put fresh anonymous storage back under [addr, addr+size) after host code
    // outside Memory replaced it in the window (a placed Vulkan map unmapped
    // with VK_MEMORY_UNMAP_RESERVE_BIT_EXT leaves a PROT_NONE reservation).
    // Contents become zero and host protection read/write; guest mapping state
    // is unchanged, so callers release the range (untrack_allocation) next.
    void restore_anonymous(uint64_t addr, uint64_t size);
    // Replace existing storage with coherent file aliases. Returns a host errno.
    int map_shared_file(uint64_t addr, uint64_t size, int fd, uint64_t offset,
                        uint8_t prot);
    int map_file(uint64_t addr, uint64_t size, int fd, uint64_t offset,
                 uint8_t prot, bool shared);
    // Called after map_file maps a file with PROT_EXEC, with the Memory lock released: (addr, length, the caller's fd, file
    // offset). The emulator uses it to find the memory routines of a libc the guest's own linker loaded; unset does nothing.
    // Close the descriptor kept for a mapped file once its last page is gone, instead of ::close. Called with `mu_` held.
    // Set it before the first mapping.
    void set_file_close_hook(std::function<void(int)> hook) { file_close_hook_ = std::move(hook); }
    void set_exec_map_hook(std::function<void(uint64_t, uint64_t, int, uint64_t)> hook) { exec_map_hook_ = std::move(hook); }
    int sync_shared(uint64_t addr, uint64_t size, int flags);
    // ── Bulk read/write ───────────────────────────────────────────────
    void write(uint64_t addr, const void* src, size_t n);
    bool compare_exchange(uint64_t addr, uint64_t expected, uint64_t desired, unsigned width, uint64_t* observed = nullptr);
    // 16-byte compare-exchange for STXP/STLXP and CASP of two X registers
    // (low word at addr). One host CMPXCHG16B where available and aligned.
    // `observed` receives the value read from memory (low, high).
    bool compare_exchange_16(uint64_t addr, uint64_t expected_lo, uint64_t expected_hi,
                             uint64_t desired_lo, uint64_t desired_hi,
                             uint64_t* observed = nullptr);
    // Validate a whole thunk output range before a host call has side effects.
    // True when a page of the range is backed by a file (see check_file_pages).
    bool check_access(uint64_t addr, size_t size, uint8_t access) const;
    // How much of a buffer a system call can use, from its start: Linux copies what fits before a bad page, or the end of a
    // mapped file, and returns that much. The whole size when even the first byte is bad, so that the copy itself fails.
    uint64_t usable_bytes(uint64_t addr, uint64_t size, uint8_t access) const;
    // The SIGBUS handler's hook for check_file_pages and copy_file_pages: an access that hit a page past the end of a
    // mapped file resumes at the returned address and reports it. 0 when `rip` is neither's access.
    static uintptr_t host_access_recovery(uintptr_t rip);
    // The JIT's direct read of code whose page flags the caller checked. False when a file behind it got shorter.
    bool read_mapped_code(uint64_t addr, void* dst, size_t n) const;
    void read(uint64_t addr, void* dst, size_t n) const;
    // BIFROST_WATCH support: interpreter snapshots its pc here so the
    // watch check in write() can attribute host+guest stores.
    static void note_interp_pc(uint64_t pc);
    // Convenience templates for fixed-width LE access.
    template<typename T> T load(uint64_t addr) const {
        T v; read(addr, &v, sizeof(T)); return v;
    }
    template<typename T> void store(uint64_t addr, T v) {
        write(addr, &v, sizeof(T));
    }
    uint32_t fetch_inst(uint64_t addr) const {
        if (__builtin_expect(addr & 3, 0)) {  // before any other fault, as the CPU checks it
            UnmappedMemory fault(addr, false);
            fault.misaligned_pc = true;
            throw fault;
        }
        uint32_t v; read_access(addr, &v, sizeof(v), GUEST_PROT_EXEC); return v;
    }
    // ── Allocators ────────────────────────────────────────────────────
    // Allocate fresh zeroed memory; returns its address, or 0 on failure.
    // A non-zero `hint` places it at exactly `hint` (MAP_FIXED), replacing
    // existing pages with zeroed ones, as Linux does.
    // direct_only selects an unmapped heap hole in the low region under
    // mu_, ignoring hints (Binder receive arenas).
    uint64_t mmap_alloc(uint64_t size, uint64_t hint = 0,
                        bool noreserve = false,
                        uint8_t prot = GUEST_PROT_READ | GUEST_PROT_WRITE |
                                       GUEST_PROT_EXEC,
                        bool direct_only = false);
    // Atomic MAP_FIXED_NOREPLACE: checks all guest mappings and reserves
    // the exact range under mu_. Returns UINT64_MAX for overlap, 0 for
    // allocation/validation failure, or the mapped address on success.
    uint64_t mmap_fixed_noreplace(uint64_t addr, uint64_t size,
                                  bool noreserve = false,
                                  uint8_t prot = GUEST_PROT_READ | GUEST_PROT_WRITE);
    // Ordinary hint: try this address, then the next free low-region gap.
    // Never replaces mappings; returns 0 if the caller should use its
    // default allocator. Check and reservation share the same lock.
    uint64_t mmap_hint(uint64_t addr, uint64_t size, bool noreserve,
                       uint8_t prot);
    // Atomic MAP_FIXED replace: evict overlapping allocations, restore host
    // prot on reclaimed guard pages, reclaim free ranges, and track the new
    // mapping under one mu_ hold (no untrack/alloc gap for racing mmaps).
    // zero_contents=false preserves bytes (PROT_NONE guard / musl brk
    // metadata); true gives fresh-zero anonymous semantics. Returns the
    // address on success, 0 on failure (caller maps to -ENOMEM).
    uint64_t mmap_fixed_replace(uint64_t addr, uint64_t size, bool noreserve,
                                bool zero_contents,
                                uint8_t prot = GUEST_PROT_READ | GUEST_PROT_WRITE);
    // Resize an allocation, preserving bytes and per-page permissions.
    // Relocation requires may_move; fixed_addr requests an exact destination.
    uint64_t mremap_grow(uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                         bool may_move = true, uint64_t fixed_addr = 0);
    // munmap: unmap [addr, addr+size), split partially covered allocations
    // and return the freed ranges to free_ranges_ for reuse.
    void untrack_allocation(uint64_t addr, uint64_t size);
    // Reset the allocation cursors after execve: the old image's heap is
    // gone, so new mmaps start from a fresh-process layout instead of the previous high-water mark.
    // Linux also drops old free-range hints: previously freed heap pages must not
    // be handed to the interpreter immediately next to the new image's brk.
    void reset_allocator_cursors(bool forget_free_ranges = false) {
        std::unique_lock<std::shared_mutex> g(mu_);
        if (forget_free_ranges) free_ranges_.clear();
        mmap_next_ = MMAP_BASE_MIN;
        high_next_ = LOW_REGION_SIZE;
    }
    // Held across a host fork() so the child's copy of mu_ is not locked by a thread that does not exist there.
    std::shared_mutex& mutex_for_fork() { return mu_; }
    // In the fork child, after taking mutex_for_fork() in the parent: a read/write lock records the queue of threads
    // waiting for it, and the child's copy would hand the lock to a waiting writer that does not exist there.
    // The index it guards was consistent when the parent took it, and no other thread exists in the child.
    void reset_mutex_in_fork_child() { new (&mu_) std::shared_mutex(); }
    // MADV_DONTNEED: discard covered pages without unmapping them.
    // Anonymous pages read back as zero; file pages refault from
    // the file. mimalloc reuses decommitted segments as "initially zero".
    // Returns EINVAL if some of the pages are locked in memory (they stay), as Linux does, else 0.
    int madvise_dontneed(uint64_t addr, uint64_t len);
    // The mlock family and MADV_WIPEONFORK/MADV_KEEPONFORK: guest pages are host pages, so the host does the work, within
    // its own RLIMIT_MEMLOCK. Returns 0 or an errno; ENOMEM, after the mapped pages, if some of the range isn't mapped.
    enum class PageLock { Unlock, Lock, LockOnFault };
    int lock_pages(uint64_t addr, uint64_t size, PageLock mode);
    int advise_fork(uint64_t addr, uint64_t size, bool wipe);
    // How much of [addr, addr + size) is mapped before the first hole, whatever the protection. Walks the mappings, not the pages.
    uint64_t mapped_length(uint64_t addr, uint64_t size) const;
    // MADV_REMOVE (mm/madvise.c madvise_remove): punch a hole in the file
    // behind a writable shared mapping, so the pages read back as zero.
    // Pages are visited in address order and the first failure stops:
    // EINVAL for storage with no file (private anonymous), EACCES for a
    // private file or shared mapping of a read-only fd. Unmapped holes give ENOMEM once
    // the rest is done. addr is page-aligned and len page-rounded; returns
    // 0 or a host errno. ART's CMC arena release relies on EINVAL for
    // private arenas: success makes it skip zeroing them, and stale bytes
    // become live DexCache entries.
    int madvise_remove(uint64_t addr, uint64_t len);
    // ── userfaultfd (SIGBUS mode) ─────────────────────────────────────
    // Missing-page tracking starts with the first userfaultfd and stays on.
    // The state lives in direct_page_flags_ for every guest page.
    void enable_uffd_tracking();
    // Every registered missing page faults on the host too, so native code needs no software check to notice one.
    // False once the host cannot do that (no userfaultfd or MREMAP_DONTUNMAP, unreadable pagemap, a refused call).
    bool host_covers_missing() const { return host_covers_missing_.load(std::memory_order_acquire); }
    // A page of anonymous guest memory: a host SIGBUS there is the host userfaultfd's, never a file's end.
    bool anonymous_page(uint64_t addr) const;
    bool uffd_tracking() const { return uffd_tracking_.load(std::memory_order_acquire); }
    // For the periodic statistics: pages that need software checks now, how
    // often the flag went on, and whether it is sticky.
    struct SoftwareCheckStats {
        uint64_t pages = 0, activations = 0;
        bool sticky = false;
    };
    SoftwareCheckStats software_check_stats() const {
        return {software_check_pages_.load(std::memory_order_relaxed),
                software_check_activations_.load(std::memory_order_relaxed),
                software_checks_sticky_.load(std::memory_order_relaxed)};
    }
    // Set while some page's host protection admits a native access the guest
    // must not make (software_check_page): a userfaultfd registered missing
    // page, whose host page may read zero. The JIT then checks page flags on
    // every access. ART calls
    // userfaultfd when libart loads but has registered missing pages only
    // while a compaction runs, so the flag is normally clear. Sticky instead
    // when /proc/self/pagemap is unreadable (refresh_missing_locked).
    // It lives at JIT_SOFTWARE_CHECKS_OFF below direct_window() (in the readable
    // header page in front of the reservation), so generated code tests it
    // with one `cmp byte [window_base + off], 0` through its window register.
    //
    // The header page ends WINDOW_GUARD_GAP below the window base, and the gap
    // stays PROT_NONE. Generated code adds a guest address to the base, and for
    // a Linux guest it does so without a bound check (access_unguarded), so a
    // guest address in 2^64 - WINDOW_GUARD_GAP .. 2^64 - 1 (a small negative
    // offset from zero) lands in the gap and faults; with the header right
    // below the base it read and wrote the JIT's own fields. Offsets below
    // must fit a 32-bit displacement.
    static constexpr uint64_t WINDOW_GUARD_GAP = 1ULL << 30;  // 1 GiB
    static constexpr int32_t JIT_HEADER_END_OFF = -static_cast<int32_t>(WINDOW_GUARD_GAP);
    static constexpr int32_t JIT_SOFTWARE_CHECKS_OFF = JIT_HEADER_END_OFF - 8;
    // DATA_ADDRESS_MASK, written once for every window whether or not TBI is on, so the TBI untag is one
    // `and reg, [window_base + JIT_UNTAG_MASK_OFF]`.
    static constexpr int32_t JIT_UNTAG_MASK_OFF = JIT_HEADER_END_OFF - 16;
    // Two tables for access widths 1..64 sit below that in the same header
    // page, so generated code bounds-checks an address with one
    // `cmp reg, [window_base + off]` instead of loading a 64-bit immediate.
    // A bound is the first address an access of that width must not start at
    // (window_size - width + 1); generated code diverts with `jae`. The gate
    // (jit_window_limit_off) holds the bound while the flag is clear and 0 while
    // it is set, so one compare covers both and every address diverts to the
    // checked path, which compares with the real bound (jit_window_bound_off).
    static constexpr uint64_t JIT_WINDOW_LIMIT_MAX_WIDTH = 64;
    static constexpr int32_t JIT_WINDOW_LIMITS_OFF =
        JIT_UNTAG_MASK_OFF - 8 * static_cast<int32_t>(JIT_WINDOW_LIMIT_MAX_WIDTH);
    static constexpr int32_t JIT_WINDOW_BOUNDS_OFF =
        JIT_WINDOW_LIMITS_OFF - 8 * static_cast<int32_t>(JIT_WINDOW_LIMIT_MAX_WIDTH);
    // The address of direct_page_flags_, for the checked path's flag loads.
    static constexpr int32_t JIT_PAGE_FLAGS_OFF = JIT_WINDOW_BOUNDS_OFF - 8;
    static_assert(JIT_HEADER_END_OFF - JIT_PAGE_FLAGS_OFF <= static_cast<int32_t>(PAGE_SIZE),
                  "the JIT's window fields must fit the header page");
    static constexpr int32_t jit_window_limit_off(uint64_t width) {
        return JIT_WINDOW_LIMITS_OFF + 8 * static_cast<int32_t>(width - 1);
    }
    static constexpr int32_t jit_window_bound_off(uint64_t width) {
        return JIT_WINDOW_BOUNDS_OFF + 8 * static_cast<int32_t>(width - 1);
    }
    const std::atomic<bool>* jit_software_checks() const { return jit_software_checks_; }
    // UFFDIO_REGISTER/UNREGISTER of [addr, addr+len): the range is already
    // validated by the caller. Only mapped private anonymous pages are covered;
    // returns -EINVAL if none is, or if a file-backed page is included.
    int uffd_register(uint64_t addr, uint64_t len, bool registered);
    // A forked child inherits no registration (no UFFD_FEATURE_EVENT_FORK);
    // its missing pages become ordinary zero pages.
    void uffd_drop_registrations();
    // UFFDIO_COPY (copy, from guest address src) / UFFDIO_ZEROPAGE of whole
    // pages. Returns bytes filled, or -ENOENT when [dst, dst+len) is not one
    // registered range, -EFAULT for an unreadable source page, or -EEXIST at
    // the first present page.
    int64_t uffd_fill(uint64_t dst, uint64_t src, uint64_t len, bool copy);
    // MREMAP_DONTUNMAP: move [old_addr, +len) to fixed_addr (or a new
    // range when 0). The old range stays mapped with its permissions and
    // registration, but empty. Returns the new address or -errno.
    int64_t mremap_dontunmap(uint64_t old_addr, uint64_t len, uint64_t fixed_addr);
    // Off: mremap_dontunmap copies every run, as on a host whose kernel
    // refuses the page-table move (before Linux 5.7). For tests.
    void set_host_page_moves(bool on) { host_page_moves_.store(on, std::memory_order_relaxed); }
    // ── Host userfaultfd (HostUserfault.cpp) ──────────────────────────
    // Once the caller's host SIGBUS handler passes the faults it does not
    // claim to resolve_host_userfault, every range the guest registers is
    // registered with the host kernel too.
    static void enable_host_userfault();
    // True: run the faulting host access again. Async-signal-safe.
    static bool resolve_host_userfault(const void* address);
    bool host_userfault_armed(uint64_t addr) const;
    // Isolated callback-stack allocation: usable_size bytes with a
    // PROT_NONE guard page on BOTH sides, placed like a normal mmap_alloc
    // block. Host-thread guest callbacks (audio pump, GLFW / SDL / Android
    // runners) execute on these stacks; an overflow hits the guard and
    // faults loudly instead of shredding neighboring malloc chunks.
    // Returns the usable base; the caller sets sp = base + usable_size.
    uint64_t mmap_alloc_callback_stack(uint64_t usable_size);
    // Exact-address lookup in the allocation map (start → page-aligned
    // size). Returns {false, 0} when `addr` is not a tracked allocation
    // start.
    std::pair<bool, uint64_t> find_allocation(uint64_t addr) const {
        std::shared_lock<std::shared_mutex> g(mu_);
        auto it = allocations_.find(addr);
        if (it == allocations_.end()) return {false, 0};
        return {true, it->second};
    }
    // Bytes of [addr, addr + want) a host writeback may touch. Inside a
    // tracked allocation: `want` clamped to its end. Outside every
    // allocation: 0, or with `allow_untracked` (guest stack, brk and ELF
    // data, which map_range installs untracked) `want` clamped to the next
    // tracked allocation. Allocations are disjoint, so this is one lookup;
    // thunks call it per writeback, never a full allocations_snapshot().
    size_t allocation_room(uint64_t addr, size_t want, bool allow_untracked) const {
        if (!want) return 0;
        std::shared_lock<std::shared_mutex> g(mu_);
        auto next = allocations_.upper_bound(addr);
        if (next != allocations_.begin()) {
            const auto& prev = *std::prev(next);
            if (addr - prev.first < prev.second) {
                const uint64_t room = prev.second - (addr - prev.first);
                return want <= room ? want : static_cast<size_t>(room);
            }
        }
        if (!allow_untracked) return 0;
        if (next != allocations_.end() && next->first - addr < want)
            return static_cast<size_t>(next->first - addr);
        return want;
    }
    // ── Atomics ───────────────────────────────────────────────────────
    // Used by LSE atomics (CAS) and futex. Returns true if swapped.
    bool atomic_cas_32(uint64_t addr, uint32_t expected, uint32_t desired);
    bool atomic_cas_64(uint64_t addr, uint64_t expected, uint64_t desired);
    // ── Fixed-width accessors ─────────────────────────────────────────
    uint32_t load_32(uint64_t addr) const { return load<uint32_t>(addr); }
    uint64_t load_64(uint64_t addr) const { return load<uint64_t>(addr); }
    void store_32(uint64_t addr, uint32_t v) { store<uint32_t>(addr, v); }
    void store_64(uint64_t addr, uint64_t v) { store<uint64_t>(addr, v); }
    // ── Diagnostics ───────────────────────────────────────────────────
    // Number of mapped guest pages.
    size_t page_count() const;
    // Snapshot of currently-tracked allocations (start → page-aligned size),
    // copied under the lock. A full walk of the map: to ask about one
    // address use allocation_room.
    std::vector<std::pair<uint64_t, uint64_t>> allocations_snapshot() const {
        std::shared_lock<std::shared_mutex> g(mu_);
        std::vector<std::pair<uint64_t, uint64_t>> out;
        out.reserve(allocations_.size());
        for (const auto& kv : allocations_) {
            out.emplace_back(kv.first, kv.second);
        }
        return out;
    }
    // ── /proc/self/maps ───────────────────────────────────────────────
    // A file as Linux names it in maps: device, inode and path. `path` is
    // a host path when `host_path`, translated to the guest view by VFS.
    struct FileIdentity {
        std::string path;
        bool host_path = false;
        uint64_t dev = 0, inode = 0;
    };
    // Loaders that copy ELF bytes instead of mapping the file attribute
    // [addr, addr+size) to file bytes at `offset`, as the kernel would name
    // the PT_LOAD mapping. Replaced or unmapped storage drops the name.
    void name_image(uint64_t addr, uint64_t size, uint64_t offset,
                    const FileIdentity& file);
    // One maps line: a run of equal protection and file identity, with
    // contiguous file offsets. Anonymous runs have no `file`.
    struct MappingView {
        uint64_t start = 0, end = 0;
        uint8_t prot = 0;
        bool shared = false;
        uint64_t offset = 0;
        std::shared_ptr<const FileIdentity> file;
    };
    // The list `mappings_snapshot` returns: shared and immutable, so holding it keeps it valid while mappings change.
    class MappingsSnapshot {
    public:
        MappingsSnapshot() = default;
        explicit MappingsSnapshot(std::shared_ptr<const std::vector<MappingView>> list) : list_(std::move(list)) {}
        std::vector<MappingView>::const_iterator begin() const { return list_->begin(); }
        std::vector<MappingView>::const_iterator end() const { return list_->end(); }
        size_t size() const { return list_ ? list_->size() : 0; }
        bool same_list(const MappingsSnapshot& other) const { return list_ && list_ == other.list_; }
    private:
        std::shared_ptr<const std::vector<MappingView>> list_;
    };
    // Every guest mapping in address order, PROT_NONE reservations included. Built once per change of the mappings
    // (`mappings_generation_`) and shared by every caller until the next one: a guest that reads /proc/self/maps in a
    // loop must not pay the per-page walk and a stat of every file backing on each read.
    MappingsSnapshot mappings_snapshot() const;
    // The snapshot's sizes in pages: all of it, the executable part, and the private writable rest. Kept up to date with the
    // mapping index: Unity reads statm about 100 times a second while its mappings change, and has thousands of them.
    struct MappingTotals { uint64_t pages = 0, text = 0, data = 0; };
    MappingTotals mapping_totals() const;
    // What `count` pages from page number `first_page` are, for /proc/self/pagemap: one byte each,
    // 0 unmapped, 1 anonymous, 2 file-backed (mapped or loader-named). One lock, no allocation:
    // a snapshot of every mapping per entry made a pagemap scan cost seconds of CPU.
    void page_kinds(uint64_t first_page, size_t count, uint8_t* kinds) const;
    // The file a guest code address was mapped or loaded from, for the JIT's
    // persistent cache: a hash of the file's path and the address's offset in
    // it. False for anonymous memory and files without a stable path (memfd,
    // deleted files), whose contents cannot be found again by name.
    struct CodeOrigin {
        uint64_t file_key = 0;
        uint64_t file_offset = 0;
    };
    bool code_origin(uint64_t addr, CodeOrigin& out) const;
    // Other executable MAP_SHARED views of these bytes, as (guest address,
    // length). The caller invalidates translations after releasing mu_.
    using CodeRanges = std::vector<std::pair<uint64_t, uint64_t>>;
    CodeRanges executable_aliases(uint64_t addr, uint64_t size) const;
    // ── The reservation ───────────────────────────────────────────────
    // The JIT addresses guest memory as `[window_base + guest_addr]` after
    // checking guest_addr + width <= window_size().
    uint8_t* direct_window() const { return direct_window_; }
    uint64_t window_size() const { return window_size_; }
    const std::atomic<uint8_t>* direct_page_flags() const {
        return direct_page_flags_;
    }
    bool in_direct_window(uint64_t addr) const { return addr < window_size_; }
    // The host address of the aligned 32-bit word at `addr` when it lies in a
    // writable MAP_SHARED file mapping (a memfd, ashmem region or file), else
    // nullptr. A futex there must be a host futex: the kernel keys it by the
    // shared page, so another mapping of that page, in this process or another,
    // reaches the same waiters.
    volatile uint32_t* shared_futex_word(uint64_t addr) const;
    // Translate a guest range to a host pointer, or nullptr when any byte
    // of it is not accessible with `access` (thunk pointer arguments).
    uint8_t* guest_to_host_ptr(uint64_t guest_addr,
                               uint8_t access = GUEST_PROT_READ,
                               size_t size = 1) const {
        if (!(access & GUEST_PROT_EXEC)) guest_addr = data_address(guest_addr);
        if (size && guest_addr < window_size_ &&
            size <= window_size_ - guest_addr &&
            range_accessible(guest_addr, size, access)) {
            return direct_window_ + guest_addr;
        }
        return nullptr;
    }
private:
    std::function<void(uint64_t, uint64_t, int, uint64_t)> exec_map_hook_;
    std::function<void(int)> file_close_hook_;  // before file_pages_, which uses it on destruction
    void record_write(uint64_t addr, const void* src, size_t n);
    std::atomic<bool> data_top_byte_ignore_{false};
    std::atomic<bool> late_tag_strip_{false};
    bool low_hints_reserved_ = false;
    static constexpr uint8_t PAGE_MAPPED = GUEST_PAGE_MAPPED;
    uint8_t* direct_window_ = nullptr;
    uint64_t window_size_ = 0;
    std::atomic<uint8_t>* direct_page_flags_ = nullptr;
    struct Vma {
        uint64_t end = 0;
        uint8_t prot = 0;
    };
    bool range_mapped_locked(uint64_t lo, uint64_t hi) const;
    int map_file_impl(uint64_t addr, uint64_t size, int fd, uint64_t offset,
                      uint8_t prot, bool shared, bool fresh);
    bool range_overlaps_locked(uint64_t lo, uint64_t hi) const;
    // Undo lock_pages and advise_fork on pages that are going away: the window's host pages outlive a guest mapping.
    void reset_host_page_state(uint64_t lo, uint64_t hi);
    template <typename Fn> int for_mapped_parts(uint64_t addr, uint64_t size, Fn&& apply);
    std::atomic<bool> host_page_state_{false};  // lock_pages or advise_fork was used
    uint64_t mmap_noreplace(uint64_t addr, uint64_t size, bool noreserve,
                            uint8_t prot, bool ordinary_hint);
    bool mapping_prot_at_locked(uint64_t addr, uint8_t& prot) const;
    bool range_accessible(uint64_t addr, size_t size, uint8_t access) const;
    // For ranges with file pages, after check_access: throw the guest's SIGBUS when the file got shorter than its
    // mapping. The check comes just before an instruction's access; the copy is one recoverable access, so it also
    // survives a file that shrinks meanwhile, and may have copied a part.
    void check_file_pages(uint64_t addr, size_t size, bool write) const;
    bool check_ordered_access(uint64_t addr, size_t size, uint8_t access) const;
    void copy_file_pages(uint64_t addr, void* dst, const void* src, size_t n, bool write) const;
    void split_vma_locked(uint64_t at);
    void erase_vma_locked(uint64_t lo, uint64_t hi);
    // First page-aligned address >= from where `size` bytes are unmapped
    // and end at or below `limit`; 0 if there is none.
    uint64_t find_gap_locked(uint64_t from, uint64_t limit, uint64_t size) const;
    // Record [lo, hi) as mapped with `prot` (or OR it into existing pages
    // when `combine`), update the page flags and the host protection.
    // Page flags carry PAGE_MAPPED only for pages with some access, so a
    // huge PROT_NONE reservation costs no flag writes; vmas_ still records
    // it. keep_uffd preserves the userfaultfd bits (protect_range has already
    // applied the host protection in this case).
    void set_mapping_locked(uint64_t lo, uint64_t hi, uint8_t prot,
                            bool combine, bool keep_uffd = false);
    // Unmap [lo, hi): flags cleared, host PROT_NONE, memory released above
    // the low region.
    void clear_mapping_locked(uint64_t lo, uint64_t hi);
    // Fresh-zero anonymous contents for [lo, hi), which must be private.
    void zero_range_locked(uint64_t lo, uint64_t hi, bool noreserve);
    // Validated, aligned range. File moves must catch host protection failures
    // before publishing a run, so they can retry by page or discard the target.
    bool protect_range(uint64_t lo, uint64_t hi, uint8_t prot, int* error);
    bool set_direct_prot(uint64_t lo, uint64_t hi, int prot) const;
    void read_access(uint64_t addr, void* dst, size_t n, uint8_t access) const;
    // Use shared_mutex for reader-writer locking.
    mutable std::shared_mutex mu_;
    // Counts changes to `vmas_`, `file_pages_` and `image_runs_`, only under an exclusive `mu_`. Every function that
    // alters one of them calls `mappings_changed_locked`; readers under a shared `mu_` compare it with the generation
    // their cached `mappings_snapshot` was built at.
    uint64_t mappings_generation_ = 0;
    void mappings_changed_locked() {
        ++mappings_generation_;
        no_exec_alias_page_.store(UINT64_MAX, std::memory_order_release);
    }
    mutable std::mutex snapshot_mu_;  // guards the two fields below; taken inside `mu_`, never around it
    mutable MappingsSnapshot snapshot_cache_;
    mutable uint64_t snapshot_generation_ = UINT64_MAX;
    // Host file mappings retain Linux COW/refault semantics in the guest
    // reservation. Keep the fd for fallocate and mremap after guest close.
    using FileKey = std::pair<uint64_t, uint64_t>;  // device, inode
    struct FileBacking {
        FileKey key{};
        uint64_t base = 0, length = 0, mapped_pages = 0;
        uint64_t file_offset = 0;
        int fd = -1;
        bool writable = false;
        bool shared = false;
        // code_origin's path hash: 0 until first asked, kNoStableFile when
        // the descriptor names no file that a later run could open again.
        mutable std::atomic<uint64_t> path_key{0};
        const std::function<void(int)>* close_hook = nullptr;  // Memory::file_close_hook_
        ~FileBacking();
    };
    static constexpr uint64_t kNoStableFile = 1;
    struct FilePage {
        std::shared_ptr<FileBacking> backing;
        uint64_t offset = 0;  // from the start of the original mapping
    };
    std::map<uint64_t, FilePage> file_pages_;  // keyed by page number
    // One entry per shared mapping, borrowed from file_pages_ until its
    // final page goes away. Partial replacements leave holes in the span.
    std::multimap<FileKey, FileBacking*> shared_views_;
    std::atomic<bool> may_have_aliases_{false};
    // A cache sweep issues one instruction per line. Cache only a negative
    // page lookup, populated under shared mu_ and cleared under exclusive mu_.
    mutable std::atomic<uint64_t> no_exec_alias_page_{UINT64_MAX};
    void drop_file_page_locked(FileBacking& backing);
    const FilePage* file_page_locked(uint64_t addr) const;
    // Restore anonymous storage over file mappings in [lo, hi), and drop
    // loader image names there.
    void detach_file_locked(uint64_t lo, uint64_t hi);
    // Loader image names (name_image), disjoint and keyed by start.
    struct ImageRun {
        uint64_t end = 0;
        uint64_t offset = 0;  // file offset of the run's start
        std::shared_ptr<const FileIdentity> file;
    };
    std::map<uint64_t, ImageRun> image_runs_;
    void forget_images_locked(uint64_t lo, uint64_t hi);
    std::map<uint64_t, Vma> vmas_;
    // `vmas_` added up, by every function that adds, removes or reprotects one. `data` leaves out the pages of shared file
    // mappings, so the functions that change `file_pages_` keep it in step as well.
    MappingTotals vma_totals_;
    static bool counts_as_data(uint8_t prot) { return (prot & (GUEST_PROT_WRITE | GUEST_PROT_EXEC)) == GUEST_PROT_WRITE; }
    void count_vma_locked(uint64_t lo, uint64_t hi, uint8_t prot, bool added);
    uint64_t shared_pages_locked(uint64_t lo, uint64_t hi) const;  // pages of shared file mappings in [lo, hi)
    uint64_t shared_data_locked(uint64_t lo, uint64_t hi) const;   // those of them that count_vma_locked calls data
    // Tracked allocations (start → page-aligned size), ordered so munmap and
    // MAP_FIXED find their overlaps without scanning every allocation. The
    // ranges are disjoint: fixed maps evict overlaps, no-replace maps refuse
    // them, and other paths take free-range or bump space.
    std::map<uint64_t, uint64_t> allocations_;
    // Allocations intersecting [lo, hi), in address order.
    std::vector<std::pair<uint64_t, uint64_t>> allocation_overlaps_locked(uint64_t lo,
                                                                          uint64_t hi) const;
    // Reclaimed (munmap'd) address ranges available for reuse, keyed by
    // start address → size. Kept coalesced so mmap_alloc can first-fit
    // and hand back the addresses the guest freed (a bump-only allocator
    // marched musl's heap until mmap failed and mallocng built its arena
    // at address 0).
    std::map<uint64_t, uint64_t> free_ranges_;
    std::atomic<bool> uffd_tracking_{false};
    std::atomic<bool> host_page_moves_{true};  // set_host_page_moves
    // Host userfaultfd (HostUserfault.cpp). host_armed_ (start → end, the ranges
    // registered with the host) and the _locked functions need mu_.
    static constexpr int kHostUffdUntried = -2;
    std::atomic<int> host_uffd_{kHostUffdUntried};  // -1: the host offers none
    std::map<uint64_t, uint64_t> host_armed_;
    bool open_host_userfault_locked();
    bool arm_host_userfault_locked(uint64_t lo, uint64_t hi);  // false: not armed, and host_covers_missing() is off
    std::atomic<bool> host_covers_missing_{false};
    // Nonzero while a range is armed before its page flags say so: resolve_host_userfault waits.
    std::atomic<int> host_arming_{0};
    // Moves one run of equal permissions: by the host's page tables, in parts where it spans host mappings, else by copy.
    void move_run_locked(uint64_t from, uint64_t to, uint64_t bytes, uint8_t prot, bool arm);
    void disarm_host_userfault_locked(uint64_t lo, uint64_t hi);
    bool host_armed_locked(uint64_t addr) const;
    // One page of a fill: 1 installed, 0 write it as usual, negative errno.
    int host_userfault_fill_locked(uint64_t at, const uint8_t* src);
    void close_host_userfault_locked();
    void release_host_userfault();  // the destructor's
    // Pages carrying GUEST_PAGE_UFFD_REGISTERED; under mu_.
    uint64_t uffd_registered_pages_ = 0;
    // Marks the registered pages of [lo, hi) missing and arms them, ahead of a discard.
    void claim_registered_locked(uint64_t lo, uint64_t hi);
    // Whether the page at addr (any alignment) can be read as a fill's source.
    bool fill_source_locked(uint64_t addr);
    std::atomic<bool>* jit_software_checks_ = nullptr;  // in the header page
    // The access a page with VMA permissions `prot` grants, as Linux arm64's
    // protection_map (arch/arm64/mm/mmap.c) sets its PTE: VM_WRITE and VM_EXEC
    // pages are readable, private and shared alike. Execute-only needs Enhanced
    // PAN (ARMv8.7), which the emulated Cortex-A72 lacks. The VMA keeps the
    // requested flags (-w-s or --xp in /proc/self/maps).
    static constexpr uint8_t effective_page_prot(uint8_t prot) {
        return (prot & (GUEST_PROT_WRITE | GUEST_PROT_EXEC))
            ? static_cast<uint8_t>(prot | GUEST_PROT_READ) : prot;
    }
    // A page native JIT code must not access through host protection alone:
    // userfaultfd registered and missing (its host page may read zero, unless
    // host_covers_missing(): it then faults there too, HostUserfault.cpp). Every
    // other mapped page's host protection grants exactly its guest access.
    static constexpr bool software_check_page(uint8_t flags) {
        return (flags & PAGE_MAPPED) &&
               (flags & GUEST_PAGE_UFFD_BITS) == GUEST_PAGE_UFFD_BITS;
    }
    // Every page-flag change under mu_ goes through here, keeping the count of
    // software_check_page pages and the JIT flag (raised before the page changes,
    // cleared after the last one does).
    void set_page_flags_locked(uint64_t page, uint8_t flags);
    // The flag and the gate table together (JIT_WINDOW_LIMITS_OFF).
    void set_software_checks(bool on);
    // Set MISSING on pages in [lo, hi) without a host page-table entry and
    // clear it on filled ones: native JIT code populates a page without
    // touching the bit. `armed` pages that hold only zeros are discarded so
    // they fault. False when /proc/self/pagemap cannot be read.
    bool refresh_missing_locked(uint64_t lo, uint64_t hi, bool armed);
    // Written under mu_; atomic for software_check_stats.
    std::atomic<uint64_t> software_check_pages_{0}, software_check_activations_{0};
    std::atomic<bool> software_checks_sticky_{false};
    // Allocation cursors: the low heap from MMAP_BASE_MIN (randomized), and
    // above the low region once it is full or for Android's large maps.
    uint64_t mmap_next_ = 0;
    uint64_t high_next_ = LOW_REGION_SIZE;
    // Per-process randomized ET_DYN load bias and main-stack top
    // (see pie_base()/stack_top() above).
    uint64_t pie_base_ = PIE_BASE_MIN;
    uint64_t stack_top_ = STACK_TOP;
    // Page-aligned random offset in [0, range) from /dev/urandom; falls
    // back to host stack-address entropy, then 0 (fixed layout).
    static uint64_t random_offset(uint64_t range);
    // BIFROST_MEMSTATS=N: background leak reporter (see Memory.cpp).
    void memstats_reporter(uint64_t period_secs);
    // Validate that a range lies inside the reservation and above the
    // NULL page, without wrapping.
    bool is_valid_guest_range(uint64_t addr, uint64_t size) const;
    // Guard pages for callback scratch stacks (PROT_NONE). Host code must
    // never touch them via memset/memcpy (madvise, reuse zeroing).
    std::unordered_set<uint64_t> guard_pages_;
    void add_free_range(uint64_t addr, uint64_t size);
    void remove_free_range(uint64_t addr, uint64_t size);
};
} // namespace arm64emu
