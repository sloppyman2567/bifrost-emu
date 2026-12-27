#pragma once
#include <cstdint>
namespace arm64emu {
// What the inline body of a half-precision instruction (kinds HalfSimd and HalfScalar) computes, and the vectors it reads.
// None: the helper runs it. The vector cache takes its operands from here, so an emitter reads nothing else.
struct HalfPlan {
    enum Op : uint8_t {
        None, Add, Sub, Mul, Div, Max, Min, MulAdd, WidenAdd, Sqrt, Round, ToInteger, FromInteger, Equal, GreaterEqual, Greater,
        Abs, Neg, Move, Immediate,
    } op = None;
    uint8_t lanes = 1;            // 1, 4 or 8; for WidenAdd the single lanes, 2 or 4
    int8_t n = -1, m = -1, acc = -1;
    int8_t index = -1;            // m is this one element
    uint8_t rounding = 0;         // ROUNDPS mode of Round and ToInteger
    uint16_t immediate = 0;
    bool zero = false;            // the second operand is 0
    bool swap = false;            // compare the operands in the other order
    bool magnitude = false;       // compare absolute values
    bool negate_product = false, negate_acc = false;
    bool clear_sign = false, flip_sign = false;  // of the rounded result: FABD, FNMUL
    bool is_unsigned = false, upper = false;     // upper: WidenAdd takes the operands' second half
};
HalfPlan half_plan(uint32_t w);
}
