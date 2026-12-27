#pragma once
#include <cstdint>
// NativeSimdKind and classify_native_simd (compile-time classification) are
// generated from Tools/CodeGen/native_simd.txt.
#include "Generated/NativeSimdTable.hpp"
namespace arm64emu {
class CPU;
// Audited run<K> bodies read vectors and FP state only. They cannot
// observe guest GPRs, access guest memory or exit to the dispatcher.
inline bool vector_only_simd(NativeSimdKind kind) {
    return kind == NativeSimdKind::Select || kind == NativeSimdKind::RoundFp ||
           kind == NativeSimdKind::VariableShift;
}
// Kinds whose cold step calls their helper instead of stepping the interpreter: the operands that bring them there are
// ordinary input, the helper is the interpreter's own function, and it cannot fault.
inline bool steps_in_helper(NativeSimdKind kind) {
    return kind == NativeSimdKind::Reciprocal || kind == NativeSimdKind::HalfSimd || kind == NativeSimdKind::HalfScalar ||
           kind == NativeSimdKind::Complex;
}
// Runtime helpers are specialized by kind and execute only that operation:
// they never decode or step the interpreter.
using NativeSimdFn = void (*)(CPU*, uint32_t);
NativeSimdFn native_simd_helper(NativeSimdKind kind);
}
