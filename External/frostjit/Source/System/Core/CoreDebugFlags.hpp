// CoreDebugFlags.hpp — diagnostic switches of the CPU core (FrostJIT, the interpreter and guest memory).
//
// All BIFROST_* switches the core reads are parsed ONCE at first use and cached, so the hot JIT and interpreter paths never
// call getenv() repeatedly. Bifrost's own switches (syscalls, graphics, audio, Android) are in DebugFlags.hpp, read through
// sys_dbg(); a switch both sides read lives here.
//
// Setting BIFROST_TRACE=1 OR-enables the whole diagnostic trace suite; the fine-grained BIFROST_* switches only add (they
// cannot disable a flag under blanket mode). Path-typed switches (capture sinks) are cached as strings.
#pragma once

#include <climits>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <cstdint>
#include <utility>
#include <vector>

namespace bifrost {

struct CoreDebugFlags {
    size_t jit_cache_initial_mb = 64; // BIFROST_JIT_CACHE_INITIAL_MB: growth-regression diagnostic
    size_t jit_cache_mb = 512; // BIFROST_JIT_CACHE_MB: code cache budget (1..1024 MiB); shared JITs can recycle chunks
    int jit_block_limit = 0; // BIFROST_JIT_BLOCK_LIMIT: override the block length limits of every tier but quick start (8..128)
    // ── loader / interpreter traces ──────────────────────────────────
    bool ld2  = false;  // BIFROST_LD2_DBG  — second-run dynamic-linker
    // ── JIT codegen diagnostics ──────────────────────────────────────
    bool regalloc_stats = false;  // BIFROST_REGALLOC_STATS — per-block spill/reload density
    bool no_chain = false; // BIFROST_NO_CHAIN — disable block/region edges
    bool jit_verify = false;  // BIFROST_JIT_VERIFY: presence enables differential replay
    // Differential-replay options (they only act with BIFROST_JIT_VERIFY):
    uint64_t jit_verify_every = 1;  // BIFROST_JIT_VERIFY_EVERY=N: re-verify each block on its first N dispatches
    bool jit_verify_mem = false;  // BIFROST_JIT_VERIFY_MEM: compare each tracked store's bytes
    bool jit_verify_memfull = false;  // BIFROST_JIT_VERIFY_MEMFULL: compare every byte of the range below
    uint64_t jit_memfull_start = 0x10000000ULL;  // BIFROST_MEMFULL_START: first guest VA of that range
    uint64_t jit_memfull_end = 0x14000000ULL;  // BIFROST_MEMFULL_END: end (exclusive) of that range
    bool verify_untracked = false;  // BIFROST_VERIFY_UNTRACKED: also verify blocks with unresolved stores
    bool verify_trace = false;  // BIFROST_VERIFY_TRACE: print each verified block's entry state
    uint32_t jit_stop_steps = 0;  // BIFROST_JIT_STOP_STEPS=N: about one interpreter step in N that a block makes returns without running its instruction, as a stop request does (0: off)
    // ── JIT toggles and diagnostics (presence of the variable turns each on) ──
    bool carry = true;  // Carry, on unless BIFROST_CARRY=0: a hot block is translated again and continues past forward conditional branches along the more common side (the other is a mid-block exit)
    bool no_reg_pass = false;  // BIFROST_NO_REG_PASS: with Carry, chain edges enter the successor through its normal entry (no guest registers passed in host registers)
    bool reg_pass_through = false;  // BIFROST_REG_PASS_THROUGH=1: with Carry, a block also loads registers it does not touch when every predecessor holds them, to hand them on (a loss on CoreMark and the small benchmarks)
    bool no_carry_follow = false;  // BIFROST_NO_CARRY_FOLLOW: with Carry, a block never profiles its exits or follows the taken side of one
    bool quick_start = true;  // BIFROST_QUICK_START=0 turns it off: with Carry, a new block is translated without IR first (Compiler/QuickStart.cpp)
    bool regions = false;  // BIFROST_REGIONS=1 (experimental): with Carry, a promoted block that keeps running goes on through several calls and the usual target of an indirect branch
    int region_after = 1024;  // BIFROST_REGION_AFTER=N: entries of a promoted block before it becomes a region
    int region_insts = 128;  // BIFROST_REGION_INSTS=N: how many guest instructions a region gets (32..512)
    uint32_t carry_after = 2048;  // BIFROST_CARRY_AFTER=N: with Carry, a new block is translated by quick start or Lean, and again with Carry after N entries (0: with Carry at once, without quick start or regions)
    bool no_reg_pass_partial = false;  // BIFROST_NO_REG_PASS_PARTIAL: an edge that covers only some entry registers enters the plain entry
    bool no_loop_copy = false;  // BIFROST_NO_LOOP_COPY: a short loop's body is never translated twice in a row
    uint32_t loop_copy_after = 2;  // BIFROST_LOOP_COPY_AFTER=N: the preemption ticks that must find a short loop running before its passes are counted (0: twice at once)
    bool no_return_ring = false;  // BIFROST_NO_RETURN_RING: guest returns always look their target up (no host call and ret)
    bool no_direct_jumps = false;  // BIFROST_NO_DIRECT_JUMPS: multithreaded blocks jump through a data word instead of a rewritten rel32
    bool no_side_exit = false;  // BIFROST_NO_SIDE_EXIT: a loop whose only inner branches are CBZ/CBNZ exits stays split into blocks
    bool no_poll_page = false;  // BIFROST_NO_POLL_PAGE: single-thread loops compare the preemption epoch instead of reading the poll page
    bool no_selfloop = false;  // BIFROST_NO_SELFLOOP: keep self-loop blocks as ordinary blocks (no pinned loop body)
    bool no_native_libc = false;  // BIFROST_NO_NATIVE_LIBC: run the guest's own memcpy/memmove/memset/inflate and mutex functions (no host-native path)
    bool no_vec_cache = false;  // BIFROST_NO_VEC_CACHE: no cached vector registers across instructions (A/B control)
    bool no_fp_cache = false;  // BIFROST_NO_FP_CACHE: no cached scalar FP registers across instructions (A/B control)
    bool step_trace = false;  // BIFROST_STEP_TRACE: trace the interpreter steps the JIT bridge takes
    bool jit_large_retire_ring = true; // BIFROST_JIT_LARGE_RETIRE_RING=0|1 overrides the shared cache budget policy
    int jit_compilers = 0;       // BIFROST_JIT_COMPILERS: threads that may translate at once (1 to 16); 0 is one per host CPU, at most 16
    bool pc_hist = false;  // BIFROST_PC_HIST: histogram of the guest pcs the JIT bridge runs
    bool interp_bl_call = false;  // BIFROST_INTERP_BL_CALL: run BL through the interpreter bridge
    bool hot_interp = false;  // BIFROST_HOT_INTERP: demote hot blocks that mostly call the interpreter
    bool jit_trace = false;  // BIFROST_JIT_TRACE: trace each block dispatch
    bool no_opt = false;  // BIFROST_NO_OPT: skip the IR optimizer
    bool no_fma3 = false;  // BIFROST_NO_FMA3: decomposed FMA codegen even on FMA3 CPUs
    bool no_avx2 = false;  // BIFROST_NO_AVX2: no AVX2 codegen even on AVX2 CPUs
    bool trace_simdst16 = false;  // BIFROST_TRACE_SIMDST16: trace 16-byte vector stores recorded for replay
    bool mem_trace = false;  // BIFROST_MEM_TRACE: trace each memory access the JIT emits
    bool jit_slow_stores = false;  // BIFROST_JIT_SLOW_STORES: route every store through the slow path (BIFROST_WATCH sees JIT stores)
    bool regalloc_check = false;  // BIFROST_REGALLOC_CHECK: vreg bounds checks in release builds
    bool no_bl_call = false;  // BIFROST_NO_BL_CALL: BL ends the block instead of calling the target
    bool no_blr_call = false;  // BIFROST_NO_BLR_CALL: BLR ends the block instead of calling the target
    bool enable_leaf_inline = false;  // BIFROST_ENABLE_LEAF_INLINE: inline leaf callees into the calling block
    bool debug_inline = false;  // BIFROST_DEBUG_INLINE: log leaf-inlining decisions
    bool malloc_interp = false;  // BIFROST_MALLOC_INTERP: run the allocator entry points through the interpreter
    bool class_prof = false;  // BIFROST_CLASS_PROF: instruction-class counts for blocks that fall back to the interpreter
    bool jit_dump = false;  // BIFROST_JIT_DUMP: dump the IR of every compiled block
    bool no_pin = false;  // BIFROST_NO_PIN: no pinned host registers in loops
    bool no_extra_pins = false;  // BIFROST_NO_EXTRA_PINS: a loop pins at most the four registers that survive C calls
    bool no_bzhi = false;  // BIFROST_NO_BZHI: use the header mask for tagged scalar addresses
    bool no_rorx = false;  // BIFROST_NO_RORX: legacy immediate rotates and bitfield extracts even with BMI2
    bool no_bmi2_shift = false;  // BIFROST_NO_BMI2_SHIFT: use CL or immediate shifts instead of BMI2
    bool no_pin_inplace = false;  // BIFROST_NO_PIN_INPLACE: pinned registers are read and updated through scratch copies
    bool no_chain_skip = false;  // BIFROST_NO_CHAIN_SKIP: chain edges do not skip the frame teardown and prologue
    bool no_direct_call = false;  // BIFROST_NO_DIRECT_CALL: BL sites call through the helper, not a patched direct call
    bool no_fwd = false;  // BIFROST_NO_FWD: skip load/store forwarding in the optimizer
    bool no_dse = false;  // BIFROST_NO_DSE: skip dead-store elimination in the optimizer
    bool no_wex = false;  // BIFROST_NO_WEX: allocate the code buffer writable and executable (no W^X toggling)
    bool dbg_pc_set = false;  // BIFROST_DBG_PC=addr: print the entry and exit state of the block at addr
    uint64_t dbg_pc = 0;
    uint64_t dump_pc = 0;  // BIFROST_DUMP_PC=addr: BIFROST_JIT_DUMP only dumps the block at addr (0 = all)
    bool ir_validate = false;  // BIFROST_IR_VALIDATE — per-op IR param contract checks after translate
    using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;  // [lo, hi) guest pcs
    Ranges fwd_ranges;   // BIFROST_FWD_RANGES=lo-hi,...  — FWD only for blocks starting here
    Ranges block_trace;  // BIFROST_BLOCK_TRACE=lo-hi,... — log every entry of blocks starting here
    bool fault_trace = false;  // BIFROST_FAULT_TRACE — one line per fault signal + its sigreturn
    bool jit_software_guard = false; // BIFROST_JIT_SOFTWARE_GUARD — compare with checked memory accesses
    bool cpu_profile = false;  // BIFROST_PROF — sampling on every guest thread
    // BIFROST_STATS_PERIOD=seconds — how often the periodic stats reporter runs (Lifecycle.cpp). The JIT also emits its
    // guest-instruction counters when this or `-v` is set, so the reported throughput covers chained blocks.
    double stats_period = 0.0;
    // BIFROST_HANG_WATCHDOG — abort same-PC/frozen tight loops and demote
    // long-running blocks to the interpreter. A codegen-bug diagnostic:
    // real Linux never stops a spinning program, so it is off by default.
    bool hang_watchdog = false;
    bool jit_dispatch_stats = false; // BIFROST_JIT_DISPATCH_STATS — TLS cache telemetry
    bool excl_stats = false;  // BIFROST_EXCL_STATS — exclusive-monitor bucket-lock contention counters
    bool struct_shapes = false;  // BIFROST_STRUCT_SHAPES — which descriptor shapes reach native_structure
    bool no_code_page_filter = false; // BIFROST_NO_CODE_PAGE_FILTER — invalidation A/B control
    bool jit_perf_map = false; // BIFROST_PERF_MAP — /tmp/perf-<pid>.map guest block names
    // BIFROST_CODE_DUMP — write generated code to /tmp/bifrost-block-<pc>.bin:
    // a guest pc, or "large" for every block of 4 KiB or more (40 files, then stop).
    bool code_dump = false;
    bool code_dump_large = false;
    uint64_t code_dump_pc = 0;
    // ── crash / decode diagnostics ───────────────────────────────────
    bool crash_dump = false;  // BIFROST_CRASH_DUMP  — detailed crash report
    bool dbg_guard  = false;  // BIFROST_DBG_GUARD   — decode-error backtraces
    bool trace_crash = false;  // BIFROST_TRACE_CRASH — BRK #1000 regs dump
    bool nan_trace = false;  // BIFROST_NAN_TRACE — nan writes in fp helpers
    bool simd_trace = false;  // BIFROST_SIMD_TRACE — unhandled simd log
    bool simd_collect = false;  // BIFROST_SIMD_COLLECT — enumerate-and-nop mode
    bool watch_trap = false;  // BIFROST_WATCH_TRAP — SIGTRAP (host) on the
                              // first write hitting the BIFROST_WATCH range
    // ── watch / store-log ──────────────────────────────────────────
    std::string watch;  // BIFROST_WATCH — addr[:size] hex; log every
                        // Memory::write overlapping it with the current
                        // interp pc (heap wild-write hunt; --no-jit).
    std::string fallback_profile; // BIFROST_FALLBACK_PROFILE=path: complete per-thread inventory ("%p" = host PID)
    std::string regalloc_profile; // BIFROST_REGALLOC_PROFILE=path: emitted IR ranges and allocation costs
    size_t regalloc_profile_mb = 256; // BIFROST_REGALLOC_PROFILE_MB: per-process size cap of that file (1..65536 MiB)
    std::string write_trace;  // BIFROST_WRITE_TRACE=path — complete guest
                              // store log (addr/size/tid/guest pc/value)
    std::string write_trace_range;  // BIFROST_WRITE_TRACE_RANGE=lo:hi hex
                                    // filter; empty = log everything

    // True when a store-time guest pc is needed (watch or store log active).
    bool need_store_pc() const { return !watch.empty() || !write_trace.empty(); }

    // Return the process-wide flags, parsed lazily on first use.
    static const CoreDebugFlags& get() {
        static const CoreDebugFlags f = parse();
        return f;
    }

    static bool env(const char* name) { return std::getenv(name) != nullptr; }

    static bool in_ranges(const Ranges& ranges, uint64_t pc) {
        for (const auto& r : ranges)
            if (pc >= r.first && pc < r.second) return true;
        return false;
    }

    // Output files stay where the user launched from: a rootfs guest's
    // startup moves the host cwd into BIFROST_ROOT (enter_root_cwd).
    static std::string host_path(const char* path) {
        char cwd[PATH_MAX];
        if (path[0] == '/' || path[0] == '\0' || !::getcwd(cwd, sizeof(cwd))) return path;
        return std::string(cwd) + "/" + path;
    }

 private:
    // "lo-hi[,lo-hi...]" (any strtoull base, e.g. 0x70000000-0x71000000).
    // Parsing stops at the first malformed or empty range.
    static Ranges parse_ranges(const char* p) {
        Ranges ranges;
        while (p && *p) {
            char* end = nullptr;
            uint64_t lo = std::strtoull(p, &end, 0);
            if (end == p || *end != '-') break;
            const char* q = end + 1;
            uint64_t hi = std::strtoull(q, &end, 0);
            if (end == q || (*end && *end != ',') || hi <= lo) break;
            ranges.push_back({lo, hi});
            p = *end ? end + 1 : end;
        }
        return ranges;
    }

    static CoreDebugFlags parse() {
        CoreDebugFlags f;
        if (const char* limit = std::getenv("BIFROST_JIT_BLOCK_LIMIT")) {
            char* end = nullptr;
            unsigned long n = std::strtoul(limit, &end, 10);
            if (end != limit && *end == '\0' && n >= 8 && n <= 128)
                f.jit_block_limit = static_cast<int>(n);
        }
        if (const char* budget = std::getenv("BIFROST_JIT_CACHE_MB")) {
            char* end = nullptr;
            unsigned long mb = std::strtoul(budget, &end, 10);
            if (end != budget && *end == '\0' && mb >= 1 && mb <= 1024)
                f.jit_cache_mb = static_cast<size_t>(mb);
        }
        if (const char* initial = std::getenv("BIFROST_JIT_CACHE_INITIAL_MB")) {
            char* end = nullptr;
            unsigned long mb = std::strtoul(initial, &end, 10);
            if (end != initial && *end == '\0' && mb >= 1 && mb <= 1024)
                f.jit_cache_initial_mb = static_cast<size_t>(mb);
        }
        if (const char* path = std::getenv("BIFROST_FALLBACK_PROFILE")) f.fallback_profile = host_path(path);
        if (const char* path = std::getenv("BIFROST_REGALLOC_PROFILE")) f.regalloc_profile = host_path(path);
        if (const char* cap = std::getenv("BIFROST_REGALLOC_PROFILE_MB")) {
            char* end = nullptr;
            unsigned long mb = std::strtoul(cap, &end, 10);
            if (end != cap && *end == '\0' && mb >= 1 && mb <= 65536) f.regalloc_profile_mb = static_cast<size_t>(mb);
        }
        const bool all = env("BIFROST_TRACE");
        f.ld2       = all || env("BIFROST_LD2_DBG");
        f.regalloc_stats = all || env("BIFROST_REGALLOC_STATS");
        f.ir_validate = all || env("BIFROST_IR_VALIDATE");
        f.fwd_ranges = parse_ranges(std::getenv("BIFROST_FWD_RANGES"));
        f.block_trace = parse_ranges(std::getenv("BIFROST_BLOCK_TRACE"));
        f.fault_trace = all || env("BIFROST_FAULT_TRACE");
        f.jit_software_guard = env("BIFROST_JIT_SOFTWARE_GUARD") || env("BIFROST_GUARD_ALLOCS") || env("BIFROST_JIT_SLOW_STORES");
        f.no_chain = env("BIFROST_NO_CHAIN");
        f.jit_verify = std::getenv("BIFROST_JIT_VERIFY") != nullptr;
        if (const char* every = std::getenv("BIFROST_JIT_VERIFY_EVERY")) f.jit_verify_every = std::strtoull(every, nullptr, 0);
        f.jit_verify_mem = env("BIFROST_JIT_VERIFY_MEM");
        f.jit_verify_memfull = env("BIFROST_JIT_VERIFY_MEMFULL");
        if (const char* start = std::getenv("BIFROST_MEMFULL_START")) f.jit_memfull_start = std::strtoull(start, nullptr, 0);
        if (const char* end = std::getenv("BIFROST_MEMFULL_END")) f.jit_memfull_end = std::strtoull(end, nullptr, 0);
        f.verify_untracked = env("BIFROST_VERIFY_UNTRACKED");
        f.verify_trace = env("BIFROST_VERIFY_TRACE");
        if (const char* n = std::getenv("BIFROST_JIT_STOP_STEPS")) f.jit_stop_steps = static_cast<uint32_t>(std::min<unsigned long>(std::strtoul(n, nullptr, 10), 1u << 30));
        if (const char* carry = std::getenv("BIFROST_CARRY")) f.carry = std::strcmp(carry, "0") != 0;
        f.no_reg_pass = env("BIFROST_NO_REG_PASS");
        f.reg_pass_through = env("BIFROST_REG_PASS_THROUGH");
        f.no_reg_pass_partial = env("BIFROST_NO_REG_PASS_PARTIAL");
        if (const char* quick = std::getenv("BIFROST_QUICK_START")) f.quick_start = std::strcmp(quick, "0") != 0;
        if (const char* regions = std::getenv("BIFROST_REGIONS")) f.regions = std::strcmp(regions, "0") != 0;
        if (const char* n = std::getenv("BIFROST_REGION_AFTER")) f.region_after = static_cast<int>(std::clamp(std::strtol(n, nullptr, 10), 1L, 1L << 30));
        if (const char* n = std::getenv("BIFROST_REGION_INSTS")) f.region_insts = static_cast<int>(std::clamp(std::strtol(n, nullptr, 10), 32L, 512L));
        f.no_carry_follow = env("BIFROST_NO_CARRY_FOLLOW");
        if (const char* after = std::getenv("BIFROST_CARRY_AFTER")) f.carry_after = static_cast<uint32_t>(std::min<unsigned long>(std::strtoul(after, nullptr, 10), 1u << 30));
        f.no_loop_copy = env("BIFROST_NO_LOOP_COPY");
        if (const char* after = std::getenv("BIFROST_LOOP_COPY_AFTER")) f.loop_copy_after = static_cast<uint32_t>(std::min<unsigned long>(std::strtoul(after, nullptr, 10), 1u << 30));
        f.no_return_ring = env("BIFROST_NO_RETURN_RING");
        f.no_direct_jumps = env("BIFROST_NO_DIRECT_JUMPS");
        f.no_side_exit = env("BIFROST_NO_SIDE_EXIT");
        f.no_poll_page = env("BIFROST_NO_POLL_PAGE");
        f.no_selfloop = env("BIFROST_NO_SELFLOOP");
        f.no_native_libc = env("BIFROST_NO_NATIVE_LIBC");
        f.no_vec_cache = env("BIFROST_NO_VEC_CACHE");
        f.no_fp_cache = env("BIFROST_NO_FP_CACHE");
        f.step_trace = env("BIFROST_STEP_TRACE");
        f.jit_large_retire_ring = f.jit_cache_mb >= 128;
        if (const char* large = std::getenv("BIFROST_JIT_LARGE_RETIRE_RING")) {
            if (std::strcmp(large, "0") == 0) f.jit_large_retire_ring = false;
            if (std::strcmp(large, "1") == 0) f.jit_large_retire_ring = true;
        }
        if (const char* n = std::getenv("BIFROST_JIT_COMPILERS")) f.jit_compilers = std::max(1, std::min(16, static_cast<int>(std::strtol(n, nullptr, 10))));
        f.pc_hist = env("BIFROST_PC_HIST");
        f.interp_bl_call = env("BIFROST_INTERP_BL_CALL");
        f.hot_interp = env("BIFROST_HOT_INTERP");
        f.jit_trace = env("BIFROST_JIT_TRACE");
        f.no_opt = env("BIFROST_NO_OPT");
        f.no_fma3 = env("BIFROST_NO_FMA3");
        f.no_avx2 = env("BIFROST_NO_AVX2");
        f.trace_simdst16 = env("BIFROST_TRACE_SIMDST16");
        f.mem_trace = env("BIFROST_MEM_TRACE");
        f.jit_slow_stores = env("BIFROST_JIT_SLOW_STORES");
        f.regalloc_check = env("BIFROST_REGALLOC_CHECK");
        f.no_bl_call = env("BIFROST_NO_BL_CALL");
        f.no_blr_call = env("BIFROST_NO_BLR_CALL");
        f.enable_leaf_inline = env("BIFROST_ENABLE_LEAF_INLINE");
        f.debug_inline = env("BIFROST_DEBUG_INLINE");
        f.malloc_interp = env("BIFROST_MALLOC_INTERP");
        f.class_prof = env("BIFROST_CLASS_PROF");
        f.jit_dump = env("BIFROST_JIT_DUMP");
        f.no_pin = env("BIFROST_NO_PIN");
        f.no_extra_pins = env("BIFROST_NO_EXTRA_PINS");
        f.no_bzhi = env("BIFROST_NO_BZHI");
        f.no_rorx = env("BIFROST_NO_RORX");
        f.no_bmi2_shift = env("BIFROST_NO_BMI2_SHIFT");
        f.no_pin_inplace = env("BIFROST_NO_PIN_INPLACE");
        f.no_chain_skip = env("BIFROST_NO_CHAIN_SKIP");
        f.no_direct_call = env("BIFROST_NO_DIRECT_CALL");
        f.no_fwd = env("BIFROST_NO_FWD");
        f.no_dse = env("BIFROST_NO_DSE");
        f.no_wex = env("BIFROST_NO_WEX");
        if (const char* pc = std::getenv("BIFROST_DBG_PC")) { f.dbg_pc_set = true; f.dbg_pc = std::strtoull(pc, nullptr, 0); }
        if (const char* pc = std::getenv("BIFROST_DUMP_PC")) f.dump_pc = std::strtoull(pc, nullptr, 0);
        if (const char* period = std::getenv("BIFROST_STATS_PERIOD")) {
            char* end = nullptr;
            const double seconds = std::strtod(period, &end);
            if (end != period && *end == '\0' && seconds > 0.0) f.stats_period = seconds;
        }
        // BIFROST_PROF=tracy[:TARGET] selects Bifrost's Tracy timeline (DebugFlags::tracy) instead of the sampler.
        if (const char* prof = std::getenv("BIFROST_PROF"))
            f.cpu_profile = !(std::strncmp(prof, "tracy", 5) == 0 && (prof[5] == '\0' || prof[5] == ':'));
        f.hang_watchdog = env("BIFROST_HANG_WATCHDOG");
        f.no_code_page_filter = env("BIFROST_NO_CODE_PAGE_FILTER");
        f.jit_perf_map = env("BIFROST_PERF_MAP");
        if (const char* dump = std::getenv("BIFROST_CODE_DUMP"); dump && *dump) {
            f.code_dump = true;
            if (std::strcmp(dump, "large") == 0) f.code_dump_large = true;
            else f.code_dump_pc = std::strtoull(dump, nullptr, 0);
        }
        f.jit_dispatch_stats = env("BIFROST_JIT_DISPATCH_STATS");
        f.excl_stats = all || env("BIFROST_EXCL_STATS");
        f.struct_shapes = env("BIFROST_STRUCT_SHAPES");
        f.crash_dump = all || env("BIFROST_CRASH_DUMP");
        f.dbg_guard  = all || env("BIFROST_DBG_GUARD");
        f.trace_crash = all || env("BIFROST_TRACE_CRASH");
        f.nan_trace = all || env("BIFROST_NAN_TRACE");
        f.simd_trace = all || env("BIFROST_SIMD_TRACE");
        f.simd_collect = all || env("BIFROST_SIMD_COLLECT");
        f.watch_trap = all || env("BIFROST_WATCH_TRAP");
        if (const char* p = std::getenv("BIFROST_WATCH"))   f.watch   = p;
        if (const char* p = std::getenv("BIFROST_WRITE_TRACE")) f.write_trace = host_path(p);
        if (const char* p = std::getenv("BIFROST_WRITE_TRACE_RANGE")) f.write_trace_range = p;
        return f;
    }
};

}  // namespace bifrost

// Convenience accessor at global scope so it is reachable from the
// arm64emu:: JIT/interp namespaces without qualification.
inline const bifrost::CoreDebugFlags& dbg() { return bifrost::CoreDebugFlags::get(); }
