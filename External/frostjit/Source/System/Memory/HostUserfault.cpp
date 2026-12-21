// HostUserfault.cpp — the host kernel's userfaultfd behind guest SIGBUS-mode registrations.
//
// Missing pages are software flags, and every range the guest registers is registered with the host kernel too (SIGBUS
// feature, user mode). Native code that skips the software check (FrostJIT::access_unguarded) relies on the host fault alone.
// Checked code needs it as well: a check can pass just before another thread empties the page, and ART's CMC GC registers
// linear alloc before moving it because suspended threads may still run (mark_compact.cc, KernelPreparation). The JIT's fault
// handler turns the fault into the guest's SIGBUS, and UFFDIO_COPY/ZEROPAGE install pages in one step. Where the host offers
// no userfaultfd (before Linux 4.14, seccomp), nothing is armed, host_covers_missing() is false and the flags work alone.
//
// Armed means registered on the host. Every path that maps over, copies out of or unregisters a range disarms it
// first, so the emulator never meets its own registration while it holds mu_.
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <shared_mutex>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1  // Linux 5.11
#endif
namespace arm64emu {
namespace {
std::atomic<bool> g_fault_handler{false};  // enable_host_userfault
std::atomic<Memory*> g_armed{nullptr};     // the instance resolve_host_userfault serves

int open_host_uffd() {
    long fd = ::syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
    // Kernels before 5.11 refuse the flag (and let any process create one, unless the system says otherwise).
    if (fd < 0 && errno == EINVAL) fd = ::syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fd < 0) return -1;
    uffdio_api api{};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_SIGBUS;
    if (::ioctl(static_cast<int>(fd), UFFDIO_API, &api)) {
        ::close(static_cast<int>(fd));
        return -1;
    }
    return static_cast<int>(fd);
}
uint64_t monotonic_ns() {
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000000u + static_cast<uint64_t>(now.tv_nsec);
}
}  // namespace

void Memory::enable_host_userfault() { g_fault_handler.store(true, std::memory_order_release); }

bool Memory::open_host_userfault_locked() {
    const int fd = host_uffd_.load(std::memory_order_relaxed);
    if (fd != kHostUffdUntried) return fd >= 0;
    if (!g_fault_handler.load(std::memory_order_acquire)) return false;
    // One address space per process serves faults; any other keeps to its software flags.
    Memory* owner = nullptr;
    if (!g_armed.compare_exchange_strong(owner, this) && owner != this) return false;
    const int opened = open_host_uffd();
    host_uffd_.store(opened, std::memory_order_release);
    return opened >= 0;
}

bool Memory::arm_host_userfault_locked(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return true;
    if (!open_host_userfault_locked()) {
        host_covers_missing_.store(false, std::memory_order_release);
        return false;
    }
    uffdio_register range{};
    range.range.start = reinterpret_cast<uintptr_t>(direct_window_ + lo);
    range.range.len = hi - lo;
    range.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (::ioctl(host_uffd_.load(std::memory_order_relaxed), UFFDIO_REGISTER, &range)) {
        host_covers_missing_.store(false, std::memory_order_release);
        return false;
    }
    // Keep host_armed_ disjoint and coalesced.
    auto it = host_armed_.upper_bound(lo);
    if (it != host_armed_.begin() && std::prev(it)->second >= lo) --it;
    while (it != host_armed_.end() && it->first <= hi) {
        lo = std::min(lo, it->first);
        hi = std::max(hi, it->second);
        it = host_armed_.erase(it);
    }
    host_armed_.emplace(lo, hi);
    return true;
}

void Memory::disarm_host_userfault_locked(uint64_t lo, uint64_t hi) {
    if (host_armed_.empty()) return;
    auto it = host_armed_.upper_bound(lo);
    if (it != host_armed_.begin()) --it;
    while (it != host_armed_.end() && it->first < hi) {
        const uint64_t start = it->first, end = it->second;
        const uint64_t a = std::max(lo, start), b = std::min(hi, end);
        if (a >= b) {
            ++it;
            continue;
        }
        uffdio_range range{reinterpret_cast<uintptr_t>(direct_window_ + a), b - a};
        (void)::ioctl(host_uffd_.load(std::memory_order_relaxed), UFFDIO_UNREGISTER, &range);
        it = host_armed_.erase(it);
        if (start < a) host_armed_.emplace(start, a);
        if (b < end) it = std::next(host_armed_.emplace(b, end).first);
    }
}

bool Memory::host_armed_locked(uint64_t addr) const {
    auto it = host_armed_.upper_bound(addr);
    return it != host_armed_.begin() && addr < std::prev(it)->second;
}

bool Memory::host_userfault_armed(uint64_t addr) const {
    std::shared_lock<std::shared_mutex> g(mu_);
    return host_armed_locked(addr);
}

int Memory::host_userfault_fill_locked(uint64_t at, const uint8_t* src) {
    if (!host_armed_locked(at)) return 0;
    const int fd = host_uffd_.load(std::memory_order_relaxed);
    const uint64_t host = reinterpret_cast<uintptr_t>(direct_window_ + at);
    for (;;) {
        int result;
        if (src) {
            uffdio_copy copy{host, reinterpret_cast<uintptr_t>(src), PAGE_SIZE, 0, 0};
            result = ::ioctl(fd, UFFDIO_COPY, &copy);
        } else {
            uffdio_zeropage zero{{host, PAGE_SIZE}, 0, 0};
            result = ::ioctl(fd, UFFDIO_ZEROPAGE, &zero);
        }
        if (!result) return 1;
        if (errno == EAGAIN) continue;
        // The host already has a page there, or no registration: an ordinary write cannot fault.
        if (errno == EEXIST || errno == ENOENT) return 0;
        return -errno;
    }
}

void Memory::close_host_userfault_locked() {
    // In a forked child the descriptor still names the parent's address space, and the child's own mappings carry no
    // registration: close it and start over.
    const int fd = host_uffd_.exchange(kHostUffdUntried, std::memory_order_acq_rel);
    if (fd >= 0) ::close(fd);
    host_armed_.clear();
}

void Memory::release_host_userfault() {
    close_host_userfault_locked();
    Memory* self = this;
    g_armed.compare_exchange_strong(self, nullptr);
}

// A host fault the JIT did not claim: emulator or library code that checked a page and then lost it to another
// thread. It has no guest instruction to give a SIGBUS to, so it waits for the fill, as a blocking userfaultfd
// would. Async-signal-safe: atomics, clock_gettime, nanosleep, ioctl and write.
bool Memory::resolve_host_userfault(const void* address) {
    Memory* mem = g_armed.load(std::memory_order_acquire);
    if (!mem) return false;
    const int fd = mem->host_uffd_.load(std::memory_order_acquire);
    const uintptr_t at = reinterpret_cast<uintptr_t>(address);
    const uintptr_t base = reinterpret_cast<uintptr_t>(mem->direct_window_);
    if (fd < 0 || at < base || at - base >= mem->window_size_) return false;
    const uint64_t page = (at - base) / PAGE_SIZE;
    const std::atomic<uint8_t>& flags = mem->direct_page_flags_[page];
    const uint64_t start = monotonic_ns();
    const timespec nap{0, 50000};
    // Armed, but the flags are not written yet: they say nothing about this page.
    while (mem->host_arming_.load(std::memory_order_acquire) && monotonic_ns() - start < 1000000000u)
        ::nanosleep(&nap, nullptr);
    if (!software_check_page(flags.load(std::memory_order_acquire))) {
        // Filled or unregistered since the fault: run the access again. One that keeps faulting is not ours.
        static thread_local uint64_t last_page = ~0ull, since = 0;
        static thread_local unsigned repeats = 0;
        if (page != last_page || start - since > 10000000u) {
            last_page = page;
            since = start;
            repeats = 0;
        }
        return ++repeats <= 64;
    }
    while (monotonic_ns() - start < 1000000000u) {
        ::nanosleep(&nap, nullptr);
        if (!software_check_page(flags.load(std::memory_order_acquire))) return true;
    }
    // Nobody filled it (the filler may be waiting on a lock this thread holds): supply the zeros the access would
    // have read without the host registration. The guest still sees the page as missing.
    uffdio_zeropage zero{{base + page * PAGE_SIZE, PAGE_SIZE}, 0, 0};
    (void)::ioctl(fd, UFFDIO_ZEROPAGE, &zero);
    static const char note[] = "[host-userfault] a page the emulator itself touched was not filled in 1 s; zeroed\n";
    (void)!::write(STDERR_FILENO, note, sizeof(note) - 1);
    return true;
}
}  // namespace arm64emu
