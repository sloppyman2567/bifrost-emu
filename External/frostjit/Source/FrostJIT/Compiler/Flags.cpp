// Flags.cpp — FrostJIT flag materialization helpers.
//
// split out of FrostJIT.cpp. Holds the
// clobber_flags() and materialize_flags_to_pstate() methods, which
// manage the lazy materialization of guest NZCV flags from host RFLAGS
// to cpu.pstate. These are called by compile_ir_inst (in FrostJIT.cpp
// and Dispatch.cpp) before any instruction that would clobber
// RFLAGS or at block exits.
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include <cstdint>
#include <cstring>
namespace arm64emu {
// EQ/NE, CS/CC, MI/PL and VS/VC test one bit of the stored LAHF/SETO
// image. Its carry bit is the inverse of ARM C. A live producer instead
// needs its own flag convention, including raw FP compare flags.
uint32_t FrostJIT::stored_flag_mask(uint8_t cond, bool& true_if_set) const {
    if (flags_in_host_ || cond >= 10) return 0;
    // HI requires both stored bits clear. LS accepts either bit set.
    if (cond >= 8) {
        true_if_set = cond == 9;
        return kHostC | kHostZ;
    }
    constexpr uint32_t masks[] = {kHostZ, kHostC, kHostN, kHostV};
    true_if_set = ((cond & 1) == 0) != ((cond >> 1) == 1);
    return masks[cond >> 1];
}

// ── clobber_flags ───────────────────────────────────────────────────────
// If the host RFLAGS currently hold valid guest NZCV (flags_in_host_),
// materialize them to cpu.pstate BEFORE a flag-clobbering instruction
// overwrites them. Without this, any ALU op after ADDS/SUBS/TST would
// lose the flags, causing wrong branch decisions downstream.
void FrostJIT::clobber_flags(bool dead, bool preserve_gprs) {
    if (fp_select_open()) close_fp_select();
    if (flags_in_host_) {
        dead = dead || host_flags_match_pstate() || nzcv_flags_dead_ahead();
        // The NZCV pack uses only RAX, saved when mapped or reserved. Allocator-safe
        // callers need no eviction. Other callers can use all three fixed
        // scratch registers afterwards, or hold an untracked value in RAX.
        constexpr uint16_t scratch = (1u << RAX) | (1u << RCX) | (1u << RDX);
        if (!preserve_gprs) {
            flush_dirty_host_regs(scratch);
            flush_scratch_host_regs(scratch);
        }
        const bool keep_rax = !preserve_gprs || rax_holds_next_pc_ || reg_vreg_[RAX] >= 0 ||
                              (unavailable_gprs() & (1u << RAX));
        if (!dead) {
            const int known = cur_insts_ ? known_nzcv(*cur_insts_, nzcv_scan_ok_ ? cur_op_index_ : cur_insts_->size()) : -1;
            if (known >= 0) emit_store_nzcv_image(known);
            else emit_materialize_flags(flags_from_sub_, keep_rax);
        }
        flags_in_host_ = false;
        if (!preserve_gprs) invalidate_host_regs(scratch);
    }
}
// CFINV, AXFLAG and XAFLAG on the image in memory (N15 Z14 V0, and bit 8 = NOT C).
void FrostJIT::emit_flag_op(SystemOp op) {
    if (op == SystemOp::CFINV) {
        emit_byte(0x81); emit_modrm_disp(6, CPU_REG, NZCV_OFF); emit_u32(kHostC);  // xor dword [nzcv], C
        return;
    }
    flush_invalidate_host_regs((1u << RAX) | (1u << RCX));
    if (op == SystemOp::AXFLAG) {
        // N = 0, Z = Z | V, C = C & !V, V = 0: V sets both Z and NOT C.
        emit_load32(RAX, CPU_REG, NZCV_OFF);
        emit_byte(0x89); emit_byte(0xC1);                                   // mov ecx, eax
        emit_byte(0x83); emit_byte(0xE1); emit_byte(kHostV);                // and ecx, V
        emit_byte(0x69); emit_byte(0xC9); emit_u32(kHostZ | kHostC);        // imul ecx, ecx, Z|C
        emit_byte(0x25); emit_u32(kHostZ | kHostC);                         // and eax, Z|C
        emit_byte(0x09); emit_byte(0xC8);                                   // or eax, ecx
    } else {
        // N = !C & !Z, Z = Z & C, C = C | Z, V = !C & Z: a table of four 16-bit images, indexed by Z:NOT C. The
        // multiply and shift put NOT C at bit 4 and Z at bit 5; Z's other product (bit 10) is outside SHR's count.
        constexpr uint64_t images = uint64_t(kHostN | kHostC) << 16 | uint64_t(kHostZ) << 32 | uint64_t(kHostV) << 48;
        emit_load32(RCX, CPU_REG, NZCV_OFF);
        emit_byte(0x81); emit_byte(0xE1); emit_u32(kHostZ | kHostC);        // and ecx, Z|C
        emit_byte(0x69); emit_byte(0xC9); emit_u32(0x84);                   // imul ecx, ecx, 0x84
        emit_byte(0xC1); emit_byte(0xE9); emit_byte(11);                    // shr ecx, 11
        emit_mov_imm64(RAX, images);
        emit_byte(0x48); emit_byte(0xD3); emit_byte(0xE8);                  // shr rax, cl
    }
    emit_store32(CPU_REG, NZCV_OFF, RAX);
}
// ── NZCV left out of memory ─────────────────────────────────────────────
// A guarded access needs NZCV in memory only for its fault exit, and the gate compare overwrites RFLAGS, so clobber_flags used to pack
// the flags before every access while they were live. Between here and the next full flag setter (ADDS, SUBS, TST) of the block, if
// nothing else can see NZCV, the pack is dead (no guarded access in between) or can move into the fault exits: they recompute the flags
// from the setter's inputs, guest registers or constants that nothing writes before the last such access (nzcv_lazy_). The window
// holds only the ops nzcv_lazy_safe_op allows, so no exit, call or interpreter step runs while the flags are out of memory; anything
// else that gets compiled meanwhile stores them first (resolve_nzcv_lazy).
// The branch that ends a loop can close the window instead of a setter: it compares again (late_nzcv_, emit_late_flags).
bool FrostJIT::nzcv_lazy_safe_op(const IRInst& inst) {
    return has_trait(inst.op, kInline) && op_info(inst.op).nzcv == NzcvUse::Keeps;
}

// The stored image of a compare's or test's NZCV if its result is zero (or is not), or -1 if that leaves a flag open. Equal operands
// give Z and C; a test clears C and V, and N too if its mask leaves out the sign.
int FrostJIT::nzcv_image_if(const std::vector<IRInst>& insts, size_t setter, bool zero) {
    const IRInst& x = insts[setter];
    if (zero) {
        if (x.op == IROp::SUBS) return static_cast<int>(host_from_arm_nzcv(0x60000000));
        return x.op == IROp::TST ? static_cast<int>(host_from_arm_nzcv(0x40000000)) : -1;
    }
    if (x.op != IROp::TST || x.src2 <= 32) return -1;
    for (size_t k = setter; k-- > 0;) {
        if (insts[k].op == IROp::IMM && insts[k].dest == x.src2)
            return insts[k].imm_value() >> (x.tst_params().sf ? 63 : 31) & 1 ? -1 : static_cast<int>(host_from_arm_nzcv(0));
        if (insts[k].dest == x.src2 && insts[k].op != IROp::STORE_REG) return -1;
    }
    return -1;
}
// NZCV at op `at`, as its stored image, if a B.EQ or B.NE that stays in the block since the setter has settled every flag; else -1.
// `zero` is what the caller knows itself: 1 or 0 on a side of such a branch at `at`, -1 for nothing.
int FrostJIT::known_nzcv(const std::vector<IRInst>& insts, size_t at, int zero) {
    for (size_t s = at; s-- > 0;) {
        const IRInst& x = insts[s];
        if (x.writes_nzcv()) return zero < 0 ? -1 : nzcv_image_if(insts, s, zero != 0);
        if (x.op == IROp::BRCOND && x.aux == 1) {
            const uint8_t cond = x.brcond_params().cond;
            if (zero < 0 && cond < 2) zero = cond;  // past a B.NE (1) the result was zero, past a B.EQ (0) it was not
        } else if (x.op == IROp::BRCOND_SKIP || op_info(x.op).kind == OpKind::Call) {
            return -1;
        }
    }
    return -1;
}
void FrostJIT::emit_store_nzcv_image(int image) {
    emit_byte(0xC7); emit_modrm_disp(0, CPU_REG, NZCV_OFF);  // mov dword [nzcv], imm32
    emit_u32(static_cast<uint32_t>(image));
}

// The flags in RFLAGS at op `at` come from the nearest ADDS/SUBS/TST before it (flags_in_host_ and not loaded from memory): how to
// compute them again from guest registers and constants, valid as long as none of those registers is written.
bool FrostJIT::nzcv_recipe(const std::vector<IRInst>& insts, size_t at, NzcvRecompute& r) const {
    if (const int known = known_nzcv(insts, at); known >= 0) {
        r = NzcvRecompute{};
        r.kind = 3;
        r.a_imm = known;
        return true;
    }
    size_t s = at;
    while (s-- > 0) {
        const IRInst& x = insts[s];
        if (x.op == IROp::ADDS || x.op == IROp::SUBS || x.op == IROp::TST) break;
        // Ops that leave NZCV alone: the straight-line ones, and readers that go on in the block.
        const bool reader = x.op == IROp::CSEL ||
            ((x.op == IROp::BRCOND || x.op == IROp::BRCOND_ZERO || x.op == IROp::BRCOND_BIT) && x.aux == 1);
        if (!nzcv_lazy_safe_op(x) && !reader && !nzcv_window_vector(x)) return false;
        if (s == 0) return false;
    }
    if (s >= at) return false;
    const IRInst& setter = insts[s];
    r = NzcvRecompute{};
    if (setter.op == IROp::TST) { r.kind = 2; r.w64 = setter.tst_params().sf; }
    else { r.kind = setter.op == IROp::SUBS ? 0 : 1; r.w64 = setter.addsub_params().bits == 64; }
    auto writes = [](const IRInst& x, int g) {
        return (x.op == IROp::STORE_REG && x.dest == g) || (x.writes_gpr_directly() && x.dest == g);
    };
    // Which guest register (or constant) holds operand v at the setter: the nearest LOAD_REG or STORE_REG that ties v to a register,
    // with no write to that register between it and the setter.
    auto source = [&](uint16_t v, int8_t& reg, int64_t& imm) {
        if (v == 32) { reg = -1; imm = 0; return true; }  // XZR
        if (v <= 32) return false;                          // a register vreg itself: not produced by the translator
        for (size_t k = s; k-- > 0;) {
            const IRInst& x = insts[k];
            int g = -1;
            if (x.op == IROp::IMM && x.dest == v) { reg = -1; imm = static_cast<int64_t>(x.imm_value()); return true; }
            if (x.op == IROp::LOAD_REG && x.dest == v) g = x.src1;
            else if (x.op == IROp::STORE_REG && x.src1 == v) g = x.dest;
            else if (x.dest == v) return false;  // computed: no register holds it
            if (g < 0) continue;
            if (g > 30) return false;
            for (size_t m = k + 1; m < s; ++m) if (writes(insts[m], g)) return false;
            reg = static_cast<int8_t>(g);
            return true;
        }
        return false;
    };
    if (!source(setter.src1, r.a, r.a_imm) || !source(setter.src2, r.b, r.b_imm)) return false;
    // An in-place ADDS/SUBS by a constant can be undone on the fault
    // path from its committed result, modulo the guest width. For a
    // register source a_imm is otherwise zero. Accept only the direct
    // writeback of this setter; any later write still invalidates it.
    size_t begin = s + 1;
    if (r.a >= 0 && r.b < 0 && r.kind != 2 && r.b_imm > 0 && r.b_imm <= INT32_MAX &&
        begin < at && insts[begin].op == IROp::STORE_REG &&
        insts[begin].dest == r.a && insts[begin].src1 == setter.dest && setter.dest > 32) {
        r.a_imm = r.kind == 0 ? r.b_imm : -r.b_imm;
        ++begin;
    }
    // Nothing between the setter and here writes them either.
    for (size_t m = begin; m < at; ++m)
        if ((r.a >= 0 && writes(insts[m], r.a)) || (r.b >= 0 && writes(insts[m], r.b))) return false;
    return true;
}

// Vector code between a setter and a reader: it can't write NZCV, and what of it can leave the block (a fault, an interpreter step)
// stores NZCV first (emit_memory_fault_exit, emit_pending_nzcv).
bool FrostJIT::nzcv_window_vector(const IRInst& inst) const {
    if (inst.op == IROp::SIMD_LD16 || inst.op == IROp::SIMD_ST16) return guards_vector_access(inst);
    const OpInfo& info = op_info(inst.op);
    return info.kind == OpKind::Vector && info.nzcv == NzcvUse::Keeps && !(info.traits & (kAnyGpr | kFaults));
}

bool FrostJIT::nzcv_flags_dead_ahead() {
    if (!nzcv_scan_ok_ || !cur_insts_ || !defer_guards_ || nzcv_lazy_.active) return false;
    if (late_nzcv_.active && cur_op_index_ > late_from_) {  // only the loop's branch reads them, and it compares again
        nzcv_lazy_ = late_nzcv_;
        nzcv_lazy_until_ = cur_insts_->size() - 1;
        return true;
    }
    const std::vector<IRInst>& insts = *cur_insts_;
    const size_t at = cur_op_index_;
    NzcvRecompute r;
    bool have = false, tried = false, wrote = false;
    size_t last_site = SIZE_MAX;
    for (size_t i = at; i < insts.size(); ++i) {
        const IRInst& x = insts[i];
        if (x.op == IROp::ADDS || x.op == IROp::SUBS || x.op == IROp::TST) {
            if (last_site == SIZE_MAX) return true;  // nothing between can see NZCV: the pack is dead
            nzcv_lazy_ = r;
            nzcv_lazy_.active = true;
            nzcv_lazy_until_ = last_site;
            return true;
        }
        if (!nzcv_lazy_safe_op(x)) return false;
        if (x.op == IROp::LOAD_MEM || x.op == IROp::STORE_MEM) {
            // A cached block may omit a dead pack between pure operations.
            // Keep all memory guards and their shifted proof on the eager path.
            if (recording_) return false;
            // Check through the first fault site: an op that clobbers host flags
            // can also overwrite a setter input before the access.
            if (!tried) { tried = true; have = nzcv_recipe(insts, i, r); }
            if (!have || wrote) return false;  // its fault exit could not recompute the flags
            last_site = i;
        }
        // An access faults before its result is written: a write by this op counts from the next one.
        if (have && ((x.op == IROp::STORE_REG && (x.dest == r.a || x.dest == r.b)) ||
                     (x.writes_gpr_directly() && (x.dest == r.a || x.dest == r.b))))
            wrote = true;
    }
    return false;  // the block ends first: its exit stores the flags
}

// Into RFLAGS the way the setter left them (cmp, add into a scratch, or test, in its width), then emit_materialize_flags. From memory
// in a fault exit, where every guest register is in cpu.regs; inline (resolve_nzcv_lazy) a register the allocator holds outside
// RAX/RCX/RDX is read there, the others from cpu.regs (those three were flushed).
void FrostJIT::emit_nzcv_recompute(bool from_memory) {
    if (from_memory) core_->nzcv_recompute_exits.fetch_add(1, std::memory_order_relaxed);
    if (nzcv_lazy_.kind == 3) { emit_store_nzcv_image(static_cast<int>(nzcv_lazy_.a_imm)); return; }
    emit_nzcv_compare(from_memory);
    emit_materialize_flags(nzcv_lazy_.kind == 0, false);
}
void FrostJIT::emit_nzcv_compare(bool from_memory) {
    const NzcvRecompute& r = nzcv_lazy_;
    auto home = [&](int g) {
        if (from_memory || g < 0) return -1;
        const int h = vreg_home_[g];
        return (h < 0 || h == RAX || h == RCX || h == RDX) ? -1 : h;
    };
    if (r.a < 0) emit_mov_imm64(RAX, static_cast<uint64_t>(r.a_imm));
    else if (const int h = home(r.a); h >= 0) emit_mov_reg(RAX, h);
    else emit_load(RAX, CPU_REG, reg_off(r.a));
    if (r.a >= 0 && r.a_imm) {
        // lea rax,[rax + disp32]; the following 32-bit operation ignores
        // the high half when the original setter wrote Wn.
        emit_byte(0x48); emit_byte(0x8D); emit_byte(0x80); emit_u32(static_cast<uint32_t>(r.a_imm));
    }
    static constexpr uint8_t kRegOp[3] = {0x3B, 0x03, 0x85};  // cmp r, r/m; add r, r/m; test r/m, r
    static constexpr uint8_t kImmExt[3] = {7, 0, 0};          // 81 /7 cmp, 81 /0 add, F7 /0 test
    const bool imm_fits = r.b < 0 && (!r.w64 || r.b_imm == static_cast<int64_t>(static_cast<int32_t>(r.b_imm)));
    if (r.b < 0 && imm_fits) {
        if (r.w64) emit_byte(0x48);
        emit_byte(r.kind == 2 ? 0xF7 : 0x81);
        emit_byte(modrm(3, kImmExt[r.kind], RAX));
        emit_u32(static_cast<uint32_t>(r.b_imm));
    } else if (r.b < 0) {
        emit_mov_imm64(RCX, static_cast<uint64_t>(r.b_imm));
        if (r.w64) emit_byte(0x48);
        emit_byte(kRegOp[r.kind]);
        emit_byte(modrm(3, RAX, RCX));
    } else if (const int h = home(r.b); h >= 0) {
        if (const uint8_t px = rex(r.w64, false, false, h >= 8); px != 0x40) emit_byte(px);
        emit_byte(kRegOp[r.kind]);
        emit_byte(modrm(3, RAX, h & 7));
    } else {
        if (r.w64) emit_byte(0x48);
        emit_byte(kRegOp[r.kind]);
        emit_modrm_disp(RAX, CPU_REG, reg_off(r.b));
    }
}

// The head of a loop has the flags of the pass before (loop_nzcv_), the rest those of the setter in front of it.
const FrostJIT::NzcvRecompute* FrostJIT::pending_nzcv() const {
    if (nzcv_lazy_.active) return &nzcv_lazy_;
    return loop_nzcv_.active && cur_op_index_ < loop_nzcv_head_ ? &loop_nzcv_ : nullptr;
}

void FrostJIT::emit_pending_nzcv() {
    const NzcvRecompute* const pending = pending_nzcv();
    if (!pending) return;
    const NzcvRecompute r = *pending;
    if (r.kind == 3) { emit_store_nzcv_image(static_cast<int>(r.a_imm)); return; }
    emit_push(RAX);
    emit_push(RCX);
    size_t first_pass = 0;
    if (r.moving >= 0) {  // as in emit_memory_fault_exit: equal on a loop's first pass, when memory has the flags
        const int pin = arch_pin_[r.moving];
        emit_byte(rex(true, pin >= 8, false, false));
        emit_byte(0x39); emit_modrm_disp(pin & 7, CPU_REG, reg_off(r.moving));
        first_pass = emit_jcc_rel32_placeholder(4);
    }
    // Both inputs from where the allocator has them, the second one first. What RCX held is at [rsp] then.
    if (r.b < 0) emit_mov_imm64(RCX, static_cast<uint64_t>(r.b_imm));
    else if (const int h = vreg_home_[r.b]; h < 0) emit_load(RCX, CPU_REG, reg_off(r.b));
    else if (h != RCX) emit_mov_reg(RCX, h);
    if (r.a < 0) emit_mov_imm64(RAX, static_cast<uint64_t>(r.a_imm));
    else if (const int h = vreg_home_[r.a]; h < 0) emit_load(RAX, CPU_REG, reg_off(r.a));
    else if (h == RCX) emit_load(RAX, RSP, 0);
    else if (h != RAX) emit_mov_reg(RAX, h);
    if (r.a >= 0 && r.a_imm) {
        emit_byte(0x48); emit_byte(0x8D); emit_byte(0x80); emit_u32(static_cast<uint32_t>(r.a_imm));  // lea rax, [rax + disp32]
    }
    static constexpr uint8_t kRegOp[3] = {0x3B, 0x03, 0x85};  // cmp, add, test
    if (r.w64) emit_byte(0x48);
    emit_byte(kRegOp[r.kind]); emit_byte(modrm(3, RAX, RCX));
    emit_materialize_flags(r.kind == 0, false);
    if (first_pass) patch_jcc_rel32(first_pass, static_cast<int32_t>(code_buf_used_ - (first_pass + 6)));
    emit_pop(RCX);
    emit_pop(RAX);
}

// The setter's comparison once more, for the branch that ends the loop, with the registers the loop has anyway where it can. After a SUBS
// of a constant into its own source a B.NE back to the head needs only to know whether the result is zero: the way out then has
// known flags, and the next pass recomputes its own.
void FrostJIT::emit_late_flags(uint8_t cond) {
    const NzcvRecompute r = nzcv_lazy_;
    const int a = r.a < 0 ? -1 : vreg_home_[r.a], b = r.b < 0 ? -1 : vreg_home_[r.b];
    const auto with = [&](uint8_t opcode, int reg, int rm) {
        if (const uint8_t prefix = rex(r.w64, reg >= 8, false, rm >= 8); prefix != 0x40) emit_byte(prefix);
        emit_byte(opcode); emit_byte(modrm(3, reg & 7, rm & 7));
    };
    if (r.kind == 0 && a >= 0 && r.a_imm && cond == 1 && selfloop_pins_in_place()) {
        with(0x85, a, a);                          // test a, a
    } else if (r.kind != 1 && a >= 0 && !r.a_imm && b >= 0) {
        with(r.kind ? 0x85 : 0x39, b, a);          // test or cmp a, b
    } else if (!r.kind && a >= 0 && !r.a_imm && r.b < 0 && r.b_imm == static_cast<int8_t>(r.b_imm)) {
        with(0x83, 7, a); emit_byte(static_cast<uint8_t>(r.b_imm));  // cmp a, imm8
    } else {
        constexpr uint16_t scratch = (1u << RAX) | (1u << RCX) | (1u << RDX);
        flush_dirty_host_regs(scratch);
        flush_scratch_host_regs(scratch);
        emit_nzcv_compare(false);
        invalidate_host_regs(scratch);
    }
    flags_in_host_ = true;
    flags_match_pstate_ = false;
    flags_from_sub_ = r.kind == 0;
    nzcv_lazy_.active = false;
}

void FrostJIT::resolve_nzcv_lazy() {
    if (!nzcv_lazy_.active) return;
    constexpr uint16_t FLAGS3 = (1u << RAX) | (1u << RCX) | (1u << RDX);
    flush_dirty_host_regs(FLAGS3);
    flush_scratch_host_regs(FLAGS3);
    emit_nzcv_recompute(false);
    invalidate_host_regs(FLAGS3);
    nzcv_lazy_.active = false;
}

// Materialize host flags to pstate. Preserve RFLAGS when a later instruction
// still consumes them; BRCOND has already consumed its condition and opts out.
// Its exits load RAX with the next PC right after, so RAX, flushed here, is not
// saved around the pack either. Both branch exits still commit guest NZCV. No-op if flags aren't
// currently in host. Does NOT clear flags_in_host_ — the caller manages that,
// since BRCOND emits this on both paths before clearing flags_in_host_ at the
// end. `known` is NZCV's image where this exit knows it (known_nzcv): one store, and only RAX is flushed.
void FrostJIT::materialize_flags_to_pstate(bool preserve_flags, bool dead, int known) {
    if (!flags_in_host_) return;
    dead = dead || host_flags_match_pstate();
    if (known >= 0) {
        flush_dirty_host_regs(1u << RAX);
        flush_scratch_host_regs(1u << RAX);
        if (!dead) emit_store_nzcv_image(known);
        invalidate_host_regs(1u << RAX);
        return;
    }
    constexpr uint16_t FLAGS3 = (1u << RAX) | (1u << RCX) | (1u << RDX);
    if (!dead && preserve_flags) emit_pushfq();
    flush_dirty_host_regs(FLAGS3);
    flush_scratch_host_regs(FLAGS3);
    if (!dead) emit_materialize_flags(flags_from_sub_, preserve_flags);
    if (!dead && preserve_flags) emit_popfq();
    invalidate_host_regs(FLAGS3);
}

// ucomiss/ucomisd a, b leave: greater CF=0 ZF=0, less CF=1 ZF=0, equal ZF=1, unordered CF=ZF=PF=1 (SF=OF=0 always). Read
// as the ARM outcome of fcmp a, b (greater N=0 Z=0 C=1 V=0, less N=1, equal Z=1 C=1, unordered C=1 V=1), every condition
// but EQ/NE is one jcc on those flags, with the operands swapped (ucomis b, a) where the plain order would need two:
//   a, b order:   GE jae, LT jb, GT ja, LE jbe, VS jp, VC jnp
//   b, a order:   HI jb, LS jae, MI ja, PL jbe, CS jbe, CC ja
// EQ is ZF and not PF, NE is not ZF or PF (unordered sets ZF too): the cc is the ZF half, je/jne, and the branch
// adds a jp (BRCOND: `jp over; je` for EQ, `jp taken; jne taken` for NE). The operand order does not matter there.
bool FrostJIT::fp_raw_flags_cc(uint8_t arm_cond, bool& swapped, uint8_t& cc) {
    swapped = false;
    switch (arm_cond & 0xF) {
        case 0x0: cc = 0x4; return true;                  // EQ (with the parity jump)
        case 0x1: cc = 0x5; return true;                  // NE (with the parity jump)
        case 0xA: cc = 0x3; return true;                  // GE
        case 0xB: cc = 0x2; return true;                  // LT
        case 0xC: cc = 0x7; return true;                  // GT
        case 0xD: cc = 0x6; return true;                  // LE
        case 0x6: cc = 0xA; return true;                  // VS
        case 0x7: cc = 0xB; return true;                  // VC
        case 0x8: swapped = true; cc = 0x2; return true;  // HI
        case 0x9: swapped = true; cc = 0x3; return true;  // LS
        case 0x4: swapped = true; cc = 0x7; return true;  // MI
        case 0x5: swapped = true; cc = 0x6; return true;  // PL
        case 0x2: swapped = true; cc = 0x6; return true;  // CS
        case 0x3: swapped = true; cc = 0x7; return true;  // CC
        default: return false;
    }
}
// Two small integers whose `cmp` leaves the flags a subtraction would give for each ARM outcome (SF=N, ZF=Z, CF=!C,
// OF=V): greater 1-0, equal 0-0, less 0-1, unordered 0x80000000-1 (signed overflow). mov and cmov keep the ucomis flags.
// In the swapped order (ucomis b, a) "greater" is CF=1 and "less" is CF=0 and ZF=0.
void FrostJIT::emit_fp_raw_flags_to_sub(bool swapped) {
    emit_mov_imm32_zext(RAX, 0);
    emit_byte(0x0F); emit_byte(swapped ? 0x92 : 0x97); emit_byte(0xC0);   // setb al (swapped) / seta al
    emit_mov_imm32_zext(RCX, 0);
    emit_byte(0x0F); emit_byte(swapped ? 0x97 : 0x92); emit_byte(0xC1);   // seta cl (swapped) / setb cl
    if (swapped) {
        emit_mov_imm32_zext(RDX, 1);
        emit_byte(0x0F); emit_byte(0x4A); emit_byte(0xCA);                // cmovp ecx, edx: unordered b = 1
    }
    emit_mov_imm32_zext(RDX, 0x80000000);
    emit_byte(0x0F); emit_byte(0x4A); emit_byte(0xC2);                    // cmovp eax, edx: unordered a = INT_MIN
    emit_byte(0x39); emit_byte(0xC8);                                     // cmp eax, ecx
}
void FrostJIT::materialize_fp_raw_flags_to_pstate(bool dead) {
    constexpr uint16_t FLAGS3 = (1u << RAX) | (1u << RCX) | (1u << RDX);
    flush_dirty_host_regs(FLAGS3);
    flush_scratch_host_regs(FLAGS3);
    if (!dead) {
        emit_fp_raw_flags_to_sub(fp_raw_swapped_);
        emit_materialize_flags(true, false);
    }
    invalidate_host_regs(FLAGS3);
}

bool FrostJIT::exit_flags_dead(uint64_t pc) {
    if (!flag_scan_active_ || !window_base_ || !guest_memory_) return false;
    for (const auto& dep : flag_deps_scratch_)
        if (dep.pc == pc) return true;  // only dead verdicts are recorded
    // Read the words directly, only from pages that are plainly mapped and
    // executable: this is a prediction about code that may never run, so it
    // must not populate a missing page or raise a fault.
    constexpr int kWords = jit_analysis::kNzcvScanWords;
    constexpr uint64_t kBytes = kWords * 4;
    const uint64_t window = guest_memory_->window_size();
    const uint64_t at = fetch_address(pc);  // the shifted proof compile reads the real words
    if ((at & 3) || at > window || kBytes > window - at) return false;
    const auto* flags = guest_memory_->direct_page_flags();
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    for (uint64_t p = at / Memory::PAGE_SIZE; p <= (at + kBytes - 1) / Memory::PAGE_SIZE; ++p) {
        const uint8_t f = flags[p].load(std::memory_order_acquire);
        if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return false;
    }
    uint32_t words[kWords];
    if (!read_code(at, words, sizeof words)) return false;
    const int used = jit_analysis::nzcv_dead_prefix(words);
    if (!used) return false;
    flag_deps_scratch_.push_back({pc, std::vector<uint32_t>(words, words + used)});
    flag_store_skipped_ = true;
    return true;
}
// A growth hint only: the words it reads are translated (and recorded) only if
// the block grows, and a block that does not grow depends on none of them.
// Like exit_flags_dead it reads plainly mapped executable pages directly, so a
// prediction never populates a missing page or raises a fault.
int FrostJIT::selfloop_extent(uint64_t start_pc, uint64_t pc, int count, int limit) {
    if (!window_base_ || !guest_memory_ || count >= limit) return 0;
    scan_words_.clear();
    const uint64_t window = guest_memory_->window_size();
    const auto* flags = guest_memory_->direct_page_flags();
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    for (int n = count; n < limit; ++n, pc += 4) {
        const uint64_t at = fetch_address(pc);
        if ((at & 3) || at > window - 4) return 0;
        const uint8_t f = flags[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
        if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return 0;
        uint32_t word;
        if (!read_code(at, &word, sizeof word)) return 0;
        DecodedInst d;
        if (!decode(d, word)) return 0;
        scan_words_.push_back(word);
        switch (d.cls) {
            case InstClass::B: case InstClass::Bcond: case InstClass::CBZ: case InstClass::CBNZ:
            case InstClass::TBZ: case InstClass::TBNZ:
                return pc + static_cast<uint64_t>(d.imm) == start_pc && jit_analysis::runs_natively(scan_words_) ? n + 1 : 0;
            case InstClass::BL: case InstClass::BLR: case InstClass::BR: case InstClass::RET:
            case InstClass::SVC: case InstClass::BRK: case InstClass::UNKNOWN:
                return 0;
            default:
                break;
        }
    }
    return 0;
}
// A hint in the same way: it decides only where a Carry translation goes on, and the words it reads become part of a block only
// if they are then translated. It walks the path a Carry translation takes: an unconditional jump is taken, and a backward
// conditional branch that goes elsewhere ends the path, as it ends a block, and so does code that can't be read past the target's
// first word (the target itself must be readable). A forward conditional branch refuses the tail: its
// copy would share the branch's follow decision with the blocks that already hold it, though it is reached another way here
// (bench_sort: a flip measured in one copy made the loop in another leave at every pass).
int FrostJIT::jump_tail_length(uint64_t from, uint64_t start, int limit) {
    if (!window_base_ || !guest_memory_) return -1;
    const uint64_t window = guest_memory_->window_size();
    const auto* flags = guest_memory_->direct_page_flags();
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    uint64_t pc = from;
    for (int n = 0; n < limit; ++n) {
        const uint64_t at = fetch_address(pc);
        if ((at & 3) || at > window - 4) return n ? n : -1;
        const uint8_t f = flags[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
        if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return n ? n : -1;
        uint32_t word;
        if (!read_code(at, &word, sizeof word)) return n ? n : -1;
        DecodedInst d;
        if (!decode(d, word)) return n ? n : -1;
        const uint64_t target = pc + static_cast<uint64_t>(d.imm);
        switch (d.cls) {
            case InstClass::Bcond: case InstClass::CBZ: case InstClass::CBNZ: case InstClass::TBZ: case InstClass::TBNZ:
                return d.imm <= 0 && target != from && target != start ? n + 1 : -1;
            case InstClass::B:
                if (target == from || target == start) return -1;
                pc = target;
                break;
            case InstClass::BL: case InstClass::BLR: case InstClass::BR: case InstClass::RET:
            case InstClass::SVC: case InstClass::BRK: case InstClass::UNKNOWN:
                return n + 1;
            default:
                pc += 4;
                break;
        }
    }
    return -1;
}
// ── Block chaining helpers ──────────────────────────────────────────────
// Patch a block's 5-byte chain slot (originally `ret` + 4 NOPs) in place
// to `jmp rel32` → target_fn. x86 is icache-coherent, so no explicit
// cache flush is needed, but we emit a memory barrier to ensure the
// patched bytes are visible to any in-flight execution on the same core.
} // namespace arm64emu
