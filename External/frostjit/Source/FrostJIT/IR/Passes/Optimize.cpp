// Optimize.cpp — IR optimization passes for bifrost-emu
//
// Implements optimize_ir(), which performs the following passes on an
// IRBlock in place:
//
//   1. Constant folding  — IMM + ALU chains collapse to a single IMM.
//   2. Copy propagation   — MOV(src, dest) lets later readers of dest
//                           use src directly.
//   3. Dead code elimination — scratch vregs whose result is never used
//                           (and which have no side effects) are removed.
//   4. Store-load forwarding — if a STORE_REG writes a vreg that is
//                           immediately read back by the next LOAD_REG,
//                           reuse the vreg.
//   5. Zero extension     — a ZEXT whose input provably fits becomes a
//                           copy (Pass 0b).
//   6. Shared constants   — equal long constants become one vreg (Pass 1.6).
//
// sink_flag_setters() runs after it and moves a compare or test next to the
// op that reads its flags.
//
// These passes together eliminate most of the redundant work that the
// naive translator produces when each ARM64 instruction reloads its
// operands from cpu.regs[]. On a tight loop like fib(N), the optimized
// IR is roughly 40% smaller than the naive IR and runs ~3x faster in
// the x86 codegen.
#include "FrostJIT/IR/IR.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>
#include <vector>
#include <cstdio>
namespace arm64emu {
// ── Per-block tables ────────────────────────────────────────────────────
// A map from a small integer to T whose clear() is O(1): a slot is live only when it carries the current epoch. The storage is
// calloc'ed (zero pages cost nothing until touched) and reused by every block a thread optimizes, so no block allocates a hash
// node (these were `unordered_map`s of vregs, about 3% of an ART startup's samples in hash-table code and `malloc`).
// Only the two tables that invalidate by value list keys written this epoch. Erasing and reinserting a key
// can list it twice, which is harmless because erase_value checks that each slot is still live.
template <class T, size_t N, bool TrackValues = false>
class EpochTable {
    struct Slot { uint32_t epoch; T value; };
public:
    EpochTable() : slots_(static_cast<Slot*>(std::calloc(N, sizeof(Slot)))) {
        if (!slots_) throw std::bad_alloc();
    }
    ~EpochTable() { std::free(slots_); }
    EpochTable(const EpochTable&) = delete;
    EpochTable& operator=(const EpochTable&) = delete;
    void clear() {
        if constexpr (TrackValues) { keys_.clear(); max_value_ = 0; }
        if (++epoch_ == 0) { std::memset(slots_, 0, N * sizeof(Slot)); epoch_ = 1; }
    }
    bool has(uint32_t k) const { return slots_[k].epoch == epoch_; }
    T get(uint32_t k) const { return slots_[k].value; }
    const T* find(uint32_t k) const { return slots_[k].epoch == epoch_ ? &slots_[k].value : nullptr; }
    void set(uint32_t k, T v) {
        Slot& slot = slots_[k];
        if constexpr (TrackValues) {
            if (slot.epoch != epoch_) keys_.push_back(k);
            if (v > max_value_) max_value_ = v;
        }
        slot.epoch = epoch_;
        slot.value = v;
    }
    void erase(uint32_t k) { slots_[k].epoch = 0; }
    void erase_value(T v) {
        static_assert(TrackValues);
        // Most destinations are fresh, increasing temporaries. Even after copy
        // path compression, every source was set in this epoch. Erasing a key
        // can leave the bound high, which only costs an extra scan.
        if (v > max_value_) return;
        for (uint32_t k : keys_)
            if (has(k) && get(k) == v) erase(k);
    }
private:
    Slot* slots_;
    uint32_t epoch_ = 1;
    std::vector<uint32_t> keys_;
    T max_value_{};
};
constexpr size_t kVregKeys = 65536;       // every uint16_t vreg or ARM register number
constexpr size_t kGuestGprs = 32;         // a guest register number (31 = SP)
// ── Constant table ─────────────────────────────────────────────────────
// Maps vreg → known constant value. Populated by IMM, updated by const
// folding, invalidated by any non-constant op or by CALL_INTERP/SVC.
struct ConstMap {
    EpochTable<uint64_t, kVregKeys> vals;
    bool has(uint16_t v) const { return vals.has(v); }
    uint64_t get(uint16_t v) const { return vals.get(v); }
    void set(uint16_t v, uint64_t val) { vals.set(v, val); }
    void clear(uint16_t v) { vals.erase(v); }
    void clear_all() { vals.clear(); }
};
// ── Copy map ───────────────────────────────────────────────────────────
// Maps vreg → vreg it's a copy of. Transitive lookups handled by find().
// Keys are full uint16_t vregs: the monotonic allocator exceeds 255 in any
// non-trivial block, and 8-bit keys would alias v with v+256k.
struct CopyMap {
    EpochTable<uint16_t, kVregKeys, true> parent;
    bool has(uint16_t v) const { return parent.has(v); }
    uint16_t find(uint16_t v) {
        // Path-compressing find.
        const uint16_t* link = parent.find(v);
        if (!link) return v;
        uint16_t root = find(*link);
        if (*link != root) parent.set(v, root);
        return root;
    }
    void set(uint16_t v, uint16_t src) { parent.set(v, src); }
    void clear(uint16_t v) { parent.erase(v); }
    void clear_all() { parent.clear(); }
    // Invalidate all copies where `src` is the source vreg.
    // Called when `src` is modified — any copy of `src` becomes stale.
    void clear_source(uint16_t src) {
        parent.erase_value(src);
    }
};
// The tables one optimize_ir call needs, kept per thread and cleared per block.
struct OptimizerTables {
    ConstMap consts;
    CopyMap copies;
    EpochTable<uint16_t, kVregKeys, true> arm_reg_cache;  // ARM register → vreg holding its value
    EpochTable<uint8_t, kVregKeys> live;            // dead-code pass: vregs read by a kept op
    EpochTable<size_t, kGuestGprs> last_store_to;   // dead-store pass: ARM register → index of the pending STORE_REG
    std::vector<uint8_t> fits;                      // zero-extension pass: bits a vreg's value fits in (0: unknown)
    std::vector<uint8_t> used;                      // dead-code pass: ops to keep
    std::vector<std::pair<uint64_t, uint16_t>> long_constants;  // shared-constant pass: value and the first vreg that holds it
};
// ── Bitwise helpers for constant folding ──────────────────────────────
static uint64_t mask_for_width(uint8_t bits) {
    if (bits >= 64) return ~0ULL;
    return (1ULL << bits) - 1;
}
// ── Fold a binary op with two constant operands ──────────────────────
static bool fold_binop(IROp op, uint64_t a, uint64_t b, uint64_t width, uint64_t& out) {
    switch (op) {
        case IROp::ADD: out = a + b; return true;
        case IROp::SUB: out = a - b; return true;
        case IROp::MUL: out = a * b; return true;
        case IROp::AND: out = a & b; return true;
        case IROp::OR:  out = a | b; return true;
        case IROp::XOR: out = a ^ b; return true;
        case IROp::SHL:
            out = width == 32 ? static_cast<uint32_t>(a) << (b & 31) : a << (b & 63);
            return true;
        case IROp::SHR:
            out = width == 32 ? static_cast<uint32_t>(a) >> (b & 31) : a >> (b & 63);
            return true;
        case IROp::SAR:
            out = width == 32
                ? static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31))
                : static_cast<uint64_t>(static_cast<int64_t>(a) >> (b & 63));
            return true;
        case IROp::ROR: {
            // Rotate within the operand width: 32-bit ROR must not spill
            // into the upper 32 bits (which the JIT/interpreter zero).
            uint64_t w = (width == 32) ? 32 : 64;
            uint64_t r = b & (w - 1);
            uint64_t va = a & ((w == 64) ? ~0ULL : 0xFFFFFFFFULL);
            if (r == 0) { out = va; return true; }
            out = (va >> r) | (va << (w - r));
            if (w == 32) out &= 0xFFFFFFFFULL;
            return true;
        }
        default: return false;
    }
}
// ── Fold a unary op with a constant operand ──────────────────────────
static bool fold_unop(IROp op, uint64_t a, uint64_t width, uint64_t& out) {
    switch (op) {
        case IROp::NOT: out = ~a; return true;
        case IROp::NEG: out = -static_cast<int64_t>(a); return true;
        case IROp::SEXT: {
            uint64_t m = mask_for_width(static_cast<int>(width));
            uint64_t v = a & m;
            if (width < 64) {
                uint64_t sb = 1ULL << (width - 1);
                out = (v ^ sb) - sb;
            } else {
                out = v;
            }
            return true;
        }
        case IROp::ZEXT:
            out = a & mask_for_width(static_cast<int>(width));
            return true;
        case IROp::CLZ: {
            // Count leading zeros within the operand width (ARM `clz w`
            // counts from bit 31 and returns 32 for zero input; the JIT
            // native path subtracts 32 when inst.width == 32). The
            // translator always sets width (64/32) on CLZ emits.
            int bits = width ? static_cast<int>(width) : 64;
            for (int i = bits - 1; i >= 0; i--) {
                if ((a >> i) & 1) { out = (bits - 1) - i; return true; }
            }
            out = bits; return true;
        }
        // Also the 32-bit `rev w`, told apart by width.
        case IROp::REV64:
            out = width == 32 ? __builtin_bswap32(static_cast<uint32_t>(a)) : __builtin_bswap64(a); return true;
        default: return false;
    }
}
// Too long for an x86 immediate: only a 10-byte MOV loads it.
static bool long_constant(uint64_t v) {
    return v > UINT32_MAX && static_cast<int64_t>(static_cast<int32_t>(v)) != static_cast<int64_t>(v);
}
// ── The main optimizer ────────────────────────────────────────────────
void optimize_ir(IRBlock& block) {
    if (block.insts.empty()) return;
    // ATOMIC (an LSE op; CAS reads Rs, which its row doesn't name), SIMD_NATIVE_STRUCT, SIMD_NATIVE_EXTRA, CALL_INTERP and SVC are
    // barriers inside the pass (kAnyGpr: they clear the caches and the pending dead stores), so a block keeps forwarding on both
    // sides of one. LDXR/STXR/STLR_FAST take and return vregs. Without BIFROST_REGIONS an ATOMIC still turns forwarding off for
    // its whole block: atomics are rare in a short one, and only regions were tested without that.
    static bool fwd_off_ = dbg().no_fwd;
    bool fwd_requested = !fwd_off_;
    // BIFROST_FWD_RANGES bisects FWD bugs by block start address.
    const auto& fwd_ranges = dbg().fwd_ranges;
    if (!fwd_ranges.empty() && !bifrost::CoreDebugFlags::in_ranges(fwd_ranges, block.start_pc))
        fwd_requested = false;
    bool block_has_atomics = false;
    // Neither forwarding nor folding creates a STORE_REG. Both dead-store
    // passes need a repeated destination. Collisions only cost an extra scan.
    uint64_t stores = 0;
    bool repeated_store = false, has_zext = false, has_skip = false;
    for (const auto& inst : block.insts) {
        // A fused exclusive loop names all its registers as vregs; no register is read behind the pass.
        block_has_atomics |= inst.op == IROp::ATOMIC && inst.atomic_params().atom_op != kAtomExclusiveOr;
        has_zext |= inst.op == IROp::ZEXT;
        has_skip |= inst.op == IROp::BRCOND_SKIP;
        if (inst.op == IROp::STORE_REG) {
            const uint64_t bit = uint64_t{1} << (inst.dest & 63);
            repeated_store |= (stores & bit) != 0;
            stores |= bit;
        }
    }
    const bool fwd_enabled = fwd_requested && (!block_has_atomics || dbg().regions);
    block.fwd_enabled = fwd_enabled;
    static thread_local OptimizerTables tables;
    ConstMap& consts = tables.consts;
    CopyMap& copies = tables.copies;
    consts.clear_all();
    copies.clear_all();
    // Per-vreg "currently in ARM64 reg" cache: arm_reg → vreg holding
    // its current value. LOAD_REG can reuse this.
    auto& arm_reg_cache = tables.arm_reg_cache;
    arm_reg_cache.clear();
    // Helper: invalidate any arm_reg_cache entries that point to vreg `v`.
    // This must be called whenever vreg `v` is redefined, because a
    // cached LOAD_REG that reused `v` would now read the wrong value.
    auto invalidate_vreg_in_cache = [&](uint16_t v) {
        arm_reg_cache.erase_value(v);
    };
    // ── Helper: dead-store elimination for STORE_REG ───────────────
    // If a STORE_REG to arch reg R is followed by another STORE_REG to
    // the same R, and nothing between them can read R (the table says
    // which ops might), the first is dead. NOP it out.
    //
    // Used by both Pass 0 (pre-FWD) and Pass 1.5 (post-substitution).
    auto& last_store_to = tables.last_store_to;
    auto dse_pass = [&block, &last_store_to]() {
        last_store_to.clear();
        for (size_t i = 0; i < block.insts.size(); i++) {
            IRInst& inst = block.insts[i];
            if (inst.op == IROp::STORE_REG) {
                if (const size_t* pending = last_store_to.find(inst.dest)) {
                    block.insts[*pending].op = IROp::NOP;
                }
                last_store_to.set(inst.dest, i);
            } else if (inst.op == IROp::BRCOND_FALLTHRU && inst.aux) {
                // A followed edge: the path goes on, and nothing leaves here.
            } else if (has_trait(inst.op, kFaults | kAnyGpr) || op_info(inst.op).kind == OpKind::Branch ||
                       op_info(inst.op).kind == OpKind::Vector) {
                // Something outside the block can see every guest register here: a
                // callee, the interpreter, the next block, or a signal handler when
                // the access faults. Its architectural inputs and interrupted state
                // must be visible even if a later store overwrites them.
                // A branch counts although nothing in THIS block reads the store: a
                // BL's STORE_REG x30 is read by the callee's `ret`.
                // A vector op may step the interpreter (emit_call_interp), and a stop request can end the block at that step.
                // What follows then runs from cpu.regs[], so a reader of the first store must find it there.
                last_store_to.clear();
            } else if (inst.src1_operand() == Operand::Gpr) {
                last_store_to.erase(inst.src1);
            }
        }
    };
    // ── Pass 0: dead-store elimination for STORE_REG ───────────────
    if (repeated_store) dse_pass();
    // ── Pass 0b: redundant zero-extension ──────────────────────────
    // A value that provably fits in N bits (a load of N/8 bytes, a smaller
    // ZEXT, a small constant, an AND with such a value, an OR/XOR of two) needs
    // no ZEXT to N or more bits: it becomes a copy, which Pass 1 propagates
    // away. Only scratch vregs (>= 33) are tracked; they are defined once.
    if (has_zext) {
        auto& fits = tables.fits;
        fits.assign(block.insts.size() * 4 + 64, 0);
        auto known = [&](uint16_t v) -> unsigned { return v >= 33 && v < fits.size() ? fits[v] : 0; };
        for (IRInst& inst : block.insts) {
            if (inst.dest < 33 || inst.dest >= fits.size()) continue;
            unsigned bits = 0;
            switch (inst.op) {
                case IROp::IMM: {
                    const uint64_t c = inst.imm;
                    bits = c ? 64 - __builtin_clzll(c) : 1;
                    break;
                }
                case IROp::LOAD_MEM: bits = inst.load_mem_params().width * 8u; break;
                // The one ADDS/SUBS emitter (both tiers) uses the 32-bit x86 form
                // for W operations, which clears bits 63:32 of the result.
                case IROp::ADDS: case IROp::SUBS:
                    bits = inst.addsub_params().bits == 32 ? 32 : 0;
                    break;
                case IROp::MOV: bits = known(inst.src1); break;
                case IROp::ZEXT: {
                    const unsigned w = inst.zext_bits();
                    const unsigned k = known(inst.src1);
                    if (k && k <= w) {
                        inst = IRInst::make(IROp::MOV, inst.dest, inst.src1, 0, 0, inst.arm_pc);
                        bits = k;
                    } else {
                        bits = k && k < w ? k : w;
                    }
                    break;
                }
                case IROp::AND: {
                    const unsigned a = known(inst.src1), b = known(inst.src2);
                    bits = a && b ? (a < b ? a : b) : a ? a : b;
                    break;
                }
                case IROp::OR: case IROp::XOR: {
                    const unsigned a = known(inst.src1), b = known(inst.src2);
                    bits = a && b ? (a > b ? a : b) : 0;
                    break;
                }
                default: break;
            }
            fits[inst.dest] = static_cast<uint8_t>(bits >= 64 ? 0 : bits);
        }
    }
    // Pass 1: walk forward, fold constants, propagate copies, cache
    // ARM64 register loads.
    // Bit v: vreg v (a guest register's own, 0-31) may be held by the tables, because an op wrote it or a
    // STORE_REG named it. Only then does a store to that register have anything to drop.
    uint32_t own_vregs = 0;
    size_t long_constants = 0;
    for (size_t i = 0; i < block.insts.size(); i++) {
        IRInst& inst = block.insts[i];
        const bool writes_value = inst.writes_value();
        // If this instruction reassigns a vreg, invalidate any copies
        // that use it as a source. If v35 was copied to v40 and now v35
        // is reassigned, the copy is stale.
        if (writes_value) copies.clear_source(inst.dest);
        // Substitute copy sources.
        if (inst.src1_operand() == Operand::Value) inst.src1 = copies.find(inst.src1);
        if (inst.src2_operand() == Operand::Value) inst.src2 = copies.find(inst.src2);
        const uint16_t named = inst.op == IROp::STORE_REG ? inst.src1 : writes_value ? inst.dest : 32;
        if (named < 32) own_vregs |= 1u << named;
        // The result is a new value nothing is known about.
        const auto define = [&] {
            invalidate_vreg_in_cache(inst.dest);
            consts.clear(inst.dest);
            copies.clear(inst.dest);
            // A guest register's own vreg, written with no STORE_REG after it:
            // a later LOAD_REG must read this and not what the cache held.
            if (inst.dest <= 31) arm_reg_cache.set(inst.dest, inst.dest);
        };
        switch (inst.op) {
            case IROp::NOP:
                break;
            case IROp::BR_EXPECT: {
                // The return of a call the path followed, with x30 still (or again) the constant that call wrote: nothing to compare.
                // Not a return out of the block, which takes a pair off the return ring.
                const BrExpectParams p = inst.br_expect_params();
                if (p.edge != FollowedEdge::ReturnOut && consts.has(inst.src1) && consts.get(inst.src1) == p.target)
                    inst = IRInst::make_brcond_fallthru(p.target, inst.arm_pc, p.edge);
                break;
            }
            case IROp::IMM:
                invalidate_vreg_in_cache(inst.dest);
                consts.set(inst.dest, inst.imm);
                copies.clear(inst.dest);
                break;
            case IROp::MOV: {
                // dest = src1. Replace subsequent uses of dest with src1.
                invalidate_vreg_in_cache(inst.dest);
                if (consts.has(inst.src1)) {
                    // Turn into IMM (constant propagation).
                    inst.op = IROp::IMM;
                    inst.imm = consts.get(inst.src1);
                    consts.set(inst.dest, inst.imm);
                } else {
                    copies.set(inst.dest, inst.src1);
                    consts.clear(inst.dest);
                }
                break;
            }
            case IROp::LOAD_REG: {
                uint8_t ar = inst.src1;
                // arm_reg_cache load-forwarding.
                //
                // The cache maps ARM reg index → vreg holding its current
                // value. After a LOAD_REG or STORE_REG of arm reg R, the
                // cache knows which vreg holds R's value. A subsequent
                // LOAD_REG of R can be replaced by MOV dest, cached_vreg
                // (or IMM if the cached vreg is a known constant). This is
                // the single most impactful IR optimization for tight loops:
                // without it, every ARM register access reloads from
                // cpu.regs[] memory, even when the value is already in a
                // host register from the previous iteration.
                //
                // The cache is invalidated by CALL_INTERP/SVC (interpreter
                // may modify any cpu.regs[]) and by vreg redefinition
                // (invalidate_vreg_in_cache). This fixes the previous
                // correctness bug that crashed `toybox ls /`.
                //
                // On by default (BIFROST_NO_FWD=1 opts out; bench_mips gets
                // ~10% from it), except where fwd_enabled says no.
                const uint16_t* cached_slot = fwd_enabled ? arm_reg_cache.find(ar) : nullptr;
                if (cached_slot) {
                    const uint16_t cached = *cached_slot;
                    // Reuse cached vreg: turn this into MOV.
                    inst.op = IROp::MOV;
                    inst.src1 = cached;
                    if (consts.has(cached)) {
                        inst.op = IROp::IMM;
                        inst.imm = consts.get(cached);
                        consts.set(inst.dest, inst.imm);
                    } else {
                        copies.set(inst.dest, cached);
                    }
                } else {
                    // Cache this load as the canonical source for ar.
                    // First, invalidate any old cache entry pointing to
                    // inst.dest (it's about to be redefined).
                    invalidate_vreg_in_cache(inst.dest);
                    arm_reg_cache.set(ar, inst.dest);
                    consts.clear(inst.dest);
                    copies.clear(inst.dest);
                }
                break;
            }
            case IROp::STORE_REG: {
                // dest is the ARM64 reg index; src1 is the vreg being stored. dest is also the register's own vreg,
                // which some ops write directly (umov): `mov x8, x5` after one records x8 as vreg 5. This store
                // changes that vreg's value, so nothing forwarded from it holds any longer.
                if (inst.src1 != inst.dest) {
                    consts.clear(inst.dest);
                    copies.clear(inst.dest);
                    if (inst.dest < 32 && (own_vregs >> inst.dest & 1)) {  // the scans over both tables
                        invalidate_vreg_in_cache(inst.dest);
                        copies.clear_source(inst.dest);
                    }
                }
                arm_reg_cache.set(inst.dest, inst.src1);
                // The stored value becomes the cached value of arm_reg[dest].
                if (consts.has(inst.src1))
                    consts.set(inst.dest, consts.get(inst.src1)); // unlikely useful
                break;
            }
            case IROp::ADD: case IROp::SUB: case IROp::MUL:
            case IROp::AND: case IROp::OR:  case IROp::XOR:
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR: {
                uint64_t a, b;
                // Commutative ops take their constant as src2, so the
                // identities below also catch ARM's MOV (register), which
                // is ORR Xd, XZR, Xm: zero arrives as the first operand.
                const bool commutative = inst.op == IROp::ADD || inst.op == IROp::MUL ||
                    inst.op == IROp::AND || inst.op == IROp::OR || inst.op == IROp::XOR;
                if (commutative && consts.has(inst.src1) && !consts.has(inst.src2))
                    std::swap(inst.src1, inst.src2);
                bool ha = consts.has(inst.src1);
                bool hb = consts.has(inst.src2);
                if (ha && hb) {
                    a = consts.get(inst.src1);
                    b = consts.get(inst.src2);
                    uint64_t r;
                    if (fold_binop(inst.op, a, b, inst.width, r)) {
                        inst.op = IROp::IMM;
                        inst.imm = r;
                        consts.set(inst.dest, r);
                        block.fold_subst++;
                    }
                } else {
                    // Special case: ADD x, 0 → MOV x
                    if (inst.op == IROp::ADD && hb && consts.get(inst.src2) == 0) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    // SUB x, 0 → MOV x
                    else if (inst.op == IROp::SUB && hb && consts.get(inst.src2) == 0) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    // MUL x, 1 → MOV x
                    else if (inst.op == IROp::MUL && hb && consts.get(inst.src2) == 1) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    // AND/OR/XOR x, 0 → IMM 0 / MOV x
                    else if (inst.op == IROp::AND && hb && consts.get(inst.src2) == 0) {
                        inst.op = IROp::IMM;
                        inst.imm = 0;
                        consts.set(inst.dest, 0);
                        block.fold_subst++;
                    }
                    else if (inst.op == IROp::OR && hb && consts.get(inst.src2) == 0) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    else if (inst.op == IROp::XOR && hb && consts.get(inst.src2) == 0) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    // AND x, 0xFFFF...F (all ones) → MOV x
                    else if (inst.op == IROp::AND && hb && consts.get(inst.src2) == ~0ULL) {
                        inst.op = IROp::MOV;
                        if (consts.has(inst.src1)) {
                            inst.op = IROp::IMM;
                            inst.imm = consts.get(inst.src1);
                            consts.set(inst.dest, inst.imm);
                        } else {
                            copies.set(inst.dest, inst.src1);
                        }
                    }
                    // AND x, 0xFF / 0xFFFF / 0xFFFFFFFF → ZEXT (a single
                    // flag-preserving MOVZX / MOV r32 instead of a constant
                    // and an AND); UXTW/UXTH/UXTB operands lower to these.
                    else if (inst.op == IROp::AND && hb &&
                             (consts.get(inst.src2) == 0xFFull ||
                              consts.get(inst.src2) == 0xFFFFull ||
                              consts.get(inst.src2) == 0xFFFFFFFFull)) {
                        const uint64_t mask = consts.get(inst.src2);
                        const uint8_t bits = mask == 0xFFull ? 8 : mask == 0xFFFFull ? 16 : 32;
                        inst = IRInst::make_zext(inst.dest, inst.src1, bits, inst.arm_pc);
                        consts.clear(inst.dest);
                        copies.clear(inst.dest);
                    }
                    else {
                        consts.clear(inst.dest);
                        copies.clear(inst.dest);
                    }
                }
                invalidate_vreg_in_cache(inst.dest);
                if (inst.dest <= 31) arm_reg_cache.set(inst.dest, inst.dest);
                break;
            }
            case IROp::NOT: case IROp::NEG:
            case IROp::SEXT: case IROp::ZEXT:
            case IROp::CLZ: case IROp::REV64: {
                if (consts.has(inst.src1)) {
                    uint64_t r;
                    if (fold_unop(inst.op, consts.get(inst.src1), inst.width, r)) {
                        inst.op = IROp::IMM;
                        inst.imm = r;
                        consts.set(inst.dest, r);
                        block.fold_subst++;
                    }
                } else {
                    consts.clear(inst.dest);
                    copies.clear(inst.dest);
                }
                invalidate_vreg_in_cache(inst.dest);
                if (inst.dest <= 31) arm_reg_cache.set(inst.dest, inst.dest);
                break;
            }
            case IROp::UBFM: case IROp::SBFM: {
                // constant-fold UBFM/SBFM when src1 is
                // a known constant. These are very common (SXTB/SXTH/SXTW/
                // UXTB/UXTH/UXTW/LSL/LSR/ASR immediate) and folding them
                // eliminates redundant shifts in tight loops.
                if (consts.has(inst.src1)) {
                    uint64_t a = consts.get(inst.src1);
                    int width = inst.sf ? 64 : 32;
                    int immr = inst.immr % width;
                    int imms = inst.imms;
                    uint64_t result;
                    // Mirror the interpreter's SBFM/UBFM semantics
                    // (Interpreter.cpp InstClass::SBFM) exactly:
                    //   imms >= immr (extract): extracted = (src >> immr)
                    //       & ones(imms-immr+1); SBFM sign-extends from
                    //       bit (imms-immr).
                    //   imms <  immr (rotate/BFI): field = src &
                    //       ones(imms+1); SBFM sign-extends from bit imms;
                    //       then shift left by (width - immr).
                    // A fold that used ROR(a, immr) and ones(imms+1) for the extract case
                    // is only correct when immr == 0 (SXTB/SXTH/SXTW), because ROR wraps
                    // the low immr bits up to the top of the register and ones(imms+1) keeps
                    // them: `asr w4, w2, #4` (SBFM #4,#31) of 0x88 must give 8, not
                    // ROR(0x88,4)=0x80000008, and `sbfx w3, w2, #4, #4` (SBFM #4,#7) must
                    // sign-extend the field 8 from bit imms-immr=3 (giving -8), not from
                    // bit imms=7 (giving +8).
                    if (imms >= immr) {
                        // Extract case (SBFX/UBFX/ASR/LSR immediate).
                        int len = imms - immr + 1;
                        uint64_t mask = (len == 64) ? ~0ULL : ((1ULL << len) - 1);
                        uint64_t extracted = (a >> immr) & mask;
                        if (inst.op == IROp::SBFM) {
                            uint64_t m = (1ULL << (len - 1));
                            if (extracted & m) {
                                uint64_t high = ~mask & (width == 64 ? ~0ULL : 0xFFFFFFFFULL);
                                extracted |= high;
                            }
                        }
                        result = extracted;
                    } else {
                        // Rotate/BFI case (SBFIZ/UBFIZ/BFI/LSL).
                        int fw = imms + 1;
                        uint64_t field = a & ((fw >= 64) ? ~0ULL : ((1ULL << fw) - 1));
                        if (inst.op == IROp::SBFM) {
                            if (fw < 64 && (field & (1ULL << (fw - 1)))) {
                                uint64_t high_bits = ~((1ULL << fw) - 1);
                                if (width == 32) high_bits &= 0xFFFFFFFFULL;
                                field |= high_bits;
                            }
                        }
                        int lsb = width - immr;
                        result = (lsb >= 64) ? 0 : (field << lsb);
                    }
                    if (width == 32) result &= 0xFFFFFFFFULL;
                    inst.op = IROp::IMM;
                    inst.imm = result;
                    block.fold_subst++;
                }
                define();
                if (inst.op == IROp::IMM) consts.set(inst.dest, inst.imm);
                break;
            }
            default:
                // Everything the pass knows nothing special about goes by its
                // row in Ops.def. An op that may touch registers it doesn't name
                // (the interpreter, a callee, a syscall, CAS with its implicit Rs)
                // ends all that is known. Any other changes only the value it
                // writes: CCMP, a branch or an op that writes a vector register
                // carries a 0 or a V number in dest, which is no definition of
                // that X register.
                if (has_trait(inst.op, kAnyGpr)) {
                    consts.clear_all();
                    copies.clear_all();
                    arm_reg_cache.clear();
                } else if (writes_value) {
                    define();
                }
                break;
        }
        long_constants += inst.op == IROp::IMM && long_constant(inst.imm);
    }
    // ── Pass 1.5: post-substitution dead-store elimination ───────
    // After Pass 1, LOAD_REGs may have been substituted to MOVs (which
    // are then turned into copy relations or DCE'd). This reveals dead
    // STORE_REGs that Pass 0 couldn't see because the intervening
    // LOAD_REGs were still present.
    //
    // A STORE_REG to ARM reg R is dead if a later STORE_REG to the same R
    // exists with NO intervening LOAD_REG of R, CALL_INTERP/SVC or vector op
    // (each could observe the first store). The first store is NOP'd.
    //
    // It needs the load-forwarding above: with BIFROST_NO_FWD=1 the
    // intervening LOAD_REGs are still present and it finds little.
    // Disable with BIFROST_NO_DSE=1.
    static bool no_dse_ = dbg().no_dse;
    if (repeated_store && !no_dse_) {
        dse_pass();
    }
    // ── Pass 1.6: one vreg for equal long constants ───────────────
    // Pass 1 turns every reader of a known guest register into an IMM of its own: an `adrp x8` that is also stored to x8 was loaded
    // twice within two instructions. Later readers take the first vreg instead, which stays in its register until its last use. That
    // costs nothing under pressure: the allocator drops a constant without a spill and loads it again. Shorter constants are left
    // alone, because the op that reads one can often take it as an immediate, but only when no later op reads it. Not across a
    // BRCOND_SKIP: a register loaded in the part that is jumped over holds nothing behind it.
    if (long_constants > 1 && !has_skip) {
        auto& known = tables.long_constants;
        known.clear();
        copies.clear_all();
        for (IRInst& inst : block.insts) {
            if (inst.src1_operand() == Operand::Value) inst.src1 = copies.find(inst.src1);
            if (inst.src2_operand() == Operand::Value) inst.src2 = copies.find(inst.src2);
            if (inst.op != IROp::IMM || inst.dest <= 32 || !long_constant(inst.imm)) continue;
            const auto first = std::find_if(known.begin(), known.end(), [&](const auto& k) { return k.first == inst.imm; });
            if (first == known.end()) known.emplace_back(inst.imm, inst.dest);
            else copies.set(inst.dest, first->second);
        }
    }
    // Pass 2: dead code elimination.
    // A vreg is "live" if it's used as a source by any later op, OR
    // if it's the dest of a non-pure op (side effects), OR if it's
    // stored into an ARM64 reg (visible outside the block).
    //
    // We compute liveness backward, then drop pure ops whose dest is
    // never used.
    auto& used = tables.used;
    used.resize(block.insts.size());
    size_t kept = 0;
    // We mark an instruction as "used" if it has a side effect, OR if
    // its dest is read by a later used instruction. Walk backward.
    auto& live = tables.live;
    live.clear();
    // ARM64 reg writes are always "used" (they're side-effecting).
    // Branches / mem ops / syscalls are always used.
    for (size_t i = block.insts.size(); i > 0; i--) {
        IRInst& inst = block.insts[i - 1];
        // Folding only changes the opcode and immediate. Clear stale inputs
        // before liveness sees them, without another walk over the block.
        if (inst.op == IROp::IMM) inst.src1 = inst.src2 = 0;
        // Keep an op with an effect besides its result, or whose result is read.
        if (!has_trait(inst.op, kPure) || (inst.writes_value() && live.has(inst.dest))) {
            used[i - 1] = true;
            ++kept;
            // Mark its sources as live. Reading guest register n also reads
            // what an earlier op wrote to vreg n, that register's own.
            const auto reads = [&](Operand kind, uint16_t v) {
                if (kind == Operand::Value || kind == Operand::Gpr) live.set(v, 1);
            };
            reads(inst.src1_operand(), inst.src1);
            reads(inst.src2_operand(), inst.src2);
        } else {
            used[i - 1] = false;
        }
    }
    // Drop the unused instructions.
    // DSE marks NOPs before this pass; its statistics are not a capacity.
    // Count actual retained instructions, including on repeated optimization.
    block.dce_removed += static_cast<int>(block.insts.size() - kept);
    if (kept == block.insts.size()) return;
    size_t out = 0;
    for (size_t i = 0; i < block.insts.size(); i++) {
        if (!used[i]) continue;
        if (out != i) block.insts[out] = std::move(block.insts[i]);
        ++out;
    }
    block.insts.resize(out);
}
// ── Compare and test next to their reader ──────────────────────────────
void sink_flag_setters(IRBlock& block) {
    auto& ops = block.insts;
    const auto temp = [](uint16_t v) { return v >= 32; };  // XZR or a value no guest register write can change
    for (size_t i = 0; i + 2 < ops.size(); ++i) {
        const IRInst& setter = ops[i];
        const bool compare = setter.op == IROp::SUBS || setter.op == IROp::ADDS;
        if ((!compare && setter.op != IROp::TST) || !temp(setter.src1) || !temp(setter.src2) ||
            (setter.dest != 0 && setter.dest <= 32)) continue;
        // The constant operand moves along, so it still folds into the setter.
        const size_t first = i && ops[i - 1].op == IROp::IMM && ops[i - 1].dest == setter.src2 && setter.src2 > 32 ? i - 1 : i;
        bool clobbers = false;
        size_t end = i + 1;
        for (; end < ops.size(); ++end) {
            const IRInst& op = ops[end];
            // Plain integer ops only: no access, so a fault still sees the setter's flags.
            if (!has_trait(op.op, kInline) || has_trait(op.op, kFaults) || op_info(op.op).nzcv != NzcvUse::Keeps) break;
            switch (op.op) {  // x86 code that leaves RFLAGS alone
                case IROp::NOP: case IROp::IMM: case IROp::GUEST_PC_IMM: case IROp::MOV: case IROp::ADD:
                case IROp::LOAD_REG: case IROp::STORE_REG: break;
                default: clobbers = true; break;
            }
            const bool same_instruction = op.arm_pc == setter.arm_pc;  // ANDS: its AND folds with the test
            const bool reads_result = setter.dest && op.op != IROp::LOAD_REG && (op.src1 == setter.dest || op.src2 == setter.dest);
            const bool reads_constant = first != i && op.op != IROp::LOAD_REG && (op.src1 == setter.src2 || op.src2 == setter.src2);
            const bool redefines = op.op != IROp::STORE_REG && op.dest > 32 && (op.dest == setter.src1 || op.dest == setter.src2);
            if (same_instruction || reads_result || reads_constant || redefines) { clobbers = false; break; }
        }
        if (!clobbers) continue;
        // Worth it only when the next op that is not an access or a register move reads the flags.
        size_t reader = end;
        while (reader < ops.size() &&
               (ops[reader].op == IROp::NOP || ops[reader].op == IROp::LOAD_MEM || ops[reader].op == IROp::STORE_MEM ||
                ops[reader].op == IROp::LOAD_REG || ops[reader].op == IROp::STORE_REG)) ++reader;
        if (reader == ops.size() || (ops[reader].op != IROp::BRCOND && ops[reader].op != IROp::CSEL)) continue;
        std::rotate(ops.begin() + first, ops.begin() + i + 1, ops.begin() + end);
        i = end - 1;
    }
}

// ── Dump IR (debug) ────────────────────────────────────────────────────
void dump_ir(const IRBlock& block, FILE* out) {
    fprintf(out, "── IR block @ 0x%llx (count=%d, ends_branch=%d) ──\n",
            static_cast<unsigned long long>(block.start_pc), block.count,
            block.ends_with_branch);
    for (size_t i = 0; i < block.insts.size(); i++) {
        const IRInst& inst = block.insts[i];
        fprintf(out, "  [%3zu] %-14s dest=v%-3u src1=v%-3u src2=v%-3u "
                "w=%u cond=%s op=%u imm=0x%llx arm_pc=0x%llx"
                " immr=%u imms=%u sf=%u\n",
                i,
                op_info(inst.op).name,
                inst.dest, inst.src1, inst.src2, inst.width,
                cond_name(inst.cond), inst.flags_op,
                static_cast<unsigned long long>(inst.imm),
                static_cast<unsigned long long>(inst.arm_pc),
                inst.immr, inst.imms, inst.sf);
    }
    fprintf(out, "  (dce_removed=%d fold_subst=%d)\n",
            block.dce_removed, block.fold_subst);
}
} // namespace arm64emu
