// Host-side invariants that a guest result oracle cannot observe:
// published bytes, edge lists, dispatch cache invalidation and preemption.
#include "System/Core/Emulator.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/Signals.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>
using namespace arm64emu;
// The bytes of every block published so far. Only the rel32 of an edge that was live then may change (Rel32 in BlockEntry.hpp).
struct PublishedCode {
    FrostJIT* jit;
    std::vector<std::pair<size_t, size_t>> ranges;
    std::vector<uint8_t> bytes;
    std::vector<bool> may_change;
    explicit PublishedCode(FrostJIT* j) : jit(j), ranges(j->published_code()) {
        std::unordered_map<size_t, bool> targets;
        for (size_t i = 0; i < j->mt_edges_.size(); ++i)
            if (const MtEdge* edge = j->mt_edges_[i].get(); edge && edge->target.site())
                for (size_t k = 0; k < 4; ++k) targets[size_t(edge->target.site() - j->code_buf()) + k] = true;
        for (const auto& r : ranges)
            for (size_t k = 0; k < r.second; ++k) may_change.push_back(targets.count(r.first + k) != 0);
        for (const auto& r : ranges) bytes.insert(bytes.end(), j->code_buf() + r.first, j->code_buf() + r.first + r.second);
    }
    bool unchanged() const {
        size_t at = 0;
        for (const auto& r : ranges) {
            for (size_t k = 0; k < r.second; ++k, ++at)
                if (bytes[at] != jit->code_buf()[r.first + k] && !may_change[at]) return false;
        }
        return true;
    }
};
// Runs `cpu` until it reaches `stop`; false after 5 seconds. The limit is time, not dispatches: while another thread
// changes the code, run_block may return without a step, thousands of times within a few milliseconds.
static bool run_to(FrostJIT* jit, Emulator& emu, CPU& cpu, uint64_t stop) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (cpu.pc != stop) {
        cpu.pc = jit->run_block(cpu, emu);
        if (cpu.pc != stop && std::chrono::steady_clock::now() > limit) return false;
    }
    return true;
}
// The BL, continuation and callee are on three separate pages. Promoting
// just the caller must record both new ranges and leave real stop PCs
// reachable even if a chain could otherwise skip the dispatcher.
static bool check_carry_call(bool mt) {
    if (!FrostJIT::chain_skip_enabled() || !dbg().carry || !dbg().carry_after ||
        dbg().no_chain || dbg().no_bl_call || dbg().no_side_exit || dbg().no_selfloop || dbg().jit_verify) return true;
    constexpr uint64_t base = 0x90000, call = base + 4088, resume = call + 8, callee = base + 8192, stop = base + 16384;
    auto e = std::make_unique<Emulator>();
    if (!e->mem().map_range(base, 12288)) return false;
    // 0x1000 is where Bifrost's own callbacks stop: no code there. Each stop needs its own x3, even though the continuing path overwrites it.
    // add x3,x19,#1; bl callee; add x3,x19,#3; add x1,x0,#2; br x19
    const uint32_t caller[] = {0x91000663, 0x94000401, 0x91000e63, 0x91000801, 0xd61f0260};
    // add x3,x19,#2; adds x0,x0,#1; ret
    const uint32_t leaf[] = {0x91000a63, 0xb1000400, 0xd65f03c0};
    e->mem().write(call, caller, sizeof(caller));
    e->mem().write(callee, leaf, sizeof(leaf));
    if (!e->mem().mprotect_guest(base, 12288, 5)) return false;
    e->enable_jit();
    auto* j = e->jit();
    if (mt) j->enter_multithreaded();
    int32_t budget = 0;
    j->carry_promote(&budget, call);
    auto run = [&](uint64_t boundary, uint64_t want, uint64_t x0, uint64_t x1, uint64_t x3) {
        CPU cpu;
        cpu.pc = call; cpu.regs[0] = UINT64_MAX; cpu.regs[19] = stop;
        cpu.jit_stop_pc = boundary;
        const uint64_t next = j->run_block(cpu, *e);
        return next == want && cpu.regs[3] == x3 && cpu.regs[0] == x0 && cpu.regs[1] == x1 && cpu.regs[30] == resume &&
               (cpu.nzcv() & 0xf0000000) == 0x60000000;
    };
    int count = 0;
    if (!j->lookup_call_target(*e, call, count) || count != 8 || !run(stop, stop, 0, 2, stop + 3) || !run(0x1000, stop, 0, 2, stop + 3)) return false;
    j->invalidate_range(resume, 4, CodeInvalidation::CacheMaintenance);
    if (j->lookup_only(call) || !run(stop, stop, 0, 2, stop + 3)) return false;
    // A different return register must go through the real BR path.
    const uint32_t ret19 = 0xd65f0260;
    if (!e->mem().mprotect_guest(callee, 4096, 7)) return false;
    e->mem().write(callee + 8, &ret19, 4);
    if (!e->mem().mprotect_guest(callee, 4096, 5)) return false;
    j->invalidate_range(callee + 8, 4, CodeInvalidation::CacheMaintenance);
    if (j->lookup_only(call) || !run(stop, stop, 0, 0, stop + 2)) return false;
    // A plain RET must also honor a replacement LR.
    const uint32_t redirect[] = {0xaa1303fe, 0xd65f03c0}; // mov x30,x19; ret
    if (!e->mem().mprotect_guest(callee, 4096, 7)) return false;
    e->mem().write(callee, redirect, sizeof(redirect));
    if (!e->mem().mprotect_guest(callee, 4096, 5)) return false;
    j->invalidate_range(callee, sizeof(redirect), CodeInvalidation::CacheMaintenance);
    CPU cpu;
    cpu.pc = call; cpu.regs[19] = stop; cpu.jit_stop_pc = stop;
    if (j->run_block(cpu, *e) != stop || cpu.regs[30] != stop || cpu.regs[1]) return false;
    std::printf("jit_mt_publication: %s Carry call, stop and invalidation PASS\n", mt ? "MT" : "ST");
    return true;
}

// A host may stop at real code, here at both ends of a call the path follows. The JIT learns such a pc when the thread enters
// (keep_stop_apart): from then on the run may take several blocks, but none goes past the stop.
static bool check_stop_in_code(bool mt) {
    if (!FrostJIT::chain_skip_enabled() || !dbg().carry || !dbg().carry_after || dbg().no_chain || dbg().jit_verify) return true;
    constexpr uint64_t base = 0x90000, call = base + 4088, resume = call + 8, callee = base + 8192, stop = base + 16384;
    // As in check_carry_call: x3 tells which part ran last.
    const uint32_t caller[] = {0x91000663, 0x94000401, 0x91000e63, 0x91000801, 0xd61f0260};
    const uint32_t leaf[] = {0x91000a63, 0xb1000400, 0xd65f03c0};
    for (const uint64_t boundary : {callee, resume}) {
        auto e = std::make_unique<Emulator>();
        if (!e->mem().map_range(base, 12288)) return false;
        e->mem().write(call, caller, sizeof(caller));
        e->mem().write(callee, leaf, sizeof(leaf));
        if (!e->mem().mprotect_guest(base, 12288, 5)) return false;
        e->enable_jit();
        auto* j = e->jit();
        if (mt) j->enter_multithreaded();
        int32_t budget = 0;
        j->carry_promote(&budget, call);
        auto run = [&](uint64_t at, uint64_t x0, uint64_t x1, uint64_t x3) {
            CPU cpu;
            cpu.pc = call; cpu.regs[0] = UINT64_MAX; cpu.regs[19] = stop; cpu.jit_stop_pc = at;
            for (int i = 0; i < 6 && cpu.pc != at; ++i) cpu.pc = j->run_block(cpu, *e);
            return cpu.pc == at && cpu.regs[0] == x0 && cpu.regs[1] == x1 && cpu.regs[3] == x3 && cpu.regs[30] == resume;
        };
        const auto at_boundary = [&] { return boundary == callee ? run(callee, UINT64_MAX, 0, stop + 1) : run(resume, 0, 0, stop + 2); };
        // The path exists and runs through the pc; then the pc becomes a stop. Not tested: a forward chain edge to a stop, which has never
        // been checked for.
        if (!run(stop, 0, 2, stop + 3) || !at_boundary() || !run(stop, 0, 2, stop + 3)) return false;
    }
    std::printf("jit_mt_publication: %s stops inside followed code PASS\n", mt ? "MT" : "ST");
    return true;
}

// A promoted bit test selects one of two vectors. Warm both arm entries
// independently; neither may inherit the folded block's selection.
static bool check_vector_diamond(bool mt) {
    if (!dbg().carry || !dbg().carry_after || dbg().no_chain || dbg().no_side_exit ||
        dbg().no_selfloop || dbg().jit_verify || dbg().jit_block_limit || dbg().need_store_pc()) return true;
    constexpr uint64_t pc = 0x90000, stop = 0xa0000;
    // tbnz w9,#15,+12; mov v22.16b,v20.16b; b +12; mov v22.16b,v21.16b; b +4; br x19
    uint32_t words[] = {0x37780069,0x4eb41e96,0x14000003,0x4eb51eb6,0x14000001,0xd61f0260};
    auto e = std::make_unique<Emulator>();
    if (!e->mem().map_range(pc, 4096)) return false;
    e->mem().write(pc, words, sizeof(words));
    if (!e->mem().mprotect_guest(pc, 4096, 5)) return false;
    e->enable_jit();
    auto* j = e->jit();
    if (mt) j->enter_multithreaded();
    auto run = [&](unsigned offset, bool taken, uint64_t want) {
        CPU cpu;
        cpu.pc = pc + offset; cpu.regs[9] = taken ? 32768 : 0;
        cpu.regs[19] = cpu.jit_stop_pc = stop;
        cpu.set_nzcv(0xa0000000);
        for (int i = 20; i <= 23; ++i) { cpu.v[i].lo = i; cpu.v[i].hi = i + 100; }
        for (int i = 0; i < 8 && cpu.pc != stop; ++i) cpu.pc = j->run_block(cpu, *e);
        return cpu.pc == stop && cpu.v[22].lo == want && cpu.v[22].hi == want + 100 &&
               (cpu.nzcv() & 0xf0000000) == 0xa0000000;
    };
    if (!run(4, true, 20) || !run(12, false, 21)) return false;
    int32_t budget = 0;
    j->carry_promote(&budget, pc);
    int count = 0;
    if (!j->lookup_call_target(*e, pc, count) || count != 6 ||
        !run(0, false, 20) || !run(0, true, 21) || !run(4, true, 20) || !run(12, false, 21)) return false;
    // Rewrite only the taken arm. Both the interior and the parent depend on it.
    if (!e->mem().mprotect_guest(pc, 4096, 7)) return false;
    words[3] = 0x4eb71ef6;  // mov v22.16b,v23.16b
    e->mem().write(pc + 12, &words[3], 4);
    if (!e->mem().mprotect_guest(pc, 4096, 5)) return false;
    j->invalidate_range(pc + 12, 4, CodeInvalidation::CacheMaintenance);
    if (j->lookup_only(pc) || j->lookup_only(pc + 12) || !run(0, true, 23) || !run(12, false, 23)) return false;
    std::printf("jit_mt_publication: %s vector diamond, interior entries and invalidation PASS\n", mt ? "MT" : "ST");
    return true;
}

static bool check_entry_order_loops(bool mt) {
    constexpr uint64_t head = 0x90000, stop = 0xa0000;
    // Warm the interior entry first, as CoreMark's list walk does. Every
    // direct conditional family must still form one five-instruction head,
    const uint32_t branches[] = {0x54ffff81, 0xb5ffff80, 0xb4ffff80,
                                 0x3647ff80, 0x3747ff80, 0x17fffffc};
    for (unsigned kind = 0; kind < sizeof(branches) / sizeof(*branches); ++kind) {
        auto e = std::make_unique<Emulator>();
        if (!e->mem().map_range(head, 4096)) return false;
        uint32_t code[] = {0xd503201f, 0x8b020021, 0x91000442,
                           0xf1000400, branches[kind], 0xd65f03c0};
        if (kind == 3) code[3] = 0x91000400; // TBZ: increment to bit 8
        e->mem().write(head, code, sizeof(code));
        if (!e->mem().mprotect_guest(head, 4096, 5)) return false;
        e->enable_jit();
        auto* j = e->jit();
        if (mt) j->enter_multithreaded();
        if (!j->lookup_or_translate(*e, head + 4)) return false;
        int count = 0;
        auto fn = j->lookup_call_target(*e, head, count);
        if (!fn || count != 5) {
            std::fprintf(stderr, "entry-order loop mt=%d kind=%u: count=%d, expected 5\n",
                         mt, kind, count);
            return false;
        }
        // All absorbed words remain dependencies: unchanged protection
        // retains the head; rewriting an interior word retires it.
        j->invalidate_range(head + 4, 4, CodeInvalidation::Protect);
        if (j->lookup_only(head) != fn) return false;
        auto run = [&](uint64_t want) {
            CPU cpu;
            cpu.pc = head; cpu.regs[0] = kind == 2 ? 1 : kind == 3 ? 0 : kind == 4 ? 511 : 5;
            cpu.regs[30] = stop; cpu.jit_stop_pc = stop;
            run_to(j, *e, cpu, stop);
            return cpu.pc == stop && cpu.regs[1] == want &&
                   cpu.regs[2] == (kind == 2 ? 2 : kind == 3 || kind == 4 ? 256 : 5);
        };
        const uint64_t n = kind == 2 ? 2 : kind == 3 || kind == 4 ? 256 : 5;
        if (kind != 5 && !run(n * (n - 1) / 2)) return false;
        const uint32_t add_three = 0x91000c21;
        if (!e->mem().mprotect_guest(head, 4096, 7)) return false;
        e->mem().write(head + 4, &add_three, 4);
        if (!e->mem().mprotect_guest(head, 4096, 5)) return false;
        j->invalidate_range(head + 4, 4, CodeInvalidation::CacheMaintenance);
        if (j->lookup_only(head)) return false;
        if (kind != 5 && !run(3 * n)) return false;
    }
    for (bool oversized : {false, true}) {
        auto e = std::make_unique<Emulator>();
        if (!e->mem().map_range(head, 4096)) return false;
        std::vector<uint32_t> code(oversized ? 34 : 5, 0xd503201f);
        // A tail that loops to itself must retain the ordinary split at its known
        // entry. One that leaves its 32-instruction block at the cap, in a loop that
        // branches back to the head within twice the cap, is translated through: the
        // words show the loop (selfloop_extent), so the head is all 34 instructions.
        // Quick start pins no loop and doesn't split.
        code.back() = oversized ? 0x17ffffdf : 0x17fffffd;
        e->mem().write(head, code.data(), code.size() * 4);
        if (!e->mem().mprotect_guest(head, 4096, 5)) return false;
        e->enable_jit();
        auto* j = e->jit();
        if (mt) j->enter_multithreaded();
        j->lookup_or_translate(*e, head + 4);
        int count = 0;
        const int want = oversized ? 34 : dbg().quick_start && FrostJIT::chain_skip_enabled() ? 5 : 1;
        if (!j->lookup_call_target(*e, head, count) || count != want) {
            std::fprintf(stderr, "known-entry split mt=%d oversized=%d: count=%d, expected %d\n",
                         mt, oversized, count, want);
            return false;
        }
    }
    std::printf("jit_mt_publication: %s entry-order loop counts, results and dependencies PASS\n",
                mt ? "MT" : "ST");
    return true;
}
static bool check_signal_return(bool mt) {
    auto e = std::make_unique<Emulator>();
    constexpr uint64_t handler = 0x50100, resume = handler + 64;
    constexpr uint64_t stack = 0x60000, top = stack + 16384, stop = 0x80000;
    if (!e->mem().map_range(handler & ~4095ULL, 4096) || !e->mem().map_range(stack, 16384))
        return false;
    const uint32_t ret = 0xd65f03c0;
    const uint32_t continuation[] = {0x91000673, ret}; // add x19,x19,#1; ret
    e->mem().write(handler, &ret, sizeof(ret));
    e->mem().write(resume, continuation, sizeof(continuation));
    if (!e->mem().mprotect_guest(handler & ~4095ULL, 4096, 5)) return false;
    const uint64_t action[] = {handler, SA_SIGINFO_EMU, 0, 0};
    e->mem().write(stack, action, sizeof(action));
    if (e->signals().install(e->mem(), BIFROST_SIGUSR1, stack, 0)) return false;
    e->enable_jit();
    auto* j = e->jit();
    if (mt) j->enter_multithreaded();
    // Warm the continuation too: sigreturn must leave through the SVC's
    // cold exit even when both its trampoline and restored PC have IBL hits.
    CPU warm;
    warm.pc = resume; warm.regs[30] = stop;
    if (j->run_block(warm, *e) != stop || warm.regs[19] != 1) return false;
    // The first return leaves at the trampoline and fills the IBL; the next two chain through it. In MT code the
    // ticker can end the lease between the dispatcher's grant and the handler's `ret`, whose probe then leaves at
    // the trampoline too: that is a preemption, so it earns a retry.
    const bool can_chain = FrostJIT::chain_skip_enabled() && !dbg().no_chain;
    unsigned passes = 0;
    for (unsigned attempt = 0; passes < 3; ++attempt) {
        if (attempt == 100) { std::fputs("signal return was preempted at every attempt\n", stderr); return false; }
        CPU cpu;
        cpu.pc = resume; cpu.sp = top; cpu.regs[30] = stop;
        cpu.regs[19] = 41; cpu.set_nzcv(0xa0000000);
        if (!deliver_signal(*e, cpu, e->signals(), BIFROST_SIGUSR1)) return false;
        // A block that reaches a syscall leaves it pending, and the next run_block runs it.
        const auto dispatch = [&] {
            uint64_t pc = j->run_block(cpu, *e);
            while (cpu.jit_svc_pc) pc = j->run_block(cpu, *e);
            return pc;
        };
        const uint32_t epoch = g_jit_preempt_epoch.load();
        const uint64_t next = dispatch();
        const bool chained = passes && can_chain;
        const bool preempted = mt && chained && next == TRAMPOLINE_ADDR && g_jit_preempt_epoch.load() != epoch;
        if (!preempted && next != (chained ? resume : TRAMPOLINE_ADDR)) return false;
        if ((!chained || preempted) && dispatch() != resume) return false;
        if (!cpu.sig_frames.empty() || cpu.sp != top || cpu.regs[19] != 41 ||
            cpu.regs[30] != stop || cpu.sigmask || (cpu.nzcv() & 0xf0000000) != 0xa0000000)
            return false;
        if (!preempted) ++passes;
    }
    // Executable host stop addresses and nested helper return boundaries
    // must still exit before running a warmed target's first instruction.
    for (unsigned boundary = 0; boundary < 2; ++boundary) {
        CPU cpu;
        cpu.pc = handler; cpu.regs[30] = resume; cpu.regs[19] = 41;
        cpu.jit_stop_pc = boundary == 0 ? resume : 0;
        cpu.jit_call_depth = boundary == 1 ? 1 : 0;
        if (j->run_block(cpu, *e) != resume || cpu.regs[19] != 41) return false;
    }
    std::printf("jit_mt_publication: %s warmed signal return and host boundaries PASS\n",
                mt ? "MT" : "ST");
    return true;
}
// MT probes have no generation check: an entry made stale by an invalidation is
// refused by the epoch compare, since the thread's lease predates the invalidation.
static bool check_ibl_revocation() {
    if (!FrostJIT::chain_skip_enabled()) return true;  // only chain-skip exits probe
    auto e = std::make_unique<Emulator>();
    constexpr uint64_t caller = 0x50000, target = 0x50100, stop = 0x60000;
    e->mem().map_range(caller, 4096);
    e->mem().mprotect_guest(caller, 4096, 7);
    const uint32_t first[] = {0x91000421, 0xd65f03c0};   // add x1,x1,#1; ret
    const uint32_t second[] = {0x91000442, 0xaa1303fe, 0xd65f03c0};  // add x2,x2,#1; mov x30,x19; ret
    e->mem().write(caller, first, sizeof(first));
    e->mem().write(target, second, sizeof(second));
    e->enable_jit();
    auto* j = e->jit();
    j->enter_multithreaded();
    CPU cpu;
    cpu.jit_stop_pc = stop; cpu.regs[19] = stop;
    auto reset = [&] { cpu.pc = caller; cpu.regs[30] = target; cpu.regs[1] = cpu.regs[2] = 0; };
    for (unsigned k = 0; k < 4; ++k) {
        reset();
        for (unsigned n = 0; cpu.pc != stop && n < 100; ++n) cpu.pc = j->run_block(cpu, *e);
        if (cpu.pc != stop) return false;
    }
    auto fn = j->lookup_or_translate(*e, caller);
    // The control: on a live lease the probe reaches the target in native code.
    // The JIT's own ticker can end a lease early, so a miss here earns a retry.
    for (unsigned k = 0; k < 100 && cpu.regs[2] != 1; ++k) {
        reset(); jit_grant_lease(cpu);
        cpu.pc = j->call_block(fn, &cpu, e.get());
    }
    if (cpu.regs[2] != 1) { std::fputs("IBL entry was never live\n", stderr); return false; }
    reset(); jit_grant_lease(cpu);
    j->invalidate_range(target, 4);
    cpu.pc = j->call_block(fn, &cpu, e.get());
    if (cpu.regs[2] || cpu.pc != target) {
        std::fprintf(stderr, "stale IBL entry ran: pc=0x%llx x2=%llu\n",
                     (unsigned long long)cpu.pc, (unsigned long long)cpu.regs[2]);
        return false;
    }
    std::puts("jit_mt_publication: invalidation revokes a leased IBL entry PASS");
    return true;
}
// A return through the ring (CodeGen/Integer/ReturnRing.cpp) takes no lookup and no poll, so with a stale lease only it gets past the RET.
static bool check_return_ring() {
    auto e = std::make_unique<Emulator>();
    // On three pages, so that each can be invalidated alone.
    constexpr uint64_t caller = 0x50ffc, resume = caller + 4, callee = 0x52000, stop = 0x60000;
    e->mem().map_range(0x50000, 3 * 4096);
    e->mem().mprotect_guest(0x50000, 3 * 4096, 7);
    const uint32_t call[] = {0x94000401, 0x91000421, 0xd61f0260};  // bl callee; add x1,x1,#1; br x19
    const uint32_t leaf[] = {0x91000400, 0xd65f03c0};              // add x0,x0,#1; ret
    e->mem().write(caller, call, sizeof(call));
    e->mem().write(callee, leaf, sizeof(leaf));
    e->enable_jit();
    auto* j = e->jit();
    j->enter_multithreaded();
    for (uint64_t pc : {caller, resume, callee})
        if (!j->lookup_or_translate(*e, pc)) return false;
    auto run = [&](uint64_t from, uint64_t lr, uint64_t boundary, uint64_t want, uint64_t x0, uint64_t x1) {
        CPU cpu;
        cpu.pc = from; cpu.regs[19] = stop; cpu.regs[30] = lr; cpu.jit_stop_pc = boundary;
        auto fn = j->lookup_or_translate(*e, from);
        cpu.jit_epoch_seen = g_jit_preempt_epoch.load() - 1;
        cpu.pc = j->call_block(fn, &cpu, e.get());
        if (cpu.pc == want && cpu.regs[0] == x0 && cpu.regs[1] == x1) return true;
        std::fprintf(stderr, "return ring from 0x%llx: pc=0x%llx x0=%llu x1=%llu\n", (unsigned long long)from,
                     (unsigned long long)cpu.pc, (unsigned long long)cpu.regs[0], (unsigned long long)cpu.regs[1]);
        return false;
    };
    if (!FrostJIT::chain_skip_enabled() || !FrostJIT::return_ring_allowed() || dbg().no_chain) return true;
    if (!run(caller, 0, stop, stop, 1, 1) || !run(caller, 0, resume, resume, 1, 0) || !run(callee, stop, stop, stop, 1, 0) ||
        !run(callee, UINT64_MAX, stop, UINT64_MAX, 1, 0)) return false;
    // The host return address stays, but it must not lead to a retired block.
    j->invalidate_range(resume, 4096);
    if (!run(caller, 0, stop, resume, 1, 0) || !j->lookup_or_translate(*e, resume) || !run(caller, 0, stop, stop, 1, 1)) return false;
    std::puts("jit_mt_publication: paired returns, host stops and retired return blocks PASS");
    return true;
}
// `head` below 2 GiB compares the callback sentinel with one imm32 compare; above it (Android code lives there) the
// back edge compares the sentinel's low 32 bits, so a head near 0x7360000000 covers that form too.
static bool check_selfloops(uint64_t head) {
    auto e = std::make_unique<Emulator>();
    const uint64_t stop = head + 0x10000;
    e->mem().map_range(head, 4096);
    e->mem().mprotect_guest(head, 4096, 7);
    e->enable_jit();
    auto* j = e->jit();
    j->enter_multithreaded();
    const std::vector<std::vector<uint32_t>> loops = {
        {0x8b020021,0x91000442,0xf1000400,0x54ffffa1,0xd65f03c0}, // SUBS/B.NE
        {0x8b020021,0x91000442,0xd1000400,0xb5ffffa0,0xd65f03c0}, // CBNZ
        {0x8b020021,0x91000442,0x91000400,0x3647ffa0,0xd65f03c0}, // TBZ bit 8
        {0x4e61d400,0x8b020021,0x91000442,0xd1000400,0xb5ffff80,0xd65f03c0}, // FADD/CBNZ
        {0xba020021,0x91000442,0xf1000400,0x54ffffa1,0xd65f03c0}, // loop-carried C
    };
    for (unsigned kind = 0; kind < loops.size(); ++kind) {
        j->invalidate_all();
        e->mem().write(head, loops[kind].data(), loops[kind].size() * 4);
        auto initialize = [&](CPU& cpu) {
            cpu.pc = head; cpu.regs[0] = kind == 2 ? 0 : 5000;
            cpu.regs[1] = 7; cpu.regs[30] = stop; cpu.jit_stop_pc = stop;
            cpu.set_nzcv(0xa0000000);
            const double one = 1.0, three = 3.0;
            std::memcpy(&cpu.v[1].lo, &one, 8);
            std::memcpy(&cpu.v[1].hi, &three, 8);
        };
        std::atomic<unsigned> failures{0};
        auto run = [&] {
            CPU cpu; initialize(cpu);
            run_to(j, *e, cpu, stop);
            const uint64_t n = kind == 2 ? 256 : 5000;
            const uint32_t nzcv = kind == 0 || kind == 4 ? 0x60000000 : 0xa0000000;
            double lo, hi;
            std::memcpy(&lo, &cpu.v[0].lo, 8); std::memcpy(&hi, &cpu.v[0].hi, 8);
            if (cpu.pc != stop || cpu.regs[1] != n * (n - 1) / 2 + 7 + (kind == 4 ? n : 0) ||
                cpu.regs[2] != n || (cpu.nzcv() & 0xf0000000) != nzcv ||
                (kind == 3 && (lo != double(n) || hi != 3.0 * n))) {
                std::fprintf(stderr, "selfloop kind %u run: pc=0x%llx x1=%llu x2=%llu flags=0x%x\n", kind,
                             (unsigned long long)cpu.pc, (unsigned long long)cpu.regs[1],
                             (unsigned long long)cpu.regs[2], cpu.nzcv() >> 28);
                ++failures;
            }
        };
        run(); // compile before the instruction-byte snapshot
        const PublishedCode before(j);
        std::atomic<bool> start{false};
        std::vector<std::thread> workers;
        for (unsigned k = 0; k < 8; ++k) workers.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (unsigned repeat = 0; repeat < 32; ++repeat) run();
        });
        start.store(true, std::memory_order_release);
        for (unsigned repeat = 0; repeat < 100; ++repeat) j->invalidate_range(head, 4);
        for (auto& t : workers) t.join();
        if (!before.unchanged()) { std::fprintf(stderr, "selfloop kind %u: published bytes changed\n", kind); ++failures; }
        // Ticks that find the loop running (BIFROST_LOOP_COPY_AFTER), then enough passes to know its length (Carry/HotLoop.hpp; 256 or
        // 5,000 a run): it is long, so the next translation holds a scalar body twice. That block still depends on its words once: a
        // protection change that leaves them alone keeps it.
        for (unsigned tick = 0; tick < dbg().loop_copy_after; ++tick) {
            CPU cpu; initialize(cpu); jit_grant_lease(cpu);
            cpu.jit_epoch_seen = g_jit_preempt_epoch.load() - 1;
            j->call_block(j->lookup_or_translate(*e, head), &cpu, e.get());
        }
        for (unsigned repeat = 0; repeat < 70; ++repeat) run();
        const auto kept = j->lookup_or_translate(*e, head);
        j->invalidate_range(head, 4, CodeInvalidation::Protect);
        if (j->lookup_only(head) != kept) { std::fprintf(stderr, "selfloop kind %u: retired by an unchanged protection\n", kind); ++failures; }
        // Expiry and callback sentinels must commit all carried state,
        // including the final comparison flags and dirty vector accumulators.
        // 0: fresh lease, runs to the end. 1: stale epoch, leaves at the first
        // back-edge, which a loop translated twice (BlockFormer::copy_loop_body) reaches after two passes.
        // 2: callback sentinel at the head: one pass, however the loop was translated. 3: a ticker advances the
        // epoch while the loop runs, so it leaves at an arbitrary iteration.
        const uint64_t first_poll = kind == 3 || dbg().no_loop_copy ? 1 : 2;
        auto fn = j->lookup_or_translate(*e, head);
        const uint64_t total = kind == 2 ? 256 : 5000;
        unsigned mid_loop_exits = 0;
        for (unsigned boundary = 0; boundary < 4 + 200; ++boundary) {
            CPU cpu; initialize(cpu);
            jit_grant_lease(cpu);
            const unsigned mode = boundary < 3 ? boundary : 3;
            if (mode == 1) cpu.jit_epoch_seen = g_jit_preempt_epoch.load() - 1;
            if (mode == 2) cpu.jit_stop_pc = head;
            std::atomic<bool> done{false};
            std::thread ticker;
            if (mode == 3) ticker = std::thread([&] {
                while (!done.load(std::memory_order_relaxed)) {
                    g_jit_preempt_epoch.fetch_add(1, std::memory_order_release);
                    std::this_thread::yield();
                }
            });
            const uint64_t epoch_before = g_jit_preempt_epoch.load();
            cpu.pc = j->call_block(fn, &cpu, e.get());
            if (mode == 2 && cpu.pc != head) run_to(j, *e, cpu, head);  // it stepped out of the loop first
            const bool preempted = g_jit_preempt_epoch.load() != epoch_before;
            done.store(true, std::memory_order_relaxed);
            if (ticker.joinable()) ticker.join();
            const uint64_t n = cpu.regs[2];
            const bool finished = n == total;
            if (!finished) ++mid_loop_exits;
            // Kind 4's loop head reads the carried C and must see it committed. Kind 0's head
            // (ADD, ADD, SUBS) overwrites all four flags before anything can read them, so its
            // back-edge exits skip the store and leave the entry flags in place. Quick start stores them: C from the SUBS.
            const uint32_t nzcv = finished ? (kind == 0 || kind == 4 ? 0x60000000 : 0xa0000000)
                                           : (kind == 4 ? 0x20000000 : 0xa0000000);
            // A finished loop leaves through its exit edge, a forward edge that carries no poll:
            // the chain ends at the return block or runs on through it to the host stop.
            const uint64_t ret_block = head + 4 * (loops[kind].size() - 1);  // kind 3's loop is a word longer
            const bool pc_ok = finished ? cpu.pc == stop || cpu.pc == ret_block : cpu.pc == head;
            double lo, hi;
            std::memcpy(&lo, &cpu.v[0].lo, 8); std::memcpy(&hi, &cpu.v[0].hi, 8);
            // The JIT's own preemption ticker can end a mode 0 run early too.
            if (!n || n > total || (mode == 0 && !finished && !preempted) || (mode == 1 && n != first_poll) || (mode == 2 && n != 1) ||
                !pc_ok ||
                cpu.regs[1] != n * (n - 1) / 2 + 7 + (kind == 4 ? n : 0) ||
                cpu.regs[0] != (kind == 2 ? n : 5000 - n) ||
                ((cpu.nzcv() & 0xf0000000) != nzcv && (kind != 0 || finished || (cpu.nzcv() & 0xf0000000) != 0x20000000)) ||
                (kind == 3 && (lo != double(n) || hi != 3.0 * n))) {
                std::fprintf(stderr, "selfloop kind %u mode %u: n=%llu pc=0x%llx flags=0x%x\n", kind, mode,
                             (unsigned long long)n, (unsigned long long)cpu.pc, cpu.nzcv() >> 28);
                ++failures;
            }
        }
        // The loops need no lease to terminate and the ticker must be able to interrupt them.
        if (!mid_loop_exits) { std::fprintf(stderr, "selfloop kind %u: no epoch exit observed\n", kind); ++failures; }
        // A thread already inside the loop holds a lease from before the invalidation. Retiring
        // the code advances the epoch, and retranslation must not revive the retired body.
        CPU retired; initialize(retired); jit_grant_lease(retired);
        j->invalidate_range(head, 4);
        j->lookup_or_translate(*e, head);
        retired.pc = j->call_block(fn, &retired, e.get());
        if (retired.pc != head || retired.regs[2] != first_poll) {
            std::fprintf(stderr, "selfloop kind %u retired: pc=0x%llx n=%llu\n", kind, (unsigned long long)retired.pc, (unsigned long long)retired.regs[2]);
            ++failures;
        }
        // A synchronized code rewrite must execute the new arithmetic,
        // rather than reconnecting a body edge to retired instructions.
        const uint32_t add_three = 0x91000c21;
        e->mem().write(head + (kind == 3 ? 4 : 0), &add_three, 4);
        j->invalidate_range(head, 4);
        CPU rewritten; initialize(rewritten);
        run_to(j, *e, rewritten, stop);
        const uint64_t count = kind == 2 ? 256 : 5000;
        if (rewritten.pc != stop || rewritten.regs[1] != 3 * count + 7) ++failures;
        if (failures) {
            std::fprintf(stderr, "MT self-loop kind=%u: %u failures\n", kind, failures.load());
            return false;
        }
    }
    std::puts("jit_mt_publication: self-loop arithmetic, flags, vectors and revocation PASS");
    return true;
}
// A static edge to a higher block start cannot recur, so it carries no poll: with a stale epoch, a
// chain of forward branches still runs end to end.
static bool check_forward_chains() {
    auto e = std::make_unique<Emulator>();
    constexpr uint64_t base = 0x50000, stop = 0x60000;
    constexpr unsigned blocks = 300;
    e->mem().map_range(base, 8192);
    e->mem().mprotect_guest(base, 8192, 7);
    std::vector<uint32_t> code;
    for (unsigned i = 0; i < blocks; ++i) { code.push_back(0x91000400); code.push_back(0x14000001); } // add x0,x0,#1; b .+4
    code.push_back(0xd65f03c0);                                                                       // ret
    e->mem().write(base, code.data(), code.size() * 4);
    e->enable_jit();
    auto* j = e->jit();
    j->enter_multithreaded();
    for (unsigned pass = 0; pass < blocks + 4; ++pass) {  // translate and link one more block per pass
        CPU cpu; cpu.pc = base; cpu.regs[30] = stop; cpu.jit_stop_pc = stop;
        run_to(j, *e, cpu, stop);
    }
    auto fn = j->lookup_or_translate(*e, base);
    CPU cpu; cpu.pc = base; cpu.regs[30] = stop; cpu.jit_stop_pc = stop;
    cpu.jit_epoch_seen = g_jit_preempt_epoch.load() - 1;
    cpu.pc = j->call_block(fn, &cpu, e.get());
    if (cpu.regs[0] != blocks) {
        std::fprintf(stderr, "forward chain: %llu of %u blocks ran with a stale epoch\n",
                     (unsigned long long)cpu.regs[0], blocks);
        return false;
    }
    std::puts("jit_mt_publication: forward edges chain without a poll PASS");
    return true;
}
// Publications and retirements land while the recycler has dropped the lock. The next slice must go on where the last one ended
// and miss no entry that was there all along, whatever moved in the slots.
static bool check_compaction_walk() {
    Sharded<PackedMap<unsigned>> entries;
    for (unsigned page = 0; page < 256; ++page)
        for (unsigned i = 0; i < (page ? page % 13 : 32); ++i) entries[page * 4096 + i * 4] = 0;
    for (size_t shard = 0; shard < entries.shard_count; ++shard) {
        size_t at = 0;
        auto visit = [](auto& kv) { if (!kv.second) kv.second = 1; };
        if (!shard) {
            unsigned* const kept = &entries[31 * 4];
            if (!entries.shard(0).visit_from(at, 7, visit) || at != 7) return false;
            const size_t before = entries.bytes();
            for (unsigned i = 32; i < 1024; ++i) entries[i * 4] = 2;
            entries.erase(0);
            entries[4] = 2;
            if (entries.bytes() <= before || &entries[31 * 4] != kept) return false;
        }
        while (entries.shard(shard).visit_from(at, 7, visit)) {}
    }
    for (auto& kv : entries) {
        const bool fresh = kv.first == 4 || (kv.first >= 32 * 4 && kv.first < 4096);
        if (kv.second != (fresh ? 2u : 1u)) return false;
    }
    if (entries.count(0)) return false;
    std::puts("jit_mt_publication: compaction across a growing shard PASS");
    return true;
}
// The packed tables against std::unordered_map: the same random additions, replacements, erasures and lookups, with keys that collide,
// entries that own memory, and the walk over what is there.
static bool check_packed_map() {
    PackedMap<std::shared_ptr<uint64_t>> packed;
    std::unordered_map<uint64_t, std::shared_ptr<uint64_t>> known;
    std::unordered_map<uint64_t, const void*> places;
    uint64_t state = 1;
    auto random = [&] { state ^= state << 13; state ^= state >> 7; return state ^= state << 17; };
    const auto nothing = packed.find(4);
    for (unsigned step = 0; step < 400000; ++step) {
        const uint64_t range = step / 50000 % 2 ? 300 : 20000, key = random() % range * 4;
        switch (random() % 4) {
            case 0: case 1: {
                const auto value = std::make_shared<uint64_t>(step);
                const void* place = &packed.insert_or_assign(key, value);
                if (known.count(key) && places[key] != place) return false;  // an entry keeps its address
                places[key] = place;
                known[key] = value;
                break;
            }
            case 2: if (packed.erase(key) != known.erase(key)) return false; break;
            default: {
                const auto it = packed.find(key);
                const auto expected = known.find(key);
                if ((it == packed.end()) != (expected == known.end())) return false;
                if (expected != known.end() && (it->first != key || it->second != expected->second || &it->second != places[key])) return false;
            }
        }
        if (packed.size() != known.size()) return false;
        if (step % 50000 == 49999) {
            size_t seen = 0;
            for (const auto& kv : packed) { const auto it = known.find(kv.first); if (it == known.end() || it->second != kv.second) return false; ++seen; }
            if (seen != known.size()) return false;
        }
    }
    if (nothing != packed.end()) return false;  // "not there" stays that as the table grows
    std::weak_ptr<uint64_t> last = known.begin()->second;
    known.clear();
    PackedMap<std::shared_ptr<uint64_t>>().swap(packed);
    if (!last.expired() || packed.size() || packed.count(4)) return false;
    std::puts("jit_mt_publication: packed map PASS");
    return true;
}
// Pause a reader after it samples the head. The writer can then reuse the oldest
// unread slot before the reader gets to it. No scheduling or sleeps are needed.
static bool check_retirement_ring(size_t expected = 0) {
    auto j = std::make_unique<FrostJIT>();
    CPU cpu;
    j->set_renewable(true);
    j->bind_ibl(cpu);
    constexpr uint64_t victim = 0x4000, other = victim + 4;
    auto marker = +[](CPU*, ExecutionContext*) -> uint64_t { return 0; };
    auto cached = [&](uint64_t pc) {
        auto fn = marker;
        int count = 0;
        return j->inline_cache_lookup(pc, &fn, count);
    };
    auto in_ibl = [&](uint64_t pc) {
        return j->tls_ibl_->slot(pc)->pc == pc;
    };
    // The same offset in two libraries, which agrees in every bit even the largest table's mask keeps.
    constexpr uint64_t library = 0x7345701848, second = 0x7485581848;
    static_assert(!((library ^ second) & (FrostJIT::IBL_MAX_ENTRIES * 4 - 1)));
    j->ibl_note(library, marker);
    j->ibl_note(second, marker);
    if (!in_ibl(library) || !in_ibl(second)) {
        std::fprintf(stderr, "targets in two libraries share an indirect-branch slot\n");
        return false;
    }
    const auto history = j->retire_history();
    const size_t n = history.capacity;
    if (!expected) expected = dbg().jit_large_retire_ring ? 16384u : 4096u;
    if (n != expected) {
        std::fprintf(stderr, "retirement ring: expected %zu slots, got %zu\n", expected, n);
        return false;
    }
    auto run = [&](size_t pending, size_t extra, bool keep_other, bool pause_writer = false) {
        j->tls_last_block_ = {victim, marker, 1};
        for (uint64_t pc : {victim, other}) {
            j->inline_cache_insert(pc, marker, 1);
            j->ibl_note(pc, marker);
        }
        auto publish = [&](size_t first, size_t end) {
            std::unique_lock<std::shared_mutex> lock(j->blocks_mutex_);
            for (size_t i = first; i < end; ++i)
                j->note_retired_pc(i == 0 ? victim : 0x8000 + 4 * i);
            j->invalidate_dispatch_cache(0);
        };
        publish(0, pending);
        const uint64_t head = j->retire_head_.load(std::memory_order_acquire);
        if (extra) publish(pending, pending + extra);
        if (pause_writer) {
            // The writer has filled the ring and stored the next PC, but hasn't advanced the head yet.
            std::unique_lock<std::shared_mutex> lock(j->blocks_mutex_);
            history.slots[(head + extra) % n].store(0x8000 + 4 * n, std::memory_order_release);
        }
        j->drain_retired_pcs(head);
        if (pause_writer) publish(n, n + 1);
        j->sync_dispatch_cache();
        if (j->tls_last_block_.pc == victim || cached(victim) || in_ibl(victim) ||
            cached(other) != keep_other || in_ibl(other) != keep_other) {
            std::fprintf(stderr, "retirement ring failed with %zu pending and %zu more during the read\n", pending, extra);
            return false;
        }
        return true;
    };
    if (!run(1, 0, true) || !run(1, 1, true) || !run(n - 1, 0, true) ||
        !run(n - 1, 2, false) || !run(n - 1, 1, false, true) ||
        !run(n, 0, false) || !run(n, 1, false) || !run(n + 1, 0, false)) return false;
    // The previous owner's cursor is ahead of the new head. Then a non-retirement
    // invalidation on the new owner must still flush all three caches with no lag.
    auto next = std::make_unique<FrostJIT>();
    if (next->retire_history().capacity != 4096 || !j->tls_retire_seen_) return false;
    for (int pass = 0; pass < 2; ++pass) {
        j->tls_last_block_ = {other, marker, 1};
        j->inline_cache_insert(other, marker, 1);
        j->ibl_note(other, marker);
        if (pass) next->invalidate_dispatch_cache(1);
        next->sync_dispatch_cache();
        if (next->tls_cache_owner_ != next.get() || next->tls_retire_seen_ ||
            next->tls_last_block_.pc == other || cached(other) || in_ibl(other)) return false;
    }
    std::printf("jit_mt_publication: retirement ring wraparound PASS (%zu slots)\n", n);
    return true;
}
// Five sources on separate pages jump to one target. Retire the middle, head and tail,
// then remove their neighbours, which must now point back through the repaired links.
static bool check_incoming_edges() {
    auto e = std::make_unique<Emulator>();
    constexpr uint64_t base = 0x50000, target = base + 5 * 4096;
    if (!e->mem().map_range(base, 6 * 4096)) return false;
    for (uint64_t pc = base; pc < target; pc += 4096) {
        const uint32_t branch = 0x14000000 | uint32_t((target - pc) / 4);
        e->mem().write(pc, &branch, 4);
    }
    // Keep the target longer than Carry's jump-follow limit even with BIFROST_CARRY_AFTER=0.
    std::vector<uint32_t> body(24, 0x91000400);  // add x0,x0,#1
    body.push_back(0xd65f03c0);                 // ret
    e->mem().write(target, body.data(), body.size() * 4);
    if (!e->mem().mprotect_guest(base, 6 * 4096, 5)) return false;
    e->enable_jit();
    auto* j = e->jit();
    j->enter_multithreaded();
    for (uint64_t pc = base; pc <= target; pc += 4096)
        if (!j->lookup_or_translate(*e, pc)) return false;

    auto check = [&](unsigned remaining) {
        bool valid = false;
        j->mt_targets_.with(target, [&](EdgeTarget& record) {
            auto** link = &record.in;
            for (int i = 4; i >= 0; --i) {
                if (!(remaining & (1u << i))) continue;
                auto* edge = *link;
                if (!edge || edge->prev_link != link || edge->source_pc != base + i * 4096 ||
                    !edge->live || !edge->target.load(std::memory_order_relaxed)) return;
                link = &edge->next_in;
            }
            valid = !*link;
        });
        return valid;
    };
    unsigned remaining = 0x1f;
    if (!check(remaining)) return false;
    for (unsigned i : {2, 4, 0, 1, 3}) {
        j->invalidate_range(base + i * 4096, 4096, CodeInvalidation::Unmap);
        remaining &= ~(1u << i);
        if (!check(remaining)) return false;
        // Replacing the target must still reach every surviving caller.
        j->invalidate_range(target, 4096, CodeInvalidation::Unmap);
        if (!j->lookup_or_translate(*e, target) || !check(remaining)) return false;
    }
    std::puts("jit_mt_publication: incoming edge removal PASS");
    return true;
}
int main(int argc, char** argv) {
    if (argc == 2) return !check_retirement_ring(std::strtoul(argv[1], nullptr, 10));
    auto e = std::make_unique<Emulator>();
    e->mem().map_range(0x10000, 8192);
    e->mem().mprotect_guest(0x10000, 8192, 7);
    const uint32_t code[] = {0xd2800001,0xd2800002,0xeb00005f,0x540000a0,
        0x8b020021,0x91000c21,0x91000442,0x17fffffb,0xaa0103e0,0xd65f03c0};
    constexpr uint64_t entry = 0x10ff0, head = entry + 8, body = 0x11000;
    constexpr uint64_t stop = 0x20000;
    e->mem().write(entry, code, sizeof(code));
    e->enable_jit();
    auto* j = e->jit();
    if (!j) return 2;
    j->enter_multithreaded();
    for (uint64_t pc : {entry, head, body, body + 16}) j->lookup_or_translate(*e, pc);
    const PublishedCode before(j);
    std::atomic<unsigned> failures{0};
    auto run = [&] {
        CPU cpu;
        cpu.pc = entry; cpu.regs[0] = 20000;
        cpu.regs[30] = stop; cpu.jit_stop_pc = stop;
        run_to(j, *e, cpu, stop);
        if (cpu.pc != stop || cpu.regs[0] != 20000ull * 19999 / 2 + 3 * 20000) {
            std::fprintf(stderr, "worker run: pc=0x%llx x0=%llu x2=%llu\n", (unsigned long long)cpu.pc,
                         (unsigned long long)cpu.regs[0], (unsigned long long)cpu.regs[2]);
            ++failures;
        }
    };
    auto unchanged = [&](const char* when) {
        if (before.unchanged()) return;
        std::fprintf(stderr, "published bytes changed %s\n", when);
        ++failures;
    };
    std::vector<std::thread> threads;
    for (unsigned k = 0; k < 8; ++k) threads.emplace_back(run);
    for (auto& t : threads) t.join();
    unchanged("after the workers");
    j->invalidate_range(body, 24);
    unchanged("after invalidate_range");
    run();
    unchanged("after the rerun");
    CPU bounded;
    bounded.pc = entry; bounded.regs[0] = 1000000000000ull;
    bounded.regs[30] = stop; bounded.jit_stop_pc = stop;
    const auto started = std::chrono::steady_clock::now();
    bounded.pc = j->run_block(bounded, *e);
    // Nothing decrements a lease: the ticker's epoch is what returns this loop to the dispatcher.
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (!bounded.regs[2] || bounded.pc == stop || ms > 500) {
        std::fprintf(stderr, "bounded run: %llu iterations, %lld ms\n", (unsigned long long)bounded.regs[2], (long long)ms);
        ++failures;
    }
    j->invalidate_all();
    unchanged("after invalidate_all");
    if (failures) { std::fprintf(stderr, "MT publication: %u failures\n", failures.load()); return 1; }
    if (!check_carry_call(false) || !check_carry_call(true) || !check_stop_in_code(false) || !check_stop_in_code(true) ||
        !check_vector_diamond(false) || !check_vector_diamond(true) ||
        !check_signal_return(false) || !check_signal_return(true) || !check_ibl_revocation() || !check_return_ring() || !check_selfloops(0x30000) || !check_selfloops(0x7360000000ULL) ||
        !check_entry_order_loops(false) || !check_entry_order_loops(true) || !check_forward_chains() ||
        !check_incoming_edges() || !check_retirement_ring() || !check_compaction_walk() || !check_packed_map()) {
        std::fputs("jit_mt_publication: FAILED after the checks that passed above\n", stderr);
        return 1;
    }
    std::puts("jit_mt_publication: published bytes and epoch exits PASS");
}
