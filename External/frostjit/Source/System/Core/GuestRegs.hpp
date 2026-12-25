// The general registers of one guest CPU, in the order generated code wants them in memory.
#pragma once
#include <cstddef>
#include <cstdint>
namespace arm64emu {
// x0-x30, and a zero for XZR at 31, by register number. In memory x29 and x30 come right after x25, in front of x26-x28: nearly
// every function saves and restores them, and there x86 reaches them with a one-byte offset (HostRegisters::kCpuBias).
// So `&regs[0]` is a plain array up to x25 only; copy_to and copy_from convert the whole file.
class GuestRegs {
public:
    static constexpr int kInOrder = 26;  // x0-x25 lie at their own number
    static constexpr int slot(int r) { return kSlot[r]; }
    uint64_t& operator[](size_t r) { return slots_[kSlot[r]]; }
    const uint64_t& operator[](size_t r) const { return slots_[kSlot[r]]; }
    void copy_to(uint64_t (&x)[31]) const { for (size_t r = 0; r < 31; ++r) x[r] = (*this)[r]; }
    void copy_from(const uint64_t (&x)[31]) { for (size_t r = 0; r < 31; ++r) (*this)[r] = x[r]; }
private:
    static constexpr uint8_t kSlot[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                          16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 28, 29, 30, 26, 27, 31};
    uint64_t slots_[32] = {};
};
}  // namespace arm64emu
