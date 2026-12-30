// VectorCache.cpp — XMM vector register cache.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <vector>
#include <stdexcept>
//
// XMM0-2 are instruction scratch. Lean keeps a stable hot loop core
// in XMM3-15 and allocates the remaining slots by next use under pressure.
// Unsupported operations synchronize locally. Retained loop edges reconcile
// demand values with the entry layout, including parallel-copy cycles.
// Precise exits and NaN recovery publish the actual layout at that point.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "FrostJIT/CodeGen/Native/HalfSIMD.hpp"
#include "System/Core/CoreDebugFlags.hpp"
namespace arm64emu {

// ── Cache enablement pre-scan ──────────────────────────────────────────
// An op either has a cached fast path for pinned XMM operands (including
// unary and indexed FP; instruction_effects describes it) or keeps_xmm: it
// neither reads cpu.v_lo/v_hi nor clobbers XMM3-15. Everything else is a
// synchronization boundary.
// (If a keeps_xmm op does fall through to emit_call_interp, the
// guard inside emit_call_interp writes back + reloads the pinned XMM
// regs around the host call, so the cache stays correct.)
// BIFROST_PROF: which operations end the vector cache inside a block that
// keeps vectors in registers. compile_ir_inst calls this once per such op as
// it is translated, so the count says what translations contain, not how
// often the boundary runs. One line per operation every 2000.
void FrostJIT::vec_note_boundary(IROp op) {
    static const bool prof = dbg().cpu_profile;
    if (!prof) return;
    static std::atomic<uint64_t> count[512] = {};
    const unsigned k = static_cast<unsigned>(op) & 511u;
    const uint64_t n = count[k].fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 2000 == 0)
        fprintf(stderr, "[frostjit] vec cache boundary: op %u x%llu\n",
                k, static_cast<unsigned long long>(n));
}

// These also read their accumulator, a vector register in the parameters.
static bool is_fused(IROp op) {
    return op == IROp::FMADD || op == IROp::FMSUB || op == IROp::FNMADD || op == IROp::FNMSUB;
}

// The register a scalar op both updates and writes, or -1. x86 can update it in place: FMA3's 231 form keeps the bits above the
// result, and VEX FADD, FSUB, FMUL and FDIV take them from their first operand, which an addition or a multiplication can swap.
static int scalar_accumulator(const IRInst& inst) {
    if (is_fused(inst.op)) return inst.fp_fused_params().acc == inst.dest ? inst.dest : -1;
    if (inst.op != IROp::FP_BINOP) return -1;
    const FpBinopParams p = inst.fp_binop_params();
    if (p.opcode > 3) return -1;
    const bool swaps = (p.opcode == 0 || p.opcode == 2) && p.lane <= 0;
    return inst.src1 == inst.dest || (swaps && inst.src2 == inst.dest) ? inst.dest : -1;
}

// Vector operands/effects used both by admission and Lean's allocator.
// Unknown operations are synchronization boundaries; no guessed effects.
bool FrostJIT::vec_inst_operands(const IRInst& inst, uint32_t& reads, uint32_t& writes) const {
    reads = writes = 0;
    auto read = [&](unsigned v) { reads |= uint32_t(1) << (v & 31); };
    auto write = [&](unsigned v) { writes |= uint32_t(1) << (v & 31); };
    switch (inst.op) {
        case IROp::SIMD_NATIVE_EXTRA: {
            const uint32_t w = inst.native_simd_opcode();
            if (!native_simd_cache_compatible(w)) return false;
            const auto kind = classify_native_simd(w);
            write(w & 31);
            if (kind == NativeSimdKind::HalfSimd || kind == NativeSimdKind::HalfScalar) {
                const HalfPlan plan = half_plan(w);
                for (const int v : {plan.n, plan.m, plan.acc})
                    if (v >= 0) read(static_cast<unsigned>(v));
                return true;
            }
            // INS from a general register keeps the rest of Vd; its Rn is not a vector.
            if (kind == NativeSimdKind::Insert) read(w & 31);
            else if (kind != NativeSimdKind::ImmediateFp) read((w >> 5) & 31);
            if (kind == NativeSimdKind::Extract || kind == NativeSimdKind::CompareFp ||
                kind == NativeSimdKind::Select || kind == NativeSimdKind::MultiplyAdd ||
                kind == NativeSimdKind::WidenThree || kind == NativeSimdKind::HalvingAdd ||
                kind == NativeSimdKind::TestBits || kind == NativeSimdKind::AbsDiffAcc ||
                kind == NativeSimdKind::SatAddSub || kind == NativeSimdKind::SatRoundShift ||
                kind == NativeSimdKind::PairwiseFp || kind == NativeSimdKind::PairFp ||
                kind == NativeSimdKind::VariableShift || kind == NativeSimdKind::Sha3 || kind == NativeSimdKind::Dot ||
                kind == NativeSimdKind::Complex ||
                (kind == NativeSimdKind::Reciprocal && ((w >> 10) & 1)))  // the steps; an estimate has one source
                read((w >> 16) & 31);
            // A halfword element by index names Vm in four bits (bit 20 belongs to the index).
            if (kind == NativeSimdKind::SatMulHigh)
                read((w >> 16) & (((w >> 24) & 1) && ((w >> 22) & 3) == 1 ? 15 : 31));
            if (kind == NativeSimdKind::Select || kind == NativeSimdKind::MultiplyAdd ||
                kind == NativeSimdKind::AbsDiffAcc || kind == NativeSimdKind::Dot ||
                kind == NativeSimdKind::Complex)  // FCADD does not read Vd; naming it is harmless
                read(w & 31);
            // EOR3 and BCAX name a third source; RAX1 and XAR (bits 23:22 not zero) don't.
            if (kind == NativeSimdKind::Sha3 && !((w >> 22) & 3))
                read((w >> 10) & 31);
            // The hashes update Vd, and their three-register forms have bit 21 clear. SHA1H (0x5E280800) only writes Vd.
            if (kind == NativeSimdKind::Sha1 || kind == NativeSimdKind::Sha256) {
                if (!(w & (1u << 21))) read((w >> 16) & 31);
                if ((w & 0xFFFFFC00u) != 0x5E280800u) read(w & 31);
            }
            // MLAL/MLSL and ADALP accumulate into Vd.
            if ((kind == NativeSimdKind::WidenThree && (((w >> 12) & 15) == 0x8 || ((w >> 12) & 15) == 0xA)) ||
                (kind == NativeSimdKind::PairLong && ((w >> 14) & 1)))
                read(w & 31);
            if ((w & (1u << 30)) && (kind == NativeSimdKind::NarrowShift ||
                kind == NativeSimdKind::NarrowFp ||
                (kind == NativeSimdKind::HalfFp && !(w & 0x1000)))) read(w & 31);
            return true;
        }
        case IROp::SIMD_ABDL:
            if (!has_sse41()) return false;
            if (inst.abdl_params().subop >= 2) read(inst.dest);  // SABAL and UABAL accumulate
            [[fallthrough]];
        case IROp::SIMD_ABD:
        case IROp::SIMD_ADDP:
        case IROp::SIMD_PAIRMIN:
        case IROp::SIMD_SATADDSUB:
            read(inst.src1); read(inst.src2); write(inst.dest); return true;
        case IROp::SIMD_ADDHN:
            read(inst.src1); read(inst.src2);
            if (inst.addhn_params().q) read(inst.dest);          // the "2" forms keep the low half of Vd
            write(inst.dest); return true;
        case IROp::SIMD_SHRN_SAT: {
            const auto p = inst.shrn_sat_params();
            if (!simd_shrn_sat_inline(p)) return false;
            read(inst.src1);
            if (p.q) read(inst.dest);
            write(inst.dest); return true;
        }
        case IROp::SIMD_MUL_ELEM: {
            const auto p = inst.mul_elem_params();
            if (!simd_mul_elem_inline(p)) return false;
            read(inst.src1); read(inst.src2);
            if (p.subop == 1 || p.subop == 2 || p.subop >= 5) read(inst.dest);
            write(inst.dest); return true;
        }
        case IROp::SIMD_TBL: {
            const auto p = inst.tbl_params();
            for (unsigned k = 0; k < p.nregs; ++k) read(inst.src1 + k);
            read(inst.src2);
            if (p.is_tbx) read(inst.dest);
            write(inst.dest); return true;
        }
        case IROp::AES_CRYPTO: {
            const unsigned subop = inst.aes_params().subop;
            if (!aes_inline(subop)) return false;
            read(inst.src1);
            if (subop != 2 && subop != 3) read(inst.src2);
            write(inst.dest); return true;
        }
        case IROp::SIMD_UMOV:
        case IROp::SIMD_SMOV:
        case IROp::FMOV_FHI2G:
            read(inst.src1); return true;
        case IROp::FMOV_G2FHI:
            read(inst.dest); write(inst.dest); return true;
        case IROp::SIMD_2REG:
        case IROp::SIMD_CVTF:
            read(inst.src1); write(inst.dest); return true;
        case IROp::SIMD_USRA:
        case IROp::SIMD_SSRA:
        case IROp::SIMD_URSRA:
        case IROp::SIMD_SRSRA:
        case IROp::SIMD_SLI:
        case IROp::SIMD_SRI:
            read(inst.dest);
            [[fallthrough]];
        case IROp::SIMD_SHL:
        case IROp::SIMD_USHR:
        case IROp::SIMD_SSHR:
            read(inst.src1); write(inst.dest); return true;
        case IROp::SIMD_FP_FMA:
            read(inst.dest);
            [[fallthrough]];
        case IROp::SIMD_ARITH:
        case IROp::SIMD_CMP:
        case IROp::SIMD_FP_ARITH:
            read(inst.src1); read(inst.src2); write(inst.dest); return true;
        case IROp::SIMD_SCALAR_DUP:
        case IROp::SIMD_FP_UNARY:
            read(inst.src1); write(inst.dest); return true;
        case IROp::SIMD_PERMUTE:  // ZIP/UZP/TRN: both sources, whole destination
            read(inst.src1); read(inst.src2); write(inst.dest); return true;
        case IROp::SIMD_INS:      // one element of Vn into Vd, the rest of Vd kept
            read(inst.src1); read(inst.dest); write(inst.dest); return true;
        case IROp::SIMD_XTN: {
            const auto p = inst.xtn_params();
            // The interpreter forms stay boundaries: they run with the cache off.
            if (!simd_xtn_inline(p.subop, p.esize)) return false;
            read(inst.src1);
            if (p.q) read(inst.dest);  // XTN2 keeps the low half of Vd
            write(inst.dest); return true;
        }
        case IROp::SIMD_DUP:
            write(inst.dest); return true;
        case IROp::SIMD_ST16: {
            const auto p = inst.st16_params();
            for (unsigned i = 0; i < (p.count ? p.count : 1); ++i)
                read(p.broadcast ? inst.src2 : inst.src2 + i);
            return true;
        }
        case IROp::SIMD_LD16: {
            const auto p = inst.ld16_params();
            for (unsigned i = 0; i < (p.count ? p.count : 1); ++i) write(inst.dest + i);
            return true;
        }
        default:
            return keeps_xmm(inst.op);
    }
}

bool FrostJIT::instruction_effects(const IRInst& inst, InstructionEffects& effects) const {
    effects = {};
    if (fixed_effects(inst, effects, /*emitting=*/false)) return true;
    if (vec_inst_operands(inst, effects.reads, effects.writes)) return true;
    auto read = [&](unsigned v) { effects.reads |= uint32_t(1) << (v & 31); };
    auto write = [&](unsigned v) { effects.writes |= uint32_t(1) << (v & 31); };
    if (inst.op == IROp::SIMD_NATIVE_EXTRA) {
        const uint32_t word = inst.native_simd_opcode();
        const auto kind = classify_native_simd(word);
        // These specialized bodies only access the stated vector operands
        // and FP control/status; they neither access guest memory nor change
        // control flow. Other helpers retain the unknown-effects boundary.
        if (!vector_only_simd(kind)) return false;
        read((word >> 5) & 31);
        if (kind != NativeSimdKind::RoundFp) read((word >> 16) & 31);
        if (kind == NativeSimdKind::Select) read(word & 31);
        write(word & 31);
        effects.memory_operands = true;
        // A C++ helper has the full SysV XMM clobber set, irrespective of the compiler used to build it.
        effects.xmm_clobbers = 0xffff;
        effects.gpr_clobbers = ALLOC_CALLER_SAVED_MASK;
        effects.clobbers_flags = true;
        return true;
    }
    if (inst.op == IROp::SIMD_STRUCT_LANE) {
        // One lane of each named register; the other lanes stay in their XMM. Deliberately not a
        // memory boundary: a load reads its destination so the lanes it does not touch survive.
        const NativeStructureParams params = inst.native_structure_params();
        for (unsigned i = 0; i < params.count; ++i) {
            read(params.first + i);
            if (params.load) write(params.first + i);
        }
        return true;
    }
    if (!has_trait(inst.op, kScalarFp)) return false;
    if (inst.op == IROp::FP_I2F || inst.op == IROp::FP_I2F_FIXED) {
        FpFixedParams fp;
        effects = conversion_effects(inst, fp);
        return true;
    }
    if (inst.src1_operand() == Operand::Vec) read(inst.src1);
    if (inst.src2_operand() == Operand::Vec) read(inst.src2);
    if (is_fused(inst.op)) read(inst.fp_fused_params().acc);
    if (inst.dest_operand() == Operand::Vec) write(inst.dest);
    // Keep the original destination resident for scalar cold steps.
    // An in-place FMA restores that pin before the step publishes it.
    // A run is repeated by instruction word, which cannot fail, so it needs only the values it reads.
    if (!fp_run_eligible(inst) && inst.op != IROp::FP_MOVI && inst.op != IROp::FMOV_G2F)
        effects.recovery_reads = effects.writes;
    return true;
}

bool FrostJIT::vec_cache_may_enable(const IRBlock& block) {
    static const bool no_vec_cache = dbg().no_vec_cache;
    if (no_vec_cache || !has_fma3()) return false;
    uint32_t used = 0, written = 0;
    unsigned uses[32] = {};
    auto& operand_sets = vec_operand_sets_;
    auto& effects_by_op = effects_by_op_;
    operand_sets.clear();
    effects_by_op.clear();
    bool boundary = false, skip = false;
    // An accumulator is updated in place only while the bits above it are
    // zero, as the Arm result needs. Track which guest values already have
    // zeros there, independent of XMM assignment.
    uint32_t zero_above_s = 0, zero_above_d = 0;
    // What the block knows about a register it has not written yet comes
    // from its entry. first_update has the op that updates one of those.
    uint32_t from_entry = UINT32_MAX, entry_acc_s = 0, entry_acc_d = 0;
    size_t first_update[32];
    for (size_t i = 0; i < block.insts.size(); ++i) {
        const auto& inst = block.insts[i];
        vec_packed_fp_ |= inst.op == IROp::SIMD_FP_ARITH || inst.op == IROp::SIMD_FP_FMA;
        InstructionEffects effects;
        if (!instruction_effects(inst, effects)) {
            boundary = true;
            zero_above_s = zero_above_d = from_entry = 0;
            effects_by_op.push_back({UINT32_MAX, UINT32_MAX, 0, false});
            continue;
        }
        const uint32_t writes = effects.writes;
        if (writes) {
            const bool fused = is_fused(inst.op), scalar = fused || inst.op == IROp::FP_BINOP;
            const bool dbl = scalar && (fused ? inst.fp_fused_params().bits == 64 : inst.fp_binop_params().ftype == 1);
            if (const int acc = scalar_accumulator(inst); acc >= 0) {
                effects.forward_acc = (dbl ? zero_above_d : zero_above_s) & writes;
                if (from_entry & writes) {
                    (dbl ? entry_acc_d : entry_acc_s) |= writes;
                    first_update[acc] = i;
                }
            }
            zero_above_s &= ~writes;
            zero_above_d &= ~writes;
            from_entry &= ~writes;
            if (const int bytes = scalar_write_bytes(block.insts, i)) {
                zero_above_d |= writes;
                if (bytes == 4) zero_above_s |= writes;
            }
        }
        effects_by_op.push_back(effects);
        skip |= inst.op == IROp::BRCOND_SKIP;
        written |= effects.writes;
        uint32_t touched = effects.reads | effects.writes | effects.recovery_reads;
        used |= touched;
        if (touched) operand_sets.push_back(touched);
        while (touched) {
            const unsigned v = __builtin_ctz(touched);
            touched &= touched - 1;
            ++uses[v];
            vec_uses_[v].push_back(static_cast<uint16_t>(i));
        }
    }
    const int count = __builtin_popcount(used);
    if (!count) return false;
    constexpr int capacity = VEC_XMM_END - VEC_XMM_START + 1;
    // Leaf-inlined conditional skips need one fixed layout at the join.
    // Retain their existing complete-layout contract until vector CFG
    // merge copies are represented explicitly.
    if (skip && (boundary || count > capacity)) return false;
    vec_allocator_active_ = !skip;
    vec_cache_active_ = true;
    // On every pass but the first, a loop's own last write has cleared the
    // bits above its accumulator. The entry checks them for the first pass;
    // a loop that failed the check keeps its copies.
    const auto& last = block.insts.back();
    const bool repeats = (last.op == IROp::BRCOND || last.op == IROp::BRCOND_ZERO || last.op == IROp::BRCOND_BIT) &&
                         last.branch_target() == block.start_pc;
    entry_acc_s &= zero_above_s;
    entry_acc_d &= zero_above_d;
    if ((entry_acc_s | entry_acc_d) && repeats && !skip && !recording_ && !dbg().jit_verify && !dbg().no_selfloop &&
        !core_->unclean_accumulators_.may_contain(block.start_pc)) {
        loop_acc_s_ = entry_acc_s;
        loop_acc_d_ = entry_acc_d;
        for (int v = 0; v < 32; ++v)
            if ((entry_acc_s | entry_acc_d) >> v & 1) effects_by_op[first_update[v]].forward_acc = true;
    }
    // Preserve the complete layout when it fits. Under pressure reserve
    // only the demand slots this block's simultaneous operands require.
    // A common broadcast source can leave twelve loop-carried pins; a
    // four-register load may require four demand slots instead.
    vec_fixed_count_ = count <= capacity ? count : capacity - 1;
    std::vector<int> ranked;
    for (int v = 0; v < 32; ++v) if (used & (uint32_t(1) << v)) ranked.push_back(v);
    if (!skip)
        std::sort(ranked.begin(), ranked.end(), [&](int a, int b) {
            return uses[a] != uses[b] ? uses[a] > uses[b] : a < b;
        });
    if (count > capacity) {
        for (; vec_fixed_count_ >= 0; --vec_fixed_count_) {
            uint32_t fixed = 0;
            for (int i = 0; i < vec_fixed_count_; ++i) fixed |= uint32_t(1) << ranked[i];
            bool fits = true;
            for (uint32_t operands : operand_sets)
                if (__builtin_popcount(operands & ~fixed) > capacity - vec_fixed_count_) {
                    fits = false; break;
                }
            if (fits) break;
        }
    }
    if (vec_allocator_active_) {
        // Compare only three layouts: the maximum legal core, half of it,
        // and demand-only. Estimate read/overwrite traffic with protected
        // operands and next use. Helpers and loop tails are conservatively
        // charged full publication; entry-layout copies can cost less.
        // This is a bounded static heuristic, not a runtime layout search.
        const bool loop = repeats || (last.op == IROp::BRCOND_FALLTHRU && last.branch_target() == block.start_pc);
        auto estimate = [&](int fixed_count) {
            bool mapped[32] = {}, valid[32] = {}, dirty[32] = {}, fixed[32] = {};
            unsigned cost = 2 * fixed_count;
            for (int i = 0; i < fixed_count; ++i)
                mapped[ranked[i]] = valid[ranked[i]] = fixed[ranked[i]] = true;
            for (unsigned trip = 0; trip < (loop ? 2u : 1u); ++trip) {
                for (size_t i = 0; i < effects_by_op.size(); ++i) {
                    const auto& e = effects_by_op[i];
                    if (e.reads == UINT32_MAX || e.memory_operands) {
                        for (int v = 0; v < 32; ++v) {
                            if (valid[v] && (dirty[v] || (loop && fixed[v] && (written & (1u << v))))) cost += 2;
                            valid[v] = dirty[v] = false; mapped[v] = fixed[v];
                        }
                        continue;
                    }
                    const uint32_t reads = e.reads | e.recovery_reads;
                    const uint32_t operands = reads | e.writes;
                    uint32_t pending = operands;
                    while (pending) {
                        const int v = __builtin_ctz(pending); pending &= pending - 1;
                        if (!mapped[v]) {
                            int resident = 0;
                            for (bool m : mapped) resident += m;
                            if (resident == capacity) {
                                int victim = -1, farthest = -1;
                                for (int old = 0; old < 32; ++old) {
                                    if (!mapped[old] || fixed[old] || (operands & (1u << old))) continue;
                                    const auto& u = vec_uses_[old];
                                    const auto next = std::upper_bound(u.begin(), u.end(), i);
                                    const int distance = next == u.end() ? INT32_MAX : *next;
                                    if (distance > farthest || (distance == farthest && victim >= 0 &&
                                        dirty[victim] && !dirty[old])) { victim = old; farthest = distance; }
                                }
                                if (victim < 0) return UINT32_MAX;
                                if (dirty[victim]) cost += 2;
                                mapped[victim] = valid[victim] = dirty[victim] = false;
                            }
                            mapped[v] = true;
                        }
                        if ((reads & (1u << v)) && !valid[v]) { cost += 2; valid[v] = true; }
                    }
                    for (int v = 0; v < 32; ++v)
                        if (e.writes & (1u << v)) valid[v] = dirty[v] = true;
                }
                if (loop) for (int v = 0; v < 32; ++v) {
                    if (!fixed[v]) {
                        if (dirty[v]) cost += 2;
                        mapped[v] = valid[v] = dirty[v] = false;
                    } else if (!valid[v]) { cost += 2; valid[v] = true; }
                }
            }
            for (int v = 0; v < 32; ++v) if (dirty[v]) cost += 2;
            return cost;
        };
        int best = vec_fixed_count_;
        unsigned best_cost = estimate(best);
        for (int candidate : {vec_fixed_count_ / 2, 0}) {
            const unsigned cost = estimate(candidate);
            if (cost < best_cost) { best = candidate; best_cost = cost; }
        }
        vec_fixed_count_ = best;
    }
    for (int v = 0; v < 32; ++v) vec_written_this_block_[v] = (written >> v) & 1;
    for (int i = 0; i < vec_fixed_count_; ++i) {
        const int v = ranked[i], xmm = VEC_XMM_START + i;
        vec_cache_[v] = xmm;
        vec_xmm_owner_[xmm] = v;
        vec_pinned_[vec_pinned_count_++] = v;
    }
    // Seed demand slots with values read before their first definition.
    // Their layout is a loop-entry contract, not another set of pins: body
    // allocation may evict them. Backedges reconcile this layout explicitly.
    if (vec_allocator_active_) {
        uint32_t defined = 0;
        int next_xmm = VEC_XMM_START + vec_fixed_count_;
        for (const auto& effects : effects_by_op) {
            if (effects.reads == UINT32_MAX || effects.memory_operands) break;
            uint32_t live_in = (effects.reads | effects.recovery_reads) & ~defined;
            while (live_in && next_xmm <= VEC_XMM_END) {
                const int v = __builtin_ctz(live_in); live_in &= live_in - 1;
                if (vec_cache_[v] >= 0) continue;
                vec_cache_[v] = next_xmm;
                vec_xmm_owner_[next_xmm++] = v;
                vec_pinned_[vec_pinned_count_++] = v;
            }
            defined |= effects.writes;
            if (next_xmm > VEC_XMM_END) break;
        }
    }
    for (int v = 0; v < 32; ++v) vec_entry_cache_[v] = vec_cache_[v];
    plan_fp_runs(block.insts);
    return true;
}

void FrostJIT::vec_writeback_one(int v) {
    const int xmm = vec_cache_[v];
    if (fp_cache_active_) store_lo(xmm, vlo_off(v));  // the lo-only cache never writes v_hi
    else store_v16(xmm, v);
    ++vec_spills_;
}

void FrostJIT::vec_prepare_operands(uint32_t reads, uint32_t writes) {
    const uint32_t operands = reads | writes;
    uint32_t pending = operands;
    while (pending) {
        const int v = __builtin_ctz(pending);
        pending &= pending - 1;
        if (vec_cache_[v] >= 0) {
            if (!vec_valid_[v] && (reads & (uint32_t(1) << v)))
                vec_emit_load_lo_hi(vec_cache_[v], v);
            continue;
        }
        int chosen = -1;
        int farthest = -1;
        for (int xmm = VEC_XMM_START + vec_fixed_count_; xmm <= VEC_XMM_END; ++xmm) {
            const int old = vec_xmm_owner_[xmm];
            if (old < 0) { chosen = xmm; break; }
            if (operands & (uint32_t(1) << old)) continue;
            const auto& uses = vec_uses_[old];
            const auto next = std::upper_bound(uses.begin(), uses.end(), cur_op_index_);
            const int distance = next == uses.end() ? 0x7fffffff : *next;
            if (distance > farthest || (distance == farthest && chosen >= 0 &&
                vec_dirty_[vec_xmm_owner_[chosen]] && !vec_dirty_[old])) {
                chosen = xmm; farthest = distance;
            }
        }
        // The pre-scan reserved enough slots for this complete operand set.
        if (chosen < 0) throw std::logic_error("vector allocator exhausted protected operands");
        const int old = vec_xmm_owner_[chosen];
        if (old >= 0) {
            if (vec_dirty_[old]) vec_writeback_one(old);
            vec_cache_[old] = -1;
            vec_dirty_[old] = false;
            ++vec_evictions_;
        }
        vec_cache_[v] = chosen;
        vec_xmm_owner_[chosen] = v;
        vec_pinned_[chosen - VEC_XMM_START] = v;
        vec_pinned_count_ = std::max(vec_pinned_count_, chosen - VEC_XMM_START + 1);
        vec_valid_[v] = false;
        if (reads & (uint32_t(1) << v)) vec_emit_load_lo_hi(chosen, v);
        vec_dirty_[v] = false;
    }
}

void FrostJIT::vec_drop_dynamic() {
    for (int i = vec_fixed_count_; i < vec_pinned_count_; ++i) {
        const int v = vec_pinned_[i];
        vec_xmm_owner_[vec_cache_[v]] = -1;
        vec_cache_[v] = -1;
        vec_dirty_[v] = false;
        vec_valid_[v] = false;
    }
    vec_pinned_count_ = vec_fixed_count_;
}

void FrostJIT::vec_writeback_dynamic() {
    if (!vec_allocator_active_) return;
    for (int i = vec_fixed_count_; i < vec_pinned_count_; ++i) {
        const int v = vec_pinned_[i];
        if (vec_dirty_[v] && vec_entry_cache_[v] < 0) vec_writeback_one(v);
    }
    struct Copy { int target, source, v; };
    std::vector<Copy> copies;
    for (int v = 0; v < 32; ++v) {
        const int target = vec_entry_cache_[v];
        if (target < VEC_XMM_START + vec_fixed_count_) continue;
        const int source = vec_valid_[v] ? vec_cache_[v] : -1;
        if (source != target) copies.push_back({target, source, v});
    }
    // Parallel copies preserve all sources, including cycles. XMM0 is
    // instruction scratch and is not part of any entry or recovery layout.
    while (!copies.empty()) {
        auto ready = std::find_if(copies.begin(), copies.end(), [&](const Copy& copy) {
            return std::none_of(copies.begin(), copies.end(), [&](const Copy& other) {
                return other.source == copy.target;
            });
        });
        if (ready == copies.end()) {
            const int source = copies.front().source;
            movdqa(0, source);
            for (auto& copy : copies) if (copy.source == source) copy.source = 0;
            continue;
        }
        if (ready->source < 0) {
            const bool valid = vec_valid_[ready->v];
            vec_emit_load_lo_hi(ready->target, ready->v);
            vec_valid_[ready->v] = valid;
        } else movdqa(ready->target, ready->source);
        copies.erase(ready);
    }
    // The retained loop entry expects the fixed layout to be valid. A
    // helper followed only by overwrites may have left some pins unloaded.
    // Re-establish that entry contract without changing fall-through state.
    for (int i = 0; i < vec_fixed_count_; ++i) {
        const int v = vec_pinned_[i];
        if (!vec_valid_[v]) {
            vec_emit_load_lo_hi(vec_cache_[v], v);
            vec_valid_[v] = false; // The alternate fall-through did not reload it.
        }
    }
}

// ── Scalar-FP cache (lo-only) ─────────────────────────────────────────
// An fp-cache block holds only scalar-FP ops with a cache-aware fast path (pinned
// XMM operand handling), ops that leave XMM registers alone, and calls with a
// writeback+reload guard (BL_CALL/BLR_CALL — the callee may clobber ANY XMM and ANY
// cpu.v_lo entry, so the guard in FrostJIT.cpp flushes + reloads around it).
// SIMD ops, SVC, CALL_INTERP, atomics, and the FMOV hi-half ops (which
// read/write v_hi, never pinned in the lo-only cache) all disqualify.
bool FrostJIT::fp_cache_may_enable(const IRBlock& block) {
    static const bool no_fp_cache_ = dbg().no_fp_cache;
    if (no_fp_cache_) return false;
    if (!has_fma3()) return false;
    int fp_use[32] = {};
    bool fp_written[32] = {};
    for (const IRInst& inst : block.insts) {
        if (!has_trait(inst.op, kScalarFp)) {
            if (keeps_xmm(inst.op) || inst.op == IROp::BL_CALL || inst.op == IROp::BLR_CALL) continue;
            return false;
        }
        const auto touch = [&](Operand kind, unsigned reg) {
            if (kind == Operand::Vec && reg < 32) fp_use[reg]++;
        };
        touch(inst.dest_operand(), inst.dest);
        touch(inst.src1_operand(), inst.src1);
        touch(inst.src2_operand(), inst.src2);
        if (is_fused(inst.op)) touch(Operand::Vec, inst.fp_fused_params().acc);
        if (inst.dest_operand() == Operand::Vec && inst.dest < 32) fp_written[inst.dest] = true;
    }
    // Partial pinning: pin the up-to-13 most-used FP regs into XMM3-15.
    // The least-used regs stay memory-authoritative (fp_load_operand /
    // fp_store_operand fall back to v_lo for unpinned operands).
    std::vector<std::pair<int, int>> cand;  // (use_count, vreg)
    for (int v = 0; v < 32; v++) {
        if (fp_use[v]) cand.emplace_back(fp_use[v], v);
    }
    if (cand.empty()) return false;
    std::sort(cand.begin(), cand.end(),
              [](const std::pair<int, int>& a, const std::pair<int, int>& b) {
                  return a.first != b.first ? a.first > b.first : a.second < b.second;
              });
    int limit = std::min<int>(static_cast<int>(cand.size()),
                              VEC_XMM_END - VEC_XMM_START + 1);
    vec_cache_active_ = true;
    fp_cache_active_ = true;
    for (int i = 0; i < 32; i++) vec_written_this_block_[i] = false;
    int xmm = VEC_XMM_START;
    for (int i = 0; i < limit; i++) {
        int v = cand[i].second;
        vec_cache_[v] = xmm;
        vec_xmm_owner_[xmm] = v;
        vec_pinned_[vec_pinned_count_++] = v;
        vec_written_this_block_[v] = fp_written[v];
        xmm++;
    }
    return true;
}

void FrostJIT::vec_cache_reset() {
    vec_cache_active_ = false;
    vec_packed_fp_ = false;
    vec_allocator_active_ = false;
    vec_fixed_count_ = 0;
    loop_acc_s_ = loop_acc_d_ = 0;
    accumulator_jcc_ = SIZE_MAX;
    vec_evictions_ = vec_reloads_ = vec_spills_ = 0;
    for (auto& uses : vec_uses_) uses.clear();
    fp_cache_active_ = false;
    vec_pinned_count_ = 0;
    fp_runs_.clear();
    for (int i = 0; i < 32; i++) {
        vec_cache_[i] = -1;
        vec_entry_cache_[i] = -1;
        vec_pinned_[i] = -1;
        vec_dirty_[i] = false;
        vec_valid_[i] = false;
        vec_written_this_block_[i] = false;
    }
    for (int i = 0; i < 16; i++) vec_xmm_owner_[i] = -1;
}

// ── Prologue / epilogue ────────────────────────────────────────────────
// The whole register: movups xmm, [rbx+v[vreg]].
void FrostJIT::vec_emit_load_lo_hi(int xmm, int vreg) {
    vec_valid_[vreg] = true;
    ++vec_reloads_;
    load_v16(xmm, vreg);
}

void FrostJIT::vec_emit_prologue_loads() {
    for (int i = 0; i < vec_pinned_count_; i++) {
        int v = vec_pinned_[i];
        if (fp_cache_active_) {
            // Scalar-FP cache: lo-only. v_hi is never cached and never
            // loaded here (scalar FP ops don't read it; vector ops can't
            // appear in an fp-cache block): MOVSD (F2 0F 10), 64 bits.
            int xmm = vec_cache_[v];
            bool r = (xmm >= 8);
            emit_byte(0xF2);
            emit_rex_if_needed(r, false, false);
            emit_byte(0x0F); emit_byte(0x10);          // movsd
            emit_modrm_disp(xmm, CPU_REG, vlo_off(v));
            ++vec_reloads_;
        } else {
            vec_emit_load_lo_hi(vec_cache_[v], v);
        }
        // Demand entry values can carry a write from the previous loop
        // trip even before their first definition on this trip. An early
        // eviction must publish them before losing their only current copy.
        vec_dirty_[v] = vec_allocator_active_ && i >= vec_fixed_count_ &&
                        vec_written_this_block_[v];
        vec_valid_[v] = true;
    }
}

// ── Loop accumulators ──────────────────────────────────────────────────
// `s += a[i] * b[i]` updates its register in place, which needs the bits above the value to be zero (vec_cache_may_enable). The loop's own
// write sees to that from the second pass on. For the first, the entry tests them: bits 127:32 of a single, 127:64 of a double. Nothing
// is live in XMM0-2 or RFLAGS here. A vector left in the register fails the test. The loop is then translated again with a copy per update.
void FrostJIT::emit_accumulator_check() {
    const uint32_t accumulators = loop_acc_s_ | loop_acc_d_;
    if (!accumulators) return;
    bool first = true;
    for (int v = 0; v < 32; ++v) {
        if (!(accumulators >> v & 1)) continue;
        int xmm = vec_xmm(v);
        if (xmm < 0) load_v16(xmm = 1, v);  // the entry layout had no slot left for it
        const int upper = first ? 0 : 1;
        emit_vex3(1, false, upper, 1, 3, xmm, true, 0x73);          // vpsrldq upper, xmm, 4 or 8
        emit_byte(loop_acc_s_ >> v & 1 ? 4 : 8);
        if (!first) emit_vex3(1, false, 0, 1, 0, 1, true, 0xEB);    // vpor xmm0, xmm0, xmm1
        first = false;
    }
    emit_vex3(2, false, 0, 1, 0, 0, true, 0x17);                    // vptest xmm0, xmm0
    accumulator_jcc_ = emit_jcc_rel32_placeholder(5);               // jne
    core_->accumulator_loops.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void jit_unclean_accumulator(FrostJIT* jit, uint64_t pc) { jit->unclean_accumulator(pc); }
// The out-of-line half, like emit_carry_trip_stub: nothing has run, so the block gives up its entry and returns at its own pc.
void FrostJIT::emit_accumulator_stub(uint64_t start_pc) {
    if (accumulator_jcc_ == SIZE_MAX) return;
    patch_jcc_rel32(accumulator_jcc_, static_cast<int32_t>(code_buf_used_ - (accumulator_jcc_ + 6)));
    const bool calls_out = block_calls_out_;  // the helper reads no cpu.pc
    emit_mov_imm64(RDI, reinterpret_cast<uint64_t>(core_));
    emit_mov_imm64(RSI, start_pc);
    emit_call_aligned(reinterpret_cast<void*>(&jit_unclean_accumulator), 0, false);
    block_calls_out_ = calls_out;
    emit_mov_imm_to_rax(start_pc);
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(false);
}
// Threads that failed the check together each retire the block: leaving one in place that fails again would never get past its entry.
void FrostJIT::unclean_accumulator(uint64_t pc) {
    lock_table();
    std::unique_lock<std::shared_mutex> table(blocks_mutex_, std::adopt_lock);
    unclean_accumulators_.add(pc);
    accumulator_retries.fetch_add(1, std::memory_order_relaxed);
    log_invalidation_for_compiles(pc, pc + 4);
    retire_for_retranslation_locked(pc);
}
// The NaN test and the commit of a result that is already in its register, with the old value in XMM0. The cold step puts that back
// before it publishes the guest state.
void FrostJIT::finish_accumulator(const IRInst& inst, int xmm, bool is_double) {
    emit_fp_ucomis(is_double, xmm, xmm);
    const size_t special = emit_jcc_rel32_placeholder(0xA);
    vec_cache_mark_dirty(inst.dest);
    DeferredFpStep step{inst, special, code_buf_used_, capture_guard_state()};
    step.restore_acc = xmm;
    deferred_fp_steps_.push_back(std::move(step));
}

void FrostJIT::vec_cache_writeback_all(bool clear_flags) {
    if (!vec_cache_active_) return;
    for (int i = 0; i < vec_pinned_count_; i++) {
        int v = vec_pinned_[i];
        if (!vec_dirty_[v]) continue;
        // The lo-only fp cache stores 8 bytes (v_hi is not in its XMM); the
        // vector cache stores the whole register.
        if (fp_cache_active_) store_lo(vec_cache_[v], vlo_off(v));
        else store_v16(vec_cache_[v], v);
        ++vec_spills_;
        if (clear_flags) vec_dirty_[v] = false;
    }
}

void FrostJIT::vec_cache_writeback_all_pinned(bool clear_flags) {
    if (!vec_cache_active_) return;
    for (int i = 0; i < vec_pinned_count_; i++) {
        int v = vec_pinned_[i];
        // Flush a pinned reg iff it is statically dirty AT this point OR
        // written anywhere in the block. The second term covers the
        // loop-carried accumulator: written after this call in the IR, so
        // clean at this codegen point, but dirty at runtime on the next
        // self-loop iteration. It is always safe to flush a clean reg
        // (its XMM value equals its slot).
        if (!vec_valid_[v] || (!vec_dirty_[v] && !vec_written_this_block_[v])) continue;
        if (fp_cache_active_) store_lo(vec_cache_[v], vlo_off(v));  // see vec_cache_writeback_all
        else store_v16(vec_cache_[v], v);
        ++vec_spills_;
        if (clear_flags) vec_dirty_[v] = false;
    }
}

void FrostJIT::vec_cache_mark_dirty(int vreg) {
    if (vreg >= 0 && vreg < 32) vec_dirty_[vreg] = vec_valid_[vreg] = true;
}

// ── VEX 3-byte helpers ────────────────────────────────────────────────
// VEX.NDS.128.XX.0F{38}: C4 [R~ X~ B~ mmmmm] [W vvvv~ L pp] opcode modrm.
// `reg_field`/`rm_field` are the (possibly ≥8) x86 register numbers used in
// the ModRM reg/rm fields; R~/B~ extend them exactly like REX.R/REX.B.
// L=0 (128-bit) always; pp: 0=no prefix, 1=66, 2=F3, 3=F2.
void FrostJIT::emit_vex3(int map, bool w, int vvvv, int pp, int reg_field,
                         int rm_field, bool rm_is_reg, uint8_t opcode, bool l256) {
    uint8_t b1 = 0;
    b1 |= (reg_field < 8) ? 0x80 : 0x00;  // VEX.R
    b1 |= 0x40;                            // VEX.X = 1
    b1 |= (!rm_is_reg || rm_field < 8) ? 0x20 : 0x00;  // VEX.B
    b1 |= static_cast<uint8_t>(map & 0x1F);
    emit_byte(0xC4); emit_byte(b1);
    // byte2 = [W] [vvvv~] [L] [pp] — L picks 128 or 256 bits, pp in bits 1-0.
    emit_byte(static_cast<uint8_t>((w ? 0x80 : 0) |
                                   (((~vvvv) & 0xF) << 3) |
                                   (l256 ? 4 : 0) | (pp & 3)));
    emit_byte(opcode);
    emit_byte(static_cast<uint8_t>((rm_is_reg ? 0xC0 : 0) |
                                   ((reg_field & 7) << 3) | (rm_field & 7)));
}

// vfmadd231ps/pd xmmD, xmmS1, xmmS2   (dest = dest + src1*src2)
// vfnmadd231ps/pd xmmD, xmmS1, xmmS2  (dest = dest - src1*src2)
void FrostJIT::emit_vex_fma(int dest, int src1, int src2,
                            bool is_double, bool is_sub) {
    // VEX.128.66.0F38.W[01]: map=2, pp=1 (66), L=0, vvvv=src1.
    emit_vex3(2, is_double, src1, 1, dest, src2, true, is_sub ? 0xBC : 0xB8);
}

// VEX packed FP binop (0F map): vaddps/vsubps/vmulps/vdivps/vminps/vmaxps
// (single, pp=0) or vaddpd/... (double, pp=1). dest = src1 OP src2, with
// VEX NDS semantics so dest may alias src1 or src2.
void FrostJIT::emit_vex_fp_binop(int dest, int src1, int src2,
                                 uint8_t op_byte, bool is_double) {
    emit_vex3(1, false, src1, is_double ? 1 : 0, dest, src2, true, op_byte);
}

// XMM0 is scratch in cached blocks. Build the sign/absolute-value mask in
// every lane, without borrowing a GPR or loading a constant from memory.
void FrostJIT::emit_vec_sign_mask(int esize, bool clear_sign) {
    emit_vex3(1, false, 0, 1, 0, 0, true, 0x76); // vpcmpeqd xmm0,xmm0,xmm0
    emit_byte(0x66); emit_byte(0x0F); emit_byte(esize == 8 ? 0x73 : 0x72);
    emit_byte(clear_sign ? 0xD0 : 0xF0); // psrl[d/q] /2 or psll[d/q] /6
    emit_byte(clear_sign ? 1 : esize * 8 - 1);
}

void FrostJIT::emit_vec_zero_upper(int xmm) {
    // VEX.128.F3.0F 7E: VMOVQ zeroes bits 127:64; vvvv is reserved.
    emit_vex3(1, false, 0, 2, xmm, xmm, true, 0x7E);
}

// ── Scalar-FP-cache helpers ────────────────────────────────────────────
// Load FP operand `vreg` (raw ARM FP reg 0-31) into scratch XMM `xmm`
// (callers pass XMM0-2). When the operand is pinned this is a reg-reg copy
// (no memory access); otherwise it loads cpu.v[vreg].lo exactly like the
// non-cached codegen. `is_double` selects MOVSD (F2) vs MOVSS (F3) there.
void FrostJIT::fp_load_operand(int xmm, int vreg, bool is_double) {
    uint8_t prefix = is_double ? 0xF2 : 0xF3;
    int xs = vec_xmm(vreg);
    if (xs >= 0) {
        // movaps xmm, xmm_s. A reg-reg movss/movsd merges into the scratch's
        // old upper bits, so it waits for the previous op's result there: in a
        // block of scalar ops every op then waits for the one before it, and the
        // FP scheduler fills (anim kernel +27% cycles once nothing else broke the
        // chain). The full copy waits for nothing and is eliminated at rename.
        // No consumer reads a scratch register above the operand's width: every
        // result is written with vinsertps, xorps+movss, movq or a narrow store.
        emit_rex_if_needed(xmm >= 8, false, xs >= 8);
        emit_byte(0x0F); emit_byte(0x28);
        emit_byte(modrm(3, xmm & 7, xs & 7));
    } else {
        emit_byte(prefix);
        emit_byte(0x0F); emit_byte(0x10);
        emit_modrm_disp(xmm, CPU_REG, vlo_off(vreg));
    }
}

// A pinned XMM in the vector cache holds all 128 bits; the low-half FP cache
// pins only v_lo (its XMM bits 63:0), and v_hi stays current in memory, since
// that cache admits no op that writes v_hi through a register.
void FrostJIT::fp_load_lane(int xmm, int vreg, int lane, bool is_double) {
    const int bytes = lane * (is_double ? 8 : 4);
    if (bytes == 0) {
        fp_load_operand(xmm, vreg, is_double);
        return;
    }
    const int xs = vec_xmm(vreg);
    if (xs >= 0 && (bytes < 8 || !fp_cache_active_)) {
        // pshufd xmm, xs, imm: the element to lane 0 (the others are unused).
        emit_byte(0x66);
        emit_rex_if_needed(xmm >= 8, false, xs >= 8);
        emit_byte(0x0F); emit_byte(0x70);
        emit_byte(modrm(3, xmm & 7, xs & 7));
        emit_byte(is_double ? 0xEE : static_cast<uint8_t>(lane * 0x55));
        return;
    }
    emit_byte(is_double ? 0xF2 : 0xF3);  // movsd/movss xmm, [element]
    emit_rex_if_needed(xmm >= 8, false, false);
    emit_byte(0x0F); emit_byte(0x10);
    emit_modrm_disp(xmm, CPU_REG, bytes < 8 ? vlo_off(vreg) + bytes
                                            : vhi_off(vreg) + bytes - 8);
}

// Resolve FP operand `vreg` to the XMM holding its value: the pinned XMM
// if cached (no code), else `scratch` after loading v[vreg].lo into it.
int FrostJIT::fp_resolve_operand(int vreg, int scratch, bool is_double) {
    int xs = vec_xmm(vreg);
    if (xs >= 0) return xs;
    fp_load_operand(scratch, vreg, is_double);
    return scratch;
}

// Both operands in scratch XMM0-2 take the SSE form, which needs dest == x, so x is copied first when it isn't. A cached
// operand (XMM3-15) takes VEX.LIG, which names three registers; a block that caches registers needs FMA3, so AVX is there.
// The bits above the result then come from x, an input the op waits for anyway. Only an accumulator updated in place counts on them.
void FrostJIT::emit_fp_scalar(uint8_t opcode, bool is_double, int dest, int x, int y) {
    if (x < 3 && y < 3) {
        if (dest != x) {
            emit_byte(0x0F); emit_byte(0x28); emit_byte(modrm(3, dest, x));  // movaps dest, x
        }
        emit_byte(is_double ? 0xF2 : 0xF3); emit_byte(0x0F); emit_byte(opcode);
        emit_byte(modrm(3, dest, y));
        return;
    }
    emit_vex3(1, false, x, is_double ? 3 : 2, dest, y, true, opcode);
}

void FrostJIT::emit_fp_ucomis(bool is_double, int x, int y) {
    if (is_double) emit_byte(0x66);
    emit_rex_if_needed(x >= 8, false, y >= 8);
    emit_byte(0x0F); emit_byte(0x2E); emit_byte(modrm(3, x & 7, y & 7));
}

// Store XMM `xmm` into FP operand `vreg`. When pinned, this is a reg-reg
// move into the pinned XMM (marked dirty); otherwise it stores to
// cpu.v[vreg].lo like the non-cached codegen. The caller is responsible
// for zeroing/copying v_hi via fp_zero_hi / the FP_MOV double path.
void FrostJIT::fp_store_operand(int xmm, int vreg, bool is_double) {
    uint8_t prefix = is_double ? 0xF2 : 0xF3;
    int xd = vec_xmm(vreg);
    if (xd >= 0) {
        // The pinned XMM gets the result with every bit above it zero, as an
        // ARM scalar write leaves the register (interp write_fp_s/write_fp_d):
        // single `vinsertps` or `xorps; movss`, double `movq`. The vector
        // cache keeps v_hi in the XMM, so fp_zero_hi then has nothing to do.
        // Callers pass scratch XMM0-2 and pins are XMM3-15, so xmm != xd.
        if (!is_double && vec_packed_fp_) {
            // Use the scratch twice, not the old destination: copy lane 0
            // and clear the other three in one instruction. Scalar-only
            // blocks keep the zero idiom to avoid extra shuffle pressure.
            emit_vex3(3, false, xmm, 1, xd, xmm, true, 0x21);
            emit_byte(0x0e);                                        // vinsertps xd,xmm,xmm,0x0e
        } else if (!is_double) {
            emit_rex_if_needed(xd >= 8, false, xd >= 8);
            emit_byte(0x0F); emit_byte(0x57);
            emit_byte(modrm(3, xd & 7, xd & 7));                     // xorps xd,xd
            emit_byte(0xF3);
            emit_rex_if_needed(xd >= 8, false, xmm >= 8);
            emit_byte(0x0F); emit_byte(0x10);
            emit_byte(modrm(3, xd & 7, xmm & 7));                    // movss xd,xmm
        } else {
            emit_byte(0xF3);
            emit_rex_if_needed(xd >= 8, false, xmm >= 8);
            emit_byte(0x0F); emit_byte(0x7E);
            emit_byte(modrm(3, xd & 7, xmm & 7));                    // movq xd,xmm
        }
        if (!fp_cache_active_) fp_hi_zeroed_vreg_ = vreg;
        vec_cache_mark_dirty(vreg);
    } else {
        emit_byte(prefix);
        emit_byte(0x0F); emit_byte(0x11);
        emit_modrm_disp(xmm, CPU_REG, vlo_off(vreg));
        if (!is_double) {
            // Same canonicalization for the memory path: movss m32 leaves
            // the old high dword in place — zero it explicitly.
            emit_byte(0xC7);
            emit_modrm_disp(0, CPU_REG, vlo_off(vreg) + 4);
            emit_u32(0);
        }
    }
}

// Zero v[vreg].hi. A vector-cache XMM holds v_hi in bits 127:64, already
// zero when this op's fp_store_operand wrote it; otherwise (the lo-only
// fp cache, or an unpinned register) it is `pxor xmm0, xmm0; movsd [hi],
// xmm0`. `mov qword [hi], 0` is one instruction fewer but made two scalar-FP
// kernels (cull, collide) about 30% slower in cycles (2026-11-10): the pxor
// was breaking the false dependency of the merging operand copies that
// fp_load_operand has since replaced with movaps; not re-measured since.
// MUST run after the lo result is stored.
void FrostJIT::fp_zero_hi(int vreg) {
    const int pinned = vec_xmm(vreg);
    if (pinned >= 0 && !fp_cache_active_) {
        if (fp_hi_zeroed_vreg_ != vreg) emit_vec_zero_upper(pinned);
        fp_hi_zeroed_vreg_ = -1;
        vec_cache_mark_dirty(vreg);
        return;
    }
    emit_byte(0x66); emit_byte(0x0F); emit_byte(0xEF); emit_byte(0xC0);  // pxor xmm0, xmm0
    emit_byte(0xF2); emit_byte(0x0F); emit_byte(0x11);                    // movsd [hi], xmm0
    emit_modrm_disp(0, CPU_REG, vhi_off(vreg));
}

// movq xmm, gpr:  66 REX.W 0F 6E /r  (reg = xmm, rm = gpr)
void FrostJIT::emit_vmovq_gpr_to_xmm(int xmm, int gpr) {
    emit_byte(0x66);
    emit_byte(rex(true, xmm >= 8, false, gpr >= 8));
    emit_byte(0x0F); emit_byte(0x6E);
    emit_byte(modrm(3, xmm & 7, gpr & 7));
}

// movq gpr, xmm:  66 REX.W 0F 7E /r  (reg = xmm source, rm = gpr dest)
void FrostJIT::emit_vmovq_xmm_to_gpr(int gpr, int xmm) {
    emit_byte(0x66);
    emit_byte(rex(true, xmm >= 8, false, gpr >= 8));
    emit_byte(0x0F); emit_byte(0x7E);
    emit_byte(modrm(3, xmm & 7, gpr & 7));
}

} // namespace arm64emu
