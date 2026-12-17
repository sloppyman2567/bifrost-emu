// Standalone policy checks; the execution test covers promotion and exit state.
#include "FrostJIT/Carry/HotLoop.hpp"
#include <cstdio>

using namespace arm64emu;

int main() {
    constexpr uint64_t start = 0x10000;
    unsigned checks = 0, failures = 0;
    // The last entry trips before executing. Cross-multiply the expected
    // relation independently from the implementation's integer division.
    for (uint64_t passes : {0u, 1u, 5u, 6u, 1024u, 1026u}) {
        for (uint64_t exits = 0; exits <= passes + 1; ++exits) {
            ++checks;
            if (frequent_carry_repeat(passes, exits) != (passes > 1 && 5 * exits < passes)) {
                std::fprintf(stderr, "repeat gate failed: %llu passes, %llu exits\n",
                             (unsigned long long)passes, (unsigned long long)exits);
                ++failures;
            }
        }
    }
    auto check = [&](const char* label, const std::vector<IRInst>& ops, bool expected) {
        ++checks;
        if (hot_carry_loop(ops, start) != expected) {
            std::fprintf(stderr, "selector failed: %s\n", label);
            ++failures;
        }
    };
    auto load = [](unsigned r) { return IRInst::make_load_reg(33, r, false, start); };
    auto store = [](unsigned r) { return IRInst::make_store_reg(r, 33, false, start + 4); };
    auto exit = [](uint64_t target) {
        auto op = IRInst::make_brcond({1, target}, start + 8);
        op.aux = 1;
        return op;
    };
    const auto out = exit(start + 0x200);
    const auto tail = IRInst::make_brcond_fallthru(start, start + 12);
    check("empty", {}, false);
    for (unsigned src = 0; src <= 32; ++src) {
        for (unsigned dest = 0; dest <= 31; ++dest) {
            check("live across edge", {load(src), store(dest), out, tail}, src == dest && src < 31);
            check("defined before use", {store(dest), load(src), out, tail}, false);
        }
    }
    const auto l = load(1), s = store(1);
    check("explicit register copy", {IRInst::make_store_reg(2, 1, false), s, out, tail}, true);
    check("no exit", {l, s, tail}, false);
    check("wrong header", {l, s, out, IRInst::make_brcond_fallthru(start + 4, start + 12)}, false);
    check("conditional tail", {l, s, out, IRInst::make_brcond({1, start}, start + 12)}, false);
    for (auto edge : {FollowedEdge::Call, FollowedEdge::Return})
        check("followed edge", {l, s, out, IRInst::make_brcond_fallthru(start, start + 12, edge)}, false);
    for (int n = 0; n <= 4; ++n)
        check("exit target", {l, s, exit(start + n*4), tail}, n == 4);
    check("64 words", {l, s, out, IRInst::make_brcond_fallthru(start, start + 252)}, true);
    check("65 words", {l, s, out, IRInst::make_brcond_fallthru(start, start + 256)}, false);
    check("six exits", {l, s, out, out, out, out, out, out, tail}, true);
    check("seven exits", {l, s, out, out, out, out, out, out, out, tail}, false);
    check("not a side exit", {l, s, IRInst::make_brcond({1, start + 16}, start + 8), tail}, false);
    check("fp load", {l, s, IRInst::make_load_reg(34, 1, true), out, tail}, false);
    check("fp store", {l, s, IRInst::make_store_reg(1, 34, true), out, tail}, false);
    check("call", {l, s, IRInst::make_bl_call(start + 16, start + 8), out, tail}, false);
    check("interior branch", {l, s, tail, out, tail}, false);
    std::printf("Carry selector: %u/%u passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
