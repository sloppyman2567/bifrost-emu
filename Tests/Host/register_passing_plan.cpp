// register_passing_plan.cpp — the exit fix-ups that let a chain slot take a successor's register entry (RegisterPassingPlan.hpp).
//
// For each pair of layouts (the copies a slot holds, the entry a successor expects) the steps run on a simulated register file, and
// every copy the resulting layout claims must hold its guest register's value, with every entry register among them. The first
// version cleared a guest's copy when another guest was moved into the host it had just left, so a register exchange claimed a
// garbage host (seen as a dex checksum failure in ART); the swaps and rotations below are that case.
#include "FrostJIT/Compiler/RegisterPassingPlan.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <random>
#include <vector>

using namespace arm64emu;

static uint64_t layout_of(const std::vector<std::pair<int, int>>& pairs) {
    uint64_t layout = 0;
    for (const auto& p : pairs) layout = rp_plan_layout_add(layout, p.first, p.second);
    return layout;
}

static uint64_t value_of(int guest) { return 0x1000 + uint64_t(guest) * 0x11; }

// Runs the plan: 0 when its claims hold, else 1 after printing what went wrong.
static int check(uint64_t have, uint64_t want, const char* name) {
    const RpFixupPlan plan = rp_plan_fixup(have, want);
    if (!plan.apply) {
        if (plan.layout != have) { printf("FAIL %s: unapplied plan changed the layout\n", name); return 1; }
        return 0;
    }
    uint64_t reg[8];
    for (int h = 0; h < 8; h++) reg[h] = 0xdead0000 + h;  // anything not claimed is garbage
    for (int j = 1; j <= static_cast<int>(have & 0xFF); j++) {
        const uint8_t entry = static_cast<uint8_t>(have >> (8 * j));
        reg[entry & 7] = value_of(entry >> 3);
    }
    for (int k = 0; k < plan.count; k++) {
        const auto& step = plan.steps[k];
        reg[step.host] = step.from >= 0 ? reg[step.from] : value_of(step.guest);
    }
    int fails = 0;
    for (int j = 1; j <= static_cast<int>(plan.layout & 0xFF); j++) {
        const uint8_t entry = static_cast<uint8_t>(plan.layout >> (8 * j));
        if (reg[entry & 7] != value_of(entry >> 3)) {
            if (fails++ < 3) printf("FAIL %s: x%d claimed in host %d holds %#llx\n", name, entry >> 3, entry & 7,
                                    static_cast<unsigned long long>(reg[entry & 7]));
        }
    }
    for (int e = 1; e <= static_cast<int>(want & 0xFF); e++) {
        const uint8_t entry = static_cast<uint8_t>(want >> (8 * e));
        bool exact = false;
        for (int j = 1; j <= static_cast<int>(plan.layout & 0xFF); j++)
            exact |= static_cast<uint8_t>(plan.layout >> (8 * j)) == entry;
        if (!exact) {
            if (fails++ < 3) printf("FAIL %s: entry x%d in host %d not covered\n", name, entry >> 3, entry & 7);
        }
    }
    return fails ? 1 : 0;
}

int main() {
    int fails = 0, cases = 0;
    // A swap: x0 and x1 trade hosts 0 and 1.
    fails += check(layout_of({{0, 1}, {1, 0}}), layout_of({{0, 0}, {1, 1}}), "swap");
    // Three-way rotations, with a bystander copy that must not be claimed once it is overwritten.
    fails += check(layout_of({{0, 1}, {1, 2}, {2, 0}, {5, 3}}), layout_of({{0, 0}, {1, 1}, {2, 2}}), "rotate");
    fails += check(layout_of({{0, 2}, {1, 0}, {2, 1}}), layout_of({{0, 0}, {1, 1}, {2, 2}, {3, 3}}), "rotate+load");
    cases += 3;
    // Every arrangement of three entry registers over four hosts, against every placement of the same guests (and one stranger).
    for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (int c = 0; c < 4; c++) {
        if (a == b || a == c || b == c) continue;
        const uint64_t want = layout_of({{4, a}, {5, b}, {6, c}});
        for (int p = 0; p < 4; p++) for (int q = 0; q < 4; q++) for (int r = 0; r < 4; r++) {
            if (p == q || p == r || q == r) continue;
            fails += check(layout_of({{4, p}, {5, q}, {7, r}}), want, "exhaustive");
            fails += check(layout_of({{6, p}, {4, q}, {5, r}}), want, "exhaustive");
            cases += 2;
        }
    }
    // Random layouts over all eight hosts.
    std::mt19937 rng(12345);
    for (int t = 0; t < 200000; t++) {
        std::vector<int> hosts = {0, 1, 2, 3, 4, 5, 6, 7};
        std::shuffle(hosts.begin(), hosts.end(), rng);
        std::vector<std::pair<int, int>> have_pairs, want_pairs;
        bool used_guest[31] = {};
        const int nh = static_cast<int>(rng() % 8), nw = 1 + static_cast<int>(rng() % 6);
        for (int i = 0; i < nh && i < 7; i++) {
            int g; do g = static_cast<int>(rng() % 12); while (used_guest[g]);
            used_guest[g] = true;
            have_pairs.push_back({g, hosts[i]});
        }
        std::shuffle(hosts.begin(), hosts.end(), rng);
        bool want_guest[31] = {};
        for (int i = 0; i < nw; i++) {
            int g; do g = static_cast<int>(rng() % 12); while (want_guest[g]);
            want_guest[g] = true;
            want_pairs.push_back({g, hosts[i]});
        }
        fails += check(layout_of(have_pairs), layout_of(want_pairs), "random");
        cases++;
    }
    if (fails) {
        printf("register_passing_plan: %d of %d cases FAILED\n", fails, cases);
        return 1;
    }
    printf("register_passing_plan: %d cases PASS\n", cases);
    return 0;
}
