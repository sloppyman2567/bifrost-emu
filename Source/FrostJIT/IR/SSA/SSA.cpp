#include "FrostJIT/IR/SSA/SSA.hpp"
#include <algorithm>
#include <functional>
#include <unordered_map>

namespace arm64emu {
namespace {
struct Shape { uint8_t uses; bool result, effect; };
// An explicit contract: never infer operands from nonzero fields, because FP
// indices, architectural slots and parameters also live in those fields.
bool shape(const IRInst& i, Shape& s) {
    switch (i.op) {
        case IROp::NOP: s = {0, false, false}; break;
        case IROp::IMM: s = {0, true, false}; break;
        case IROp::LOAD_REG: s = {0, true, false}; break;
        case IROp::STORE_REG: s = {1, false, true}; break;
        case IROp::MOV: case IROp::NOT: case IROp::NEG:
        case IROp::SEXT: case IROp::ZEXT: case IROp::CLZ: case IROp::REV64:
        case IROp::UBFM: case IROp::SBFM:
            s = {1, true, false}; break;
        case IROp::ADD: case IROp::SUB: case IROp::MUL:
        case IROp::AND: case IROp::OR: case IROp::XOR:
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
        case IROp::CSEL: case IROp::EXTR:
        case IROp::UDIV: case IROp::SDIV: case IROp::SMULH: case IROp::UMULH:
        case IROp::CRC32:
            // CSEL reads implicit NZCV and therefore cannot be CSE'd/DCE'd
            // as ordinary arithmetic by this pass.
            s = {3, true, i.op == IROp::CSEL}; break;
        case IROp::ADDS: case IROp::SUBS: case IROp::ADCS: case IROp::SBCS:
            s = {3, i.dest != 0, true}; break;
        case IROp::TST: case IROp::CCMP: s = {3, false, true}; break;
        case IROp::TST_ZERO: s = {1, false, true}; break;
        case IROp::LOAD_MEM: s = {1, true, true}; break;
        case IROp::STORE_MEM: s = {3, false, true}; break;
        case IROp::BR: case IROp::BRCOND_ZERO: case IROp::BRCOND_BIT:
        case IROp::MSR: s = {1, false, true}; break;
        case IROp::MRS: s = {0, true, true}; break;
        case IROp::BRCOND: case IROp::BRCOND_FALLTHRU:
        case IROp::MEMORY_BARRIER: case IROp::CLEAR_EXCLUSIVE: s = {0, false, true}; break;
        // Helpers, calls, atomics, and direct FP/SIMD architectural accesses
        // require explicit state effects before they can enter this graph.
        default: return false;
    }
    return !s.result || i.dest >= 33;
}

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}
// One bit row per block, intersected a word at a time. The graph is capped at
// 512 blocks (build_ssa), so a row is at most eight words and the inner loop
// allocates nothing.
struct Dominators {
    size_t blocks = 0, words = 0;
    std::vector<uint64_t> bits;
    bool test(size_t b, size_t d) const {
        return b < blocks && d < blocks && ((bits[b * words + d / 64] >> (d % 64)) & 1);
    }
};
// Entry reachable from block 0 and every block reachable from it.
bool all_reachable(const SSAFunction& f) {
    const size_t n = f.blocks.size();
    if (!n || !f.blocks[0].predecessors.empty()) return false;
    std::vector<uint8_t> seen(n, 0);
    std::vector<size_t> work{0};
    seen[0] = 1;
    for (size_t k = 0; k < work.size(); ++k)
        for (size_t s : f.blocks[work[k]].successors) {
            if (s >= n) return false;
            if (!seen[s]) { seen[s] = 1; work.push_back(s); }
        }
    return work.size() == n;
}
bool dominators(const SSAFunction& f, Dominators& dom) {
    const size_t n = f.blocks.size();
    dom = Dominators{};
    if (!n || !f.blocks[0].predecessors.empty()) return false;
    // Reverse postorder: the fixed point converges in a few passes instead of
    // one per backedge, and the entry is post[0]. The same traversal rejects a
    // bad edge and, through its count, an unreachable block.
    std::vector<uint8_t> state(n, 0);
    std::vector<size_t> post;
    post.reserve(n);
    std::vector<std::pair<size_t, size_t>> stack{{0, 0}};
    state[0] = 1;
    while (!stack.empty()) {
        auto& top = stack.back();
        const auto& successors = f.blocks[top.first].successors;
        if (top.second < successors.size()) {
            const size_t s = successors[top.second++];
            if (s >= n) return false;
            if (!state[s]) { state[s] = 1; stack.emplace_back(s, 0); }
        } else {
            post.push_back(top.first);
            stack.pop_back();
        }
    }
    if (post.size() != n) return false;
    std::reverse(post.begin(), post.end());
    const size_t w = (n + 63) / 64;
    dom.blocks = n;
    dom.words = w;
    dom.bits.assign(n * w, ~uint64_t{0});
    std::fill_n(dom.bits.begin(), w, uint64_t{0});
    dom.bits[0] = 1;
    std::vector<uint64_t> next(w);
    bool changed;
    do {
        changed = false;
        for (size_t i = 1; i < n; ++i) {
            const size_t b = post[i];
            const auto& predecessors = f.blocks[b].predecessors;
            if (predecessors.empty()) return false;
            std::fill(next.begin(), next.end(), ~uint64_t{0});
            for (size_t p : predecessors) {
                if (p >= n) return false;
                const uint64_t* row = &dom.bits[p * w];
                for (size_t k = 0; k < w; ++k) next[k] &= row[k];
            }
            next[b / 64] |= uint64_t{1} << (b % 64);
            uint64_t* row = &dom.bits[b * w];
            for (size_t k = 0; k < w; ++k)
                if (row[k] != next[k]) { row[k] = next[k]; changed = true; }
        }
    } while (changed);
    return true;
}

// The current definition of every variable in every block, in one
// open-addressing table for the whole graph. A map per block cost an
// allocation each, and a build writes only a few entries per block.
class Definitions {
public:
    Definitions() : keys_(64, kEmpty), values_(64, 0) {}
    SSAValue find(size_t block, SSAVariable variable) const {
        const uint64_t k = key(block, variable);
        for (size_t i = slot(k);; i = (i + 1) & mask_) {
            if (keys_[i] == k) return values_[i];
            if (keys_[i] == kEmpty) return 0;
        }
    }
    void set(size_t block, SSAVariable variable, SSAValue value) {
        if ((entries_ + 1) * 2 > keys_.size()) grow();
        const uint64_t k = key(block, variable);
        for (size_t i = slot(k);; i = (i + 1) & mask_) {
            if (keys_[i] == k) { values_[i] = value; return; }
            if (keys_[i] == kEmpty) {
                keys_[i] = k;
                values_[i] = value;
                ++entries_;
                return;
            }
        }
    }
private:
    // No key has both words set, so an all-ones key marks an empty slot.
    static constexpr uint64_t kEmpty = ~uint64_t{0};
    static uint64_t key(size_t block, SSAVariable variable) {
        return (static_cast<uint64_t>(block) << 32) | variable;
    }
    size_t slot(uint64_t k) const {
        k *= 0x9e3779b97f4a7c15ULL;
        return static_cast<size_t>(k >> 32) & mask_;
    }
    void grow() {
        const size_t old_size = keys_.size();
        std::vector<uint64_t> old_keys;
        std::vector<SSAValue> old_values;
        old_keys.swap(keys_);
        old_values.swap(values_);
        keys_.assign(old_size * 2, kEmpty);
        values_.assign(old_size * 2, 0);
        mask_ = keys_.size() - 1;
        for (size_t i = 0; i < old_size; ++i) {
            if (old_keys[i] == kEmpty) continue;
            size_t j = slot(old_keys[i]);
            while (keys_[j] != kEmpty) j = (j + 1) & mask_;
            keys_[j] = old_keys[i];
            values_[j] = old_values[i];
        }
    }
    std::vector<uint64_t> keys_;
    std::vector<SSAValue> values_;
    size_t entries_ = 0;
    size_t mask_ = 63;
};

class Builder {
public:
    SSAFunction f;
    std::string error;
    explicit Builder(size_t n) { f.blocks.resize(n); }
    SSAValue value(SSAVariable variable) {
        f.variables.push_back(variable);
        return static_cast<SSAValue>(f.variables.size() - 1);
    }
    SSAValue read(size_t b, SSAVariable variable) {
        const SSAValue current = definitions.find(b, variable);
        if (current) return current;
        if (b == 0) {
            if (variable < SSA_GPR || variable >= SSA_FP + 32) {
                error = "undefined scalar temporary";
                return 0;
            }
            SSAValue v = value(variable);
            f.inputs.emplace_back(v, variable);
            definitions.set(b, variable, v);
            return v;
        }
        // Install before recursing: a backedge can read this very phi.
        SSAValue v = value(variable);
        definitions.set(b, variable, v);
        f.blocks[b].phis.push_back({v, variable, {}});
        if (sealed) fill(b, v, variable);
        return v;
    }
    void fill(size_t b, SSAValue v, SSAVariable variable) {
        std::vector<std::pair<size_t, SSAValue>> incoming;
        for (size_t p : f.blocks[b].predecessors)
            incoming.emplace_back(p, read(p, variable));
        // Recursive read may grow the phi vector, so never retain a reference.
        for (auto& phi : f.blocks[b].phis)
            if (phi.result == v) { phi.incoming = std::move(incoming); break; }
    }
    bool append(size_t b, const IRInst& ir) {
        Shape s;
        if (!shape(ir, s)) { error = "unsupported SSA operand/effect contract"; return false; }
        SSAInstruction node{ir, 0, {}, s.uses, s.effect};
        uint16_t sources[] = {ir.src1, ir.src2, ir.aux};
        for (unsigned k = 0; k < 3; ++k) if (s.uses & (1u << k)) {
            // Slot 32 is the backend's synthetic XZR, not FP slot 0.
            if (sources[k] == 32) { error = "unlowered XZR operand"; return false; }
            node.inputs[k] = read(b, sources[k] < 32 ? SSA_GPR + sources[k] : sources[k]);
        }
        if (ir.op == IROp::LOAD_REG) {
            if (ir.src1 >= 32) { error = "invalid architectural load slot"; return false; }
            node.ir = IRInst::make(IROp::MOV, ir.dest, 0, 0, 0, ir.arm_pc);
            node.input_mask = 1;
            node.inputs[0] = read(b, (ir.is_fp_load() ? SSA_FP : SSA_GPR) + ir.src1);
        }
        if (s.result) {
            node.result = value(ir.dest);
            definitions.set(b, ir.dest, node.result);
        }
        if (ir.op == IROp::STORE_REG) {
            if (ir.dest >= 32) { error = "invalid architectural store slot"; return false; }
            definitions.set(b, (ir.is_fp_store() ? SSA_FP : SSA_GPR) + ir.dest, node.inputs[0]);
        }
        f.blocks[b].instructions.push_back(node);
        return error.empty();
    }
    void seal() {
        sealed = true;
        // A phi created before sealing has no inputs yet. One created while
        // filling (a sealed read) already has them, and a block other than the
        // entry always has a predecessor, so an empty list means "unfilled".
        for (size_t b = 1; b < f.blocks.size(); ++b)
            for (size_t p = 0; p < f.blocks[b].phis.size(); ++p) {
                if (!f.blocks[b].phis[p].incoming.empty()) continue;
                const SSAValue v = f.blocks[b].phis[p].result;
                const SSAVariable variable = f.blocks[b].phis[p].variable;
                fill(b, v, variable);
            }
    }
private:
    bool sealed = false;
    Definitions definitions;
};

// Only operations without implicit state inputs may be value-numbered. Typed
// readers form semantic keys; arm_pc and original destination are not values.
// IMM is excluded: the backend folds a constant into its single following
// consumer as an x86 immediate, which a shared constant register defeats.
bool cse_parameter(const IRInst& i, uint64_t& parameter) {
    parameter = 0;
    switch (i.op) {
        case IROp::MOV: case IROp::ADD: case IROp::SUB: case IROp::MUL:
        case IROp::AND: case IROp::OR: case IROp::XOR:
        case IROp::NOT: case IROp::NEG: case IROp::SMULH: case IROp::UMULH:
            return true;
        case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR:
            parameter = i.gpr_shift_params().width; return true;
        case IROp::SEXT: parameter = i.sext_bits(); return true;
        case IROp::ZEXT: parameter = i.zext_bits(); return true;
        case IROp::CLZ: parameter = i.clz_params().bits; return true;
        case IROp::REV64: parameter = i.rev64_params().bits; return true;
        case IROp::UDIV: case IROp::SDIV: parameter = i.div_bits(); return true;
        case IROp::CRC32: {
            auto p = i.crc32_params();
            parameter = p.bytes | (uint64_t(p.castagnoli) << 8);
            return true;
        }
        default: return false;
    }
}
} // namespace

bool build_ssa(const std::vector<SSASourceBlock>& source, SSAFunction& result,
               std::string* error, bool check) {
    if (source.empty() || source.size() > 512) return fail(error, "invalid SSA graph size");
    Builder b(source.size());
    // A stamp per source block, rather than a set per block, rejects a
    // duplicate successor without allocating.
    std::vector<uint32_t> seen(source.size(), 0);
    for (size_t p = 0; p < source.size(); ++p) {
        b.f.blocks[p].successors = source[p].successors;
        for (size_t s : source[p].successors) {
            if (s >= source.size() || seen[s] == p + 1)
                return fail(error, "invalid/duplicate CFG successor");
            seen[s] = static_cast<uint32_t>(p + 1);
            b.f.blocks[s].predecessors.push_back(p);
        }
    }
    if (!all_reachable(b.f)) return fail(error, "unreachable block or invalid entry");
    for (size_t i = 0; i < source.size(); ++i)
        for (const auto& ir : source[i].ir.insts)
            if (!b.append(i, ir)) { if (error) *error = b.error; return false; }
    b.seal();
    if (!b.error.empty()) { if (error) *error = b.error; return false; }
    if (check && !validate_ssa(b.f, error)) return false;
    result = std::move(b.f);
    return true;
}

bool validate_ssa(const SSAFunction& f, std::string* error) {
    Dominators dom;
    if (!dominators(f, dom)) return fail(error, "invalid SSA CFG");
    const size_t blocks = f.blocks.size();
    const size_t n = f.variables.size();
    struct Definition { int block = -1; int index = -1; };
    std::vector<Definition> defs(n);
    auto define = [&](SSAValue v, size_t b, int index) {
        if (!v || v >= n || defs[v].block != -1) return false;
        defs[v] = {static_cast<int>(b), index};
        return true;
    };
    for (const auto& input : f.inputs)
        if (input.second < SSA_GPR || input.second >= SSA_FP + 32 ||
            !define(input.first, 0, -2) || f.variables[input.first] != input.second) return fail(error, "invalid/duplicate SSA input");
    // Every block's predecessor set, built in one pass over the successors (a
    // counting sort). Comparing that with each block's predecessor list then
    // costs one pass over itself instead of a scan of every other block.
    std::vector<size_t> offsets(blocks + 1, 0), filled(blocks, 0), expected;
    std::vector<uint32_t> stamped(blocks, 0);
    for (size_t b = 0; b < blocks; ++b)
        for (size_t s : f.blocks[b].successors) {
            if (s >= blocks) return fail(error, "invalid SSA CFG edge");
            if (stamped[s] == b + 1) return fail(error, "duplicate SSA CFG edge");
            stamped[s] = static_cast<uint32_t>(b + 1);
            ++offsets[s + 1];
        }
    for (size_t b = 0; b < blocks; ++b) offsets[b + 1] += offsets[b];
    expected.resize(offsets[blocks]);
    for (size_t b = 0; b < blocks; ++b)
        for (size_t s : f.blocks[b].successors) expected[offsets[s] + filled[s]++] = b;
    std::vector<uint32_t> is_pred(blocks, 0), listed(blocks, 0), entered(blocks, 0);
    uint32_t pred_stamp = 0, phi_stamp = 0;
    for (size_t b = 0; b < blocks; ++b) {
        const auto& block = f.blocks[b];
        const size_t predecessor_count = offsets[b + 1] - offsets[b];
        if (block.predecessors.size() != predecessor_count)
            return fail(error, "inconsistent SSA CFG edges");
        ++pred_stamp;
        for (size_t k = offsets[b]; k < offsets[b + 1]; ++k) is_pred[expected[k]] = pred_stamp;
        for (size_t p : block.predecessors) {
            if (p >= blocks || is_pred[p] != pred_stamp || listed[p] == pred_stamp)
                return fail(error, "inconsistent SSA CFG edges");
            listed[p] = pred_stamp;
        }
        for (const auto& phi : block.phis) {
            if (!define(phi.result, b, -1) || f.variables[phi.result] != phi.variable) return fail(error, "multiple SSA definitions");
            if (phi.incoming.size() != predecessor_count)
                return fail(error, "phi must have one input per predecessor");
            ++phi_stamp;
            for (auto edge : phi.incoming) {
                if (edge.first >= blocks || is_pred[edge.first] != pred_stamp ||
                    entered[edge.first] == phi_stamp)
                    return fail(error, "phi must have one input per predecessor");
                entered[edge.first] = phi_stamp;
            }
        }
        for (size_t j = 0; j < block.instructions.size(); ++j) {
            const auto& inst = block.instructions[j];
            Shape s;
            if (!shape(inst.ir, s) || inst.input_mask != s.uses || inst.effect != s.effect ||
                (inst.result != 0) != s.result)
                return fail(error, "invalid SSA instruction contract");
            if (inst.result && !define(inst.result, b, static_cast<int>(j)))
                return fail(error, "multiple SSA definitions");
        }
    }
    auto use = [&](SSAValue v, size_t b, int index) {
        if (!v || v >= n || defs[v].block < 0) return false;
        auto d = defs[v];
        return dom.test(b, static_cast<size_t>(d.block)) &&
               (d.block != static_cast<int>(b) || d.index < index);
    };
    for (size_t b = 0; b < f.blocks.size(); ++b) {
        for (const auto& phi : f.blocks[b].phis)
            for (auto edge : phi.incoming)
                if (!use(edge.second, edge.first, static_cast<int>(f.blocks[edge.first].instructions.size())))
                    return fail(error, "phi input does not dominate predecessor edge");
        for (size_t j = 0; j < f.blocks[b].instructions.size(); ++j) {
            const auto& inst = f.blocks[b].instructions[j];
            for (unsigned k = 0; k < 3; ++k)
                if ((inst.input_mask & (1u << k)) && !use(inst.inputs[k], b, static_cast<int>(j)))
                    return fail(error, "SSA definition does not dominate use");
        }
    }
    return true;
}

void optimize_ssa(SSAFunction& f) {
    std::vector<SSAValue> alias(f.variables.size());
    for (SSAValue v = 0; v < alias.size(); ++v) alias[v] = v;
    std::function<SSAValue(SSAValue)> resolve = [&](SSAValue v) -> SSAValue {
        if (alias[v] != v) alias[v] = resolve(alias[v]);
        return alias[v];
    };
    // A MOV's result aliases its input, and no phi collapse changes that;
    // resolve follows a chain, so one pass over the MOVs is enough. Doing it
    // before the phi loop keeps that loop off every instruction in the graph.
    for (auto& block : f.blocks)
        for (auto& inst : block.instructions)
            if (inst.ir.op == IROp::MOV && resolve(inst.result) == inst.result)
                alias[inst.result] = resolve(inst.inputs[0]);
    // Propagating trivial phis to a fixed point handles loop phis with self
    // inputs, and chains of newly trivial joins.
    bool changed;
    do {
        changed = false;
        for (auto& block : f.blocks) {
            for (auto& phi : block.phis) {
                if (resolve(phi.result) != phi.result) continue;
                SSAValue unique = 0; bool different = false;
                for (auto& edge : phi.incoming) {
                    SSAValue v = resolve(edge.second);
                    if (v == phi.result) continue;
                    if (unique && unique != v) different = true;
                    unique = v;
                }
                if (!different && unique) { alias[phi.result] = unique; changed = true; }
            }
        }
    } while (changed);
    Dominators dom;
    // An invalid CFG is rejected by build_ssa when it validates; leave the
    // function alone rather than walk an empty dominator set.
    if (!dominators(f, dom)) return;
    // Dominator-scoped value numbering: an expression in a sibling branch
    // cannot supply a value at a join. No memory load is value-numbered.
    using Key = std::array<uint64_t, 5>;
    struct KeyHash {
        size_t operator()(const Key& key) const {
            uint64_t h = 0x9e3779b97f4a7c15ULL;
            for (uint64_t v : key) h = (h ^ v) * 0x100000001b3ULL;
            return static_cast<size_t>(h);
        }
    };
    const size_t n = f.blocks.size();
    const size_t w = dom.words;
    std::vector<unsigned> depth(n, 0);
    for (size_t b = 0; b < n; ++b) {
        unsigned d = 0;
        for (size_t k = 0; k < w; ++k)
            d += static_cast<unsigned>(__builtin_popcountll(dom.bits[b * w + k]));
        depth[b] = d;
    }
    std::vector<std::vector<size_t>> children(n);
    for (size_t b = 1; b < n; ++b) {
        size_t parent = 0;
        unsigned deepest = 0;
        for (size_t d = 0; d < n; ++d)
            if (d != b && dom.test(b, d) && depth[d] > deepest) { deepest = depth[d]; parent = d; }
        children[parent].push_back(b);
    }
    // One table for the whole walk. A block's insertions are erased when the
    // walk returns, so a child never sees a sibling's values and nothing is
    // copied per dominator-tree edge.
    std::unordered_map<Key, SSAValue, KeyHash> available;
    std::vector<Key> inserted;
    std::function<void(size_t)> number = [&](size_t b) {
        const size_t mark = inserted.size();
        for (auto& inst : f.blocks[b].instructions) {
            for (unsigned k = 0; k < 3; ++k) if (inst.input_mask & (1u << k))
                inst.inputs[k] = resolve(inst.inputs[k]);
            uint64_t parameter;
            if (inst.result && !inst.effect && resolve(inst.result) == inst.result &&
                cse_parameter(inst.ir, parameter)) {
                Key key{static_cast<uint64_t>(inst.ir.op), parameter,
                        inst.inputs[0], inst.inputs[1], inst.inputs[2]};
                auto found = available.find(key);
                if (found != available.end()) alias[inst.result] = resolve(found->second);
                else { available.emplace(key, inst.result); inserted.push_back(key); }
            }
        }
        for (size_t child : children[b]) number(child);
        for (size_t i = inserted.size(); i-- > mark;) available.erase(inserted[i]);
        inserted.resize(mark);
    };
    number(0);
    for (auto& block : f.blocks) {
        for (auto& phi : block.phis) for (auto& edge : phi.incoming) edge.second = resolve(edge.second);
        for (auto& inst : block.instructions)
            for (unsigned k = 0; k < 3; ++k) if (inst.input_mask & (1u << k))
                inst.inputs[k] = resolve(inst.inputs[k]);
    }
    // Mark from effects through def-use edges. A phi's incoming uses are on
    // edges, but all are dependencies of its live result (including backedges).
    // Each live value records where it is defined, so the walk reads its
    // operands in place instead of keeping a dependency vector per value.
    struct Site { uint32_t block = ~uint32_t{0}; int32_t index = 0; };
    std::vector<Site> sites(f.variables.size());
    std::vector<uint8_t> live(f.variables.size(), 0);
    std::vector<SSAValue> work;
    for (size_t b = 0; b < f.blocks.size(); ++b) {
        auto& block = f.blocks[b];
        for (size_t p = 0; p < block.phis.size(); ++p)
            if (resolve(block.phis[p].result) == block.phis[p].result)
                sites[block.phis[p].result] = {static_cast<uint32_t>(b), -1 - static_cast<int32_t>(p)};
        for (size_t j = 0; j < block.instructions.size(); ++j) {
            const auto& inst = block.instructions[j];
            if (inst.result && resolve(inst.result) == inst.result)
                sites[inst.result] = {static_cast<uint32_t>(b), static_cast<int32_t>(j)};
            if (inst.effect) {
                if (inst.result) work.push_back(inst.result);
                for (unsigned k = 0; k < 3; ++k) if (inst.input_mask & (1u << k))
                    work.push_back(inst.inputs[k]);
            }
        }
    }
    while (!work.empty()) {
        const SSAValue v = work.back(); work.pop_back();
        if (!v || v >= live.size() || live[v]) continue;
        live[v] = 1;
        const Site site = sites[v];
        // An input or an aliased value has no site here: its uses were
        // rewritten to the value it names.
        if (site.block == ~uint32_t{0}) continue;
        const auto& block = f.blocks[site.block];
        if (site.index < 0) {
            for (auto edge : block.phis[static_cast<size_t>(-1 - site.index)].incoming)
                work.push_back(edge.second);
        } else {
            const auto& inst = block.instructions[static_cast<size_t>(site.index)];
            for (unsigned k = 0; k < 3; ++k) if (inst.input_mask & (1u << k))
                work.push_back(inst.inputs[k]);
        }
    }
    for (auto& block : f.blocks) {
        block.phis.erase(std::remove_if(block.phis.begin(), block.phis.end(),
            [&](const SSAPhi& p) { return resolve(p.result) != p.result || !live[p.result]; }), block.phis.end());
        block.instructions.erase(std::remove_if(block.instructions.begin(), block.instructions.end(),
            [&](const SSAInstruction& i) { return !i.effect && (!i.result || resolve(i.result) != i.result || !live[i.result]); }), block.instructions.end());
    }
    f.inputs.erase(std::remove_if(f.inputs.begin(), f.inputs.end(),
        [&](const auto& input) { return !live[input.first]; }), f.inputs.end());
}

bool lower_ssa(const SSAFunction& f, std::vector<SSASourceBlock>& result,
               std::string* error, SSAPhiLowering phis, bool check) {
    if (check && !validate_ssa(f, error)) return false;
    const size_t value_count = f.variables.size();
    std::vector<SSASourceBlock> out(f.blocks.size());
    std::vector<uint16_t> homes(value_count);
    unsigned next = 33;
    auto home = [&](SSAValue v) -> uint16_t {
        if (!homes[v] && next < 4096) homes[v] = static_cast<uint16_t>(next++);
        return homes[v];
    };
    // SSA values are dense, so per-value state is a flat array, not a set.
    std::vector<uint8_t> body_inputs(value_count, 0);
    if (phis == SSAPhiLowering::ArchitecturalState)
        for (const auto& block : f.blocks) for (const auto& node : block.instructions)
            for (unsigned k = 0; k < 3; ++k) if (node.input_mask & (1u << k))
                body_inputs[node.inputs[k]] = 1;
    // A shared constant (e.g. forwarded through a STORE_REG/LOAD_REG pair)
    // is rematerialized right before each consumer that can fold it as src2,
    // under the backend's own fold rules, so its immediate form survives.
    std::vector<uint8_t> is_constant(value_count, 0);
    std::vector<uint64_t> constant_value(value_count, 0);
    std::vector<uint32_t> constant_uses(value_count, 0);
    for (const auto& block : f.blocks)
        for (const auto& node : block.instructions)
            if (node.ir.op == IROp::IMM && node.result && node.result < value_count) {
                is_constant[node.result] = 1;
                constant_value[node.result] = node.ir.imm_value();
            }
    auto count_use = [&](SSAValue v) {
        if (v < value_count && is_constant[v]) ++constant_uses[v];
    };
    for (const auto& block : f.blocks) {
        for (const auto& phi : block.phis)
            for (auto edge : phi.incoming) count_use(edge.second);
        for (const auto& node : block.instructions)
            for (unsigned k = 0; k < 3; ++k)
                if (node.input_mask & (1u << k)) count_use(node.inputs[k]);
    }
    auto rematerialize = [&](const SSAInstruction& node) -> bool {
        if (!(node.input_mask & 2) || node.inputs[0] == node.inputs[1]) return false;
        const SSAValue c = node.inputs[1];
        if (c >= value_count || !is_constant[c] || constant_uses[c] < 2) return false;
        switch (node.ir.op) {
            case IROp::SHL: case IROp::SHR: case IROp::SAR: case IROp::ROR: return true;
            case IROp::ADD: case IROp::SUB: case IROp::AND:
            case IROp::OR:  case IROp::XOR: case IROp::MUL: {
                const int64_t v = static_cast<int64_t>(constant_value[c]);
                return static_cast<int64_t>(static_cast<int32_t>(v)) == v;
            }
            default: return false;
        }
    };
    // A constant whose every reader takes a fresh copy has none left.
    std::vector<uint32_t> rematerialized(value_count, 0);
    for (const auto& block : f.blocks)
        for (const auto& node : block.instructions)
            if (rematerialize(node)) ++rematerialized[node.inputs[1]];
    // Read each input just before its first use in the entry block, keeping
    // short live ranges for the backend's ten host registers. A load never
    // moves past a store to its own slot. Inputs used only by later blocks
    // or phi edges stay at the entry's start.
    const auto& entry = f.blocks[0].instructions;
    // One pass over the entry records where each value is first read and where
    // each architectural slot is first written, instead of scanning the entry
    // once per input.
    std::vector<size_t> first_touch(value_count, entry.size());
    std::array<size_t, 64> first_store;
    first_store.fill(entry.size());
    for (size_t j = 0; j < entry.size(); ++j) {
        const auto& node = entry[j];
        for (unsigned k = 0; k < 3; ++k) {
            const SSAValue v = node.inputs[k];
            if ((node.input_mask & (1u << k)) && v < value_count && first_touch[v] == entry.size())
                first_touch[v] = j;
        }
        if (node.ir.op == IROp::STORE_REG && node.ir.dest < 32) {
            const size_t slot = static_cast<size_t>(node.ir.dest) + (node.ir.is_fp_store() ? 32 : 0);
            if (first_store[slot] == entry.size()) first_store[slot] = j;
        }
    }
    // Pending entry loads are (position, instruction) pairs in one array,
    // stably sorted, rather than a vector per entry instruction.
    std::vector<std::pair<size_t, IRInst>> input_loads;
    for (auto input : f.inputs) {
        if (phis == SSAPhiLowering::ArchitecturalState && !body_inputs[input.first]) continue;
        const bool fp = input.second >= SSA_FP;
        const auto slot = static_cast<uint16_t>(input.second - (fp ? SSA_FP : SSA_GPR));
        size_t at = input.first < value_count ? first_touch[input.first] : entry.size();
        // The load reads the guest register, so it must stay ahead of the
        // entry's first store to that same slot.
        if (slot < 32) at = std::min(at, first_store[slot + (fp ? 32 : 0)]);
        if (at >= entry.size()) at = 0;
        // Keep IMM -> consumer adjacency: the backend skips a constant's
        // mov only when its single consumer immediately follows it.
        while (at > 0 && entry[at - 1].ir.op == IROp::IMM) --at;
        const uint64_t pc = entry.empty() ? 0 : entry[at].ir.arm_pc;
        input_loads.emplace_back(at, IRInst::make_load_reg(home(input.first), slot, fp, pc));
    }
    std::stable_sort(input_loads.begin(), input_loads.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    size_t next_load = 0;
    auto flush_loads = [&](size_t at) {
        while (next_load < input_loads.size() && input_loads[next_load].first <= at)
            out[0].ir.insts.push_back(input_loads[next_load++].second);
    };
    for (size_t b = 0; b < f.blocks.size(); ++b) {
        out[b].successors = f.blocks[b].successors;
        if (phis == SSAPhiLowering::ArchitecturalState) for (const auto& phi : f.blocks[b].phis) {
            if (phi.variable < SSA_GPR || phi.variable >= SSA_FP + 32)
                return fail(error, "temporary phi requires edge copies");
            bool fp = phi.variable >= SSA_FP;
            auto slot = static_cast<uint16_t>(phi.variable - (fp ? SSA_FP : SSA_GPR));
            const uint64_t pc = f.blocks[b].instructions.empty() ? 0 :
                                f.blocks[b].instructions.front().ir.arm_pc;
            out[b].ir.insts.push_back(IRInst::make_load_reg(home(phi.result), slot, fp, pc));
        }
        for (size_t j = 0; j < f.blocks[b].instructions.size(); ++j) {
            if (b == 0) flush_loads(j);
            const auto& node = f.blocks[b].instructions[j];
            // Its readers each get their own copy next to them, so nothing
            // reads this register.
            if (node.ir.op == IROp::IMM && node.result && node.result < value_count &&
                rematerialized[node.result] == constant_uses[node.result])
                continue;
            IRInst i = node.ir;
            if (node.result) i.dest = home(node.result);
            if (node.input_mask & 1) i.src1 = home(node.inputs[0]);
            if (node.input_mask & 2) i.src2 = home(node.inputs[1]);
            if (rematerialize(node)) {
                if (next >= 4096) return fail(error, "SSA lowering exceeds vreg budget");
                i.src2 = static_cast<uint16_t>(next++);
                out[b].ir.insts.push_back(IRInst::make_imm(i.src2, constant_value[node.inputs[1]], i.arm_pc));
            }
            if (node.input_mask & 4) i.aux = home(node.inputs[2]);
            out[b].ir.insts.push_back(i);
        }
        if (b == 0) flush_loads(entry.size());
    }
    if (phis == SSAPhiLowering::EdgeCopies) for (size_t b = 0; b < f.blocks.size(); ++b) {
        for (size_t e = 0; e < f.blocks[b].successors.size(); ++e) {
            size_t target = f.blocks[b].successors[e];
            if (f.blocks[target].phis.empty()) continue;
            SSASourceBlock edge;
            std::vector<std::pair<uint16_t, uint16_t>> copies; // destination, source
            for (const auto& phi : f.blocks[target].phis) {
                SSAValue input = 0;
                for (auto pair : phi.incoming) if (pair.first == b) input = pair.second;
                uint16_t from = home(input), to = home(phi.result);
                if (from == to) continue;
                copies.emplace_back(to, from);
            }
            // Parallel copies need a temporary only when one copy writes a
            // register another reads; independent copies move straight across.
            std::vector<uint16_t> written;
            written.reserve(copies.size());
            for (auto copy : copies) written.push_back(copy.first);
            std::sort(written.begin(), written.end());
            const bool overlap = std::any_of(copies.begin(), copies.end(), [&](const auto& copy) {
                return std::binary_search(written.begin(), written.end(), copy.second);
            });
            if (overlap) {
                // Save all sources before assigning any destination: parallel
                // semantics also for cyclic phi copies on loop backedges.
                std::vector<std::pair<uint16_t, uint16_t>> staged;
                for (auto copy : copies) {
                    if (next >= 4096) return fail(error, "SSA lowering exceeds vreg budget");
                    const uint16_t temp = static_cast<uint16_t>(next++);
                    edge.ir.insts.push_back(IRInst::make(IROp::MOV, temp, copy.second));
                    staged.emplace_back(copy.first, temp);
                }
                for (auto copy : staged) edge.ir.insts.push_back(IRInst::make(IROp::MOV, copy.first, copy.second));
            } else {
                for (auto copy : copies)
                    edge.ir.insts.push_back(IRInst::make(IROp::MOV, copy.first, copy.second));
            }
            edge.successors = {target};
            out[b].successors[e] = out.size();
            out.push_back(std::move(edge));
        }
    }
    if (next >= 4096) return fail(error, "SSA lowering exceeds vreg budget");
    result = std::move(out);
    return true;
}

bool optimize_ir_ssa(IRBlock& block, bool check) {
    for (const auto& i : block.insts) {
        Shape s;
        // Existing flattened branch codegen retains compile-time mappings
        // across skips. It cannot yet consume edge-copy CFGs safely.
        if (i.op == IROp::BRCOND_SKIP || !shape(i, s)) return false;
    }
    SSAFunction f;
    std::string error;
    if (!build_ssa({SSASourceBlock{block, {}}}, f, &error, check)) {
        if (check) fprintf(stderr, "[SSA] build @0x%llx: %s\n", (unsigned long long)block.start_pc, error.c_str());
        return false;
    }
    optimize_ssa(f);
    std::vector<SSASourceBlock> lowered;
    if (!lower_ssa(f, lowered, &error, SSAPhiLowering::EdgeCopies, check)) {
        if (check) fprintf(stderr, "[SSA] lower @0x%llx: %s\n", (unsigned long long)block.start_pc, error.c_str());
        return false;
    }
    block.insts = std::move(lowered[0].ir.insts);
    return true;
}
} // namespace arm64emu
