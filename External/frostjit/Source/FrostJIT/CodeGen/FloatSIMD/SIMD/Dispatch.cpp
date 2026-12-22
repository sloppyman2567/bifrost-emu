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
static int gpr_index(unsigned reg) {
    // Accept the byte, dword and full-width forms used by these bodies.
    // High-byte and 16-bit writes are outside the declared lowerings.
    static constexpr unsigned aliases[][3] = {
        {X86_REG_AL, X86_REG_EAX, X86_REG_RAX}, {X86_REG_CL, X86_REG_ECX, X86_REG_RCX},
        {X86_REG_DL, X86_REG_EDX, X86_REG_RDX}, {X86_REG_BL, X86_REG_EBX, X86_REG_RBX},
        {X86_REG_SPL, X86_REG_ESP, X86_REG_RSP}, {X86_REG_BPL, X86_REG_EBP, X86_REG_RBP},
        {X86_REG_SIL, X86_REG_ESI, X86_REG_RSI}, {X86_REG_DIL, X86_REG_EDI, X86_REG_RDI},
    };
    for (int i = 0; i < 8; ++i)
        for (unsigned alias : aliases[i]) if (alias == reg) return i;
    for (unsigned base : {X86_REG_R8B, X86_REG_R8D, X86_REG_R8})
        if (reg >= base && reg < base + 8) return 8 + (reg - base);
    return -1;
}

void FrostJIT::check_body(uint64_t pc, size_t begin, const InstructionEffects& effects, int result, BodyFlow flow) {
    if (code_buf_overflow_) return;
    if (code_buf_used_ <= begin) {
        std::fprintf(stderr, "FrostJIT effects: missing body at guest %#llx\n", (unsigned long long)pc);
        std::abort();
    }
    const uint8_t* code = code_buf_ + begin;
    size_t size = code_buf_used_ - begin;
    const unsigned gprs = effects.gpr_clobbers | (result < 0 ? 0u : 1u << result);
    uint16_t xmms = effects.xmm_clobbers;
    for (uint32_t mask = effects.writes; mask; mask &= mask - 1) {
        const int slot = vec_xmm(__builtin_ctz(mask));
        if (slot >= 0) xmms |= 1u << slot;
    }
    csh handle = 0;
    if (cs_open(CS_ARCH_X86, CS_MODE_64, &handle) != CS_ERR_OK ||
        cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK || cs_support(CS_SUPPORT_DIET)) {
        std::fprintf(stderr, "FrostJIT effects check needs Capstone with x86 detail support\n");
        std::abort();
    }
    // XMM registers holding a guest register that the body may not read yet. A destination that is not also a source
    // was not loaded, so it becomes readable only once the body has written it.
    uint16_t unloaded = 0;
    for (int v = 0; v < 32; ++v) {
        const int slot = vec_xmm(v);
        if (slot >= 0 && !((effects.reads | effects.recovery_reads) & (1u << v))) unloaded |= 1u << slot;
    }
    auto xmm_index = [](unsigned reg) {
        if (reg >= X86_REG_XMM0 && reg <= X86_REG_XMM15) return int(reg - X86_REG_XMM0);
        if (reg >= X86_REG_YMM0 && reg <= X86_REG_YMM15) return int(reg - X86_REG_YMM0);
        return -1;
    };
    cs_insn* ins = cs_malloc(handle);
    if (!ins) std::abort();
    uint64_t offset = 0;
    auto fail = [&](const char* reason) {
        std::fprintf(stderr, "FrostJIT effects at guest %#llx: %s (%s %s)\n",
                     (unsigned long long)pc, reason, ins->mnemonic, ins->op_str);
        std::abort();
    };
    // U64 branches over the large arm to one signed conversion. The
    // large arm jumps over that instruction to the shared scale/store.
    enum class Arm { Straight, Test, Large, Small };
    Arm arm = flow == BodyFlow::U64Conversion ? Arm::Test : Arm::Straight;
    uint64_t small = 0, join = 0;
    while (size) {
        if (!cs_disasm_iter(handle, &code, &size, &offset, ins)) {
            std::fprintf(stderr, "FrostJIT effects: decode failed at guest %#llx + %#llx\n",
                         (unsigned long long)pc, (unsigned long long)offset);
            std::abort();
        }
        if (arm == Arm::Small) {
            if ((ins->id != X86_INS_CVTSI2SD && ins->id != X86_INS_CVTSI2SS) || offset != join)
                fail("invalid U64 conversion join");
            arm = Arm::Straight;
        }
        if (cs_insn_group(handle, ins, CS_GRP_JUMP)) {
            const auto& x86 = ins->detail->x86;
            if (x86.op_count != 1 || x86.operands[0].type != X86_OP_IMM) fail("indirect jump");
            const uint64_t target = x86.operands[0].imm;
            if (arm == Arm::Test && ins->id == X86_INS_JNS) {
                small = target;
                arm = Arm::Large;
            } else if (arm == Arm::Large && ins->id == X86_INS_JMP && offset == small) {
                join = target;
                arm = Arm::Small;
            } else fail("unexpected jump");
        }
        if (cs_insn_group(handle, ins, CS_GRP_CALL) || cs_insn_group(handle, ins, CS_GRP_RET))
            fail("unexpected control flow");
        cs_regs reads, writes;
        uint8_t nr, nw;
        if (cs_regs_access(handle, ins, reads, &nr, writes, &nw) != CS_ERR_OK) fail("unknown register effects");
        // XOR of a register with itself only zeroes it.
        const auto& x86 = ins->detail->x86;
        const unsigned id = ins->id;
        const bool zeroes = (id == X86_INS_PXOR || id == X86_INS_XORPS || id == X86_INS_XORPD ||
                             id == X86_INS_VPXOR || id == X86_INS_VXORPS || id == X86_INS_VXORPD) &&
                            x86.op_count >= 2 && x86.operands[x86.op_count - 1].type == X86_OP_REG &&
                            x86.operands[x86.op_count - 2].type == X86_OP_REG &&
                            x86.operands[x86.op_count - 1].reg == x86.operands[x86.op_count - 2].reg;
        for (unsigned i = 0; i < nr && !zeroes; ++i) {
            const int xmm = xmm_index(reads[i]);
            if (xmm >= 0 && (unloaded & (1u << xmm))) fail("undeclared vector read");
        }
        for (unsigned i = 0; i < nw; ++i) {
            const int xmm = xmm_index(writes[i]);
            if (xmm >= 0) unloaded &= ~(1u << xmm);
            const unsigned r = writes[i];
            if (r == X86_REG_EFLAGS && effects.clobbers_flags) continue;
            if (r >= X86_REG_XMM0 && r <= X86_REG_XMM15 && (xmms & (1u << (r - X86_REG_XMM0)))) continue;
            // Fail closed on any register form outside the converted bodies.
            const int gpr = gpr_index(r);
            if (gpr >= 0 && (gprs & (1u << gpr))) continue;
            const char* name = cs_reg_name(handle, r);
            fail(name ? name : "unknown destination");
        }
    }
    if (arm != Arm::Straight) fail("incomplete U64 conversion");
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
        check_body(inst.arm_pc, begin, effects);
    }
#endif
    return handled;
}
}  // namespace arm64emu
