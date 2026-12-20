// Straight-line SIMD bodies with declared scratch use the same description
// for vector planning and for allocation immediately before emission.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/IR/IR.hpp"
#ifdef FROST_CHECK_EFFECTS
#include <capstone/capstone.h>
#include <cstdio>
#include <cstdlib>
#endif
namespace arm64emu {
bool FrostJIT::fixed_effects(const IRInst& inst, InstructionEffects& e, bool emitting) const {
    auto bit = [](unsigned v) { return uint32_t(1) << (v & 31); };
    switch (inst.op) {
        case IROp::SIMD_LOGICAL:
            if (inst.logical_params().subop > 5) return false;  // interpreter
            e.reads = bit(inst.src1) | bit(inst.src2);
            e.writes = bit(inst.dest);
            e.xmm_clobbers = 0x7;
            return true;
        case IROp::SIMD_MOVI:
            e.writes = bit(inst.dest);
            e.gpr_clobbers = 1u << RAX;
            return true;
        case IROp::SIMD_ORRIMM:
            e.reads = e.writes = bit(inst.dest);
            e.gpr_clobbers = 1u << RAX;
            // Only after operand preparation is the actual cache slot known.
            // OR/BIC in memory uses integer ALU ops. The VEX path keeps NZCV.
            if (emitting && vec_xmm(inst.dest) >= 0) {
                e.xmm_clobbers = 1;
            } else {
                e.gpr_clobbers |= 1u << RCX;
                e.clobbers_flags = true;
            }
            return true;
        case IROp::SIMD_STRUCT_MEM: {
            const auto p = inst.native_structure_params();
            for (unsigned i = 0; i < p.count; ++i)
                (p.load ? e.writes : e.reads) |= bit(p.first + i);
            e.memory_operands = true;
            e.xmm_clobbers = 0xf007;
            e.gpr_clobbers = (1u << RAX) | (1u << RDX);  // address and shuffle masks
            e.clobbers_flags = true;  // untagging
            return true;
        }
        default: return false;
    }
}

#ifdef FROST_CHECK_EFFECTS
// Only the test runner links this object. Decode the actual straight-line
// body after guards and allocator spills, independently of the emitter.
static void check_writes(uint64_t pc, const uint8_t* code, size_t size, uint16_t gprs, uint16_t xmms, bool flags) {
    csh handle = 0;
    if (cs_open(CS_ARCH_X86, CS_MODE_64, &handle) != CS_ERR_OK ||
        cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK || cs_support(CS_SUPPORT_DIET)) {
        std::fprintf(stderr, "FrostJIT effects check needs Capstone with x86 detail support\n");
        std::abort();
    }
    cs_insn* ins = cs_malloc(handle);
    if (!ins) std::abort();
    uint64_t offset = 0;
    auto fail = [&](const char* reason) {
        std::fprintf(stderr, "FrostJIT effects at guest %#llx: %s (%s %s)\n",
                     (unsigned long long)pc, reason, ins->mnemonic, ins->op_str);
        std::abort();
    };
    while (size) {
        if (!cs_disasm_iter(handle, &code, &size, &offset, ins)) {
            std::fprintf(stderr, "FrostJIT effects: decode failed at guest %#llx + %#llx\n",
                         (unsigned long long)pc, (unsigned long long)offset);
            std::abort();
        }
        if (cs_insn_group(handle, ins, CS_GRP_CALL) || cs_insn_group(handle, ins, CS_GRP_JUMP) ||
            cs_insn_group(handle, ins, CS_GRP_RET)) fail("unexpected control flow");
        cs_regs reads, writes;
        uint8_t nr, nw;
        if (cs_regs_access(handle, ins, reads, &nr, writes, &nw) != CS_ERR_OK) fail("unknown register effects");
        for (unsigned i = 0; i < nw; ++i) {
            const unsigned r = writes[i];
            if (r == X86_REG_EFLAGS && flags) continue;
            if (r >= X86_REG_XMM0 && r <= X86_REG_XMM15 && (xmms & (1u << (r - X86_REG_XMM0)))) continue;
            // Fail closed on any register form outside the converted bodies.
            const int gpr = r == X86_REG_RAX || r == X86_REG_EAX ? 0 :
                            r == X86_REG_RCX || r == X86_REG_ECX ? 1 :
                            r == X86_REG_RDX || r == X86_REG_EDX ? 2 : -1;
            if (gpr >= 0 && (gprs & (1u << gpr))) continue;
            const char* name = cs_reg_name(handle, r);
            fail(name ? name : "unknown destination");
        }
    }
    cs_free(ins, 1);
    cs_close(&handle);
}
#endif

bool FrostJIT::compile_ir_simd(const IRInst& inst) {
    InstructionEffects effects;
    const bool declared = fixed_effects(inst, effects, /*emitting=*/true);
    if (declared) {
        // The memory guard has already run with the original register layout.
        if (effects.clobbers_flags) clobber_flags(false, /*preserve_gprs=*/true);
        if (inst.op == IROp::SIMD_MOVI || inst.op == IROp::SIMD_ORRIMM)
            relocate_simd_temps(effects.gpr_clobbers);
        if (effects.gpr_clobbers) flush_invalidate_host_regs(effects.gpr_clobbers);
    }
#ifdef FROST_CHECK_EFFECTS
    const size_t begin = code_buf_used_;
#endif
    const bool handled = compile_simd_arithmetic_(inst) || compile_simd_floating_point_(inst) ||
                         compile_simd_moves_(inst) || compile_simd_memory_(inst) ||
                         compile_simd_shifts_(inst) || compile_simd_elements_(inst) ||
                         compile_simd_widening_(inst);
#ifdef FROST_CHECK_EFFECTS
    // An overflowed translation is discarded. Its last instruction can be incomplete.
    if (declared && !code_buf_overflow_) {
        if (!handled || code_buf_used_ <= begin) {
            std::fprintf(stderr, "FrostJIT effects: missing body at guest %#llx\n", (unsigned long long)inst.arm_pc);
            std::abort();
        }
        uint16_t allowed = effects.xmm_clobbers;
        for (uint32_t mask = effects.writes; mask; mask &= mask - 1) {
            const int slot = vec_xmm(__builtin_ctz(mask));
            if (slot >= 0) allowed |= 1u << slot;
        }
        check_writes(inst.arm_pc, code_buf_ + begin, code_buf_used_ - begin,
                     effects.gpr_clobbers, allowed, effects.clobbers_flags);
    }
#endif
    return handled;
}
}  // namespace arm64emu
