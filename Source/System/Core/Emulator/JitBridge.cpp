// JitBridge.cpp — Glue between Emulator and FrostJIT.
//
// Emulator's constructor/destructor live in System/Core/Emulator/Lifecycle.cpp.
// This file holds the JIT-specific Emulator methods that need to see
// FrostJIT's full definition (held via unique_ptr in Emulator).
#include "System/Core/Emulator.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/TracyProfile.hpp"
#include "FrostJIT/Runtime/Profiling/FallbackProfile.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/EmulatorBridge.hpp"
#include "FrostJIT/Runtime/Profiling/SampleProfile.hpp"
#include "FrostJIT/Runtime/CodeCache/Generations.hpp"
#include "FrostJIT/Runtime/Profiling/RuntimeSampler.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Core/FrameTrace.hpp"
#include "System/Core/WaitProfile.hpp"
#include "System/Core/Signals.hpp"
#include "System/Loader/DynamicLinker.hpp"
#include "System/Graphics/Thunks/GraphicThunk.hpp"
#include "System/Audio/AudioThunk.hpp"
#include "System/Graphics/Thunks/DisplayThunk.hpp"
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <mutex>
#include <sys/time.h>
#include <ucontext.h>
namespace arm64emu {
JitSet::~JitSet() {
    // The reaper must not touch an instance this destructor is about to free.
    for (auto& jit : owned_) jit_generations::forget(jit.get());
}
FrostJIT* JitSet::add(FrostJITPtr fresh) {
    std::lock_guard<std::mutex> g(mu_);
    FrostJIT* jit = fresh.get();
    owned_.push_back(std::move(fresh));
    live_.push_back(jit);
    current_.store(jit, std::memory_order_release);
    return jit;
}
std::vector<FrostJIT*> JitSet::all() const {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<FrostJIT*> out;
    for (const auto& jit : owned_) out.push_back(jit.get());
    return out;
}
bool jit_released(const FrostJIT* jit) { return jit->released(); }
size_t JitSet::live_snapshot(FrostJIT** out) const {
    std::lock_guard<std::mutex> g(mu_);
    live_.erase(std::remove_if(live_.begin(), live_.end(), [](FrostJIT* jit) { return jit->released(); }),
                live_.end());
    size_t n = 0;
    for (FrostJIT* jit : live_) if (n < kMaxLive) out[n++] = jit;
    return n;
}
void JitSet::abandon() {
    std::lock_guard<std::mutex> g(mu_);
    current_.store(nullptr, std::memory_order_release);
    for (auto& jit : owned_) (void)jit.release();
    owned_.clear();
    live_.clear();
}
void Emulator::configure_jit(FrostJIT& jit) {
    jit.set_direct_window(mem_.direct_window(), &mem_);
    jit.set_vdso_range(vdso_base_, vdso_size_);
    jit.set_renewable(jit_shared_mode_);
}
void Emulator::enable_jit() {
    if (jit_) return;
    // Shared-JIT mode (default): spawned threads share the main's FrostJIT,
    // saving 64 MiB of code-cache per thread. This requires the code buffer to be RWX
    // (not W^X) so translation (writes) and execution (reads/exec) can
    // happen concurrently. W^X would toggle mprotect on the WHOLE buffer,
    // crashing any thread executing JIT code.
    // We force-disable W^X before the FrostJIT constructor runs
    // (FrostJIT::force_rwx_code_buffers; it applies to every later JIT too).
    // Opt out via BIFROST_NO_SHARED_JIT=1 for per-thread JIT (lock-free,
    // W^X-protected, but 64 MiB per thread).
    // Security tradeoff: acceptable — the emulator is a single-process
    // user-mode emulator; the only code in the JIT buffer is generated
    // from the trusted guest binary.
    static bool shared_jit_checked = false;
    static bool shared_jit_mode = false;
    if (!shared_jit_checked) {
        shared_jit_mode = !sys_dbg().no_shared_jit;
        shared_jit_checked = true;
    }
    if (shared_jit_mode) {
        FrostJIT::force_rwx_code_buffers();
    }
    jit_shared_mode_ = shared_jit_mode;
    // Guest-instruction counters are emitted only for a run that prints them (-v or the stats reporter).
    FrostJIT::request_block_stats(verbose_ || dbg().stats_period > 0.0);
    jit_.add(make_frost_jit());
    jit_enabled_ = static_cast<bool>(jit_);
    jit_wanted_ = jit_enabled_;
    if (jit_enabled_) {
        configure_jit(*jit_.get());
        if (verbose_) {
            const auto& cf = jit_->cpu_features();
            fprintf(stderr, "[%s] frostJIT enabled (x86 codegen, %s mode, "
                    "features: %s)\n",
                    CODENAME, shared_jit_mode ? "shared" : "per-thread",
                    cpu_features_string(cf));
        }
    }
}
bool Emulator::renew_jit(FrostJIT* full, const char* reason) {
    if (jit_generations::unreleased() >= jit_generations::kMaxUnreleased) return false;
    std::lock_guard<std::mutex> g(jit_renew_mu_);
    if (jit_.get() != full) return true;  // another thread already replaced it
    if (jit_generations::unreleased() >= jit_generations::kMaxUnreleased) return false;
    BIFROST_INSTANT("jit replaced by a fresh instance");
    FrostJITPtr fresh = make_frost_jit();
    configure_jit(*fresh);
    // Join multithreaded mode before any thread can run it (the ticker is already running).
    if (full->mt_active()) fresh->enter_multithreaded();
    const size_t used = full->code_buf_used(), blocks = full->cache_entries();
    jit_.add(std::move(fresh));
    full->retire();
    if (verbose_) {
        size_t retired = 0, released = 0;
        jit_generations::counts(retired, released);
        fprintf(stderr, "[%s] frostJIT: %s (%zu KiB, %zu blocks): replaced by a fresh one "
                "(%zu retired, %zu released)\n", CODENAME, reason, used >> 10, blocks, retired, released);
    }
    return true;
}
// Called when the host cannot fault on registered missing pages (Memory::host_covers_missing): the new instance compiles every
// access with its gate compare. Code of the old one can still run until each thread passes a dispatch boundary, so a page
// registered missing within that window could be read natively; ART opens its userfaultfd long before it registers missing pages.
void Emulator::require_jit_guards() {
    if (!jit_ || !jit_enabled_) return;
    FrostJIT* current = jit_.get();
    if (!current || !current->unguarded_access_count()) return;
    if (renew_jit(current, "a userfaultfd needs checked accesses")) return;
    // A previous instance is still waiting to be released: drop this one's translations instead.
    current->invalidate_range(0, mem_.window_size(), CodeInvalidation::Map);
}
void Emulator::set_data_top_byte_ignore(bool enabled) {
    if (mem_.data_top_byte_ignore() == enabled) return;
    // Android apps are refused the tagged-address ABI, so their heap pointers have no tag; Scudo's own chunk headers do.
    // A Linux program that enables the ABI (static Bionic) tags its whole heap, and there a late strip costs far more.
    mem_.set_late_tag_strip(enabled && (sys_dbg().lazy_tag < 0 ? android_runtime_ : sys_dbg().lazy_tag != 0));
    mem_.set_data_top_byte_ignore(enabled);
    // data_tbi() is read while translating: it decides whether a data access untags its effective address and whether
    // a Linux access can stay unguarded. Code translated under the old value cannot be kept. A Linux program only
    // turns it on here (execve turns it off and builds a fresh JIT itself).
    if (!jit_ || !jit_enabled_) return;
    FrostJIT* current = jit_.get();
    if (!current) return;
    if (renew_jit(current, "the guest changed tagged-address control")) return;
    // A previous instance is still waiting to be released: drop this one's translations instead.
    current->invalidate_range(0, mem_.window_size(), CodeInvalidation::Map);
}
void Emulator::restart_jit_for_exec() {
    if (!jit_ && !jit_wanted_) return;
    // Abandon the old JIT instead of destroying it: this thread is still inside its code buffer
    // (the execve syscall was called from JIT code and returns through it), and destroying it would
    // unmap that buffer. It is released with the process.
    // Exec has joined the other guests. Keep their code, but not any maintenance threads.
    // Do not do this inside abandon(): a fork child on the fallback path can inherit locked mutexes.
    jit_.for_each_live([](FrostJIT* jit) { jit->stop_recycler(); });
    jit_.abandon();
    jit_enabled_ = false;
    enable_jit();
}
uint64_t Emulator::guest_instruction_total() {
    // Run-loop interpreter steps (the warmup threshold's, or all of them without the JIT) are not in any JIT total.
    uint64_t total = interp_count_;
    if (!jit_ || !jit_enabled_) return total;
    total += main_cpu_.jit_stat_instr_total();
    for (FrostJIT* j : jit_.all()) total += j->instructions_executed.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            total += gt->cpu.jit_stat_instr_total();
            // Per-thread JITs (BIFROST_NO_SHARED_JIT) are not in jit_.all(); in shared mode every thread runs the
            // main JIT, so adding its totals again here would double count.
            if (gt->jit) total += gt->jit->instructions_executed.load(std::memory_order_relaxed);
        }
    }
    return total;
}
void Emulator::print_jit_stats() {
    if (!jit_ || !jit_enabled_) return;
    // Aggregate main JIT + all per-thread JITs for a complete picture.
    uint64_t blocks_translated = jit_->blocks_translated;
    uint64_t blocks_executed   = jit_->blocks_executed;
    uint64_t instructions      = jit_->instructions_executed;
    uint64_t cache_hits        = jit_->cache_hits;
    uint64_t cache_misses      = jit_->cache_misses;
    uint64_t fallbacks         = jit_->interpreter_fallbacks;
    uint64_t chains            = jit_->block_chains_patched;
    size_t    code_used        = jit_->code_buf_used();
    size_t    code_size        = jit_->code_buf_size();
    size_t    cache_entries    = jit_->cache_entries();
    size_t    num_jits         = 1;  // main JIT
    // Generated code counts into its own CPU: chained edges never return here, so add what no dispatch boundary has
    // folded into a JIT's totals yet.
    uint64_t live_instr = main_cpu_.jit_stat_instr_total(), live_blocks = main_cpu_.jit_stat_blocks_total();
    // Earlier generations of the main JIT: their work counts toward the totals, not the cache size.
    const auto all_jits = jit_.all();
    for (FrostJIT* old : all_jits) {
        if (old == jit_.get()) continue;
        blocks_translated += old->blocks_translated;
        blocks_executed   += old->blocks_executed;
        instructions      += old->instructions_executed;
        cache_hits        += old->cache_hits;
        cache_misses      += old->cache_misses;
        fallbacks         += old->interpreter_fallbacks;
        chains            += old->block_chains_patched;
    }
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            live_instr += gt->cpu.jit_stat_instr_total();
            live_blocks += gt->cpu.jit_stat_blocks_total();
            if (gt->jit) {
                blocks_translated += gt->jit->blocks_translated;
                blocks_executed   += gt->jit->blocks_executed;
                instructions      += gt->jit->instructions_executed;
                cache_hits        += gt->jit->cache_hits;
                cache_misses      += gt->jit->cache_misses;
                fallbacks         += gt->jit->interpreter_fallbacks;
                chains            += gt->jit->block_chains_patched;
                code_used         += gt->jit->code_buf_used();
                cache_entries     += gt->jit->cache_entries();
                num_jits++;
            }
        }
    }
    instructions += live_instr;
    blocks_executed += live_blocks;
    fprintf(stderr, "[%s] frostJIT (%zu thread%s): %llu blocks translated, "
            "%llu executed (%llu instructions, %llu cache hits, %llu misses, "
            "%llu fallbacks, %llu chains)\n",
            CODENAME, num_jits, num_jits == 1 ? "" : "s",
            static_cast<unsigned long long>(blocks_translated),
            static_cast<unsigned long long>(blocks_executed),
            static_cast<unsigned long long>(instructions),
            static_cast<unsigned long long>(cache_hits),
            static_cast<unsigned long long>(cache_misses),
            static_cast<unsigned long long>(fallbacks),
            static_cast<unsigned long long>(chains));
    fprintf(stderr, "[%s] frostJIT: code cache %zu/%zu bytes, %zu blocks\n",
            CODENAME, code_used, code_size * num_jits, cache_entries);
    if (native_libc_.calls() > 0)
        fprintf(stderr, "[%s] native libc: %llu memcpy/memmove/memset calls, %llu bytes\n", CODENAME,
                static_cast<unsigned long long>(native_libc_.calls()),
                static_cast<unsigned long long>(native_libc_.bytes()));
    if (native_libc_.unknown_mutex_lock())
        fprintf(stderr, "[%s] native mutexes: off, unknown Bionic code {0x%llx, 0x%llx}\n", CODENAME,
                static_cast<unsigned long long>(native_libc_.unknown_mutex_lock()),
                static_cast<unsigned long long>(native_libc_.unknown_mutex_unlock()));
    if (native_libc_.unknown_sincosf())
        fprintf(stderr, "[%s] native sincosf: off, unknown Bionic code 0x%llx\n", CODENAME,
                static_cast<unsigned long long>(native_libc_.unknown_sincosf()));
    if (native_inflate_.calls() > 0)
        fprintf(stderr, "[%s] native inflate: %llu calls, %llu bytes\n", CODENAME,
                static_cast<unsigned long long>(native_inflate_.calls()),
                static_cast<unsigned long long>(native_inflate_.bytes()));
    if (all_jits.size() > 1) {
        size_t retired = 0, released = 0;
        jit_generations::counts(retired, released);
        fprintf(stderr, "[%s] frostJIT: %zu code cache generations, %zu retired, %zu released\n",
                CODENAME, all_jits.size(), retired, released);
    }
    if (blocks_executed > 0) {
        double avg = static_cast<double>(instructions) /
                     static_cast<double>(blocks_executed);
        fprintf(stderr, "[%s] frostJIT: avg %.1f instructions/block\n",
                CODENAME, avg);
    }
    if (sys_dbg().block_prof) {
        auto& bp = jit_->block_profile;
        fprintf(stderr, "[%s] frostJIT block-end reasons: "
                "natural_branch=%llu entry_point=%llu call_interp_cap=%llu "
                "bl_call_cap=%llu max_size=%llu decode_fail=%llu interp_only=%llu\n",
                CODENAME,
                static_cast<unsigned long long>(bp.natural_branch.load()),
                static_cast<unsigned long long>(bp.entry_point.load()),
                static_cast<unsigned long long>(bp.call_interp_cap.load()),
                static_cast<unsigned long long>(bp.bl_call_cap.load()),
                static_cast<unsigned long long>(bp.max_size.load()),
                static_cast<unsigned long long>(bp.decode_fail.load()),
                static_cast<unsigned long long>(bp.interp_only.load()));
    }
    dump_prof_snapshot();
    jit_->dump_compile_stats();
    jit_->dump_code_cache_stats();
    jit_->dump_memory_stats();
    dump_memory_breakdown();
}
// Periodic (or exit-time) SIGPROF bucket snapshot. Shared by print_jit_stats
// and the BIFROST_STATS_PERIOD reporter so the jit/dispatch/translate/interp
// split can be observed DURING a run phase (e.g. worldgen) without requiring a
// clean guest exit. Inert unless BIFROST_PROF=1.
void Emulator::dump_wait_profile() {
    if (!dbg().cpu_profile) return;
    wait_prof_print(stderr, [this](int tid) {
        std::string name;
        find_task_comm(tid, name);
        return name;
    });
}
void Emulator::dump_prof_snapshot() {
    dump_interpreted_profile();
    // Where the threads waited, next to where the sampler found them running.
    dump_wait_profile();
    if (!bifrost_prof_enabled()) return;
    const ProfBuckets buckets = bifrost_prof_buckets();
    uint64_t jit = buckets.jit;
    uint64_t disp = buckets.dispatch;
    uint64_t trans = buckets.translate;
    uint64_t interp = buckets.interp;
    uint64_t other = buckets.other;
    uint64_t total = jit + disp + trans + interp + other;
    if (total > 0) {
        fprintf(stderr, "[%s] SIGPROF samples: jit=%llu (%.1f%%) dispatch=%llu "
                "(%.1f%%) translate=%llu (%.1f%%) interp=%llu (%.1f%%) other=%llu (%.1f%%)\n",
                CODENAME,
                static_cast<unsigned long long>(jit), 100.0 * jit / total,
                static_cast<unsigned long long>(disp), 100.0 * disp / total,
                static_cast<unsigned long long>(trans), 100.0 * trans / total,
                static_cast<unsigned long long>(interp), 100.0 * interp / total,
                static_cast<unsigned long long>(other), 100.0 * other / total);
    }
    // Where the JIT samples fell: thread, and entry/body/exit/cold of the block. BIFROST_PC_HIST=1 also lists the hottest
    // guest blocks (map a pc to a function with aarch64 objdump). Gated separately so the default run stays short.
    static const bool pc_hist = dbg().pc_hist;
    // The loop report wants more blocks than the listing shows: it joins their hotness with their static successors.
    ProfReport report = prof_collect(pc_hist ? 200 : 0);
    ProfReport listing = report;
    if (listing.hottest.size() > 20) listing.hottest.resize(20);
    prof_print(stderr, CODENAME, listing, pc_hist, [this](uint64_t pc) { return describe_guest_address(*this, pc); });
    if (pc_hist && jit_) jit_->dump_carry_candidates(report);
}
// Periodic real-guest-throughput + block-structure reporter. The old
// BIFROST_STATS_PERIOD "rolling MIPS" used the run-loop dispatch counter
// (block dispatches, NOT guest instructions) so it under-reported real
// throughput ~10x. This aggregates jit_->instructions_executed across all
// JITs (the actual guest-instruction count, incremented per block body)
// and prints the block-end-reason histogram deltas so the codegen-quality
// levers (avg instr/block, CALL_INTERP/BL_CALL caps, max_size) stay visible
// DURING a run phase. Inert unless BIFROST_STATS_PERIOD is set.
void Emulator::dump_periodic_stats(double dt) {
    if (!jit_ || !jit_enabled_) {
        // Interpreter mode (--no-jit): no JIT counters, but throughput and
        // the syscall histogram are still useful. interp_count_ counts
        // step() calls on the main CPU (benign racy read from the reporter
        // thread — stats-grade accuracy only).
        static uint64_t last_ic_ = 0;
        uint64_t ic = interp_count_;
        double mips = dt > 0 ? static_cast<double>(ic - last_ic_) / 1e6 / dt : 0.0;
        last_ic_ = ic;
        fprintf(stderr, "[%s] guest(interp): %.1f MIPS real (%llu instructions total)\n",
                CODENAME, mips, static_cast<unsigned long long>(ic));
        dump_wait_profile();
        dump_syscall_histogram(dt);
        return;
    }
    // Totals over every JIT whose counters are still reachable: all generations of the main JIT
    // (renew_jit replaces a full code cache with a fresh instance whose counters start at zero)
    // and the per-thread JITs of BIFROST_NO_SHARED_JIT.
    uint64_t instr = 0, blocks = 0, blocks_tr = 0, chains = 0;
    uint64_t natural = 0, entry = 0, ci_cap = 0, bl_cap = 0, max_sz = 0, decfail = 0, ionly = 0;
    auto add = [&](const FrostJIT& j) {
        constexpr auto r = std::memory_order_relaxed;
        instr     += j.instructions_executed.load(r);
        blocks    += j.blocks_executed.load(r);
        blocks_tr += j.blocks_translated.load(r);
        chains    += j.block_chains_patched.load(r);
        natural   += j.block_profile.natural_branch.load(r);
        entry     += j.block_profile.entry_point.load(r);
        ci_cap    += j.block_profile.call_interp_cap.load(r);
        bl_cap    += j.block_profile.bl_call_cap.load(r);
        max_sz    += j.block_profile.max_size.load(r);
        decfail   += j.block_profile.decode_fail.load(r);
        ionly     += j.block_profile.interp_only.load(r);
    };
    for (FrostJIT* j : jit_.all()) add(*j);
    // Generated code counts into its own CPU, and a guest parked in chained blocks never reaches a dispatch boundary:
    // add the counts still on the CPUs live.
    instr += main_cpu_.jit_stat_instr_total();
    blocks += main_cpu_.jit_stat_blocks_total();
    {
        std::lock_guard<std::mutex> g(threads_mu_);
        for (auto& gt : threads_) {
            instr += gt->cpu.jit_stat_instr_total();
            blocks += gt->cpu.jit_stat_blocks_total();
            if (gt->jit) add(*gt->jit);
        }
    }
    // deltas since the last dump. A total can still fall when counters leave the sum (exec starts
    // a fresh JIT, a per-thread JIT exits with its thread); the delta is then the new total rather
    // than an unsigned wrap.
    auto delta = [](uint64_t now, uint64_t before) { return now >= before ? now - before : now; };
    static uint64_t last_instr_, last_blocks_, last_blocks_tr_, last_chains_;
    static uint64_t last_natural_, last_entry_, last_ci_cap_, last_bl_cap_,
                    last_max_sz_, last_decfail_, last_ionly_;
    uint64_t d_instr     = delta(instr, last_instr_);
    uint64_t d_blocks    = delta(blocks, last_blocks_);
    uint64_t d_blocks_tr = delta(blocks_tr, last_blocks_tr_);
    uint64_t d_chains    = delta(chains, last_chains_);
    double mips = dt > 0 ? d_instr / 1e6 / dt : 0.0;
    fprintf(stderr,
            "[%s] guest: %.1f MIPS real (%.1f M blocks/s, avg %.1f instr/block, "
            "%llu new blocks translated, %llu chains patched)\n",
            CODENAME, mips,
            dt > 0 ? d_blocks / 1e6 / dt : 0.0,
            d_blocks > 0 ? static_cast<double>(d_instr) / d_blocks : 0.0,
            static_cast<unsigned long long>(d_blocks_tr),
            static_cast<unsigned long long>(d_chains));
    // Block-end reasons: why translated blocks stop early (structural
    // branch vs JIT caps). Deltas so a phase-local spike is visible.
    fprintf(stderr,
            "[%s] block-end: natural=%llu entry=%llu call_interp=%llu "
            "bl_call=%llu max_size=%llu decode_fail=%llu interp_only=%llu\n",
            CODENAME,
            static_cast<unsigned long long>(delta(natural, last_natural_)),
            static_cast<unsigned long long>(delta(entry, last_entry_)),
            static_cast<unsigned long long>(delta(ci_cap, last_ci_cap_)),
            static_cast<unsigned long long>(delta(bl_cap, last_bl_cap_)),
            static_cast<unsigned long long>(delta(max_sz, last_max_sz_)),
            static_cast<unsigned long long>(delta(decfail, last_decfail_)),
            static_cast<unsigned long long>(delta(ionly, last_ionly_)));
    last_instr_     = instr;     last_blocks_     = blocks;
    last_blocks_tr_ = blocks_tr; last_chains_     = chains;
    last_natural_   = natural;   last_entry_      = entry;
    last_ci_cap_    = ci_cap;    last_bl_cap_     = bl_cap;
    last_max_sz_    = max_sz;    last_decfail_    = decfail;
    last_ionly_     = ionly;
    // SIGPROF bucket snapshot too: games/loops that exit via exit_group
    // (or are killed by a timeout) never reach print_jit_stats's exit-time
    // dump, so the jit/dispatch/translate/interp split was unobservable
    // without a clean exit. Inert unless BIFROST_PROF=1.
    dump_prof_snapshot();
    jit_->dump_compile_stats();
    jit_->dump_code_cache_stats();
    jit_->dump_memory_stats();
    dump_memory_breakdown();
    // Syscall histogram (attributes the SIGPROF "other" bucket). Always
    // counted; printed whenever this periodic reporter runs.
    dump_syscall_histogram(dt);
}
void Emulator::jit_step(CPU& cpu) {
    jit_->run_block(cpu, *this);
}
// ── ExecutionContext: host services called by FrostJIT ─────────────────
bool Emulator::raise_signal(CPU& cpu, int signo, int si_code, uint64_t fault_addr) {
    return force_signal(*this, cpu, signals_, signo, si_code, fault_addr);
}
// SVC with x8 == GraphicThunk::SYSCALL_NUMBER, reached directly from jit_native_svc.
// Replicates Syscalls/HostCalls/Thunks.cpp's dispatch (GraphicThunk -> AudioThunk ->
// DisplayThunk -> ENOSYS) and skips Emulator::syscall()'s signal drain, running check,
// trace gates and six-handler pre-dispatch: on some games thunk calls are 99.8% of all
// syscalls. Signals still drain at the run-loop boundary and at every real syscall.
void Emulator::thunk_syscall(CPU& cpu, uint32_t sym_id) {
    note_syscall(GraphicThunk::SYSCALL_NUMBER);
    // BIFROST_PROF: time in this call; a0 of a stall line is the thunk's symbol id
    WaitTimer wait_timer(cpu.tid, GraphicThunk::SYSCALL_NUMBER, cpu.regs[9], 0, cpu.regs[30]);
    frame_trace::Call frame_call(GraphicThunk::SYSCALL_NUMBER, &cpu.regs[0]);
    // last-call record for crash reports (this path bypasses Emulator::syscall).
    cpu.last_svc_num = GraphicThunk::SYSCALL_NUMBER;
    cpu.last_svc_pc = cpu.pc;
    cpu.last_thunk_sym = sym_id;
    cpu.has_last_svc = true;
    // The id's bank is the display thunk's (Vulkan records thousands of commands per frame): the others need not be asked.
    const bool display = (sym_id & DisplayThunk::ID_MASK) == DisplayThunk::ID_BASE;
    auto* gthunk = display ? nullptr : graphics_.thunk();
    if (gthunk && gthunk->enabled()) {
        int64_t r = gthunk->dispatch(cpu, sym_id);
        if (r == 0) return;                 // handled
        if (r != -ENOENT) {                  // real error from GraphicThunk
            cpu.regs[0] = static_cast<uint64_t>(r);
            return;
        }
    }
    auto* athunk = display ? nullptr : graphics_.audio_thunk();
    if (athunk && athunk->enabled()) {
        int64_t r = athunk->dispatch(cpu, sym_id);
        // AudioThunk arms return the REAL guest x0 value (0 is a
        // legitimate success, e.g. snd_pcm_open). Only -ENOENT means
        // "not my symbol".
        if (r != -ENOENT) {
            cpu.regs[0] = static_cast<uint64_t>(r);
            return;
        }
    }
    auto* dthunk = graphics_.display_thunk();
    if (dthunk && dthunk->enabled()) {
        int64_t r = dthunk->dispatch(cpu, sym_id);
        if (r == 0) return;
        if (r != -ENOENT) {
            cpu.regs[0] = static_cast<uint64_t>(r);
            return;
        }
    }
    // None of the thunks recognized the symbol id.
    cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-ENOSYS));
}
bool Emulator::vdso_clock(CPU& cpu, uint64_t num) {
    return syscall_vdso_clock(*this, cpu, num);
}
uint64_t Emulator::libc_object_relative_offset(uint64_t pc) {
    return dyn_linker_ ? dyn_linker_->object_relative_offset(pc, "libc") : ~uint64_t(0);
}
static_assert(GraphicThunk::SYSCALL_NUMBER == FrostJIT::THUNK_SVC_NUMBER,
              "generated SVC exits keep thunk calls inline by this x8 value");

} // namespace arm64emu
