// RegisterAllocator.cpp — virtual-register allocator + spill/evict/flush.
//
// Maps IR vregs to host x86 registers. Each vreg has a "home" x86 reg
// (or -1 if spilled to stack). The allocator tracks which vreg owns each
// x86 reg. When a vreg is needed, its home reg is used directly (no
// load/store). When a reg is needed for a new vreg, the old owner is
// spilled if dirty.
//
// Methods implemented here:
//   vreg_stack_slot      — allocate a stack slot for a spilled vreg
//   evict_vreg           — spill a vreg from its host reg to stack
//   alloc_reg            — pick a free host reg (no preferred)
//   alloc_reg_for        — pick a host reg for vreg v, evicting old occupant
//   ensure_vreg          — make sure vreg v is in a host reg, load if needed
//   set_vreg_reg         — bind vreg v to a specific host reg
//   kill_vreg            — drop a vreg from its host reg (no spill)
//   flush_all_vregs      — write back all dirty vregs to cpu.regs[]/stack
//   invalidate_all_vregs — drop all vreg→host mappings (after a C call)
//   drop_vreg            — safe drop: evict if dirty, then clear mapping
//   clobber_host_reg     — evict occupant of a host reg if dirty
//   force_vreg_to_reg    — move/load vreg v into a specific host reg
//   force_two_vregs_to   — same for two vregs (handles aliasing)
//   ensure_two_vregs / force_two_vregs_to helpers, load_vreg_to_reg_fast
//   (tiered fast path), vreg_last_use_this_op / next_use_after /
//   vreg_fast_keep_candidate (liveness), load_vreg_to_reg /
//   store_reg_to_vreg, verify_dirty_host_regs_ + check_* guards
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <cstdio>
#include <cstring>
#include <cstdlib>   // getenv, abort
#include <cstdint>   // UINT32_MAX
#include <climits>    // INT_MAX
#include <algorithm>
#include <array>
#include <bitset>
#include <mutex>
#include <unistd.h>
namespace arm64emu {
void FrostJIT::write_allocation_profile(size_t begin, size_t hot_end, size_t cold_begin) {
    if (!allocation_profile_active_ || code_buf_overflow_) return;
    static std::mutex output_mutex;
    static FILE* output = nullptr;
    static bool attempted = false;
    // The file holds a row for every emitted IR range: a game wrote 3.3 GB in 15 seconds. Past the cap the blocks
    // translated later are not recorded, and the file says so once.
    static uint64_t written = 0;
    static bool capped = false;
    // A fork child opens its own file (`%p` is its pid): rows from several processes would interleave in one file at
    // code addresses they share. No translation is running at a fork and every call flushes, so the inherited stream
    // holds nothing unwritten.
    static pid_t owner = 0;
    std::lock_guard<std::mutex> lock(output_mutex);
    if (attempted && owner != getpid()) {
        if (output) std::fclose(output);
        output = nullptr;
        attempted = capped = false;
    }
    if (capped) return;
    if (!attempted) {
        attempted = true;
        owner = getpid();
        std::string path = dbg().regalloc_profile;
        if (const auto pos = path.find("%p"); pos != std::string::npos)
            path.replace(pos, 2, std::to_string(getpid()));
        output = std::fopen(path.c_str(), "a");
        if (!output) { std::perror("register allocation profile"); return; }
        written = static_cast<uint64_t>(std::max<long>(0, std::ftell(output)));  // the file is appended to: count what it has
        if (written == 0)
            written += std::fprintf(output, "block_pc\tguest_pc\thost_begin\thost_end\tkind\tir_op\t"
                "gpr_spill\tgpr_reload\tgpr_evict\trematerialize\tvector_spill\tvector_reload\tvector_evict\treason\tcounter_scope\n");
    }
    if (!output) return;
    if (written >= uint64_t(dbg().regalloc_profile_mb) << 20) {
        capped = true;
        std::fprintf(output, "# cap reached: blocks translated after this are not recorded (BIFROST_REGALLOC_PROFILE_MB=%zu)\n",
                     dbg().regalloc_profile_mb);
        std::fprintf(stderr, "[frostjit] register allocation profile reached %zu MiB; later blocks are not recorded "
                     "(BIFROST_REGALLOC_PROFILE_MB)\n", dbg().regalloc_profile_mb);
        std::fclose(output);
        output = nullptr;
        return;
    }
    auto emit = [&](uint64_t pc, size_t first, size_t last, const char* kind, unsigned op,
                    const regalloc_stats_t& rs, uint64_t spills, uint64_t reloads,
                    uint64_t evictions, const char* reason, bool counted = true) {
        if (first == last) return;
        written += std::fprintf(output, "0x%llx\t0x%llx\t0x%llx\t0x%llx\t%s\t%u\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%s\t%s\n",
            (unsigned long long)current_start_pc_, (unsigned long long)pc,
            (unsigned long long)(reinterpret_cast<uintptr_t>(code_buf_) + first),
            (unsigned long long)(reinterpret_cast<uintptr_t>(code_buf_) + last), kind, op,
            (unsigned long long)(rs.spill_stack + rs.spill_arm),
            (unsigned long long)(rs.reload_stack + rs.reload_arm),
            (unsigned long long)rs.evicts, (unsigned long long)rs.rematerialized,
            (unsigned long long)spills, (unsigned long long)reloads,
            (unsigned long long)evictions, reason, counted ? "ir-delta" : "range-only");
    };
    for (const auto& e : allocation_events_)
        emit(e.pc, e.begin, e.end, e.grouped ? "lean-group" : "lean-ir", e.op, e.scalar,
             e.vector_spills, e.vector_reloads, e.vector_evictions,
             e.boundary ? "synchronize" : "allocate");
    const size_t body = allocation_events_.empty() ? hot_end : allocation_events_.front().begin;
    emit(current_start_pc_, begin, body, "entry", 0, {}, 0, 0, 0, "canonical-layout", false);
    emit(current_start_pc_, hot_end, cold_begin, "exit", 0, {}, 0, 0, 0, "publish-state", false);
    emit(current_start_pc_, cold_begin, code_buf_used_, "cold", 0, {}, 0, 0, 0, "recovery-or-exit", false);
    std::fflush(output);
}
// Constants are recovered with flag-neutral MOVs. Architectural values are
// never rematerialized: their canonical state must remain observable at exits.
bool FrostJIT::rematerialize_vreg(int v, int reg) {
    if (v <= 32) return false;
    const auto found = jit_consts_.find(v);
    if (found == jit_consts_.end()) return false;
    emit_mov_const(reg, found->second);
    ++regalloc_stats_.rematerialized;
    return true;
}

// All pins past R12-R15 live in registers a C call clobbers, so every op of the loop must stay in generated code:
// plain integer work, and loads and stores that compile_guarded_mem takes, whose cold paths either call a page-check
// stub that preserves every register or end the block. Add an op only if its emitter never calls out and returns.
bool FrostJIT::loop_allows_extra_pins(const std::vector<IRInst>& instructions) const {
    if (dbg().no_extra_pins || !fault_sites_ || !guest_memory_ || !window_base_) return false;
    for (const IRInst& inst : instructions) {
        switch (inst.op) {
            case IROp::LOAD_MEM:
            case IROp::STORE_MEM: {
                const MemParams mp = inst.op == IROp::LOAD_MEM ? inst.load_mem_params() : inst.store_mem_params();
                const int64_t offset = static_cast<int64_t>(mp.offset);
                if (!inst.arm_pc || (mp.width != 1 && mp.width != 2 && mp.width != 4 && mp.width != 8) ||
                    offset < INT32_MIN || offset > INT32_MAX) return false;
                break;
            }
            case IROp::BRCOND_FALLTHRU:
                // A promoted region's terminal B only polls and repeats.
                // No call, and neither RSI nor RDI is scratch on the edge.
                if (&inst != &instructions.back() || inst.fallthru_params().edge != FollowedEdge::None ||
                    inst.branch_target() != current_start_pc_) return false;
                break;
            case IROp::NOP: case IROp::GUEST_PC_IMM: case IROp::IMM: case IROp::MOV: case IROp::LOAD_REG: case IROp::STORE_REG:
            case IROp::ADD: case IROp::SUB: case IROp::MUL: case IROp::SMULH: case IROp::UMULH:
            case IROp::UDIV: case IROp::SDIV: case IROp::AND: case IROp::OR: case IROp::XOR:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR: case IROp::NOT: case IROp::NEG:
            case IROp::SEXT: case IROp::ZEXT: case IROp::CLZ: case IROp::BFM: case IROp::UBFM: case IROp::SBFM:
            case IROp::EXTR: case IROp::ADDS: case IROp::SUBS: case IROp::TST: case IROp::TST_ZERO:
            case IROp::CSEL: case IROp::CSINC: case IROp::CSINV: case IROp::CSNEG: case IROp::CCMP:
            case IROp::BRCOND: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                break;
            default:
                return false;
        }
    }
    return true;
}

void FrostJIT::select_arch_pins(const std::vector<IRInst>& instructions) {
    std::array<int, 32> first_read, first_write, benefit{}, stores{};
    std::array<bool, 32> direct{};
    std::array<int, 4096> last_use;
    first_read.fill(INT_MAX); first_write.fill(INT_MAX); last_use.fill(-1);
    for (size_t i = 0; i < instructions.size(); ++i) {
        const auto& inst = instructions[i];
        if (inst.op == IROp::STORE_REG && !inst.is_fp_store()) {
            if (inst.dest < 31) {
                first_write[inst.dest] = std::min(first_write[inst.dest], int(i));
                ++benefit[inst.dest];
                ++stores[inst.dest];
            }
            if (inst.src1 < 31) {
                first_read[inst.src1] = std::min(first_read[inst.src1], int(i));
                ++benefit[inst.src1];
            }
        } else if (inst.op == IROp::LOAD_REG && !inst.is_fp_load() && inst.src1 < 31) {
            first_read[inst.src1] = std::min(first_read[inst.src1], int(i));
            ++benefit[inst.src1];
        } else if (writes_arch_gpr_directly(inst) && inst.dest < 32) direct[inst.dest] = true;
        for (unsigned v : {inst.src1, inst.src2, inst.aux})
            if (v > 32 && v < 4096) last_use[v] = i;
    }
    std::vector<int> candidates;
    for (int a = 0; a < 31; ++a)
        if (!direct[a] && (first_read[a] != INT_MAX || first_write[a] != INT_MAX) &&
            (first_read[a] <= first_write[a] || !dbg().no_pin_inplace))
            candidates.push_back(a);
    if (!instructions.empty() && instructions.back().op == IROp::BRCOND_FALLTHRU) {
        // Prefer live-ins over written-first temporaries on a selected repeat.
        // An intermediate used again after MULH also avoids a stack round
        // trip if it can be read from its pin rather than a copy in RAX.
        for (int a : candidates)
            if (first_read[a] < first_write[a]) ++benefit[a];
        std::bitset<4096> crosses_mulh;
        for (size_t i = instructions.size(); i-- > 0;) {
            const auto& op = instructions[i];
            if (op.op == IROp::UMULH || op.op == IROp::SMULH) {
                for (unsigned v : {op.src1, op.src2})
                    if (v > 32 && v < last_use.size() && last_use[v] > int(i)) crosses_mulh[v] = true;
            } else if (op.op == IROp::STORE_REG && op.dest < 31 && op.src1 < crosses_mulh.size() && crosses_mulh[op.src1]) {
                benefit[op.dest] += 2;
            }
        }
    }
    std::sort(candidates.begin(), candidates.end(), [&](int a, int b) {
        if (benefit[a] != benefit[b]) return benefit[a] > benefit[b];
        return stores[a] != stores[b] ? stores[a] > stores[b] : a < b;
    });
    // Estimate simultaneous scalar temporaries, not the total number of
    // definitions. A LOAD_REG of a chosen register is read from its pin
    // (scan_pin_reads) and takes no register, unless `no_pin_inplace` keeps the
    // copies; a constant takes none (it folds or is rematerialized); a result
    // may take the register of an operand that dies in the op; a guarded access
    // needs a scratch register besides its address and result, and one for the
    // address when it has an offset. Score prefixes in benefit order;
    // no search through register permutations on Lean's compilation path.
    std::array<bool, 32> chosen{};
    const auto peak_temporaries = [&](bool discount_pin_results = false) {
        std::array<bool, 4096> live{};
        int live_count = 0, peak = 0;
        for (size_t i = 0; i < instructions.size(); ++i) {
            const auto& inst = instructions[i];
            const bool from_pin = inst.op == IROp::LOAD_REG && !inst.is_fp_load() && inst.src1 < 31 &&
                                  chosen[inst.src1] && !dbg().no_pin_inplace;
            const bool load = inst.op == IROp::LOAD_MEM, store = inst.op == IROp::STORE_MEM;
            const bool defines = inst.dest > 32 && inst.dest < 4096 && last_use[inst.dest] >= int(i) &&
                                 !live[inst.dest] && !from_pin && inst.op != IROp::IMM;
            if (load || store) {
                const uint64_t offset = load ? inst.load_mem_params().offset : inst.store_mem_params().offset;
                peak = std::max(peak, live_count + 2 + (offset || data_tbi() ? 1 : 0));
            }
            for (unsigned v : {inst.src1, inst.src2, inst.aux})
                if (v > 32 && v < 4096 && last_use[v] == int(i) && live[v]) {
                    live[v] = false; --live_count;
                }
            // scan_pin_dests and scan_pin_reads can use the destination pin for
            // subsequent reads. Stop charging the temporary after the store if
            // the pin lasts through its final use. This affects the estimate
            // only. The emitter still checks each reader before using the pin.
            if (discount_pin_results && inst.op == IROp::STORE_REG && !inst.is_fp_store() &&
                inst.dest < 31 && chosen[inst.dest] &&
                inst.src1 < live.size() && live[inst.src1] && i && instructions[i - 1].dest == inst.src1) {
                bool survives = true;
                for (int j = int(i) + 1; j < last_use[inst.src1]; ++j) {
                    const auto& next = instructions[j];
                    if (next.op == IROp::STORE_REG && !next.is_fp_store() && next.dest == inst.dest) {
                        survives = false;
                        break;
                    }
                }
                if (survives) {
                    live[inst.src1] = false;
                    --live_count;
                }
            }
            if (defines) {
                live[inst.dest] = true; ++live_count;
            }
            peak = std::max(peak, live_count);
        }
        return peak;
    };
    const int peak_unpinned = peak_temporaries();
    int best = 0, score = 0, best_score = 0;
    const int pin_limit = loop_allows_extra_pins(instructions) ? NUM_PIN_REGS : NUM_SAVED_PIN_REGS;
    for (int k = 1; k <= pin_limit && k <= int(candidates.size()); ++k) {
        score += benefit[candidates[k - 1]];
        chosen[candidates[k - 1]] = true;
        const int extra_pressure = std::max(0, peak_temporaries() - (NUM_ALLOC_REGS - k)) -
                                   std::max(0, peak_unpinned - NUM_ALLOC_REGS);
        // The extra two come out of the scratch pool, so they are taken only while every temporary still fits.
        if (k > NUM_SAVED_PIN_REGS && extra_pressure > 0) break;
        const int value = score - 2 * extra_pressure;
        if (value > best_score) { best = k; best_score = value; }
    }
    for (int k = 0; k < best; ++k) {
        arch_pin_[candidates[k]] = PIN_REGS[k];
        pinned_host_regs_ |= 1u << PIN_REGS[k];
    }
    // A loop that untags with BZHI keeps its bit count in the next callee-saved pin register, so each untag is one
    // instruction. Only while every temporary still fits the smaller pool, and only beside an arch pin: later passes
    // read a nonzero pinned_host_regs_ as a pinned loop.
    if (best > 0 && best < NUM_SAVED_PIN_REGS && untag_with_bzhi() &&
        std::any_of(instructions.begin(), instructions.end(), [](const IRInst& inst) {
            return inst.op == IROp::LOAD_MEM || inst.op == IROp::STORE_MEM;
        })) {
        chosen.fill(false);
        for (int k = 0; k < best; ++k) chosen[candidates[k]] = true;
        if (peak_temporaries() <= NUM_ALLOC_REGS - best - 1) {
            tag_count_reg_ = PIN_REGS[best];
            pinned_host_regs_ |= 1u << tag_count_reg_;
        }
    }

    if (best != NUM_PIN_REGS || candidates.size() <= NUM_PIN_REGS || dbg().no_pin_inplace) return;
    // R9/R11/R8 are safe only on paths that use allocator-selected registers
    // and the ordinary self-loop back edge. No calls, stores, side exits or
    // fixed uses of these pins. Leave RAX/RCX/RDX for operands and results.
    int scratch = 3;
    for (const IRInst& inst : instructions) {
        switch (inst.op) {
            case IROp::LOAD_MEM:
                // Even a dead address must coexist with the compare and page
                // registers in compile_guarded_mem, plus any effective address.
                if (inst.load_mem_params().offset || data_tbi()) scratch = 4;
                break;
            case IROp::NOP: case IROp::GUEST_PC_IMM: case IROp::IMM: case IROp::LOAD_REG: case IROp::STORE_REG:
            case IROp::ADD: case IROp::SUB: case IROp::MUL: case IROp::AND: case IROp::OR: case IROp::XOR:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
            case IROp::SEXT: case IROp::ZEXT: case IROp::UBFM: case IROp::SBFM:
            case IROp::ADDS: case IROp::SUBS: case IROp::TST:
                break;
            case IROp::BRCOND: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
                if (inst.aux == 1) return;  // mid-block exit (Branch.cpp)
                break;
            default:
                return;
        }
    }
    // A longer prefix can fit even when the shorter one didn't: pinning
    // another input can remove a temporary at the peak.
    int extra = 0, fit = 0;
    int invariant[std::size(INVARIANT_PIN_REGS)];
    for (int a : candidates) {
        if (chosen[a] || stores[a]) continue;
        if (extra == int(std::size(INVARIANT_PIN_REGS)) || NUM_ALLOC_REGS - best - extra <= scratch) break;
        invariant[extra++] = a;
        chosen[a] = true;
        if (peak_temporaries(true) <= NUM_ALLOC_REGS - best - extra) fit = extra;
    }
    for (int k = 0; k < fit; ++k) {
        arch_pin_[invariant[k]] = INVARIANT_PIN_REGS[k];
        pinned_host_regs_ |= 1u << INVARIANT_PIN_REGS[k];
    }
}
// Bounds-check helper: ensures vreg index is within the fixed-size arrays.
// If a block needs more than the 4096 vregs the fixed-size arrays hold, we'd have a buffer overflow. This check
// catches it at the earliest point (vreg allocation) instead of silently
// corrupting memory.
//
// Active in debug builds (NDEBUG not defined) OR when BIFROST_REGALLOC_CHECK
// is set. In release builds without the env var, the check is skipped for
// performance (the typical max_vreg_ is 33-250, well within the 4096 limit).
static inline bool regalloc_check_enabled() {
#ifndef NDEBUG
    return true;
#else
    static bool enabled = dbg().regalloc_check;
    return enabled;
#endif
}
static inline void check_vreg_bounds(int v) {
    if (!regalloc_check_enabled()) return;
    if (v < 0 || v >= 4096) {
        fprintf(stderr, "[JIT REGALLOC BUG] vreg %d out of bounds (max 4096). "
                "Block too long? Please report this.\n", v);
        // In debug, abort so the bug is caught immediately. In release with
        // the env var, just log (don't crash the user's program).
#ifndef NDEBUG
        abort();
#endif
    }
}
// Verify the dirty_host_regs_ invariant.
// Bit r is set iff reg_vreg_[r] >= 0 && vreg_dirty_[reg_vreg_[r]].
// Called at block boundaries to catch maintenance bugs.
bool FrostJIT::verify_dirty_host_regs_() const {
    if (!regalloc_check_enabled()) return true;
    for (int r = 0; r < NUM_HOST_REGS; r++) {
        int v = reg_vreg_[r];
        bool bit_set = (dirty_host_regs_ >> r) & 1;
        bool should_set = (v >= 0 && v < 4096 && vreg_dirty_[v]);
        if (bit_set != should_set) {
            fprintf(stderr, "[JIT REGALLOC BUG] dirty_host_regs_ bit %d mismatch: "
                    "bit=%d expected=%d (reg_vreg_[%d]=%d, vreg_dirty_[%d]=%d)\n",
                    r, bit_set, should_set, r, v, v, (v >= 0 && v < 4096) ? vreg_dirty_[v] : 0);
            return false;
        }
    }
    return true;
}
int32_t FrostJIT::vreg_stack_slot(int v) {
    check_vreg_bounds(v);
    if (vreg_slot_[v] != 0) return vreg_slot_[v];
    num_stack_slots_++;
    vreg_slot_[v] = -8 * num_stack_slots_;
    return vreg_slot_[v];
}
// FP register index validation. FP ops use inst.dest/src1/src2 as FP
// register indices (0-31). Values > 31 would cause out-of-bounds writes
// to the CPU struct (v[32+].lo or v[32+].hi = past the array).
void FrostJIT::check_fp_reg_index(int idx, const char* context) const {
    if (!regalloc_check_enabled()) return;
    if (idx < 0 || idx > 31) {
        fprintf(stderr, "[JIT CODEGEN BUG] FP register index %d out of bounds "
                "(must be 0-31) in %s. Decoder or IR translator bug?\n",
                idx, context);
#ifndef NDEBUG
        abort();
#endif
    }
}
// Spill a vreg from its x86 reg back to its home (cpu.regs[] or stack).
void FrostJIT::evict_vreg(int v) {
    int r = vreg_home_[v];
    if (r < 0) return;
    regalloc_stats_.evicts++;
    if (vreg_dirty_[v] && v > 32 && jit_consts_.count(v)) {
        ++regalloc_stats_.rematerializable_spills_avoided;
    } else if (vreg_dirty_[v]) {
        if (v <= 31) {
            emit_store_arm(v, r);  // write back to cpu.regs[]/sp
            regalloc_stats_.spill_arm++;
        } else {
            int32_t off = vreg_stack_slot(v);
            emit_store(RBP, off, r);
            regalloc_stats_.spill_stack++;
        }
    }
    vreg_home_[v] = -1;
    reg_vreg_[r] = -1;
    vreg_dirty_[v] = false;
    vreg_last_use_[v] = 0;  // clear LRU timestamp
    dirty_host_regs_ &= ~(1u << r);  // vreg no longer dirty in r
}
// Drop a vreg's cache mapping WITHOUT spilling.
//
// This is the "safe drop" helper: if the vreg is dirty (its cached value
// differs from memory), we EVICT it first (write back to cpu.regs[] or
// stack slot) so the value is preserved. Only then do we clear the
// mapping.
//
// Use this instead of the raw pattern:
//     vreg_home_[v] = -1;
//     vreg_dirty_[v] = false;
// which silently loses dirty values. That pattern was the root cause of
// the jit_simd crash — REV64 and CLZ both dropped a dirty
// src1 vreg without spilling, then a later reader reloaded from an
// uninitialized stack slot.
//
// If you INTEND to drop a dirty value (because the value is genuinely
// dead — e.g. the register was overwritten by a computation whose result
// you're keeping), use kill_vreg(v) instead, which does NOT evict.
//
// In debug builds (NDEBUG not defined), this function asserts that the
// regalloc state is consistent: reg_vreg_[vreg_home_[v]] == v.
void FrostJIT::drop_vreg(int v) {
    int r = vreg_home_[v];
    if (r < 0) {
        // Not cached — nothing to do.
        vreg_dirty_[v] = false;
        return;
    }
#ifndef NDEBUG
    // Consistency check: the reverse mapping must agree.
    if (reg_vreg_[r] != v) {
        fprintf(stderr, "[JIT REGALLOC BUG] drop_vreg(%d): reg_vreg_[%d]=%d (expected %d) — "
                "cache state corrupted. This is a bug in the JIT codegen; please report it.\n",
                v, r, reg_vreg_[r], v);
    }
#endif
    if (vreg_dirty_[v]) {
        // Value is dirty — preserve it by spilling to memory first.
        if (v <= 31) {
            emit_store_arm(v, r);
            regalloc_stats_.spill_arm++;
        } else {
            int32_t off = vreg_stack_slot(v);
            emit_store(RBP, off, r);
            regalloc_stats_.spill_stack++;
        }
    }
    vreg_home_[v] = -1;
    reg_vreg_[r] = -1;
    vreg_dirty_[v] = false;
    vreg_last_use_[v] = 0;  // clear LRU timestamp
    dirty_host_regs_ &= ~(1u << r);  // vreg no longer dirty in r
}
// Only for results that can be written directly to another free register.
// The candidate may be a dying operand. Don't change its mapping here:
// set_vreg_reg and the usual last-use release handle both choices.
int FrostJIT::avoid_gpr_clobbers(int v, int candidate, int excl1, int excl2) {
    if (v <= 32 || v > vreg_last_use_high_ ||
        rp_dest_hint_ >= 0 || (pinned_host_regs_ & (1u << candidate))) return candidate;
    const int last = vreg_last_use_op_[v];
    if (last <= int(cur_op_index_) + 1) return candidate;
    while (next_clobber_ < gpr_clobbers_.size() && gpr_clobbers_[next_clobber_].index <= cur_op_index_)
        ++next_clobber_;
    // A fixed input can be consumed by the very op that clobbers it.
    // Only avoid a conflict strictly inside the result's live range.
    uint16_t avoid = 0;
    for (size_t i = next_clobber_; i < gpr_clobbers_.size() && gpr_clobbers_[i].index < last; ++i)
        avoid |= gpr_clobbers_[i].mask;
    if (avoid & (1u << candidate)) {
        for (int r : ALLOC_REGS)
            if (r != excl1 && r != excl2 && !((avoid | pinned_host_regs_) & (1u << r)) &&
                reg_vreg_[r] == -1) return r;
    }
    return candidate;
}

// Called before a declared SIMD immediate body, with no GPR inputs in
// flight. Only bridge a short run of such bodies. Avoid both scratch
// registers even on the cached path: the next ORR/BIC may use memory.
void FrostJIT::relocate_simd_temps(uint16_t clobbers) {
    uint16_t candidates = dirty_host_regs_ & clobbers & ~pinned_host_regs_;
    // Freeing RAX under live flags can force a push/pop around LAHF.
    if (!candidates || flags_in_host_ || nzcv_lazy_.active || !carry_writes_.empty() || !cur_insts_) return;
    const unsigned blocked = pinned_host_regs_ | clobbers | (1u << RAX) | (1u << RCX);
    while (candidates) {
        const int from = __builtin_ctz(candidates);
        candidates &= candidates - 1;
        const int v = reg_vreg_[from];
        if (v <= 32 || rp_arch_of_[v] || jit_consts_.count(v)) continue;
        const int next = next_use_after(v, cur_op_index_);
        if (next < 0 || size_t(next) > cur_op_index_ + 3) continue;
        // Require an actual integer reader, not an aux field or a fixed
        // register consumer that would immediately spill the new home.
        const auto& reader = (*cur_insts_)[next];
        if (reader.src1 != v && reader.src2 != v) continue;
        switch (reader.op) {
            case IROp::ADD: case IROp::SUB: case IROp::AND: case IROp::OR: case IROp::XOR:
                break;
            default: continue;
        }
        bool straight = true;
        for (size_t i = cur_op_index_ + 1; i < size_t(next); ++i) {
            const auto op = (*cur_insts_)[i].op;
            if (op != IROp::SIMD_MOVI && op != IROp::SIMD_ORRIMM) straight = false;
        }
        if (!straight) continue;
        for (int to : ALLOC_REGS) {
            if ((blocked & (1u << to)) || to == rp_dest_hint_ || reg_vreg_[to] != -1) continue;
            emit_mov_reg(to, from);
            reg_vreg_[from] = -1;
            reg_vreg_[to] = v;
            vreg_home_[v] = to;
            dirty_host_regs_ = (dirty_host_regs_ & ~(1u << from)) | (1u << to);
            break;
        }
    }
}
// Evict the occupant of `host_reg` if dirty, then clear the mapping.
// Use this BEFORE clobbering `host_reg` with a computation that doesn't
// preserve the old value (e.g. emit_mov_imm64(RAX, ...) in FP_MOVI).
void FrostJIT::clobber_host_reg(int host_reg) {
    int v = reg_vreg_[host_reg];
    if (v < 0) return;
    if (vreg_dirty_[v]) {
        // Preserve the dirty value by spilling to memory.
        if (v <= 31) {
            emit_store_arm(v, host_reg);
            regalloc_stats_.spill_arm++;
        } else {
            int32_t off = vreg_stack_slot(v);
            emit_store(RBP, off, host_reg);
            regalloc_stats_.spill_stack++;
        }
    }
    vreg_home_[v] = -1;
    reg_vreg_[host_reg] = -1;
    vreg_dirty_[v] = false;
    vreg_last_use_[v] = 0;  // clear LRU timestamp
    dirty_host_regs_ &= ~(1u << host_reg);  // host_reg no longer holds dirty vreg
}
int FrostJIT::alloc_reg(int preferred, int result) {
    if (preferred < 0) preferred = rp_take_hint(-1, -1);  // register passing: the op's result should land in its canonical register
    // Try preferred first.
    if (preferred >= 0 && reg_vreg_[preferred] == -1 &&
        !(pinned_host_regs_ & (1u << preferred))) {
        return preferred;
    }
    // Try each alloc reg in order.
    for (int i = 0; i < NUM_ALLOC_REGS; i++) {
        int r = ALLOC_REGS[i];
        if (pinned_host_regs_ & (1u << r)) continue;
        if (reg_vreg_[r] == -1) return result < 0 ? r : prefer_result_home(result, r);
    }
    // All regs taken — evict the cached vreg whose NEXT use is furthest in
    // the future (Belady's optimal algorithm). Dead vregs (no remaining
    // read) are evicted first: a dead eviction costs at most a spill store
    // and never a reload, while LRU can evict a hot vreg that is needed
    // again on the very next op. Provably minimizes reloads for
    // straight-line basic blocks. next_use_after builds the use lists
    // here if the planner did not need them.
    int best_r = -1;
    int best_score = -1;  // furthest next use wins; dead (no next use) = INT_MAX
    for (int i = 0; i < NUM_ALLOC_REGS; i++) {
        int r = ALLOC_REGS[i];
        if (pinned_host_regs_ & (1u << r)) continue;
        int v = reg_vreg_[r];
        if (v < 0) continue;
        int nu = next_use_after(v, cur_op_index_);
        int score = (nu < 0) ? INT_MAX : nu;
        if (score > best_score || (score == best_score && best_r >= 0 &&
            vreg_dirty_[reg_vreg_[best_r]] &&
            (!vreg_dirty_[v] || (v > 32 && jit_consts_.count(v))))) {
            best_score = score;
            best_r = r;
        }
    }
    // All regs are occupied, so best_r is always set; keep a defensive
    // fallback anyway (evicting ALLOC_REGS[0] matches the pre-Belady LRU).
    if (best_r < 0) best_r = ALLOC_REGS[0];
    evict_vreg(reg_vreg_[best_r]);
    return best_r;
}
// Allocate a host reg excluding `excl1` and `excl2`. Used by ALU codegen
// to place `dest` in a reg that doesn't collide with src1/src2's host regs,
// so we can compute dest = src1 op src2 without spilling the operands.
int FrostJIT::alloc_reg_excluding(int excl1, int excl2, int result) {
    if (const int h = rp_take_hint(excl1, excl2); h >= 0) return h;  // register passing: the result goes to its canonical register
    // First pass: look for a free reg (skipping excluded ones).
    for (int i = 0; i < NUM_ALLOC_REGS; i++) {
        int r = ALLOC_REGS[i];
        if (pinned_host_regs_ & (1u << r)) continue;
        if (r == excl1 || r == excl2) continue;
        if (reg_vreg_[r] == -1) return result < 0 ? r : prefer_result_home(result, r, excl1, excl2);
    }
    // No free reg — evict a non-excluded reg using Belady's next-use (see
    // alloc_reg): evict the vreg whose next use is furthest in the future,
    // dead vregs first. Optimal for straight-line blocks.
    int best_r = -1;
    int best_score = -1;  // furthest next use wins; dead (no next use) = INT_MAX
    for (int i = 0; i < NUM_ALLOC_REGS; i++) {
        int r = ALLOC_REGS[i];
        if (pinned_host_regs_ & (1u << r)) continue;
        if (r == excl1 || r == excl2) continue;
        int v = reg_vreg_[r];
        if (v < 0) continue;
        int nu = next_use_after(v, cur_op_index_);
        int score = (nu < 0) ? INT_MAX : nu;
        if (score > best_score || (score == best_score && best_r >= 0 &&
            vreg_dirty_[reg_vreg_[best_r]] &&
            (!vreg_dirty_[v] || (v > 32 && jit_consts_.count(v))))) {
            best_score = score;
            best_r = r;
        }
    }
    if (best_r >= 0) {
        evict_vreg(reg_vreg_[best_r]);
        return best_r;
    }
    // Every non-pinned alloc reg is excl1/excl2 (extreme pressure: e.g.
    // FLAGS3 + arch pins excluded leaves a
    // 2-reg pool, and a 2-operand op excludes both). Falling back to
    // `return alloc_reg()` would silently ignore the exclusions: alloc_reg
    // could hand back excl2's register, and the caller's canonical sequence
    //     mov d, excl1 ; op d, excl2
    // then read excl2 from the clobbered reg (observed as `add %r11,%r11`
    // with the SHL result already destroyed in r11 — silent wrong answer).
    //
    // The excl1 constraint is RELAXABLE by caller contract: every site
    // passes the IN-PLACE-SAFE operand as excl1 — their `mov d, excl1`
    // degenerates to a no-op and the op computes in place; excl1's vreg is
    // evicted (value preserved to cpu.regs[]/slot) right before returning,
    // so its later uses reload correctly. excl2 must stay intact. Retry the
    // Belady scan excluding only excl2; last resort is excl1's own reg
    // (caller computes in place into it).
    best_r = -1;
    best_score = -1;
    for (int i = 0; i < NUM_ALLOC_REGS; i++) {
        int r = ALLOC_REGS[i];
        if (pinned_host_regs_ & (1u << r)) continue;
        if (r == excl2) continue;
        int v = reg_vreg_[r];
        if (v < 0) { best_r = r; break; }  // free beats any eviction
        int nu = next_use_after(v, cur_op_index_);
        int score = (nu < 0) ? INT_MAX : nu;
        if (score > best_score || (score == best_score && best_r >= 0 &&
            vreg_dirty_[reg_vreg_[best_r]] &&
            (!vreg_dirty_[v] || (v > 32 && jit_consts_.count(v))))) {
            best_score = score;
            best_r = r;
        }
    }
    if (best_r >= 0) {
        int v = reg_vreg_[best_r];
        if (v >= 0) evict_vreg(v);
        return best_r;
    }
    return excl1;  // truly nothing else — caller computes in place
}
// Ensure vreg v is in an x86 reg. Returns the reg.
// `preferred` is a HINT for newly loaded vregs only — if v is already
// cached, we return its current reg WITHOUT moving (avoids overhead).
int FrostJIT::ensure_vreg(int v, int preferred) {
    if (v > max_vreg_) max_vreg_ = v;
    // A reader other than the compare a lazy LOAD_REG was left for.
    if (v == lazy_load_vreg_) materialize_lazy_load();
    // Already cached? Just return it — no moving.
    if (vreg_home_[v] >= 0) return vreg_home_[v];
    // Need to load. Try preferred first, then any free reg.
    int r = alloc_reg(preferred);
    // Load v into r.
    if (rematerialize_vreg(v, r)) {
        // No stack home is required for a recoverable constant.
    } else if (v <= 31) {
        emit_load_arm(r, v);
        regalloc_stats_.reload_arm++;
    } else {
        int32_t off = vreg_stack_slot(v);
        emit_load(r, RBP, off);
        regalloc_stats_.reload_stack++;
    }
    vreg_home_[v] = r;
    reg_vreg_[r] = v;
    vreg_dirty_[v] = false;
    vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
    return r;
}
// ── ensure_two_vregs (ALU-emitter variant-2 fix, 2026-08-21) ──────────
// The plain emitter idiom
//     s1 = ensure_vreg(src1); s2 = ensure_vreg(src2);
// leaves s1 STALE when the second ensure finds every alloc reg occupied
// and Belady evicts a DEAD-after-this-op src1 (dead evictions are
// Belady's preferred victims — score INT_MAX). The emitter then reads
// src2's register as src1 (the disassembly-confirmed
// `mov %r9,%r11 ; add %r11,%r11` class; EOR variant-2 from the P2
// review). This helper re-reads BOTH homes after the last evicting
// call and re-establishes whichever operand lost its home, so the
// caller never observes a stale register number or an unmapped
// operand. next_use_after() excludes the current op, so an operand
// that dies here scores as dead and is Belady's FIRST victim: loading
// v1 under full pressure evicted v2, and re-loading v2 then evicted v1.
// An already-cached operand is therefore pinned while its partner loads;
// otherwise v2 loads first and stays pinned while v1 loads. Pools too small
// for that fall back to fixed RAX/RCX placement.
void FrostJIT::ensure_two_vregs(uint16_t v1, uint16_t v2, int* r1, int* r2) {
    if (v1 == v2) {
        int r = ensure_vreg(v1);
        *r1 = r;
        *r2 = r;
        return;
    }
    const uint32_t saved_pins = pinned_host_regs_;
    // Protect an already-cached first operand while loading the second.
    // next_use_after excludes this op, so an operand consumed here can
    // otherwise be selected as the eviction victim, then immediately
    // spilled/reloaded just to establish the pair.
    if (vreg_home_[v1] >= 0) {
        pinned_host_regs_ |= 1u << vreg_home_[v1];
        ensure_vreg(v2);
    } else {
        const int h2 = ensure_vreg(v2);
        pinned_host_regs_ |= 1u << h2;
        ensure_vreg(v1);
    }
    pinned_host_regs_ = saved_pins;
    *r1 = vreg_home_[v1];
    *r2 = vreg_home_[v2];
    if (*r1 < 0 || *r2 < 0 || *r1 == *r2) {
        force_two_vregs_to(v1, RAX, v2, RCX);
        *r1 = vreg_home_[v1];
        *r2 = vreg_home_[v2];
    }
}
// Record that vreg v is now in reg r (e.g., after a computation).
// The old occupant of reg r is KILLED (not evicted) — its value was
// already overwritten by the computation, so we must NOT write it back.
// If the old vreg was dirty, its modified value is lost. Callers must
// ensure dirty vregs are evicted BEFORE overwriting the register.
void FrostJIT::set_vreg_reg(int v, int r) {
    if (v > max_vreg_) max_vreg_ = v;
    if (v <= 30) rp_unbind(v);  // a guest register written straight into a host register: no temporary holds its value any more
    // If v was in a different reg, drop that mapping (v is moving).
    if (vreg_home_[v] >= 0 && vreg_home_[v] != r) {
        // Clear dirty bit for the old reg if v was dirty there.
        if (vreg_dirty_[v]) dirty_host_regs_ &= ~(1u << vreg_home_[v]);
        reg_vreg_[vreg_home_[v]] = -1;
    }
    // If r held a different vreg, KILL it — the computation already
    // overwrote the register's content.
    int old_v = reg_vreg_[r];
    if (old_v >= 0 && old_v != v) {
        vreg_home_[old_v] = -1;
        vreg_dirty_[old_v] = false;
        // old_v was either dirty (now lost) or clean — either way, r no
        // longer holds old_v's value. Clear the bit; we'll set it below
        // if v becomes dirty in r.
        dirty_host_regs_ &= ~(1u << r);
    }
    vreg_home_[v] = r;
    reg_vreg_[r] = v;
    vreg_dirty_[v] = true;
    vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
    dirty_host_regs_ |= (1u << r);  // v is now dirty in r
}
// Allocate reg r for vreg v, evicting the current occupant FIRST (before
// any computation overwrites the register). Use this instead of
// set_vreg_reg when you need to preserve the old occupant's value.
int FrostJIT::alloc_reg_for(int v, int preferred) {
    if (v > max_vreg_) max_vreg_ = v;
    if (v <= 30) rp_unbind(v);
    // If v is already in a reg, use it.
    if (vreg_home_[v] >= 0) return vreg_home_[v];
    // Allocate a reg, evicting if needed.
    int r = alloc_reg(preferred);
    // Evict the current occupant BEFORE any computation.
    int old_v = reg_vreg_[r];
    if (old_v >= 0 && old_v != v) {
        evict_vreg(old_v);
    }
    // Record v in r (no value loaded — caller will set it via computation).
    vreg_home_[v] = r;
    reg_vreg_[r] = v;
    vreg_dirty_[v] = true;
    vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
    dirty_host_regs_ |= (1u << r);  // v is now dirty in r
    return r;
}
// Drop a vreg's register mapping (value is dead / will be overwritten).
void FrostJIT::kill_vreg(int v) {
    int r = vreg_home_[v];
    if (r >= 0) {
        reg_vreg_[r] = -1;
        vreg_home_[v] = -1;
        vreg_dirty_[v] = false;
        vreg_last_use_[v] = 0;  // clear LRU timestamp
        dirty_host_regs_ &= ~(1u << r);  // r no longer holds v (or any dirty vreg)
    }
    vreg_dirty_[v] = false;
}
// Spill all dirty vregs to their home (before CALL_INTERP/SVC/branch).
// walks the dirty_host_regs_ bitmask — O(popcount) instead
// of O(max_vreg_). For typical blocks (max_vreg_ ≈ 100) this is ~10x
// faster; for FP-heavy blocks (max_vreg_ ≈ 256+) it's 30x+ faster.
void FrostJIT::flush_all_vregs() {
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;  // clear lowest set bit
        int v = reg_vreg_[r];
        if (v >= 0 && vreg_dirty_[v]) {
            evict_vreg(v);
        }
    }
}
// Before a conditional branch whose two paths are emitted one after the
// other: everything is spilled except the loop-carried pins. Those stay
// mapped and dirty in their PIN_REGS, which neither path's flag commit touches, so
// a self-loop iteration stores none of them and each exit writes them back.
void FrostJIT::flush_all_vregs_but_pins() {
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v < 0 || !vreg_dirty_[v]) continue;
        if (v <= 30 && arch_pin_[v] == r) continue;
        evict_vreg(v);
    }
}
// Block-exit forms: the code after an exit never reads a scratch vreg's
// stack slot, so only architectural registers are written back. The final
// epilogue unmaps dirty scratch vregs without storing them; the taken-path
// epilogue keeps every mapping and dirty bit for the fall-through emission,
// which still spills a scratch value itself if it later needs the slot.
void FrostJIT::flush_all_vregs_exit() {
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v < 0 || !vreg_dirty_[v]) continue;
        if (v <= 31) { evict_vreg(v); continue; }
        vreg_home_[v] = -1;
        reg_vreg_[r] = -1;
        vreg_dirty_[v] = false;
        vreg_last_use_[v] = 0;
        dirty_host_regs_ &= ~(1u << r);
    }
}
void FrostJIT::flush_arch_vregs_keep() {
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v >= 0 && v <= 31 && vreg_dirty_[v]) emit_store_arm(v, r);
    }
}
void FrostJIT::flush_all_vregs_keep() {
    // Same stores as flush_all_vregs, but the cache mappings and dirty
    // bits are left intact for a LATER epilogue to flush again. Both
    // branch-exit paths need their own writeback (each executes once),
    // so the duplicate emission is required, not bloat. Mirrors
    // evict_vreg's store selection exactly (ARM regs -> cpu.regs[],
    // scratch vregs -> stack slots).
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;  // clear lowest set bit
        int v = reg_vreg_[r];
        if (v >= 0 && vreg_dirty_[v]) {
            if (v <= 31) {
                emit_store_arm(v, r);
            } else {
                emit_store(RBP, vreg_stack_slot(v), r);
            }
        }
    }
}
void FrostJIT::store_dirty_unpinned_arch_regs() {
    // Self-loop back-edge writeback: like flush_all_vregs_keep, but only
    // architectural vregs, and not the loop-carried pins the body start
    // expects to find in their pin registers. Stores are flag-neutral.
    uint16_t m = dirty_host_regs_;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v < 0 || v > 31 || !vreg_dirty_[v]) continue;
        if (v <= 30 && arch_pin_[v] == r) continue;
        emit_store_arm(v, r);
    }
}
// ── Targeted flush/invalidate ────────────────────────
// Walk only the host regs whose bits are set in `mask`, spilling any
// dirty vreg cached there. This is the heart of the flush-penalty
// reduction: FP JIT ops can flush just RAX/RCX/RDX in ~3 iterations
// instead of scanning all max_vreg_ vreg entries.
void FrostJIT::flush_dirty_host_regs(uint16_t mask) {
    uint16_t m = dirty_host_regs_ & mask;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v >= 0 && vreg_dirty_[v]) {
            evict_vreg(v);
        }
    }
}
// Drop cache mappings for host regs in `mask` (no spill — caller must
// have already flushed if any were dirty). Companion to above.
void FrostJIT::invalidate_host_regs(uint16_t mask) {
    uint16_t m = mask;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v >= 0) {
            vreg_home_[v] = -1;
            reg_vreg_[r] = -1;
            vreg_dirty_[v] = false;
        }
        dirty_host_regs_ &= ~(1u << r);
    }
}
// Spill scratch vregs (v > 31) in `mask` only when DIRTY. Every caller
// runs flush_dirty_host_regs on the same mask first, which evicts (spills +
// unmaps) all dirty vregs — so at flush_scratch time any remaining cached
// scratch is CLEAN, and the dirty-flag invariant (dirty=false ⇒ the stack
// slot holds the current value) makes the store redundant. The
// `vreg_dirty_[v]` guard keeps the defensive standalone-call behavior
// for a scratch whose value lives only in the host register.
void FrostJIT::flush_scratch_host_regs(uint16_t mask) {
    uint16_t m = mask;
    while (m) {
        int r = __builtin_ctz(m);
        m &= m - 1;
        int v = reg_vreg_[r];
        if (v >= 0 && v > 31) {
            if (vreg_dirty_[v]) {
                // Dirty scratch: spill to its stack slot.
                int32_t off = vreg_stack_slot(v);
                emit_store(RBP, off, r);
                regalloc_stats_.spill_stack++;
            }
            // Mark as non-dirty (we just wrote it to its home — or it
            // already was).
            vreg_dirty_[v] = false;
            dirty_host_regs_ &= ~(1u << r);
        }
    }
}
// ── vreg_last_use_this_op ──────────────────────────────────────────────
// Equivalent to membership in the final-use list, including an in-place
// source. Only release excludes the destination, not this query.
bool FrostJIT::vreg_last_use_this_op(int v) const {
    return cur_op_index_ < kill_ops_ && v >= 32 && v <= vreg_last_use_high_ &&
           vreg_last_use_op_[v] == static_cast<int>(cur_op_index_);
}
void FrostJIT::reset_vreg_uses() {
    if (vreg_uses_.size() != 4096) {
        vreg_uses_.assign(4096, {});
    } else {
        for (uint16_t v : vreg_uses_touched_) vreg_uses_[v].clear();
    }
    vreg_uses_touched_.clear();
}
// First read strictly after cur. The original instructions are in scope
// only during emission. With at least one scratch read the first build
// makes the touched list nonempty, so later queries never scan again.
// Do not test the pin mask here: emitters temporarily pin operands too.
int FrostJIT::next_use_after(int v, size_t cur) {
    if (vreg_uses_touched_.empty() && vreg_last_use_high_ >= 32 &&
        kill_ops_ && cur_insts_) {
        visit_scratch_reads(*cur_insts_, [&](uint16_t src, size_t i) {
            note_vreg_use(src, static_cast<uint16_t>(i));
        });
    }
    if (v < 0 || static_cast<size_t>(v) >= vreg_uses_.size()) return -1;
    const std::vector<uint16_t>& u = vreg_uses_[v];
    for (uint16_t idx : u) {
        if (static_cast<size_t>(idx) > cur) return static_cast<int>(idx);
    }
    return -1;
}
bool FrostJIT::vreg_fast_keep_candidate(int v, int reg, int dest_vreg) const {
    if (v <= 32 || v >= 4096 || v == dest_vreg) return false;
    if (vreg_home_[v] != reg) return false;
    return vreg_last_use_this_op(v);
}
// ── load_vreg_to_reg_fast ──────────────────────────────────────────────
// Load vreg `v` into host reg `dst` before an op that clobbers the regs
// in `clobber_mask` (dst must be a member of the mask). Avoids the
// flush→reload sandwich (`mov dst,slot; mov slot,dst`) when the previous
// op left `v` cached in `dst`:
//
//   Tier 1 (always safe): v is already cached in `dst`. The flush never
//   modifies the register (it only writes to memory), so `dst` still
//   physically holds v's value after the flush+invalidate. Skip the
//   redundant reload. The mapping is dropped (v reloads from memory if
//   a later op needs it).
//   Tier 2 (dead scratch only): additionally, if v is a scratch vreg
//   (v > 32) that dies at this op, skip the flush of `dst` entirely and
//   keep v mapped dirty in `dst` — the op consumes it and the caller's
//   trailing set_vreg_reg(dest, dst) (UBFM/SBFM) or explicit
//   kill_vreg(v) (LOAD_MEM) drops the mapping.
//
// Returns the set of host regs in `clobber_mask` that were kept live
// (bit set = that reg's scratch vreg stayed cached there, Tier 2). Pass
// `clobber_mask & ~kept` to a subsequent call (STORE_MEM loads both
// operands) so an earlier kept reg isn't flushed by the second call.
uint16_t FrostJIT::load_vreg_to_reg_fast(int dst, int v, int dest_vreg,
                                         uint16_t clobber_mask) {
    // Capture cache state BEFORE any flush (flush+invalidate drops mappings).
    bool in_dst = (v <= max_vreg_ && vreg_home_[v] == dst);
    int home = (v <= max_vreg_) ? vreg_home_[v] : -1;
    // Tier 2: dead scratch vreg already cached in dst. No spill, no
    // invalidate of dst, no reload — keep it mapped for the op to consume.
    if (v > 32 && v < 4096 && v != dest_vreg && in_dst &&
        vreg_last_use_this_op(v)) {
        uint16_t flush_mask = clobber_mask & ~(1u << dst);
        flush_dirty_host_regs(flush_mask);
        flush_scratch_host_regs(flush_mask);
        invalidate_host_regs(flush_mask);
        vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
        return (1u << dst);
    }
    // Tier 1.5: v is cached in ANOTHER reg that the op will clobber. Copy
    // it to dst first, then flush+invalidate (the flush preserves the value
    // for later readers via its stack slot), skip the reload. A dead
    // scratch instead transfers its mapping to dst and skips that spill.
    // Common case:
    // ADD/SHL leaves a scratch vreg in RCX, then LOAD_MEM consumes it.
    //
    // CRITICAL: clobber_host_reg(dst) BEFORE the mov. If dst was still
    // mapped to a DIFFERENT dirty vreg, the mov destroys that cached value
    // and the subsequent flush_dirty_host_regs writes the NEW value into the
    // old vreg's stack slot (value corruption). This is the same class of
    // bug as the SIMD DUP broadcast: drop the mapping (spilling if dirty)
    // before overwriting the register.
    if (home >= 0 && home != dst && (clobber_mask & (1u << home))) {
        clobber_host_reg(dst);
        emit_mov_reg(dst, home);
        if (v > 32 && v < 4096 && v != dest_vreg &&
            vreg_last_use_this_op(v)) {
            // Transfer a dead scratch operand to dst before flushing. Its
            // original register can now be invalidated without a spill,
            // and dst follows the same consumption contract as the in-dst
            // fast path above. Live or architectural sources still spill.
            set_vreg_reg(v, dst);
            const uint16_t flush_mask = clobber_mask & ~(1u << dst);
            flush_dirty_host_regs(flush_mask);
            flush_scratch_host_regs(flush_mask);
            invalidate_host_regs(flush_mask);
            return (1u << dst);
        }
        flush_dirty_host_regs(clobber_mask);
        flush_scratch_host_regs(clobber_mask);
        invalidate_host_regs(clobber_mask);
        vreg_last_use_[v] = ++regalloc_lru_counter_;
        return 0;
    }
    // Flush+invalidate everything in the clobber mask.
    flush_dirty_host_regs(clobber_mask);
    flush_scratch_host_regs(clobber_mask);
    invalidate_host_regs(clobber_mask);
    // Tier 1: v was already in dst — the flush preserved the value in
    // memory and dst still physically holds it, so skip the redundant reload.
    if (in_dst) {
        return 0;  // no live mapping; dst holds the value for the op to use
    }
    load_vreg_to_reg(dst, v);
    return 0;
}
// ── Codegen helpers (reduce boilerplate in compile_ir_inst) ────────────
// These wrap the "load vreg to host reg" / "store host reg to vreg"
// patterns. load_vreg_to_reg is cache-aware: if v is already cached in
// a host reg, it emits a mov from that reg (preserving the dirty value)
// instead of loading stale data from memory. store_reg_to_vreg writes
// to memory and kills any stale cache mapping for v.
void FrostJIT::load_vreg_to_reg(int dst, int v) {
    // If v is cached in a host reg, mov from there — the cached value
    // may be dirty and not yet written to memory.
    if (v <= max_vreg_ && vreg_home_[v] >= 0) {
        int src = vreg_home_[v];
        if (src != dst) emit_mov_reg(dst, src);
        vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
        return;
    }
    // Not cached — load from memory (cpu.regs[] or stack slot).
    if (rematerialize_vreg(v, dst)) {
        return;
    }
    if (v <= 31) {
        emit_load_arm(dst, v);
        regalloc_stats_.reload_arm++;
    } else {
        int32_t off = vreg_stack_slot(v);
        emit_load(dst, RBP, off);
        regalloc_stats_.reload_stack++;
    }
}
void FrostJIT::store_reg_to_vreg(int v, int src) {
    if (v <= 30) rp_unbind(v);
    // Write to memory (cpu.regs[] or stack slot).
    if (v <= 31) {
        emit_store_arm(v, src);
    } else {
        int32_t off = vreg_stack_slot(v);
        emit_store(RBP, off, src);
    }
    // Kill any stale cache mapping for v — memory now has the new value,
    // but a cached entry would still hold the old one.
    if (v <= max_vreg_ && vreg_home_[v] >= 0) {
        int r = vreg_home_[v];
        reg_vreg_[r] = -1;
        vreg_home_[v] = -1;
        vreg_dirty_[v] = false;
        vreg_last_use_[v] = 0;  // clear LRU timestamp
        dirty_host_regs_ &= ~(1u << r);
    }
}
// Drop all cached vreg→reg mappings WITHOUT spilling.
// Used after operations that clobber all caller-saved regs (C calls).
// Assumes flush_all_vregs was called BEFORE the clobbering operation,
// so all dirty values were already written back. This just drops the
// stale reg→vreg associations.
void FrostJIT::invalidate_all_vregs() {
    rp_unbind_all();  // the call may have written any guest register
    for (int v = 0; v <= max_vreg_; v++) {
        int r = vreg_home_[v];
        if (r >= 0) {
            reg_vreg_[r] = -1;
            vreg_home_[v] = -1;
            vreg_dirty_[v] = false;
            vreg_last_use_[v] = 0;  // clear LRU timestamp
        }
    }
    dirty_host_regs_ = 0;
    // Phase 2 (loop-carried arch-GPR pinning): RESTORE the pin mappings.
    // The pins hold the CURRENT arch-vreg values at runtime —
    // they survive whatever invalidate_all_vregs' callers do: the CSEL
    // flag-materialize path clobbers only FLAGS3 (RAX/RCX/RDX), and
    // call-like ops (CALL_INTERP / SVC / vDSO) are EXCLUDED from pinned
    // blocks by the eligibility scan (has_call), so a call can never
    // modify cpu.regs[a] under a live pin, and a loop with pins in RSI or RDI
    // has no op that calls out at all (loop_allows_extra_pins). Dropping the mapping here
    // (as the original invalidate did) strands a pinned vreg: a later
    // LOAD_REG reads cpu.regs[a], which is STALE for a deferred store —
    // the CoreMark region corruption (LOAD_REG x0 after a CSEL read the
    // pre-loop x0 instead of the loop-carried pin r12). The pin must be
    // re-claimed by MAPPING ONLY — do NOT re-emit a load, cpu.regs[a]
    // may be stale and would destroy the loop-carried value. Mark dirty:
    // the pin is the current value, so any flush stores it (a redundant
    // store to an already-current cpu.regs[a] is harmless).
    for (int a = 0; a <= 30; a++) {
        if (arch_pin_[a] >= 0) {
            int r = arch_pin_[a];
            vreg_home_[a] = r;
            reg_vreg_[r] = a;
            vreg_dirty_[a] = true;
            dirty_host_regs_ |= (1u << r);
            vreg_last_use_[a] = ++regalloc_lru_counter_;
        }
    }
    flags_in_host_ = false;
}
// ── force_vreg_to_reg ──────────────────────────────────────────────────
// Force vreg `v` to live in host register `host_reg` (MOVE semantics).
//
// Callers write:
//
//     force_vreg_to_reg(inst.src1, RAX);
//     force_vreg_to_reg(inst.src2, RCX);
//
// instead of inlining the eviction + move/load logic (SHL/SHR/SAR/ROR, ADDS/SUBS and ADCS/SBCS use it).
//
// After this call:
//   vreg_home_[v]   == host_reg
//   reg_vreg_[host_reg] == v
//
// Any previous occupant of `host_reg` (other than `v` itself) is evicted
// (spilled if dirty). If `v` was previously in another reg, that reg's
// mapping is cleared (the value moves to `host_reg`).
void FrostJIT::force_vreg_to_reg(int v, int host_reg) {
    if (v > max_vreg_) max_vreg_ = v;
    // Step 1: evict whatever is in host_reg (unless it's already v).
    int cur = reg_vreg_[host_reg];
    if (cur >= 0 && cur != v) {
        evict_vreg(cur);
    }
    // Step 2: place v in host_reg.
    int home = vreg_home_[v];
    if (home == host_reg) {
        return;  // already there
    }
    if (home >= 0) {
        // v is in another reg — move it (clear old mapping).
        // Note: we preserve v's dirty bit (it stays dirty in the new home).
        bool was_dirty = vreg_dirty_[v];
        emit_mov_reg(host_reg, home);
        reg_vreg_[home] = -1;
        if (was_dirty) dirty_host_regs_ &= ~(1u << home);
    } else {
        // v is spilled — load from memory (not dirty after load).
        if (rematerialize_vreg(v, host_reg)) {
            // Reconstruct the constant instead of reading an absent spill.
        } else if (v <= 31) {
            emit_load_arm(host_reg, v);
        } else {
            int32_t off = vreg_stack_slot(v);
            emit_load(host_reg, RBP, off);
        }
    }
    vreg_home_[v] = host_reg;
    reg_vreg_[host_reg] = v;
    // Dirty bit is preserved: if v was dirty before, it's still dirty
    // (we just moved its value, not written it back).
    if (vreg_dirty_[v]) dirty_host_regs_ |= (1u << host_reg);
    vreg_last_use_[v] = ++regalloc_lru_counter_;  // mark as recently used
}
// ── force_two_vregs_to ─────────────────────────────────────────────────
// Force two vregs into two specific host registers in one call.
//
// After this call:
//   vreg_home_[src1] == host_reg1,  reg_vreg_[host_reg1] == src1
//   vreg_home_[src2] == host_reg2,  reg_vreg_[host_reg2] == src2
//
// When src1 == src2 (FWD turns `cmp w23, w23` into SUBS v, v), the vreg
// keeps its single home in host_reg1 and host_reg2 gets an UNMAPPED copy.
// Callers compute in host_reg1, so their "save src1 before overwriting
// host_reg1" logic and their dest == src1 in-place update both see the
// real home. Mapping both registers to the vreg with the home in host_reg2
// would let SUBS overwrite host_reg1 without saving the vreg; set_vreg_reg
// would drop its only valid home and a later reader would load a stack slot
// that was never written (ART's inlined Arrays.copyOf passed garbage as the
// System.arraycopy length).
void FrostJIT::force_two_vregs_to(int src1, int host_reg1,
                                  int src2, int host_reg2) {
    // Force src1 into host_reg1 (MOVE semantics).
    force_vreg_to_reg(src1, host_reg1);
    if (src1 == src2) {
        if (reg_vreg_[host_reg2] >= 0) evict_vreg(reg_vreg_[host_reg2]);
        emit_mov_reg(host_reg2, host_reg1);
        return;
    }
    // Force src2 into host_reg2. Evict host_reg2's current occupant
    // if it's not src2. (If src1 == src2 and src1 is now in host_reg1,
    // the eviction of host_reg2 won't touch host_reg1.)
    if (reg_vreg_[host_reg2] >= 0 && reg_vreg_[host_reg2] != src2) {
        evict_vreg(reg_vreg_[host_reg2]);
    }
    int home2 = vreg_home_[src2];
    if (home2 == host_reg2) {
        return;  // already there
    }
    bool was_dirty2 = vreg_dirty_[src2];
    if (home2 >= 0) {
        // src2 is in some other reg — move it (clear old mapping).
        emit_mov_reg(host_reg2, home2);
        reg_vreg_[home2] = -1;
        if (was_dirty2) dirty_host_regs_ &= ~(1u << home2);
    } else {
        // src2 is spilled — load from memory.
        if (rematerialize_vreg(src2, host_reg2)) {
            // Reconstruct the constant instead of reading an absent spill.
        } else if (src2 <= 31) {
            emit_load_arm(host_reg2, src2);
        } else {
            int32_t off = vreg_stack_slot(src2);
            emit_load(host_reg2, RBP, off);
        }
    }
    vreg_home_[src2] = host_reg2;
    reg_vreg_[host_reg2] = src2;
    // Preserve dirty bit.
    if (was_dirty2) dirty_host_regs_ |= (1u << host_reg2);
    else            dirty_host_regs_ &= ~(1u << host_reg2);
    vreg_last_use_[src2] = ++regalloc_lru_counter_;  // mark as recently used
}
// ── emit_fmov_helper ───────────────────────────────────────────────────
// Unified FMOV codegen for all four GPR↔FP register moves:
//   dir=0, fp_field=0: FMOV_G2F   — v[idx].lo = src1; v[idx].hi = 0
//   dir=0, fp_field=1: FMOV_G2FHI — v[idx].hi = src1
//   dir=1, fp_field=0: FMOV_F2G   — dest = v[idx].lo
//   dir=1, fp_field=1: FMOV_FHI2G — dest = v[idx].hi
//
// G→F path uses RCX as scratch for the zero store
// (v_hi) so src1 stays cached in RAX. The F→G path loads the FP slot
// into a fresh vreg via alloc_reg + emit_load + set_vreg_reg.
} // namespace arm64emu
