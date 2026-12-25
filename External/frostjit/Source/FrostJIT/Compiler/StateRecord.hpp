// StateRecord.hpp — where a block keeps the guest's registers at one place in its code, as data behind a call to a shared stub.
//
// A cold path that must bring the guest's state into memory would otherwise repeat the same stores and reloads in every block, with only
// the register numbers changed. emit_state_record (CallHelpers.cpp) writes those numbers down; the stub saves every host register, and
// its C++ part (jit_fp_record_step) finds the record from its return address and each value under its register's number.
#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
namespace arm64emu {
struct StateRecord {
    static constexpr uint64_t kPcMask = (uint64_t(1) << 48) - 1;
    enum Flag : uint8_t {
        LowHalves = 1,   // the XMMs hold only the low half of their guest registers
        Reciprocal = 2,  // the Reciprocal helper replaces the interpreter's step
        Run = 4,         // a run of scalar float operations is done again (ScalarRuns.cpp)
    };
    uint64_t pc = 0;              // the guest instruction
    uint8_t flags = 0;
    uint16_t gprs = 0, xmms = 0;  // the host registers that hold a guest register
    uint16_t stored = 0;          // of `xmms`: the ones that can be newer than memory
    uint32_t opcode = 0;          // for the Reciprocal helper
    uint8_t gpr_guest[16] = {}, xmm_guest[16] = {};
    // Of a Run: its instruction words, and the guest registers whose values from before it are in XMM1 and XMM2 (255: none).
    static constexpr size_t kMaxRun = 8;
    uint32_t run[kMaxRun] = {};
    uint8_t run_count = 0, run_saved[2] = {255, 255};
    // PC and flags, the three masks, a Reciprocal's opcode, one guest number for each bit of `gprs` and `xmms`, then the Run.
    static constexpr size_t kMaxBytes = 8 + 3 * 2 + 4 + 32 + 3 + 4 * kMaxRun;
    size_t write(uint8_t* out) const {
        const uint64_t head = pc | uint64_t(flags) << 48;
        const uint16_t masks[] = {gprs, xmms, stored};
        uint8_t* at = out;
        std::memcpy(at, &head, 8); at += 8;
        std::memcpy(at, masks, 6); at += 6;
        if (flags & Reciprocal) { std::memcpy(at, &opcode, 4); at += 4; }
        for (unsigned m = gprs; m; m &= m - 1) *at++ = gpr_guest[std::countr_zero(m)];
        for (unsigned m = xmms; m; m &= m - 1) *at++ = xmm_guest[std::countr_zero(m)];
        if (flags & Run) {
            *at++ = run_count; *at++ = run_saved[0]; *at++ = run_saved[1];
            std::memcpy(at, run, 4 * run_count); at += 4 * run_count;
        }
        return size_t(at - out);
    }
    void read(const uint8_t* at) {
        uint64_t head;
        uint16_t masks[3];
        std::memcpy(&head, at, 8); at += 8;
        std::memcpy(masks, at, 6); at += 6;
        pc = head & kPcMask;
        flags = uint8_t(head >> 48);
        gprs = masks[0]; xmms = masks[1]; stored = masks[2];
        if (flags & Reciprocal) { std::memcpy(&opcode, at, 4); at += 4; }
        for (unsigned m = gprs; m; m &= m - 1) gpr_guest[std::countr_zero(m)] = *at++;
        for (unsigned m = xmms; m; m &= m - 1) xmm_guest[std::countr_zero(m)] = *at++;
        if (flags & Run) {
            run_count = *at++; run_saved[0] = *at++; run_saved[1] = *at++;
            std::memcpy(run, at, 4 * run_count);
        }
    }
};
} // namespace arm64emu
