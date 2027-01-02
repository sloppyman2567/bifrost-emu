// Registered native access faults resume in generated recovery code. No
// allocation, locks, interpreter work or guest signal delivery in the handler.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/SignalAbi.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/HostPagePolicy.hpp"
#include "FrostJIT/Runtime/Host/HostCallRecord.hpp"
#include <csignal>
#include <cerrno>
#include <cstdio>
#include <new>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

namespace arm64emu {
thread_local std::atomic<FrostJIT*> FrostJIT::fault_jit_{nullptr};
static thread_local std::atomic<int> pending_signo{0};
static thread_local std::atomic<int> pending_code{0};
static thread_local std::atomic<uint64_t> pending_address{0};
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<size_t>::is_always_lock_free);
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<FrostJIT*>::is_always_lock_free);
static_assert(sizeof(std::atomic<bool>) == 1);

static struct sigaction previous_segv, previous_bus;
static std::once_flag install_once;
static bool handlers_installed = false;

static void append(char*& out, char* end, const char* text) {
    while (*text && out < end) *out++ = *text++;
}
static void append_number(char*& out, char* end, uint64_t value, unsigned base) {
    char digits[20];
    int n = 0;
    do { digits[n++] = "0123456789abcdef"[value % base]; value /= base; } while (value);
    if (base == 16) append(out, end, "0x");
    while (n && out < end) *out++ = digits[--n];
}
static uint64_t parse_hex(const char*& p) {
    uint64_t value = 0;
    for (;; ++p) {
        unsigned c = static_cast<unsigned char>(*p);
        if (c - '0' < 10) value = value * 16 + (c - '0');
        else if ((c | 32) - 'a' < 6) value = value * 16 + ((c | 32) - 'a' + 10);
        else return value;
    }
}
// The /proc/self/maps line containing `pc`, as "path+0xoffset" (async-signal-safe).
static void append_mapping(char*& out, char* end, uint64_t pc) {
    int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buffer[4096], line[512];
    size_t used = 0;
    bool found = false;
    ssize_t n;
    while (!found && (n = ::read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t i = 0; i < n && !found; ++i) {
            if (buffer[i] != '\n') { if (used < sizeof(line) - 1) line[used++] = buffer[i]; continue; }
            line[used] = 0;
            used = 0;
            const char* p = line;
            uint64_t start = parse_hex(p);
            if (*p++ != '-') continue;
            uint64_t stop = parse_hex(p);
            if (pc < start || pc >= stop) continue;
            found = true;
            while (*p == ' ') ++p;  // permissions
            while (*p && *p != ' ') ++p;
            while (*p == ' ') ++p;
            uint64_t offset = parse_hex(p);  // then device, inode and path
            for (int field = 0; field < 2 && *p; ++field) { while (*p == ' ') ++p; while (*p && *p != ' ') ++p; }
            while (*p == ' ') ++p;
            append(out, end, " map=");
            append(out, end, *p ? p : "[anonymous]");
            append(out, end, "+");
            append_number(out, end, pc - start + offset, 16);
        }
    }
    ::close(fd);
}
// A host fault outside registered guest accesses (a host library, thunk or
// the emulator itself) terminates the process. Name its PC first: the
// re-raised signal alone leaves only the raise() frame in a core dump.
static void report_host_fault(int signo, const siginfo_t* info, const void* context) {
    const uint64_t pc = context
        ? static_cast<uint64_t>(static_cast<const ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]) : 0;
    char text[768];
    char* out = text;
    char* end = text + sizeof(text) - 1;
    append(out, end, "[host-fault] sig=");
    append_number(out, end, static_cast<unsigned>(signo), 10);
    append(out, end, " code=");
    append_number(out, end, info ? static_cast<uint64_t>(static_cast<uint32_t>(info->si_code)) : 0, 10);
    append(out, end, " addr=");
    append_number(out, end, info ? reinterpret_cast<uint64_t>(info->si_addr) : 0, 16);
    append(out, end, " pc=");
    append_number(out, end, pc, 16);
    append(out, end, " tid=");
    append_number(out, end, static_cast<uint64_t>(::syscall(SYS_gettid)), 10);
    if (pc) append_mapping(out, end, pc);
    // The host call (a Bifrost graphics or audio thunk) this thread was inside, if any: the fault is then in the
    // host driver or libc acting on that call's arguments, not in the emulator's own code (HostCallRecord.hpp).
    if (const char* thunk = host_call::in_flight) {
        append(out, end, " thunk=");
        append(out, end, thunk);
    }
    *out++ = '\n';
    (void)!::write(STDERR_FILENO, text, static_cast<size_t>(out - text));
}

static void native_fault_handler(int signo, siginfo_t* info, void* context) {
    const int saved_errno = errno;
    if (FrostJIT::redirect_memory_fault(signo, info, context)) {
        errno = saved_errno;
        return;
    }
    // Emulator or library code that checked a page and then lost it to a userfaultfd move or discard.
    if (signo == SIGBUS && info && info->si_code == BUS_ADRERR && Memory::resolve_host_userfault(info->si_addr)) {
        errno = saved_errno;
        return;
    }
    // Memory's own access to a page past the end of a mapped file (Memory::check_file_pages).
    if (signo == SIGBUS && info && info->si_code == BUS_ADRERR && context) {
        auto& rip = static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP];
        if (const uintptr_t resume = Memory::host_access_recovery(static_cast<uintptr_t>(rip))) {
            rip = static_cast<greg_t>(resume);
            errno = saved_errno;
            return;
        }
    }
    // Respect an embedder's prior handler for faults outside registered guest
    // accesses. Default faults still terminate with the original host signal.
    const auto& previous = signo == SIGBUS ? previous_bus : previous_segv;
    if (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN) {
        report_host_fault(signo, info, context);
        ::sigaction(signo, &previous, nullptr);
        ::raise(signo);
    } else {
        if (previous.sa_flags & SA_RESETHAND) ::signal(signo, SIG_DFL);
        if (previous.sa_flags & SA_SIGINFO) previous.sa_sigaction(signo, info, context);
        else previous.sa_handler(signo);
    }
    errno = saved_errno;
}

FrostJIT* FrostJIT::running(ExecutionContext& emu) {
    FrostJIT* scope = fault_jit_.load(std::memory_order_relaxed);
    return scope && scope->renewable_ ? scope : emu.current_jit();
}
FrostJIT::FaultScope::FaultScope(FrostJIT* jit)
    : saved_(fault_jit_.load(std::memory_order_relaxed)) {
    fault_jit_.store(jit, std::memory_order_relaxed);
}
FrostJIT::FaultScope::~FaultScope() {
    fault_jit_.store(saved_, std::memory_order_relaxed);
}

void FrostJIT::init_fault_recovery() {
    if (!code_buf_ || dbg().jit_software_guard) return;
    // Even a two-byte native instruction can have at most one site. This
    // reserves metadata VA, not physical memory; records are constructed only
    // as code is appended. The table never moves while guest CPUs run.
    const size_t bytes = fault_table_bytes();
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return; // allocation failure keeps software guards
    // A chunk reserves 1 MiB of slots and most of them stay empty, so one written site must not
    // commit a 2 MiB page.
    host_pages_no_huge(p, bytes);
    std::call_once(install_once, [] {
        struct sigaction sa{};
        sa.sa_sigaction = native_fault_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        ::sigfillset(&sa.sa_mask);
        if (::sigaction(SIGSEGV, &sa, &previous_segv) != 0) return;
        if (::sigaction(SIGBUS, &sa, &previous_bus) != 0) {
            ::sigaction(SIGSEGV, &previous_segv, nullptr);
            return;
        }
        handlers_installed = true;
        Memory::enable_host_userfault();
    });
    if (!handlers_installed) { ::munmap(p, bytes); return; }
    fault_sites_ = static_cast<std::atomic<uint64_t>*>(p);
    fault_chunks_ = reinterpret_cast<FaultChunk*>(fault_sites_ + fault_chunk_count() * kFaultSitesPerChunk);
    for (size_t i = 0; i < fault_chunk_count(); ++i) new (fault_chunks_ + i) FaultChunk{};
}

void FrostJIT::destroy_fault_recovery() {
    // The owner joins its CPUs before destroying the JIT, just as for code.
    if (fault_sites_)
        ::munmap(fault_sites_, fault_table_bytes());
}

void FrostJIT::register_memory_fault_site() {
    if (memory_fault_stub_ && !code_buf_overflow_) append_fault_site(code_buf_used_, memory_fault_stub_);
}

void FrostJIT::rewind_codegen(size_t offset) {
    if (fault_sites_)
        for (size_t c = offset / kCodeChunk; c * kCodeChunk < code_buf_used_; ++c) {  // never the next chunk, which may be another compiler's
            uint32_t n = fault_chunks_[c].count.load(std::memory_order_relaxed);
            const std::atomic<uint64_t>* sites = fault_sites_ + c * kFaultSitesPerChunk;
            while (n && (sites[n - 1].load(std::memory_order_relaxed) >> 32) >= offset) --n;
            fault_chunks_[c].count.store(n, std::memory_order_release);
        }
    // Only an unpublished tail is reused. Readers with an older count can
    // see old/new atomic tail entries, all above every executable prefix site.
    // Direct-call records in the tail would later rewrite reused bytes.
    if (call_site_end_ > offset) {
        auto purge = [offset](auto& sites, auto slot_of) {
            for (auto it = sites.begin(); it != sites.end();) {
                auto& v = it->second;
                v.erase(std::remove_if(v.begin(), v.end(),
                    [&](const auto& s) { return slot_of(s) >= offset; }), v.end());
                it = v.empty() ? sites.erase(it) : std::next(it);
            }
        };
        purge(pending_call_sites_, [](size_t s) { return s; });
        purge(direct_call_sites_, [](const std::pair<size_t, size_t>& s) { return s.first; });
        call_site_end_ = offset;
    }
    if (frame_return_off_ != SIZE_MAX && frame_return_off_ >= offset) frame_return_off_ = SIZE_MAX;
    // So would an edge that jumps from the tail. Other blocks' edges can follow the mark, with code in any chunk.
    for (size_t i = compile_edge_mark_; i < mt_edges_.size(); ++i)
        if (MtEdge* edge = mt_edges_[i].get(); edge && edge->target.site() >= code_buf_ + offset && edge->target.site() < code_buf_ + code_buf_used_)
            edge->target.forget_site();
    code_buf_used_ = offset;
}

bool FrostJIT::redirect_memory_fault(int signo, void* raw_info, void* context) {
    FrostJIT* jit = fault_jit_.load(std::memory_order_relaxed);
    auto* info = static_cast<siginfo_t*>(raw_info);
    if (!jit || !jit->fault_sites_ || !jit->guest_memory_ || !info ||
        info->si_code <= 0 || !context) return false;
    auto* uc = static_cast<ucontext_t*>(context);
    const uintptr_t rip = uc->uc_mcontext.gregs[REG_RIP];
    const uintptr_t base = reinterpret_cast<uintptr_t>(jit->code_buf_);
    const uintptr_t win = reinterpret_cast<uintptr_t>(jit->window_base_);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(info->si_addr);
    if (rip < base || rip - base >= jit->code_buf_limit_) return false;
    // A loop's read of the protected poll page. Its site leads to the exit of the loop's own backward edge.
    const bool poll = jit->poll_page_.contains(addr);
    if (!poll && static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_R10]) != win) return false;
    // An unguarded access (access_unguarded) can fault past the window, or on a non-canonical address (si_addr 0). At a registered
    // site that is still the guest's access: the interpreter replays it and raises the guest's SIGSEGV with the guest address.
    // SIGBUS is delivered with the address below, so it keeps the window test.
    if ((addr < win || addr - win >= jit->guest_memory_->window_size()) && signo != SIGSEGV) return false;
    const uint32_t offset = static_cast<uint32_t>(rip - base);
    const size_t chunk = offset / kCodeChunk;
    const std::atomic<uint64_t>* sites = jit->fault_sites_ + chunk * kFaultSitesPerChunk;
    size_t lo = 0, hi = jit->fault_chunks_[chunk].count.load(std::memory_order_acquire);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const uint64_t entry = sites[mid].load(std::memory_order_relaxed);
        const uint32_t site = static_cast<uint32_t>(entry >> 32);
        if (site < offset) lo = mid + 1;
        else if (site > offset) hi = mid;
        else {
            if (poll) {
                jit->poll_page_.note_fault();
            } else {
                pending_address.store(addr - win, std::memory_order_relaxed);
                pending_code.store(info->si_code, std::memory_order_relaxed);
                pending_signo.store(signo, std::memory_order_relaxed);
            }
            uc->uc_mcontext.gregs[REG_RIP] = base + static_cast<uint32_t>(entry);
            return true;
        }
    }
    return false;
}

void FrostJIT::keep_access_gate(uint64_t pc) {
    tagged_accesses_.add(pc);
    invalidate_range(pc, 4, CodeInvalidation::Map);
}

extern "C" void jit_forget_fault() { pending_signo.store(0, std::memory_order_relaxed); }

extern "C" uint64_t jit_fault_step(ExecutionContext* emu, CPU* cpu, uint64_t block_pc) {
    const int signo = pending_signo.exchange(0, std::memory_order_relaxed);
    const uint64_t access_pc = cpu->pc, at = pending_address.load(std::memory_order_relaxed);
    // A tag makes the host address non-canonical (SI_KERNEL, no address) or a kernel one, both outside the window.
    const bool outside = signo == SIGSEGV &&
        (pending_code.load(std::memory_order_relaxed) == SI_KERNEL || at >= emu->mem().window_size());
    if (signo && dbg().fault_trace)
        fprintf(stderr, "[jit-fault] tid=%d host-signal=%d guest-pc=0x%llx addr=0x%llx\n",
                cpu->tid, signo, static_cast<unsigned long long>(cpu->pc),
                static_cast<unsigned long long>(pending_address.load(std::memory_order_relaxed)));
    // On anonymous memory the host userfaultfd faulted: the interpreter raises the guest's SIGBUS for a page that is still
    // missing, after any move of it has ended, and otherwise makes the access. On a file page (one past the file's end) the
    // fault is the guest's SIGBUS as it stands.
    if (signo == SIGBUS && !emu->mem().anonymous_page(at)) {
        const int code = pending_code.load(std::memory_order_relaxed);
        if (dbg().fault_trace) fault_trace_block_pc() = block_pc;
        emu->raise_signal(*cpu, BIFROST_SIGBUS,
                       code, pending_address.load(std::memory_order_relaxed));
        if (dbg().fault_trace) fault_trace_block_pc() = 0;
    } else if (dbg().fault_trace) {
        jit_guard_step(emu, cpu, block_pc);
    } else {
        // Revalidate in normal execution to distinguish guest MAPERR/ACCERR
        // and allow an access repaired concurrently with the host fault.
        jit_interp_step(emu, cpu);
    }
    if (outside)
        if (FrostJIT* jit = FrostJIT::running(*emu)) jit->keep_access_gate(access_pc);
    return cpu->pc;
}
} // namespace arm64emu
