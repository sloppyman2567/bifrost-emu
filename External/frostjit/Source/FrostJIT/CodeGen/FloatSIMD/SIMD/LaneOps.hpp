// LaneOps.hpp — x86 opcodes of the lane-wise integer instructions, by element size in bytes.
#pragma once
#include <cstdint>
namespace arm64emu {
// The opcode map (1 = 0F, 2 = 0F 38) and opcode of a two-operand instruction with the 66 prefix. The min and max of map 2 need SSE4.1.
struct LaneOp { uint8_t map, op; };
constexpr int lane_index(int esize) { return esize == 1 ? 0 : esize == 2 ? 1 : esize == 4 ? 2 : 3; }
constexpr LaneOp lane_add(int esize) {
    constexpr uint8_t ops[] = {0xFC, 0xFD, 0xFE, 0xD4};
    return {1, ops[lane_index(esize)]};
}
constexpr LaneOp lane_sub(int esize) { return {1, static_cast<uint8_t>(0xF8 + lane_index(esize))}; }
constexpr LaneOp lane_min_max(bool max, bool is_unsigned, int esize) {  // no 64-bit lanes before AVX-512
    if (esize == 1 && is_unsigned) return {1, static_cast<uint8_t>(max ? 0xDE : 0xDA)};
    if (esize == 2 && !is_unsigned) return {1, static_cast<uint8_t>(max ? 0xEE : 0xEA)};
    constexpr uint8_t min_ops[2][3] = {{0x38, 0, 0x39}, {0, 0x3A, 0x3B}};
    return {2, static_cast<uint8_t>(min_ops[is_unsigned][lane_index(esize)] + (max ? 4 : 0))};
}
// The group opcode of the shifts by immediate for lanes of 2, 4 and 8 bytes; 8 has no arithmetic right shift.
constexpr uint8_t lane_shift(int esize) { return static_cast<uint8_t>(0x70 + lane_index(esize)); }
enum LaneShift : int { kShiftRight = 2, kShiftRightSigned = 4, kShiftLeft = 6 };
constexpr uint8_t kByteShift = 0x73;  // the whole register by bytes, in the same group
enum : int { kBytesRight = 3, kBytesLeft = 7 };
} // namespace arm64emu
