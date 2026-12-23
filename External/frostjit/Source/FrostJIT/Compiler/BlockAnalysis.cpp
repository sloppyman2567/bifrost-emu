// Interpreter fallbacks, the dead-NZCV scan and bounded leaf-inlining eligibility.
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include <algorithm>
#include <cstddef>
#include <iterator>
namespace arm64emu {
namespace jit_analysis {
// ── Interpreter fallback ──────────────────────────────────────────────
bool has_call_interp(const IRBlock& block, size_t begin) {
    return std::any_of(block.insts.begin() + static_cast<std::ptrdiff_t>(begin), block.insts.end(),
                       [](const IRInst& inst) { return inst.op == IROp::CALL_INTERP; });
}
// The translator decides what the interpreter steps, so this translates d into a scratch block and looks. Do not list
// instructions here: such a list called scalar FABD a fallback long after the translator handled it.
bool instr_will_call_interp(const DecodedInst& d) {
    static thread_local IRBlock trial;  // keeps its memory from one question to the next
    const VregAlloc in_use = g_alloc;   // the block being translated goes on with its own numbers
    trial.insts.clear();
    translate_to_ir(trial, d, 0);
    g_alloc = in_use;
    return has_call_interp(trial, 0);
}
bool runs_natively(const std::vector<uint32_t>& words) {
    return std::all_of(words.begin(), words.end(), [](uint32_t word) {
        DecodedInst d;
        return decode(d, word) && !instr_will_call_interp(d);
    });
}
// ── Dead NZCV at a block exit ─────────────────────────────────────────
// A block that exits with host flags still live must store them to
// cpu.pstate unless the successor overwrites them first. The scan is an
// instruction-semantics fact about the successor's first words, so it holds
// for every way of executing them (chained, dispatched, interpreted). An
// instruction before the overwrite must neither read NZCV, fault (a guest
// signal frame would show stale flags), branch, nor leave the straight line;
// anything unrecognized ends the scan as "live".
template <typename Words>
static int scan_nzcv_prefix(const Words& words) {
    for (int n = 0; n < kNzcvScanWords && static_cast<size_t>(n) < std::size(words); ++n) {
        DecodedInst d;
        if (!decode(d, words[n])) return 0;
        switch (d.cls) {
            // Rewrite N, Z, C and V completely.
            case InstClass::ADDS_IMM: case InstClass::SUBS_IMM:
            case InstClass::ADDS_REG: case InstClass::SUBS_REG:
            case InstClass::ANDS_IMM: case InstClass::ANDS_REG:
                return n + 1;
            case InstClass::FP_SCALAR: {
                const uint32_t w = words[n];
                // FCMP/FCMPE (register and zero forms) rewrite all four.
                if ((w & 0xFF20FC07u) == 0x1E202000u) return n + 1;
                // FCCMP/FCCMPE and FCSEL read the flags (bits 11:10 = 01 and 11).
                const uint32_t sel = w & 0xFF200C00u;
                if (sel == 0x1E200400u || sel == 0x1E200C00u) return 0;
                // Only bit-30-clear scalar FP passed the decoder's allocation
                // check. The other encodings share FP_SCALAR but may still
                // raise SIGILL in the interpreter, exposing incoming NZCV.
                if (w & (1u << 30)) return 0;
                break;
            }
            // Pure integer data processing: no flag access, no fault.
            case InstClass::ADR: case InstClass::ADRP:
            case InstClass::MOVN: case InstClass::MOVZ: case InstClass::MOVK:
            case InstClass::ADD_IMM: case InstClass::SUB_IMM:
            case InstClass::AND_IMM: case InstClass::ORR_IMM: case InstClass::EOR_IMM:
            case InstClass::SBFM: case InstClass::BFM: case InstClass::UBFM: case InstClass::EXTR:
            case InstClass::ADD_REG: case InstClass::SUB_REG:
            case InstClass::AND_REG: case InstClass::ORR_REG: case InstClass::EOR_REG:
            case InstClass::MADD: case InstClass::MSUB:
            case InstClass::SMADDL: case InstClass::SMSUBL:
            case InstClass::UMADDL: case InstClass::UMSUBL:
            case InstClass::SMULH: case InstClass::UMULH:
            case InstClass::UDIV: case InstClass::SDIV:
            case InstClass::LSL: case InstClass::LSR: case InstClass::ASR: case InstClass::ROR:
            case InstClass::RBIT: case InstClass::REV16: case InstClass::REV32: case InstClass::REV:
            case InstClass::CLZ: case InstClass::CLS: case InstClass::CRC32:
                if (d.set_flags) return 0;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

int nzcv_dead_prefix(const uint32_t (&words)[kNzcvScanWords]) {
    return scan_nzcv_prefix(words);
}
bool nzcv_dead_in(const std::vector<uint32_t>& words) {
    return scan_nzcv_prefix(words) != 0;
}
// ── Leaf inlining scan ────────────────────────────────────
// A small leaf function (no calls, no memory, no stack usage, straight-line
// or with a single forward conditional branch) can be inlined into its
// caller's block. Inlining replaces a BL_CALL — whose codegen flushes ALL
// vregs + the fp-cache writeback/reload (~26 movsd in fp-cache blocks) and
// dispatches through jit_call_helper — with the leaf's body translated
// inline, so the caller block continues at the leaf's RET. The game's
// grad3 (16 instrs, one forward b.eq) is the target: ~80K calls per
// worldgen column.
//
// The scan walks linearly from the BL target and must end at a RET within
// 16 instructions. Every instruction must be inline-compatible:
//   - no branches except ONE forward conditional (Bcond) whose skip region
//     [pc+4, pc+4+imm) stays inside the leaf (becomes a BRCOND_SKIP)
//   - no memory, no SP access, no system/syscall, no vector/SIMD
//   - carry-dependent conditions (CS/CC/HI/LS) rejected: the skip's jcc
//     needs a cmc dance that would corrupt CF on the taken path

LeafScanResult leaf_scan(ExecutionContext& emu, uint64_t target) {
    LeafScanResult r;
    uint64_t pc = target;
    for (int n = 0; n < 16; n++) {
        uint32_t inst;
        try {
            inst = emu.mem().fetch_inst(pc);
        } catch (...) { return {}; }
        DecodedInst d;
        if (!decode(d, inst)) return {};
        if (d.reads_sp || d.writes_sp) return {};
        if (d.cls == InstClass::RET) {
            // Any recorded branch must target on or before the RET.
            if (r.has_branch && r.branch_target > pc) return {};
            r.size = n;
            return r;
        }
        switch (d.cls) {
            // Control flow / system / memory / atomics / vectors / adrp → no.
            case InstClass::B: case InstClass::BL: case InstClass::BR:
            case InstClass::BLR:
            case InstClass::CBZ: case InstClass::CBNZ:
            case InstClass::TBZ: case InstClass::TBNZ:
            case InstClass::SVC: case InstClass::SVC_IMM:
            case InstClass::HVC_IMM: case InstClass::SMC_IMM:
            case InstClass::BRK: case InstClass::BRK_IMM:
            case InstClass::HLT: case InstClass::HLT_IMM:
            case InstClass::MSR_SYS:
            case InstClass::MRS_SYS:
            case InstClass::CLREX: case InstClass::CLREX_INST:
            case InstClass::BARRIER: case InstClass::HINT: case InstClass::SYS_NOP:
            case InstClass::LDR_IMM: case InstClass::STR_IMM:
            case InstClass::LDR_UNS: case InstClass::STR_UNS:
            case InstClass::LDR_REG: case InstClass::STR_REG:
            case InstClass::LDP: case InstClass::STP:
            case InstClass::LDRSW: case InstClass::LDRSB: case InstClass::LDRSH:
            case InstClass::LDXR: case InstClass::STXR:
            case InstClass::LDAXR: case InstClass::STLXR:
            case InstClass::STLR: case InstClass::LDAR:
            case InstClass::LDXP: case InstClass::STXP: case InstClass::CASP:
            case InstClass::LSE_ATOMIC:
            case InstClass::SIMD_LD1: case InstClass::SIMD_ST1:
            case InstClass::ADR: case InstClass::ADRP:
            case InstClass::UNKNOWN:
                return {};
            case InstClass::Bcond: {
                // Forward conditional branch only; exactly one per leaf.
                if (d.imm <= 0) return {};
                if (r.has_branch) return {};
                uint8_t c = d.cond & 0xF;
                if (c == 2 || c == 3 || c == 8 || c == 9) return {};  // CS/CC/HI/LS
                r.has_branch = true;
                r.branch_pc = pc;
                r.branch_target = pc + 4 + static_cast<uint64_t>(d.imm);
                break;
            }
            default:
                break;  // data-processing / scalar FP → OK
        }
        pc += 4;
    }
    return {};  // no RET within the cap
}
} // namespace jit_analysis
} // namespace arm64emu
