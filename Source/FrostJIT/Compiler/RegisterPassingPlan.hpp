// RegisterPassingPlan.hpp — what an exit does so that its chain slot covers a successor's register entry.
//
// Layouts are FrostJIT's: a count byte, then one byte per guest register, (guest << 3) | host index, where the index is into
// RP_HOSTS. rp_plan_fixup is pure so that Tests/Host/register_passing_plan.cpp can check it on its own: every copy the resulting
// layout claims must hold its guest register's value after the steps run, whatever order the registers had to be exchanged in.
#pragma once
#include <cstdint>

namespace arm64emu {

struct RpFixupPlan {
    // host index <- host index `from`, or <- cpu.regs[guest] when `from` is negative.
    struct Step { int8_t host; int8_t from; uint8_t guest; };
    Step steps[8] = {};
    int count = 0;
    uint64_t layout = 0;  // what the slot leaves once the steps ran
    bool apply = false;   // false: emit nothing; the slot leaves the layout it had
};

inline uint64_t rp_plan_layout_add(uint64_t layout, int guest, int index) {
    const int n = static_cast<int>(layout & 0xFF);
    if (n >= 7) return layout;
    return ((layout & ~uint64_t(0xFF)) | (uint64_t((guest << 3) | index) << (8 * (n + 1)))) | uint64_t(n + 1);
}

// `have`: the clean copies at the slot. `want`: the successor's entry layout (distinct host indices). The plan is applied only when
// some entry register is already in place or can be moved, so it never costs more loads than the successor's plain entry would.
inline RpFixupPlan rp_plan_fixup(uint64_t have, uint64_t want) {
    RpFixupPlan plan;
    plan.layout = have;
    const int n = static_cast<int>(want & 0xFF);
    if (!n) return plan;
    int8_t host_of[32], guest_in[8];  // guest -> host index it is copied in, and back
    for (int g = 0; g < 32; g++) host_of[g] = -1;
    for (int h = 0; h < 8; h++) guest_in[h] = -1;
    for (int j = 1; j <= static_cast<int>(have & 0xFF); j++) {
        const uint8_t entry = static_cast<uint8_t>(have >> (8 * j));
        host_of[entry >> 3] = static_cast<int8_t>(entry & 7);
        guest_in[entry & 7] = static_cast<int8_t>(entry >> 3);
    }
    int useful = 0, missing = 0;
    for (int e = 0; e < n; e++) {
        const uint8_t entry = static_cast<uint8_t>(want >> (8 * (e + 1)));
        if (host_of[entry >> 3] >= 0) ++useful;  // in place, or a move instead of a load
        if (host_of[entry >> 3] != (entry & 7)) ++missing;
    }
    if (!missing || !useful) return plan;
    plan.apply = true;
    for (int e = 0; e < n; e++) {
        const uint8_t entry = static_cast<uint8_t>(want >> (8 * (e + 1)));
        const int g = entry >> 3, h = entry & 7;
        if (host_of[g] == h) continue;
        // That copy is overwritten (memory still has the value), unless its guest was already moved on to another host.
        if (guest_in[h] >= 0 && host_of[guest_in[h]] == h) host_of[guest_in[h]] = -1;
        plan.steps[plan.count++] = {static_cast<int8_t>(h), host_of[g], static_cast<uint8_t>(g)};
        guest_in[h] = static_cast<int8_t>(g);
        host_of[g] = static_cast<int8_t>(h);
    }
    // The entry registers first: a layout holds at most seven, and the edge needs every one of them.
    uint64_t layout = 0;
    uint32_t added = 0;
    for (int e = 0; e < n; e++) {
        const int g = static_cast<uint8_t>(want >> (8 * (e + 1))) >> 3;
        if (host_of[g] < 0 || guest_in[host_of[g]] != g) continue;  // never: every entry was placed above
        layout = rp_plan_layout_add(layout, g, host_of[g]);
        added |= 1u << g;
    }
    for (int g = 0; g < 32; g++)
        if (!((added >> g) & 1) && host_of[g] >= 0 && guest_in[host_of[g]] == g) layout = rp_plan_layout_add(layout, g, host_of[g]);
    plan.layout = layout;
    return plan;
}

}  // namespace arm64emu
