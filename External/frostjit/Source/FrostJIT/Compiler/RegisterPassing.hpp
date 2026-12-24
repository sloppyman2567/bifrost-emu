// RegisterPassing.hpp — guest registers a chain edge passes in host registers: the layouts, and this compile's part in them.
//
// Reset per block (reset_block_state). What a published block passes is RegPass and RegStub in Runtime/CodeCache/BlockEntry.hpp.
#pragma once
#include "FrostJIT/Backend/HostRegisters.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
struct RegisterPassingState {
    // ── Register passing (BIFROST_CARRY; RegisterPassing.cpp) ────────────────────────────────
    // A chain edge may pass guest registers in host registers: the predecessor leaves clean copies at its slot, and a successor
    // whose entry loads are all covered by them is entered past those loads. A guest register has one canonical host register
    // (rp_host_for), so layouts agree without negotiation. The host registers are the allocatable ones the chain slot code leaves
    // alone (RAX holds the next pc, R11 is an MT exit's scratch), the callee-saved ones first because flag and call
    // sequences clobber the others.
    static constexpr int RP_HOSTS[8] = {HostRegisters::R12, HostRegisters::R13, HostRegisters::R14, HostRegisters::R15,
                                         HostRegisters::R9, HostRegisters::R8, HostRegisters::RDX, HostRegisters::RCX};
    static constexpr int RP_MAX_ENTRIES = 4;  // registers a block reads first that its entry loads
    static constexpr int RP_MAX_PASS = 2;     // registers it neither reads nor writes that its entry loads to hand on
    static constexpr int RP_MAX_TOTAL = RP_MAX_ENTRIES + RP_MAX_PASS;
    static constexpr int RP_MAX_STUBS = 4;
    static int rp_host_index(int host) {
        for (int i = 0; i < 8; i++) if (RP_HOSTS[i] == host) return i;
        return -1;
    }
    static int rp_host_for(int guest) { return RP_HOSTS[guest & 7]; }
    // A layout is a count byte, then one byte per guest register: (guest << 3) | host index.
    static uint64_t rp_layout_add(uint64_t layout, int guest, int host) {
        const int n = static_cast<int>(layout & 0xFF);
        if (n >= 7) return layout;
        return ((layout & ~uint64_t(0xFF)) | (uint64_t((guest << 3) | rp_host_index(host)) << (8 * (n + 1)))) | uint64_t(n + 1);
    }
    // True when every register of `entry` is in `exit` at the same host register.
    static bool rp_layout_covers(uint64_t exit, uint64_t entry) {
        for (int i = 1; i <= static_cast<int>(entry & 0xFF); i++) {
            const uint8_t want = static_cast<uint8_t>(entry >> (8 * i));
            bool found = false;
            for (int j = 1; j <= static_cast<int>(exit & 0xFF) && !found; j++)
                found = static_cast<uint8_t>(exit >> (8 * j)) == want;
            if (!found) return false;
        }
        return true;
    }
    bool rp_mirrors_ = false;   // this compile leaves clean copies of guest registers at its exits
    bool rp_entry_ = false;     // ordinary register entry, separate from loop pin loads
    bool rp_pc_store_ = false;  // the register entry stores the block's pc itself (the block calls out)
    uint64_t rp_entry_layout_ = 0;
    int rp_entry_n_ = 0;
    int rp_entry_guest_[RP_MAX_TOTAL] = {}, rp_entry_host_[RP_MAX_TOTAL] = {};
    bool rp_entry_pass_[RP_MAX_TOTAL] = {};  // loaded only to be handed on: the block does not touch it
    uint8_t rp_stub_loaded_[RP_MAX_STUBS] = {};  // for each partial-entry stub, the entry registers (bit i = entry i) it loads
    int rp_stub_n_ = 0;
    // The host register each guest register should be left in or loaded to: where the translated successors of this block expect it,
    // else its canonical register (rp_host_for).
    int8_t rp_want_host_[31];
    size_t regs_entry_off_ = 0;
    size_t regs_entry_pc_off_ = SIZE_MAX;
    // The temporary that currently holds guest register a's value (-1: none), and the guest register a temporary was loaded from
    // or stored to (-1: none). A temporary that dies while it still holds the value becomes the clean copy of the register.
    int16_t rp_binding_[32] = {};
    uint8_t rp_arch_of_[4096] = {};  // guest register + 1
    std::vector<uint16_t> rp_bound_temps_;
    uint64_t rp_taken_layout_ = 0;
    // The host register a temporary should be defined in, +1 (0: none): the canonical one of the guest register it is finally stored to,
    // so that it can stay there as that register's copy. rp_dest_hint_ is the hint of the op being compiled.
    uint8_t rp_pref_[4096] = {};
    std::vector<uint16_t> rp_pref_set_;
    int rp_dest_hint_ = -1;
    // An overwritten GPR write can be needed only at an intervening
    // side exit or fault. Its source stays live through the last such site;
    // a constant has none and is written from `value`.
    struct CarryWrite {
        int store, through;
        uint16_t guest, source;
        bool constant = false;
        uint64_t value = 0;
    };
    std::vector<CarryWrite> carry_writes_;
    bool carry_holds_sources_ = false;  // one of them is not a constant
    std::vector<uint64_t> rp_pred_scratch_;
    uint32_t rp_succ_want_ = 0;  // guest registers a translated successor of the block reads first
    // The entry layouts of the block's static successors that are translated with a register entry (rp_prepare_hints; 0 for none),
    // for rp_fixup_exit: a slot to one of them moves or loads what that entry lacks, so the edge takes the register entry.
    uint64_t rp_target_pc_[2] = {}, rp_target_entry_[2] = {};
    uint32_t rp_stub_first_ = 0;
};
} // namespace arm64emu
