#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
class ExecutionContext;
struct DecodedInst;
struct IRBlock;
namespace jit_analysis {
// CMN x,k can use CMP x,-k with subtraction carry polarity. Zero would
// change carry; keeping k in 1..INT32_MAX also excludes W signed minimum
// and makes -k an exact sign-extended imm32 in either width.
constexpr bool can_fold_cmn(uint64_t k) { return k > 0 && k <= INT32_MAX; }
struct LeafScanResult {
    int size = 0;            // non-RET instructions before the RET (0 = no)
    bool has_branch = false;
    uint64_t branch_pc = 0;  // pc of the forward branch
    uint64_t branch_target = 0;
};
// Whether the instructions translated from `begin` on include an interpreter step.
bool has_call_interp(const IRBlock& block, size_t begin);
// Whether translating the instruction gives an interpreter step. It costs a translation.
bool instr_will_call_interp(const DecodedInst& instruction);
// No word of a loop is an interpreter step. The loop scans ask once they have found a loop: most find none.
bool runs_natively(const std::vector<uint32_t>& words);
constexpr int kNzcvScanWords = 6;
// A successor snapshot must include all six words. Return the length
// through the first complete NZCV overwrite for dependency tracking,
// or zero when incoming flags might be observed.
int nzcv_dead_prefix(const uint32_t (&words)[kNzcvScanWords]);
// A loop only needs the verdict and may contain fewer words.
bool nzcv_dead_in(const std::vector<uint32_t>& words);
LeafScanResult leaf_scan(ExecutionContext& emu, uint64_t target);
} // namespace jit_analysis
} // namespace arm64emu
