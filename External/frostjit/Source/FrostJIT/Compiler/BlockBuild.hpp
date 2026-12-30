// BlockBuild.hpp — what the stages of one translate_block call hand on to each other.
//
// translate_block (BlockCompiler.cpp) runs the stages in order; each is a FrostJIT member that fills the part of this struct the
// later ones read. What an emitter reads while an op compiles is a FrostJIT member instead.
#pragma once
#include "FrostJIT/IR/IR.hpp"
#include <cstddef>
#include <cstdint>
namespace arm64emu {
class ExecutionContext;
struct BlockBuild {
    ExecutionContext& emu;
    const uint64_t start_pc;
    IRBlock ir_block{};
    size_t block_start = 0;  // code offset of the block's first byte

    // Which translation this is (translate_block).
    // Lean first, Carry when hot (Carry/HotSide.cpp): with BIFROST_CARRY_AFTER above 0 a block gets Carry's translation only after it ran
    // that many entries as a quick start or Lean block. Recording and verification compiles never use Carry, so they never count either.
    bool lean_first = false;
    bool carry_hot = false;  // it spent that budget: this is its Carry translation
    bool carry_now = false;
    // A loop whose only inner branches are CBZ/CBNZ exits stays one block: the exits become mid-block exits (SideExit.cpp).
    // Not in a recording compile: a block with a mid-block exit is not recordable.
    bool side_exits_allowed = false;
    // Carry formation (on unless BIFROST_CARRY=0): past any forward conditional branch the block goes on along its fall-through, or along the taken
    // side if that is known to be the common one; the other side becomes a mid-block exit, and the guest registers stay in
    // host registers across what used to be a block edge.
    bool carry_formation = false;

    // What formation decided (BlockFormation.cpp).
    uint64_t cur_pc = 0;            // the first guest instruction that is not in the block
    int instr_count = 0;
    bool has_inlined_leaf = false;  // not one contiguous guest range: no interpreter step counts, and the next pc is cur_pc
    bool has_brcond_skip = false;   // blocks with BRCOND_SKIP skip optimize_ir (op-count stability)
    bool profile_done = false;      // the exit profile had its rounds (Carry/HotSide.cpp)
    bool region = false;            // a promoted block that follows calls and indirect branches (BlockFormation.cpp)
    bool wants_region = false;      // a promoted block that a region would go on from: it counts its entries towards one
    bool no_region = false;         // its counts say it is better without one (kCarryNoRegion)
    uint64_t tail_pc = 0;           // the indirect branch that ends it, if its usual target is not known yet
    bool counts_loop_length = false;  // a short loop whose profile decides whether the next translation holds the body twice
    int32_t loop_ticks = 0;           // a short loop translated once: the ticks that find it running before its passes are counted, or 0
    bool repeat_selected = false;   // the profile chose to keep the unconditional repeat inside the block

    // What its ops are (classify_block), before the optimizer runs.
    int call_interp_ops = 0;
    bool has_bl_call = false;
    bool has_call_interp = false;  // not looked for past the first BL_CALL
    bool has_svc = false;

    // How it is entered (BlockPrologue.cpp).
    uint32_t stack_bytes = 0;
    bool repeat_candidate = false;  // a hot contiguous integer loop closed by an unconditional branch
    bool loop_block = false;        // the last op branches back to start_pc and the block repeats inside itself
    int copy_pin = -1;              // the temporary of a straight-line copy that is pinned, or -1
    bool rp_possible = false;       // register passing may be used
    bool loop_pass_allowed = false;  // a matching edge may supply the pins of a loop
    uint64_t loop_layout = 0;       // RegLayout of the pins it supplies
    size_t loop_entry = 0;          // and the code offset it enters at

    // Where its parts are, as code offsets (BlockEpilogue.cpp).
    size_t epilogue_off = 0;
    size_t chain_patch_off = 0;
    size_t recovery_start = 0;       // cold code from here on
    size_t chain_entry_publish = 0;  // the entries to publish: the plain ones, or the stubs that store the pc first
    size_t regs_entry_publish = 0;
    uint64_t rp_exit_layout = 0;     // RegLayout the fall-through slot leaves
};
} // namespace arm64emu
