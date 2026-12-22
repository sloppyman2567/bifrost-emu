// OpInfo.hpp — the IROp enum and the facts about each op that the passes and planners share, both made from Ops.def.
//
// A pass that needs to know which ops write a guest register, can fault or read NZCV asks here. Keep a list of ops in a pass only
// for what one emitter can do (a fold, a fused pair), which is no property of the op.
#pragma once
#include <cstddef>
#include <cstdint>
#include <initializer_list>
namespace arm64emu {
// What the number in an IRInst's dest, src1 or src2 field names. The three register kinds share the numbers 0-31, so nothing may
// look at a field before asking its kind (IRInst::dest_operand and its siblings).
enum class Operand : uint8_t {
    None,        // unused, holds 0
    Value,       // a value (vreg): 33 and up a temporary, 32 XZR, 0-31 that guest register's own value (SIMD_UMOV writes one)
    MaybeValue,  // a value, or 0 for none
    Gpr,         // a general guest register, by number
    Vec,         // a guest vector register, by number
    Packed,      // the field is unused: vector registers are named in `imm`
    Varies,      // depends on the op's parameters
};
enum class NzcvUse : uint8_t { Keeps, Reads, Writes, ReadsWrites, Varies };
enum class OpKind : uint8_t { State, Memory, Alu, Flags, Branch, Call, Vector, Other };

// Traits. Each is a promise the code that reads it relies on, so check those readers before giving one to an op.
//
// Its only effect is its result: dead-code elimination drops it when nothing reads that.
inline constexpr uint8_t kPure = 1 << 0;
// Ordinary integer code: its x86 stays in the block. It never calls out, ends the block or leaves it, except for the fault of its own
// memory access, and touches no vector register. Passes look through runs of these.
inline constexpr uint8_t kInline = 1 << 1;
// Names no vector register, and its code preserves XMM registers or saves what the block keeps there. Implied by kInline.
inline constexpr uint8_t kKeepsXmm = 1 << 2;
// Scalar floating point on the low half of the vector registers it names: both vector caches keep those in XMM across it.
inline constexpr uint8_t kScalarFp = 1 << 3;
// Accesses guest memory, or steps the instruction: a signal handler can see the guest's registers and NZCV as they are here.
inline constexpr uint8_t kFaults = 1 << 4;
// May read or write guest registers its fields don't name (a callee, a syscall, the interpreter, a helper): a barrier for everything
// known about them.
inline constexpr uint8_t kAnyGpr = 1 << 5;

enum class IROp : uint8_t {
#define IR_OP(name, ...) name,
#include "FrostJIT/IR/Ops.def"
#undef IR_OP
};

struct OpInfo {
    const char* name;
    Operand dest, src1, src2;
    NzcvUse nzcv;
    OpKind kind;
    uint8_t traits;
};
inline constexpr OpInfo kOpInfo[] = {
#define IR_OP(name, dest, src1, src2, nzcv, kind, traits) \
    {#name, Operand::dest, Operand::src1, Operand::src2, NzcvUse::nzcv, OpKind::kind, traits},
#include "FrostJIT/IR/Ops.def"
#undef IR_OP
};
constexpr const OpInfo& op_info(IROp op) { return kOpInfo[static_cast<uint8_t>(op)]; }
constexpr bool has_trait(IROp op, uint8_t any_of) { return (op_info(op).traits & any_of) != 0; }
constexpr bool keeps_xmm(IROp op) { return has_trait(op, kInline | kKeepsXmm); }
constexpr bool names_vectors(IROp op) {
    const OpInfo& o = op_info(op);
    for (Operand field : {o.dest, o.src1, o.src2})
        if (field == Operand::Vec || field == Operand::Packed) return true;
    return false;
}

// Rows that contradict themselves do not compile.
constexpr bool op_rows_consistent() {
    for (size_t i = 0; i < sizeof(kOpInfo) / sizeof(kOpInfo[0]); ++i) {
        const IROp op = static_cast<IROp>(i);
        const OpInfo& o = kOpInfo[i];
        const bool leaves = o.kind == OpKind::Branch || o.kind == OpKind::Call;
        if (has_trait(op, kPure) && (has_trait(op, kFaults | kAnyGpr) || leaves || o.nzcv != NzcvUse::Keeps ||
                                     (o.dest != Operand::Value && op != IROp::NOP))) return false;
        if (has_trait(op, kInline) && (has_trait(op, kAnyGpr) || leaves)) return false;
        if (keeps_xmm(op) && (names_vectors(op) || o.kind == OpKind::Vector)) return false;
        if (has_trait(op, kScalarFp) && (!names_vectors(op) || o.kind != OpKind::Vector)) return false;
        if (o.kind == OpKind::Call && !has_trait(op, kAnyGpr)) return false;
    }
    return true;
}
static_assert(op_rows_consistent(), "a row of IR/Ops.def contradicts itself");
} // namespace arm64emu
