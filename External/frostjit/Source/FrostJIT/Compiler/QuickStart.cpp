// QuickStart.cpp — a new block's first translation without IR or optimizer (on by default, BIFROST_QUICK_START=0 turns it off).
//
// Most code of a starting program runs a few times, and then translating it costs more than running it. This goes from the decoded
// instructions straight to x86. The block counts its entries like a Lean block, and after BIFROST_CARRY_AFTER of them the usual stages
// translate it again with Carry (carry_promote).
//
// Registers only save loads: guest state in CPU is complete wherever the block can be left. So a fault exit needs no more than the
// instruction's index, and every edge is the plain one, without passed registers. A result that a later instruction overwrites before
// any such place is not stored (find_dead_stores), unless its register is needed for something else first (claim).
// Memory accesses have the same checks as in other blocks (compile_guarded_mem); one that fails them is run by the interpreter, which
// then leaves the block.
//
// An instruction that covers() does not know ends the block in front of it. When it is the first one, compile_quick declines and the
// usual stages take the block.
//
// The count is a 32-bit word behind the code buffer, one for every kQuickGranule bytes of code: a block's is the one its first byte
// belongs to. It is reused with the code, so nothing keeps track of it. A second word counts how often the forward branch that ends the
// block was taken, so that Carry knows which side to follow before its first translation (learn_quick_branches_locked). With regions on it
// also counts backward branches, and a block that ends in an indirect branch votes on its usual target.
//
// Every way out that is not chained goes through the block's tail: a call of a shared stub (emit_quick_stubs) with the block's pc behind
// it as data. EAX says what is wanted: the low two bits a QuickExit, the rest the distance from the block's pc.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockBuild.hpp"
#include "FrostJIT/IR/Builder.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "Generated/SIMDTable.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
namespace arm64emu {
extern "C" void jit_carry_promote(FrostJIT* jit, int32_t* budget, uint64_t pc);
enum QuickExit : uint8_t { kQuickLeave, kQuickFault, kQuickPromote, kQuickSyscall };
class FrostJIT::QuickCompiler {
public:
    QuickCompiler(FrostJIT& j, BlockBuild& b) : jit(j), build(b), start(b.start_pc) {}
    bool run();

private:
    static constexpr int kMaxInsts = 64, kZero = 32;  // guest ids: 0-30, 31 = SP, 32 = XZR
    static constexpr int kPool[9] = {RSI, RDI, R8, R9, R11, R12, R13, R14, R15};
    FrostJIT& jit;
    BlockBuild& build;
    const uint64_t start;
    uint8_t* c = nullptr;
    // Only the first `count` exist: decode_block makes each as it needs it, since clearing them all costs more than most blocks.
    struct Insts {
        alignas(DecodedInst) unsigned char bytes[kMaxInsts * sizeof(DecodedInst)];
        DecodedInst& operator[](int i) { return reinterpret_cast<DecodedInst*>(bytes)[i]; }
        const DecodedInst& operator[](int i) const { return reinterpret_cast<const DecodedInst*>(bytes)[i]; }
    } insts;
    static_assert(std::is_trivially_destructible_v<DecodedInst>);
    bool flags_needed[kMaxInsts];   // NZCV has to be in CPU after it
    bool flags_carried[kMaxInsts];  // ... or only in RFLAGS, for the instructions right behind it
    bool store_needed[kMaxInsts];   // its integer result has to be in CPU
    int count = 0, at = 0;
    int8_t host_of[33];   // guest id -> host register, -1
    int8_t guest_in[16];  // host register -> guest id, -1
    uint16_t held = 0;    // host registers this instruction uses
    int next = 0;
    uint64_t dirty = 0;   // guest ids whose value is only in their host register
    uint8_t* tail_jump = nullptr;  // a short jump of an exit to the tail
    bool host_flags = false;  // RFLAGS hold NZCV as a subtraction leaves it
    bool ended = false;
    int32_t* taken = nullptr;  // the block's word in quick_taken_
    struct Fault { size_t site; uint8_t* jump; uint8_t inst; };  // a way out of instruction `inst`: a jump, or a fault site
    Fault faults[kMaxInsts * 3];
    int n_faults = 0;

    // Bytes.
    void u8(int v) { *c++ = static_cast<uint8_t>(v); }
    void u32(uint32_t v) { std::memcpy(c, &v, 4); c += 4; }
    void u64(uint64_t v) { std::memcpy(c, &v, 8); c += 8; }
    size_t here() const { return static_cast<size_t>(c - jit.code_buf_); }
    void sync() { jit.code_buf_used_ = here(); }
    void resync() { c = jit.code_buf_ + jit.code_buf_used_; }
    void rexb(bool w, int reg, int index, int base, bool force = false) {
        const int r = 0x40 | (w << 3) | ((reg >> 3) << 2) | ((index >> 3) << 1) | (base >> 3);
        if (r != 0x40 || force) u8(r);
    }
    void rr(int op, int reg, int rm, bool w) { rexb(w, reg, 0, rm); u8(op); u8(0xC0 | (reg & 7) << 3 | (rm & 7)); }
    void rr0f(int op, int reg, int rm, bool w, bool force = false) { rexb(w, reg, 0, rm, force); u8(0x0F); u8(op); u8(0xC0 | (reg & 7) << 3 | (rm & 7)); }
    void cpu_operand(int reg, int off) {
        off -= kCpuBias;
        if (off >= -128 && off <= 127) { u8(0x40 | (reg & 7) << 3 | RBX); u8(off); }
        else { u8(0x80 | (reg & 7) << 3 | RBX); u32(static_cast<uint32_t>(off)); }
    }
    void load_cpu(int reg, int off, bool w = true) { rexb(w, reg, 0, 0); u8(0x8B); cpu_operand(reg, off); }
    void store_cpu(int reg, int off, bool w = true) { rexb(w, reg, 0, 0); u8(0x89); cpu_operand(reg, off); }
    void sib_operand(int reg, int base, int index, int scale, int32_t disp) {
        const int mod = disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
        u8(mod << 6 | (reg & 7) << 3 | 4);
        u8(scale << 6 | (index & 7) << 3 | (base & 7));
        if (mod == 1) u8(disp); else if (mod == 2) u32(static_cast<uint32_t>(disp));
    }
    void lea_disp(int d, int base, int32_t disp, bool w) {
        rexb(w, d, 0, base); u8(0x8D);
        if ((base & 7) == 4) { sib_operand(d, base, 4, 0, disp); return; }
        const int mod = disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
        u8(mod << 6 | (d & 7) << 3 | (base & 7));
        if (mod == 1) u8(disp); else if (mod == 2) u32(static_cast<uint32_t>(disp));
    }
    void lea_index(int d, int base, int index, int scale, bool w) { rexb(w, d, index, base); u8(0x8D); sib_operand(d, base, index, scale, 0); }
    void mov(int d, int s, bool w = true) { if (d != s || !w) rr(0x8B, d, s, w); }
    void alu_imm(int kind, int d, int32_t imm, bool w) {
        rexb(w, 0, 0, d);
        const bool small = imm >= -128 && imm <= 127;
        u8(small ? 0x83 : 0x81); u8(0xC0 | kind << 3 | (d & 7));
        if (small) u8(imm); else u32(static_cast<uint32_t>(imm));
    }
    void shift_imm(int kind, int d, int n, bool w) { if (n) { rexb(w, 0, 0, d); u8(0xC1); u8(0xC0 | kind << 3 | (d & 7)); u8(n); } }
    void unary(int kind, int d, bool w) { rexb(w, 0, 0, d); u8(0xF7); u8(0xC0 | kind << 3 | (d & 7)); }
    void constant(int d, uint64_t v) {
        if (v <= 0xFFFFFFFFu) { rexb(false, 0, 0, d); u8(0xB8 | (d & 7)); u32(static_cast<uint32_t>(v)); }
        else if (static_cast<int64_t>(v) == static_cast<int32_t>(v)) { rexb(true, 0, 0, d); u8(0xC7); u8(0xC0 | (d & 7)); u32(static_cast<uint32_t>(v)); }
        else { rexb(true, 0, 0, d); u8(0xB8 | (d & 7)); u64(v); }
    }
    uint8_t* jcc8(int cc) { u8(0x70 | cc); u8(0); return c; }
    uint8_t* jmp8() { u8(0xEB); u8(0); return c; }
    void land8(uint8_t* from) { from[-1] = static_cast<uint8_t>(c - from); }
    void jump_to(size_t target) { u8(0xE9); u32(static_cast<uint32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(here() + 4))); }

    // Guest registers.
    static int xzr(int r) { return r == 31 ? kZero : r; }
    static int slot(int g) { return g == 31 ? SP_OFF : reg_off(g); }
    int claim() {
        for (;;) {
            const int h = kPool[next];
            next = next == 8 ? 0 : next + 1;
            if (held >> h & 1) continue;
            if (const int g = guest_in[h]; g >= 0) {
                if (dirty >> g & 1) store_cpu(h, slot(g));
                forget(g);
            }
            held |= 1u << h;
            return h;
        }
    }
    void forget(int g) { dirty &= ~(uint64_t(1) << g); if (const int h = host_of[g]; h >= 0) { guest_in[h] = -1; host_of[g] = -1; } }
    void bind(int g, int h) { forget(g); host_of[g] = static_cast<int8_t>(h); guest_in[h] = static_cast<int8_t>(g); }
    int use(int g) {
        if (const int h = host_of[g]; h >= 0) { held |= 1u << h; return h; }
        const int h = claim();
        if (g == kZero) zero(h); else load_cpu(h, slot(g));
        bind(g, h);
        return h;
    }
    void zero(int h) { if (host_flags) constant(h, 0); else rr(0x33, h, h, false); }
    bool in_memory(int g) const { return g != kZero && host_of[g] < 0; }
    // Whether one of the next few instructions names `g`, so that a register for it pays. A wrong answer costs a few bytes.
    bool used_soon(int g) const {
        for (int i = at + 1; i < count && i <= at + 6; ++i) {
            const DecodedInst& d = insts[i];
            if (d.rn == g || d.rm == g || d.rt == g || d.rt2 == g) return true;
        }
        return false;
    }
    // d = g, without a register for a value that is in none.
    void fetch(int d, int g, bool w = true) {
        if (in_memory(g) && !used_soon(g)) load_cpu(d, slot(g), w); else mov(d, use(g), w);
    }
    // The register for the result of `g`, holding `from` already.
    int result_from(int g, int from, bool w = true) {
        if (g == from) { const int r = use(g); mov(r, r, w); return r; }
        if (in_memory(from) && !used_soon(from)) { const int r = result(g); load_cpu(r, slot(from), w); return r; }
        const int n = use(from), r = result(g);
        mov(r, n, w);
        return r;
    }
    // op reg, g with the operand in memory when no register has it.
    void op_guest(int op, int reg, int g, bool w) {
        if (in_memory(g)) { rexb(w, reg, 0, 0); u8(op); cpu_operand(reg, slot(g)); } else rr(op, reg, use(g), w);
    }
    // op g, imm in memory.
    void op_memory_imm(int kind, int g, int32_t imm, bool w) {
        const bool small = imm >= -128 && imm <= 127;
        rexb(w, 0, 0, 0); u8(small ? 0x83 : 0x81); cpu_operand(kind, slot(g));
        if (small) u8(imm); else u32(static_cast<uint32_t>(imm));
    }
    // The register for the result of `g`: the one it is in when `in_place` (the operation reads it first), else a new one.
    int result(int g, bool in_place = false) {
        if (in_place && g != kZero) if (const int h = host_of[g]; h >= 0) { held |= 1u << h; return h; }
        const int h = claim();
        if (g != kZero) bind(g, h);
        return h;
    }
    void done(int g) {
        if (g == kZero) return;
        if (!store_needed[at]) { dirty |= uint64_t(1) << g; return; }
        store_cpu(host_of[g], slot(g));
        dirty &= ~(uint64_t(1) << g);
    }

    // Flags.
    static int x86_cond(int cond) {
        static constexpr uint8_t map[14] = {4, 5, 3, 2, 8, 9, 0, 1, 7, 6, 13, 12, 15, 14};
        return map[cond];
    }
    void pack_flags(bool sub) {
        if (!sub) u8(0xF5);
        u8(0x9F); u8(0x0F); u8(0x90); u8(0xC0);
        store_cpu(RAX, NZCV_OFF, false);
    }
    void set_flags(bool sub) {
        if (flags_needed[at]) pack_flags(sub); else if (flags_carried[at] && !sub) u8(0xF5);
        host_flags = flags_needed[at] || flags_carried[at];
    }
    void need_flags() {
        if (host_flags) return;
        load_cpu(RAX, NZCV_OFF, false);
        u8(0x04); u8(0x7F); u8(0x9E);
        host_flags = true;
    }

    // Memory.
    void fault_jump(int cc) { u8(0x0F); u8(0x80 | cc); u32(0); faults[n_faults++] = {SIZE_MAX, c, static_cast<uint8_t>(at)}; }
    void fault_site() {
        jit.append_fault_site(here(), 0);
        faults[n_faults++] = {jit.fault_last_site_, nullptr, static_cast<uint8_t>(at)};
    }
    // The checked address of [base + index + disp] as {register, displacement} for win().
    struct Address { int reg; int32_t disp; };
    Address address(int base, int32_t disp, int span) {
        if (jit.access_unguarded(pc_of(at))) return {base, disp};
        if (base != RAX || disp) lea_disp(RAX, base, disp, true);
        host_flags = false;
        if (jit.data_tbi()) { rexb(true, RAX, 0, WIN_REG); u8(0x23); u8(0x80 | RAX << 3 | (WIN_REG & 7)); u32(static_cast<uint32_t>(Memory::JIT_UNTAG_MASK_OFF)); }
        rexb(true, RAX, 0, WIN_REG); u8(0x3B); u8(0x80 | RAX << 3 | (WIN_REG & 7)); u32(static_cast<uint32_t>(Memory::jit_window_limit_off(span)));
        fault_jump(3);
        return {RAX, 0};
    }
    void win(int reg, Address a, int32_t more) { sib_operand(reg, WIN_REG, a.reg, 0, a.disp + more); }
    void load(int d, Address a, int32_t more, int size, bool sign, bool to64) {
        fault_site();
        if (size == 3) { rexb(true, d, a.reg, WIN_REG); u8(0x8B); }
        else if (size == 2) { rexb(sign, d, a.reg, WIN_REG); u8(sign ? 0x63 : 0x8B); }
        else { rexb(sign && to64, d, a.reg, WIN_REG); u8(0x0F); u8((sign ? 0xBE : 0xB6) | size); }
        win(d, a, more);
    }
    void store(int s, Address a, int32_t more, int size) {
        fault_site();
        if (size == 1) u8(0x66);
        rexb(size == 3, s, a.reg, WIN_REG, size == 0);
        u8(size == 0 ? 0x88 : 0x89);
        win(s, a, more);
    }
    void vector(int x, Address a, int32_t more, int bytes, bool is_store) {
        fault_site();
        if (bytes == 8) u8(0xF2); else if (bytes == 4) u8(0xF3);
        rexb(false, x, a.reg, WIN_REG); u8(0x0F); u8(is_store ? 0x11 : 0x10);
        win(x, a, more);
    }
    // A scalar of a vector register, 4 or 8 bytes: the rest of the XMM register becomes zero.
    void scalar_cpu(int x, int v, bool dbl) { u8(dbl ? 0xF2 : 0xF3); u8(0x0F); u8(0x10); cpu_operand(x, vlo_off(v)); }
    void scalar_op(int op, int x, int y, bool dbl) { u8(dbl ? 0xF2 : 0xF3); u8(0x0F); u8(op); u8(0xC0 | x << 3 | y); }
    void zero_xmm(int x) { u8(0x0F); u8(0x57); u8(0xC0 | x << 3 | x); }
    void gpr_to_xmm(int x, int r) { u8(0x66); rexb(true, x, 0, r); u8(0x0F); u8(0x6E); u8(0xC0 | x << 3 | (r & 7)); }
    void clear_high(int v) { rexb(true, 0, 0, 0); u8(0xC7); cpu_operand(0, vhi_off(v)); u32(0); }
    // Vd = r (its low half), zero above.
    void set_vector(int v, int r) { store_cpu(r, vlo_off(v)); clear_high(v); }
    // To the interpreter when the result in XMM0 is a NaN: which one Arm gives is its business.
    void leave_on_nan(bool dbl) { if (dbl) u8(0x66); u8(0x0F); u8(0x2E); u8(0xC0); fault_jump(0xA); host_flags = false; }
    void vector_cpu(int x, int v, bool is_store) { u8(0x0F); u8(is_store ? 0x11 : 0x10); cpu_operand(x, vlo_off(v)); }

    bool decode_block();
    void find_dead_stores();
    bool emit(const DecodedInst& d);
    bool memory(const DecodedInst& d);
    bool pair(const DecodedInst& d);
    bool add_sub(const DecodedInst& d);
    bool logic(const DecodedInst& d);
    bool bitfield(const DecodedInst& d);
    bool one_source(const DecodedInst& d);
    bool scalar_float(uint32_t op);
    bool vector(uint32_t op);
    bool runs_syscall_here(uint64_t pc) const { return !jit.core_->guest_svc_exits_ && !jit.in_vdso(jit.fetch_address(pc)); }
    int shifted(const DecodedInst& d);
    void exit_to(uint64_t target, bool taken, uint64_t return_pc, bool last = true);
    void exit_indirect(uint64_t return_pc, bool is_ret);
    void conditional(int cc, uint64_t target, uint64_t next_pc);
    void tail(size_t begin, uint8_t* promote);
    uint64_t pc_of(int i) const { return start + 4 * static_cast<uint64_t>(i); }
};

// The scalar floating-point instructions covered here, S and D only.
enum class QuickFloat : uint8_t { None, ToGeneral, FromGeneral, Move, Abs, Neg, Sqrt, Widen, Narrow, Constant, Binary, Compare, Select, FromInt, FromWord,
                                  FromVectorInt, ToInt };
static QuickFloat classify_float(uint32_t op) {
    switch (op & 0xFFFFFC00u) {
        case 0x9E660000u: case 0x1E260000u: return QuickFloat::ToGeneral;
        case 0x9E670000u: case 0x1E270000u: return QuickFloat::FromGeneral;
        case 0x1E604000u: case 0x1E204000u: return QuickFloat::Move;
        case 0x1E60C000u: case 0x1E20C000u: return QuickFloat::Abs;
        case 0x1E614000u: case 0x1E214000u: return QuickFloat::Neg;
        case 0x1E61C000u: case 0x1E21C000u: return QuickFloat::Sqrt;
        case 0x1E22C000u: return QuickFloat::Widen;
        case 0x1E624000u: return QuickFloat::Narrow;
        case 0x5E21D800u: case 0x5E61D800u: return QuickFloat::FromVectorInt;  // SCVTF Sd, Sn and Dd, Dn
        default: break;
    }
    if ((op >> 23) & 1) return QuickFloat::None;  // ftype: S and D only
    if (fp_decode::is_fmov_imm(op)) return QuickFloat::Constant;
    if (fp_decode::is_fcmp(op) && !(op & 7)) return QuickFloat::Compare;
    if ((op & 0xFF200C00u) == 0x1E200C00u) return QuickFloat::Select;
    if ((op & 0xFF200C00u) == 0x1E200800u) {
        const uint32_t kind = (op >> 12) & 15;
        return kind <= 3 || kind == 8 ? QuickFloat::Binary : QuickFloat::None;  // FMUL, FDIV, FADD, FSUB, FNMUL
    }
    if ((op & 0x7FBFFC00u) == 0x1E220000u) return QuickFloat::FromInt;    // SCVTF from W or X
    if ((op & 0xFFBFFC00u) == 0x1E230000u) return QuickFloat::FromWord;   // UCVTF from W
    if ((op & 0x7FBFFC00u) == 0x1E380000u) return QuickFloat::ToInt;      // FCVTZS to W or X
    return QuickFloat::None;
}
static bool covers_vector(uint32_t op) {
    const auto kind = simd::classify(op);
    switch (kind.family) {
        case simd::Family::MODIMM: { uint64_t pattern; bool reads; return expand_modified_immediate(op, pattern, reads); }
        case simd::Family::LOGIC: return kind.subop <= 3;                                   // AND, ORR, EOR, BIC
        case simd::Family::INT_ARITH: return kind.subop <= 1 && (((op >> 22) & 3) != 3 || (op >> 30 & 1));  // ADD, SUB
        case simd::Family::INT_CMP: return kind.subop == 0 && ((op >> 22) & 3) != 3;        // CMEQ
        case simd::Family::DUP: return true;
        case simd::Family::UMOV: return ((op >> 16) & 15) != 0;
        default: return false;
    }
}
static bool covers(const DecodedInst& d) {
    switch (d.cls) {
        case InstClass::B: case InstClass::BL: case InstClass::Bcond: case InstClass::BR: case InstClass::BLR: case InstClass::RET:
        case InstClass::CBZ: case InstClass::CBNZ: case InstClass::TBZ: case InstClass::TBNZ: case InstClass::ADR: case InstClass::ADRP:
        case InstClass::MOVN: case InstClass::MOVZ: case InstClass::MOVK:
        case InstClass::ADD_IMM: case InstClass::SUB_IMM: case InstClass::ADDS_IMM: case InstClass::SUBS_IMM:
        case InstClass::ADD_REG: case InstClass::SUB_REG: case InstClass::ADDS_REG: case InstClass::SUBS_REG:
        case InstClass::AND_IMM: case InstClass::ORR_IMM: case InstClass::EOR_IMM: case InstClass::ANDS_IMM:
        case InstClass::AND_REG: case InstClass::ORR_REG: case InstClass::EOR_REG: case InstClass::ANDS_REG:
        case InstClass::SBFM: case InstClass::UBFM: case InstClass::BFM: case InstClass::EXTR:
        case InstClass::MADD: case InstClass::MSUB: case InstClass::SMADDL: case InstClass::UMADDL: case InstClass::SMSUBL: case InstClass::UMSUBL:
        case InstClass::SMULH: case InstClass::UMULH: case InstClass::UDIV: case InstClass::SDIV:
        case InstClass::LSL: case InstClass::LSR: case InstClass::ASR: case InstClass::ROR:
        case InstClass::CSEL: case InstClass::CSINC: case InstClass::CSINV: case InstClass::CSNEG: case InstClass::CCMP: case InstClass::CCMN:
            return true;
        case InstClass::HINT:
            return (d.raw & 0xFFFFF000u) != 0xD5033000u || is_data_memory_barrier(d.raw);  // not ISB
        case InstClass::LDR_IMM: case InstClass::LDR_UNS: case InstClass::LDR_REG: case InstClass::LDRSW: case InstClass::LDRSB: case InstClass::LDRSH:
        case InstClass::STR_IMM: case InstClass::STR_UNS: case InstClass::STR_REG:
            return d.is_vec || !(d.writeback && d.rn == d.rt && d.rn != 31);
        case InstClass::LDP: case InstClass::STP:
            return d.is_vec || d.mode == 2 || d.rn == 31 || (d.rn != d.rt && d.rn != d.rt2);
        case InstClass::LDAR:  // no reservation; the alignment test takes the base alone, so LDAPUR's offset must be aligned
            return d.acquire && d.excl_low6 == 0x3F && !(d.disp & ((1 << d.size) - 1));
        case InstClass::MRS_SYS: return d.sys == SystemOp::TPIDR || d.sys == SystemOp::TPIDRRO || d.sys == SystemOp::CONSTANT;
        case InstClass::CLZ: case InstClass::RBIT: case InstClass::REV: case InstClass::REV32: case InstClass::SVC: case InstClass::SVC_IMM:
        case InstClass::FMOV_VD1: case InstClass::FMOV_RVD1: return true;
        case InstClass::FP_SCALAR: return classify_float(d.raw) != QuickFloat::None;
        case InstClass::SIMD_DP: return covers_vector(d.raw);
        default:
            return false;
    }
}
static bool ends_block(InstClass c) {
    switch (c) {
        case InstClass::B: case InstClass::BL: case InstClass::Bcond: case InstClass::BR: case InstClass::BLR: case InstClass::RET:
        case InstClass::CBZ: case InstClass::CBNZ: case InstClass::TBZ: case InstClass::TBNZ: case InstClass::SVC: case InstClass::SVC_IMM: return true;
        default: return false;
    }
}

bool FrostJIT::QuickCompiler::decode_block() {
    // The words up to the end of the page at once, if it is plainly mapped and executable (as exit_flags_dead); the others one by one.
    uint32_t words[kMaxInsts];
    int n_words = 0;
    const uint64_t first = jit.fetch_address(start), window = jit.guest_memory_ ? jit.guest_memory_->window_size() : 0;
    if (jit.window_base_ && !(first & 3) && first < window) {
        constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
        const uint8_t flags = jit.guest_memory_->direct_page_flags()[first / Memory::PAGE_SIZE].load(std::memory_order_acquire);
        const uint64_t bytes = std::min({uint64_t(sizeof words), Memory::PAGE_SIZE - first % Memory::PAGE_SIZE, window - first});
        if ((flags & (need | Memory::GUEST_PAGE_UFFD_MISSING)) == need && jit.read_code(first, words, bytes)) n_words = static_cast<int>(bytes / 4);
    }
    for (uint64_t pc = start; count < kMaxInsts; pc += 4) {
        uint32_t word;
        if (count < n_words) word = words[count];
        else try { word = jit.fetch_code(pc); } catch (...) { break; }
        DecodedInst& d = *new (&insts[count]) DecodedInst;
        if (!decode(d, word) || !covers(d)) break;
        if ((d.cls == InstClass::SVC || d.cls == InstClass::SVC_IMM) && !runs_syscall_here(pc)) break;
        jit.block_words_.push_back(word);
        ++count;
        if (ends_block(d.cls)) { ended = true; break; }
    }
    return count > 0;
}

// What need not be stored, because a later instruction overwrites it before anything can leave the block: NZCV and integer results.
// An instruction in between that reads NZCV takes it from RFLAGS, so all up to the last reader have to leave those alone. The code behind the
// exits is not looked at (exit_flags_dead): that made translation 10% slower.
void FrostJIT::QuickCompiler::find_dead_stores() {
    constexpr uint64_t kAll = ~uint64_t(0);
    uint64_t needed = kAll;    // guest ids whose value has to be in CPU behind instruction i
    bool flags = true;         // NZCV has to be there too
    bool read = false, kept = true;  // an instruction behind i reads what i leaves in NZCV; RFLAGS survive up to the last such one
    for (int i = count - 1; i >= 0; --i) {
        const DecodedInst& d = insts[i];
        flags_needed[i] = flags || (read && !kept);
        flags_carried[i] = read;
        store_needed[i] = true;
        const auto writes_rd = [&] {
            if (d.rd == 31) return;  // SP or XZR
            store_needed[i] = needed >> d.rd & 1;
            needed &= ~(uint64_t(1) << d.rd);
        };
        switch (d.cls) {
            case InstClass::ADDS_IMM: case InstClass::SUBS_IMM: case InstClass::ADDS_REG: case InstClass::SUBS_REG:
            case InstClass::ANDS_IMM: case InstClass::ANDS_REG: flags = read = false; kept = true; writes_rd(); break;
            case InstClass::CCMP: case InstClass::CCMN: flags = false; read = d.cond < 14; kept = true; break;  // stores all of it
            case InstClass::CSEL: case InstClass::CSINC: case InstClass::CSINV: case InstClass::CSNEG:
                if (d.cond < 14 && !read) { read = true; kept = true; }
                writes_rd();
                break;
            case InstClass::MOVZ: case InstClass::MOVN: case InstClass::ADR: case InstClass::ADRP: case InstClass::ADD_IMM: case InstClass::SUB_IMM:
                writes_rd();
                break;
            case InstClass::MOVK: case InstClass::ADD_REG: case InstClass::SUB_REG:
            case InstClass::AND_IMM: case InstClass::ORR_IMM: case InstClass::EOR_IMM: case InstClass::AND_REG: case InstClass::ORR_REG: case InstClass::EOR_REG:
            case InstClass::SBFM: case InstClass::UBFM: case InstClass::BFM: case InstClass::EXTR:
            case InstClass::MADD: case InstClass::MSUB: case InstClass::SMADDL: case InstClass::UMADDL: case InstClass::SMSUBL: case InstClass::UMSUBL:
            case InstClass::SMULH: case InstClass::UMULH: case InstClass::UDIV: case InstClass::SDIV:
            case InstClass::LSL: case InstClass::LSR: case InstClass::ASR: case InstClass::ROR:
            case InstClass::CLZ: case InstClass::RBIT: case InstClass::REV: case InstClass::REV32: kept = false; writes_rd(); break;
            case InstClass::LDR_IMM: case InstClass::LDR_UNS: case InstClass::LDR_REG: case InstClass::LDRSW: case InstClass::LDRSB: case InstClass::LDRSH:
                store_needed[i] = d.is_vec || d.writeback || (needed >> d.rt & 1);  // a fault leaves in front of the write
                needed = kAll;
                flags = true;
                break;
            case InstClass::FP_SCALAR:  // it may leave the block, or read NZCV
                needed = kAll;
                flags = classify_float(d.raw) != QuickFloat::Compare;
                if (!flags) { read = false; kept = true; }
                break;
            default: needed = kAll; flags = true; kept = false; break;  // memory, an exit, or nothing known
        }
    }
}

// The second operand of a register form: Rm itself, or RAX with the shift or extension applied.
int FrostJIT::QuickCompiler::shifted(const DecodedInst& d) {
    const bool logical = d.cls == InstClass::AND_REG || d.cls == InstClass::ORR_REG || d.cls == InstClass::EOR_REG || d.cls == InstClass::ANDS_REG;
    const int gm = xzr(d.rm);
    if (d.shift && (logical || !(d.raw & 0x00200000u))) {
        static constexpr int kinds[4] = {4, 5, 7, 1};
        fetch(RAX, gm, d.sf);
        shift_imm(kinds[d.shift_type], RAX, d.shift, d.sf);
        host_flags = false;
        return RAX;
    }
    const int m = use(gm);
    if (!logical && (d.raw & 0x00200000u)) {
        switch (d.extend) {
            case 0: rr0f(0xB6, RAX, m, false, true); break;
            case 1: rr0f(0xB7, RAX, m, false); break;
            case 2: mov(RAX, m, false); break;
            case 4: rr0f(0xBE, RAX, m, true); break;
            case 5: rr0f(0xBF, RAX, m, true); break;
            case 6: rr(0x63, RAX, m, true); break;
            default: if (!d.shift) return m; mov(RAX, m); break;
        }
        if (d.shift) { shift_imm(4, RAX, d.shift, true); host_flags = false; }
        return RAX;
    }
    return m;
}

bool FrostJIT::QuickCompiler::add_sub(const DecodedInst& d) {
    const bool imm = d.cls == InstClass::ADD_IMM || d.cls == InstClass::SUB_IMM || d.cls == InstClass::ADDS_IMM || d.cls == InstClass::SUBS_IMM;
    const bool sub = d.cls == InstClass::SUB_IMM || d.cls == InstClass::SUB_REG || d.cls == InstClass::SUBS_IMM || d.cls == InstClass::SUBS_REG;
    const bool sets = d.cls == InstClass::ADDS_IMM || d.cls == InstClass::SUBS_IMM || d.cls == InstClass::ADDS_REG || d.cls == InstClass::SUBS_REG;
    const int gn = d.rn == 31 && d.reads_sp ? 31 : xzr(d.rn);
    const int gd = d.rd == 31 ? (d.writes_sp && !sets ? 31 : kZero) : d.rd;
    const bool w = d.sf;
    if (gd == kZero && !sets) return true;
    if (imm) {
        const int32_t v = static_cast<int32_t>(d.imm_u << d.shift);
        if (!sets && gd == gn && v && in_memory(gd) && !host_flags && store_needed[at] && w) { op_memory_imm(sub ? 5 : 0, gd, v, w); return true; }
        if (gd == kZero && sub && in_memory(gn) && !used_soon(gn)) { op_memory_imm(7, gn, v, w); set_flags(true); return true; }
        const int n = use(gn);
        if (!sets) {
            const int r = result(gd, gd == gn);
            if (!v) mov(r, n, w); else lea_disp(r, n, sub ? -v : v, w);
            done(gd);
            return true;
        }
        if (gd == kZero && sub) alu_imm(7, n, v, w);
        else {
            const int r = gd == kZero ? RAX : result(gd, gd == gn);
            mov(r, n);
            alu_imm(sub ? 5 : 0, r, v, w);
        }
        set_flags(sub);
        done(gd);
        return true;
    }
    const bool extended = d.raw & 0x00200000u;
    const int gm = xzr(d.rm);
    // LEA takes a small left shift.
    if (!sub && !sets && d.shift <= 3 && (extended ? (d.extend & 3) == 3 : d.shift_type == 0)) {
        const int n = use(gn), m = use(gm), r = result(gd, gd == gn || gd == gm);
        lea_index(r, n, m, d.shift, w);
        done(gd);
        return true;
    }
    const bool plain = !extended && !d.shift && in_memory(gm) && gm != gn && gm != gd;  // Rm straight from memory
    const int m = plain ? -1 : shifted(d);
    const auto operate = [&](int op, int reg) { if (plain) op_guest(op, reg, gm, w); else rr(op, reg, m, w); };
    if (gn == kZero && sub && !sets && !plain) {
        const int r = result(gd, gd == gm);
        mov(r, m); unary(3, r, w);
        host_flags = false;
        done(gd);
        return true;
    }
    if (gd == kZero && sub) { operate(0x3B, use(gn)); set_flags(true); return true; }
    if (gd == kZero) { fetch(RCX, gn); operate(0x03, RCX); set_flags(false); return true; }
    const int r = result_from(gd, gn);
    operate(sub ? 0x2B : 0x03, r);
    if (sets) set_flags(sub); else host_flags = false;
    done(gd);
    return true;
}

bool FrostJIT::QuickCompiler::logic(const DecodedInst& d) {
    const bool imm = d.cls == InstClass::AND_IMM || d.cls == InstClass::ORR_IMM || d.cls == InstClass::EOR_IMM || d.cls == InstClass::ANDS_IMM;
    const bool sets = d.cls == InstClass::ANDS_IMM || d.cls == InstClass::ANDS_REG;
    const bool is_or = d.cls == InstClass::ORR_IMM || d.cls == InstClass::ORR_REG, is_xor = d.cls == InstClass::EOR_IMM || d.cls == InstClass::EOR_REG;
    const int gn = xzr(d.rn);
    const int gd = d.rd == 31 ? (d.writes_sp && !sets ? 31 : kZero) : d.rd;
    const bool w = d.sf;
    if (gd == kZero && !sets) return true;
    int m = -1;
    bool plain = false;  // Rm straight from memory
    if (imm) {
        const uint64_t v = w ? d.imm_u : static_cast<uint32_t>(d.imm_u);
        if (is_or && gn == kZero) { const int r = result(gd); constant(r, v); done(gd); return true; }
        const bool small = w ? static_cast<int64_t>(v) == static_cast<int32_t>(v) : true;
        if (small) {
            const int n = use(gn);
            const int32_t v32 = static_cast<int32_t>(v);
            if (gd == kZero) { rexb(w, 0, 0, n); u8(0xF7); u8(0xC0 | (n & 7)); u32(static_cast<uint32_t>(v32)); set_flags(false); return true; }
            const int r = result(gd, gd == gn);
            mov(r, n);
            alu_imm(is_or ? 1 : is_xor ? 6 : 4, r, v32, w);
            if (sets) set_flags(false); else host_flags = false;
            done(gd);
            return true;
        }
        constant(RAX, v);
        m = RAX;
    } else {
        const int gm = xzr(d.rm);
        if (is_or && gn == kZero && !d.N && !d.shift) {  // MOV
            if (w) { const int s = use(gm); forget(gd); store_cpu(s, slot(gd)); return true; }
            const int s = use(gm), r = result(gd, gd == gm);
            mov(r, s, false);
            done(gd);
            return true;
        }
        plain = !d.N && !d.shift && in_memory(gm) && gm != gn && gm != gd;
        if (!plain) m = shifted(d);
        if (d.N) { mov(RAX, m); unary(2, RAX, w); m = RAX; }
        if (is_or && gn == kZero) { const int r = result(gd); mov(r, m, w); done(gd); return true; }
    }
    const auto operate = [&](int op, int reg) { if (plain) op_guest(op, reg, xzr(d.rm), w); else rr(op, reg, m, w); };
    if (gd == kZero) { operate(0x85, use(gn)); set_flags(false); return true; }
    const int r = result_from(gd, gn);
    operate(is_or ? 0x0B : is_xor ? 0x33 : 0x23, r);
    if (sets) set_flags(false); else host_flags = false;
    done(gd);
    return true;
}

bool FrostJIT::QuickCompiler::bitfield(const DecodedInst& d) {
    const bool w = d.sf;
    const int width = w ? 64 : 32, gd = xzr(d.rd), gn = xzr(d.rn);
    if (gd == kZero) return true;
    const int n = use(gn);
    if (d.cls == InstClass::EXTR) {
        const int m = use(xzr(d.rm));
        if (!d.imms) { const int r = result(gd); mov(r, m, w); done(gd); return true; }
        mov(RAX, m, w);
        if (d.rn == d.rm) shift_imm(1, RAX, d.imms, w);
        else { rexb(w, n, 0, RAX); u8(0x0F); u8(0xAC); u8(0xC0 | (n & 7) << 3 | RAX); u8(d.imms); }
        const int r = result(gd);
        mov(r, RAX);
        host_flags = false;
        done(gd);
        return true;
    }
    const int left = width - 1 - d.imms;
    const int right = d.imms >= d.immr ? left + d.immr : left - (width - d.immr);
    if (d.cls == InstClass::BFM) {
        const int bits = d.imms >= d.immr ? d.imms - d.immr + 1 : d.imms + 1, lsb = d.imms >= d.immr ? 0 : width - d.immr;
        uint64_t mask = (bits == 64 ? ~uint64_t(0) : (uint64_t(1) << bits) - 1) << lsb;
        mov(RAX, n);
        shift_imm(4, RAX, left, w); shift_imm(5, RAX, right, w);
        const int r = use(gd);
        constant(RCX, w ? ~mask : static_cast<uint32_t>(~mask));
        rr(0x23, r, RCX, w); rr(0x0B, r, RAX, w);
        host_flags = false;
        done(gd);
        return true;
    }
    const bool sign = d.cls == InstClass::SBFM;
    const int r = result(gd, gd == gn);
    if (!d.immr && d.imms == 31 && w) { if (sign) rr(0x63, r, n, true); else mov(r, n, false); }
    else if (!d.immr && d.imms == 15) rr0f(sign ? 0xBF : 0xB7, r, n, sign && w);
    else if (!d.immr && d.imms == 7) rr0f(sign ? 0xBE : 0xB6, r, n, sign && w, true);
    else {
        mov(r, n, w);
        shift_imm(4, r, left, w);
        shift_imm(sign ? 7 : 5, r, right, w);
        host_flags = false;
    }
    done(gd);
    return true;
}

bool FrostJIT::QuickCompiler::memory(const DecodedInst& d) {
    const bool quad = d.is_vec && d.size == 0 && (d.opc_ls & 2);
    const int bytes = quad ? 16 : 1 << d.size;
    const bool is_load = d.is_load;
    // The value of a store first: address() leaves RAX in use.
    const int value = !is_load && !d.is_vec ? use(xzr(d.rt)) : -1;
    Address a;
    const bool post = d.mode == 1 && d.writeback;
    if (d.pc_relative) {
        const int h = claim();
        constant(h, pc_of(at) + static_cast<uint64_t>(d.disp));
        a = address(h, 0, bytes);
    } else if (d.cls == InstClass::LDR_REG || d.cls == InstClass::STR_REG) {
        const int n = use(d.rn), m = use(xzr(d.rm));
        const int scale = d.shift & 1 ? (quad ? 4 : d.size) : 0;
        int index = m;
        if ((d.extend & 3) == 2) { if (d.extend & 4) rr(0x63, RAX, m, true); else mov(RAX, m, false); index = RAX; }
        if (scale > 3) { if (index != RAX) mov(RAX, index); shift_imm(4, RAX, scale, true); index = RAX; host_flags = false; }
        lea_index(RAX, n, index, scale > 3 ? 0 : scale, true);
        a = address(RAX, 0, bytes);
    } else {
        a = address(use(d.rn), post ? 0 : static_cast<int32_t>(d.disp), bytes);
    }
    if (d.is_vec && bytes < 4) {
        const int r = claim();
        if (is_load) { load(r, a, 0, d.size, false, false); set_vector(d.rt, r); }
        else { load_cpu(r, vlo_off(d.rt)); store(r, a, 0, d.size); }
    } else if (d.is_vec) {
        if (is_load) { vector(0, a, 0, bytes, false); vector_cpu(0, d.rt, true); }
        else { vector_cpu(0, d.rt, false); vector(0, a, 0, bytes, true); }
    } else if (is_load) {
        const int g = xzr(d.rt), r = result(g);
        load(r, a, 0, d.size, d.opc_ls & 2, !(d.opc_ls & 1));
        done(g);
    } else {
        store(value, a, 0, d.size);
    }
    if (d.writeback) {
        const int n = use(d.rn);
        lea_disp(n, n, static_cast<int32_t>(d.disp), true);
        done(d.rn);
    }
    return true;
}

bool FrostJIT::QuickCompiler::pair(const DecodedInst& d) {
    const int opc = d.raw >> 30, bytes = d.is_vec ? 4 << opc : opc == 2 ? 8 : 4;
    const bool post = d.mode == 1;
    const int v1 = !d.is_load && !d.is_vec ? use(xzr(d.rt)) : -1, v2 = !d.is_load && !d.is_vec ? use(xzr(d.rt2)) : -1;
    const Address a = address(use(d.rn), post ? 0 : static_cast<int32_t>(d.disp), bytes * 2);
    const int size = bytes == 8 ? 3 : 2;
    if (d.is_vec) {
        if (d.is_load) {
            vector(0, a, 0, bytes, false); vector(1, a, bytes, bytes, false);
            vector_cpu(0, d.rt, true); vector_cpu(1, d.rt2, true);
        } else {
            vector_cpu(0, d.rt, false); vector_cpu(1, d.rt2, false);
            vector(0, a, 0, bytes, true); vector(1, a, bytes, bytes, true);
        }
    } else if (d.is_load) {
        // Neither register is written before both loads are done.
        const int h1 = claim(), h2 = claim();
        load(h1, a, 0, size, opc == 1, true);
        load(h2, a, bytes, size, opc == 1, true);
        if (d.rt != 31) { bind(d.rt, h1); done(d.rt); }
        if (d.rt2 != 31) { bind(d.rt2, h2); done(d.rt2); }
    } else {
        store(v1, a, 0, size);
        store(v2, a, bytes, size);
    }
    if (d.writeback || d.mode == 1 || d.mode == 3) {
        const int n = use(d.rn);
        lea_disp(n, n, static_cast<int32_t>(d.disp), true);
        done(d.rn);
    }
    return true;
}

bool FrostJIT::QuickCompiler::one_source(const DecodedInst& d) {
    if (d.rd == 31) return true;
    const int n = use(xzr(d.rn));
    mov(RAX, n, d.sf);
    const auto bswap = [&](bool w) { rexb(w, 0, 0, RAX); u8(0x0F); u8(0xC8); };
    switch (d.cls) {
        case InstClass::REV: bswap(d.sf); break;
        case InstClass::REV32: bswap(true); shift_imm(1, RAX, 32, true); break;
        case InstClass::CLZ:
            sync(); jit.emit_clz64_reg(RAX); resync();
            if (!d.sf) alu_imm(5, RAX, 32, false);
            break;
        default: {  // RBIT: the bytes, then the bits in each
            bswap(true);
            static constexpr uint64_t masks[3] = {0x0F0F0F0F0F0F0F0F, 0x3333333333333333, 0x5555555555555555};
            for (int i = 0; i < 3; ++i) {
                constant(RCX, masks[i]);
                mov(RDX, RAX);
                shift_imm(5, RDX, 4 >> i, true);
                rr(0x23, RDX, RCX, true); rr(0x23, RAX, RCX, true);
                shift_imm(4, RAX, 4 >> i, true);
                rr(0x0B, RAX, RDX, true);
            }
            if (!d.sf) shift_imm(5, RAX, 32, true);
        }
    }
    host_flags = false;
    const int r = result(d.rd);
    mov(r, RAX);
    done(d.rd);
    return true;
}

bool FrostJIT::QuickCompiler::scalar_float(uint32_t op) {
    const int rd = op & 31, rn = (op >> 5) & 31, rm = (op >> 16) & 31;
    const bool dbl = (op >> 22) & 1, w = op >> 31;
    switch (classify_float(op)) {
        case QuickFloat::ToGeneral:
            if (rd != 31) { load_cpu(result(rd), vlo_off(rn), w); done(rd); }
            return true;
        case QuickFloat::FromGeneral: {
            int r = use(xzr(rn));
            if (!w) { mov(RAX, r, false); r = RAX; }
            set_vector(rd, r);
            return true;
        }
        case QuickFloat::Move: load_cpu(RAX, vlo_off(rn), dbl); set_vector(rd, RAX); return true;
        case QuickFloat::Abs: case QuickFloat::Neg:
            load_cpu(RAX, vlo_off(rn), dbl);
            rexb(dbl, 0, 0, RAX); u8(0x0F); u8(0xBA); u8(classify_float(op) == QuickFloat::Abs ? 0xF0 : 0xF8); u8(dbl ? 63 : 31);  // btr or btc
            host_flags = false;
            set_vector(rd, RAX);
            return true;
        case QuickFloat::Constant: constant(RAX, fp_decode::vfp_expand_imm((op >> 13) & 0xFF, dbl)); set_vector(rd, RAX); return true;
        case QuickFloat::Sqrt: scalar_cpu(0, rn, dbl); scalar_op(0x51, 0, 0, dbl); leave_on_nan(dbl); break;
        case QuickFloat::Widen: scalar_cpu(0, rn, false); scalar_op(0x5A, 0, 0, false); leave_on_nan(true); break;
        case QuickFloat::Narrow: scalar_cpu(1, rn, true); zero_xmm(0); scalar_op(0x5A, 0, 1, true); leave_on_nan(false); break;
        case QuickFloat::Binary: {
            static constexpr uint8_t ops[4] = {0x59, 0x5E, 0x58, 0x5C};
            const int kind = (op >> 12) & 15;
            scalar_cpu(0, rn, dbl); scalar_cpu(1, rm, dbl);
            scalar_op(ops[kind & 3], 0, 1, dbl);
            leave_on_nan(dbl);
            if (kind == 8) { constant(RAX, dbl ? uint64_t(1) << 63 : uint64_t(1) << 31); gpr_to_xmm(1, RAX); u8(0x0F); u8(0x57); u8(0xC1); }
            break;
        }
        case QuickFloat::Compare:
            scalar_cpu(0, rn, dbl);
            if (fp_decode::fcmp_with_zero(op)) zero_xmm(1); else scalar_cpu(1, rm, dbl);
            if (dbl) u8(0x66);
            u8(0x0F); u8(0x2E); u8(0xC1);
            fault_jump(0xA);  // unordered
            u8(0x9F); u8(0x25); u32(kHostZ | kHostC);                 // lahf; and eax: equal is Z, less is "not C" ...
            mov(RCX, RAX, false); alu_imm(4, RCX, kHostC, false);
            shift_imm(4, RCX, 7, false); rr(0x0B, RAX, RCX, false);    // ... and N
            static_assert(kHostC << 7 == kHostN);
            store_cpu(RAX, NZCV_OFF, false);
            host_flags = false;
            return true;
        case QuickFloat::Select: {
            const int cond = (op >> 12) & 15;
            if (cond < 14) need_flags();
            load_cpu(RCX, vlo_off(rn), dbl);
            if (cond < 14) { load_cpu(RAX, vlo_off(rm), dbl); rr0f(0x40 | x86_cond(cond), RAX, RCX, dbl); }
            set_vector(rd, cond < 14 ? RAX : RCX);
            return true;
        }
        case QuickFloat::FromInt: case QuickFloat::FromWord: case QuickFloat::FromVectorInt: {
            const auto kind = classify_float(op);
            int r = RAX;
            bool wide = w;
            if (kind == QuickFloat::FromVectorInt) { load_cpu(RAX, vlo_off(rn), dbl); wide = dbl; }
            else if (kind == QuickFloat::FromWord) { mov(RAX, use(xzr(rn)), false); wide = true; }
            else r = use(xzr(rn));
            zero_xmm(0);
            u8(dbl ? 0xF2 : 0xF3); rexb(wide, 0, 0, r); u8(0x0F); u8(0x2A); u8(0xC0 | (r & 7));
            break;
        }
        case QuickFloat::ToInt: {
            if (rd == 31) return true;
            scalar_cpu(0, rn, dbl);
            u8(dbl ? 0xF2 : 0xF3); rexb(w, 0, 0, 0); u8(0x0F); u8(0x2C); u8(0xC0);
            alu_imm(7, RAX, 1, w);  // overflows for the smallest integer alone, x86's answer to a NaN and to a value out of range
            fault_jump(0);
            host_flags = false;
            const int r = result(rd);
            mov(r, RAX);
            done(rd);
            return true;
        }
        case QuickFloat::None: return false;
    }
    vector_cpu(0, rd, true);
    return true;
}

bool FrostJIT::QuickCompiler::vector(uint32_t op) {
    const int rd = op & 31, rn = (op >> 5) & 31, rm = (op >> 16) & 31, size = (op >> 22) & 3;
    const bool q = (op >> 30) & 1;
    const auto kind = simd::classify(op);
    switch (kind.family) {
        case simd::Family::MODIMM: {
            uint64_t pattern;
            bool reads;
            expand_modified_immediate(op, pattern, reads);
            const bool bic = reads && ((op >> 29) & 1);
            constant(RAX, bic ? ~pattern : pattern);
            if (!reads) {
                store_cpu(RAX, vlo_off(rd));
                if (q) store_cpu(RAX, vhi_off(rd));
            } else {
                for (const int off : {vlo_off(rd), vhi_off(rd)}) {
                    if (off == vhi_off(rd) && !q) break;
                    rexb(true, RAX, 0, 0); u8(bic ? 0x21 : 0x09); cpu_operand(RAX, off);
                }
                host_flags = false;
            }
            if (!q) clear_high(rd);
            return true;
        }
        case simd::Family::DUP: {
            const int log2 = __builtin_ctz(rm);
            int r = use(xzr(rn));
            if (log2 < 3) {
                if (log2 == 0) rr0f(0xB6, RAX, r, false, true); else if (log2 == 1) rr0f(0xB7, RAX, r, false); else mov(RAX, r, false);
                constant(RCX, log2 == 0 ? 0x0101010101010101 : log2 == 1 ? 0x0001000100010001 : 0x0000000100000001);
                rr0f(0xAF, RAX, RCX, true);
                host_flags = false;
                r = RAX;
            }
            store_cpu(r, vlo_off(rd));
            if (q) store_cpu(r, vhi_off(rd)); else clear_high(rd);
            return true;
        }
        case simd::Family::UMOV: {
            if (rd == 31) return true;
            const int log2 = __builtin_ctz(rm), off = vlo_off(rn) + ((rm >> (log2 + 1)) << log2), r = result(rd);
            if (log2 >= 2) load_cpu(r, off, log2 == 3);
            else { rexb(false, r, 0, 0); u8(0x0F); u8(0xB6 | log2); cpu_operand(r, off); }
            done(rd);
            return true;
        }
        default: break;
    }
    // Two registers in XMM0 and XMM1, the result in XMM0.
    int x = 0;
    vector_cpu(0, rn, false);
    vector_cpu(1, rm, false);
    if (kind.family == simd::Family::LOGIC) {
        static constexpr uint8_t ops[3] = {0x54, 0x56, 0x57};
        if (kind.subop == 3) { u8(0x0F); u8(0x55); u8(0xC8); x = 1; }  // andnps xmm1, xmm0: Vn and not Vm
        else { u8(0x0F); u8(ops[kind.subop]); u8(0xC1); }
    } else {
        static constexpr uint8_t add[4] = {0xFC, 0xFD, 0xFE, 0xD4}, sub[4] = {0xF8, 0xF9, 0xFA, 0xFB};
        u8(0x66); u8(0x0F); u8(kind.family == simd::Family::INT_CMP ? 0x74 + size : (kind.subop ? sub : add)[size]); u8(0xC1);
    }
    if (!q) { u8(0xF3); u8(0x0F); u8(0x7E); u8(0xC0 | x); x = 0; }  // movq: the low half
    vector_cpu(x, rd, true);
    return true;
}

// `last`: the tail follows. Otherwise a short jump leads there.
void FrostJIT::QuickCompiler::exit_to(uint64_t target, bool taken, uint64_t return_pc, bool last) {
    const bool mt = jit.mt_active(), pc_first = mt && target <= start;
    if (pc_first) constant(RAX, target);
    sync();
    const size_t expired = mt ? SIZE_MAX : jit.emit_st_slot_poll(target, CPU_REG, false);
    const size_t off = jit.code_buf_used_;
    if (mt) jit.emit_mt_chain_slot(target, false, CPU_REG, return_pc);
    else jit.emit_slot_nop5();
    if (expired != SIZE_MAX) jit.patch_jcc_rel8(expired, static_cast<int8_t>(jit.code_buf_used_ - (expired + 2)));
    if (taken) {
        jit.has_taken_chain_slot_ = true;
        jit.taken_chain_patch_off_ = off;
        jit.taken_chain_target_pc_ = target;
    } else {
        build.chain_patch_off = off;
        jit.chain_target_pc_ = target;
    }
    resync();
    if (pc_first) { jump_to(jit.core_->quick_leave_); return; }
    u8(0xB8); u32(static_cast<uint32_t>(target - start) | kQuickLeave);  // mov eax: a branch reaches 128 MiB
    if (!last) tail_jump = jmp8();
}

// RAX = the target.
void FrostJIT::QuickCompiler::exit_indirect(uint64_t return_pc, bool is_ret) {
    if (jit.core_->quick_votes_) {
        FrostJIT::QuickVote* const vote = jit.core_->quick_votes_ + (taken - jit.core_->quick_taken_);
        *vote = {};
        u8(0x48); u8(0x8D); u8(0x15); u32(static_cast<uint32_t>(reinterpret_cast<uint8_t*>(vote) - (c + 4)));  // lea rdx, [rip + vote]
        u8(0xE8); u32(static_cast<uint32_t>(static_cast<int64_t>(jit.core_->quick_vote_) - static_cast<int64_t>(here() + 4)));
    }
    sync();
    build.chain_patch_off = jit.code_buf_used_;
    jit.unchainable_end_ = true;
    if (!jit.mt_active()) jit.emit_slot_nop5();
    if (is_ret && jit.uses_return_ring()) jit.emit_ring_return();
    if (return_pc) {
        jit.emit_indirect_branch_probe(return_pc);
        resync();
        store_cpu(RAX, PC_OFF);
        jump_to(jit.frame_exit_stub_);
        return;
    }
    resync();
    jump_to(jit.core_->quick_probe_[jit.mt_active()]);
}

// The exit to the next instruction goes forward, so it is a slot and a few bytes; a short jump passes it.
void FrostJIT::QuickCompiler::conditional(int cc, uint64_t target, uint64_t next_pc) {
    uint8_t* const jump = jcc8(cc);
    exit_to(next_pc, false, 0, false);
    land8(jump);
    if (target > next_pc || jit.core_->quick_votes_) {  // add dword [rip + taken], 1
        u8(0x83); u8(0x05); u32(static_cast<uint32_t>(reinterpret_cast<uint8_t*>(taken) - (c + 5))); u8(1);
    }
    exit_to(target, true, 0);
}

bool FrostJIT::QuickCompiler::emit(const DecodedInst& d) {
    const uint64_t pc = pc_of(at);
    held = 0;
    const uint64_t ring = jit.uses_return_ring() ? pc + 4 : 0;
    switch (d.cls) {
        case InstClass::HINT:
            if (is_data_memory_barrier(d.raw) && data_memory_barrier_types(d.raw) == 3) {  // as IROp::MEMORY_BARRIER
                u8(0xF0); rexb(true, 0, 0, 0); u8(0xF7); cpu_operand(2, offsetof(CPU, jit_fence_word));  // lock not
            }
            return true;
        case InstClass::MOVZ: case InstClass::MOVN: case InstClass::ADR: case InstClass::ADRP: {
            uint64_t v = static_cast<uint64_t>(d.imm16) << (d.hw * 16);
            if (d.cls == InstClass::MOVN) v = ~v;
            if (d.cls == InstClass::ADR) v = pc + static_cast<uint64_t>(d.imm);
            else if (d.cls == InstClass::ADRP) v = (pc & ~uint64_t(0xFFF)) + static_cast<uint64_t>(d.imm);
            else if (!d.sf) v = static_cast<uint32_t>(v);
            // The rest of a constant: MOVK, or the low part of an address.
            while (at + 1 < count && d.rd != 31) {
                const DecodedInst& e = insts[at + 1];
                if (e.cls == InstClass::MOVK && e.rd == d.rd) {
                    v = (v & ~(uint64_t(0xFFFF) << (e.hw * 16))) | static_cast<uint64_t>(e.imm16) << (e.hw * 16);
                    if (!e.sf) v = static_cast<uint32_t>(v);
                } else if (e.cls == InstClass::ADD_IMM && e.sf && e.rd == d.rd && e.rn == d.rd) {
                    v += e.imm_u << e.shift;
                } else break;
                ++at;
            }
            if (d.rd == 31) return true;
            const int r = result(d.rd);
            if (v) constant(r, v); else zero(r);
            done(d.rd);
            return true;
        }
        case InstClass::MOVK: {
            if (d.rd == 31) return true;
            const int r = use(d.rd);
            constant(RAX, ~(uint64_t(0xFFFF) << (d.hw * 16)) & (d.sf ? ~uint64_t(0) : 0xFFFFFFFFu));
            rr(0x23, r, RAX, true);
            constant(RAX, static_cast<uint64_t>(d.imm16) << (d.hw * 16));
            rr(0x0B, r, RAX, true);
            host_flags = false;
            done(d.rd);
            return true;
        }
        case InstClass::ADD_IMM: case InstClass::SUB_IMM: case InstClass::ADDS_IMM: case InstClass::SUBS_IMM:
        case InstClass::ADD_REG: case InstClass::SUB_REG: case InstClass::ADDS_REG: case InstClass::SUBS_REG: return add_sub(d);
        case InstClass::AND_IMM: case InstClass::ORR_IMM: case InstClass::EOR_IMM: case InstClass::ANDS_IMM:
        case InstClass::AND_REG: case InstClass::ORR_REG: case InstClass::EOR_REG: case InstClass::ANDS_REG: return logic(d);
        case InstClass::SBFM: case InstClass::UBFM: case InstClass::BFM: case InstClass::EXTR: return bitfield(d);
        case InstClass::MADD: case InstClass::MSUB: case InstClass::SMADDL: case InstClass::UMADDL: case InstClass::SMSUBL: case InstClass::UMSUBL: {
            const bool sub = d.cls == InstClass::MSUB || d.cls == InstClass::SMSUBL || d.cls == InstClass::UMSUBL;
            const bool wide = d.cls != InstClass::MADD && d.cls != InstClass::MSUB, w = d.sf || wide;
            const int gd = xzr(d.rd), ga = xzr(d.ra);
            if (gd == kZero) return true;
            const int n = use(xzr(d.rn)), m = use(xzr(d.rm));
            host_flags = false;
            if (wide) {
                const bool sign = d.cls == InstClass::SMADDL || d.cls == InstClass::SMSUBL;
                if (sign) { rr(0x63, RAX, n, true); rr(0x63, RCX, m, true); } else { mov(RAX, n, false); mov(RCX, m, false); }
                rr0f(0xAF, RAX, RCX, true);
            } else { mov(RAX, n); rr0f(0xAF, RAX, m, w); }
            if (ga == kZero) { if (sub) unary(3, RAX, w); const int r = result(gd); mov(r, RAX); done(gd); return true; }
            const int a = use(ga);
            const int r = result(gd, gd == ga);
            if (sub) { mov(r, a); rr(0x2B, r, RAX, w); } else lea_index(r, a, RAX, 0, w);
            done(gd);
            return true;
        }
        case InstClass::SMULH: case InstClass::UMULH: {
            if (d.rd == 31) return true;
            const int n = use(xzr(d.rn)), m = use(xzr(d.rm));
            mov(RAX, n); unary(d.cls == InstClass::SMULH ? 5 : 4, m, true);
            const int r = result(d.rd); mov(r, RDX);
            host_flags = false;
            done(d.rd);
            return true;
        }
        case InstClass::UDIV: case InstClass::SDIV: {
            if (d.rd == 31) return true;
            const bool w = d.sf, sign = d.cls == InstClass::SDIV;
            const int n = use(xzr(d.rn)), m = use(xzr(d.rm));
            mov(RCX, n);
            rr(0x33, RAX, RAX, false);
            rr(0x85, m, m, w);
            uint8_t* const zero = jcc8(4);
            mov(RAX, RCX, w);
            uint8_t* minus = nullptr;
            if (sign) {
                alu_imm(7, m, -1, w);
                uint8_t* const divide = jcc8(5);
                unary(3, RAX, w);
                minus = jmp8();
                land8(divide);
                rexb(w, 0, 0, 0); u8(0x99);
            } else rr(0x33, RDX, RDX, false);
            unary(sign ? 7 : 6, m, w);
            if (minus) land8(minus);
            land8(zero);
            const int r = result(d.rd); mov(r, RAX);
            host_flags = false;
            done(d.rd);
            return true;
        }
        case InstClass::LSL: case InstClass::LSR: case InstClass::ASR: case InstClass::ROR: {
            if (d.rd == 31) return true;
            const int n = use(xzr(d.rn)), m = use(xzr(d.rm));
            mov(RCX, m);
            const int r = result(d.rd, d.rd == d.rn);
            mov(r, n, d.sf);
            rexb(d.sf, 0, 0, r); u8(0xD3);
            u8(0xC0 | (d.cls == InstClass::LSL ? 4 : d.cls == InstClass::LSR ? 5 : d.cls == InstClass::ASR ? 7 : 1) << 3 | (r & 7));
            host_flags = false;
            done(d.rd);
            return true;
        }
        case InstClass::CSEL: case InstClass::CSINC: case InstClass::CSINV: case InstClass::CSNEG: {
            if (d.rd == 31) return true;
            const int gn = xzr(d.rn), gm = xzr(d.rm);
            const bool w = d.sf;
            if (d.cond >= 0xE) { const int n = use(gn), r = result(d.rd); mov(r, n, w); done(d.rd); return true; }
            need_flags();
            const int cc = x86_cond(d.cond);
            if (gn == kZero && gm == kZero && d.cls == InstClass::CSINC) {  // CSET
                u8(0x0F); u8(0x90 | (cc ^ 1)); u8(0xC0);
                const int r = result(d.rd);
                rr0f(0xB6, r, RAX, false);
                done(d.rd);
                return true;
            }
            const int n = use(gn), m = use(gm), r = result(d.rd);
            if (d.cls == InstClass::CSINC) lea_disp(r, m, 1, w);
            else mov(r, m, w);
            if (d.cls == InstClass::CSINV || d.cls == InstClass::CSNEG) unary(2, r, w);
            if (d.cls == InstClass::CSNEG) lea_disp(r, r, 1, w);
            rr0f(0x40 | cc, r, n, w);
            done(d.rd);
            return true;
        }
        case InstClass::CCMP: case InstClass::CCMN: {
            const bool sub = d.cls == InstClass::CCMP;
            const int n = use(xzr(d.rn)), m = d.is_register ? use(xzr(d.rm)) : -1;
            uint8_t* skip = nullptr;
            if (d.cond < 0xE) {
                need_flags();
                skip = jcc8(x86_cond(d.cond) ^ 1);
            }
            int l = n;
            if (!sub) { mov(RCX, n); l = RCX; }
            if (m >= 0) rr(sub ? 0x3B : 0x03, l, m, d.sf);
            else alu_imm(sub ? 7 : 0, l, static_cast<int32_t>(d.imm_u), d.sf);
            if (!sub) u8(0xF5);
            u8(0x9F); u8(0x0F); u8(0x90); u8(0xC0);
            host_flags = !skip;
            if (skip) {
                uint8_t* const join = jmp8();
                land8(skip);
                constant(RAX, host_from_arm_nzcv(static_cast<uint32_t>(d.nzcv_field) << 28));
                land8(join);
            }
            store_cpu(RAX, NZCV_OFF, false);
            return true;
        }
        case InstClass::LDP: case InstClass::STP: return pair(d);
        case InstClass::B: exit_to(pc + static_cast<uint64_t>(d.imm), false, 0); return true;
        case InstClass::BL: {
            const int r = result(30);
            constant(r, pc + 4);
            done(30);
            exit_to(pc + static_cast<uint64_t>(d.imm), false, ring);
            return true;
        }
        case InstClass::Bcond:
            if (d.cond >= 0xE) { exit_to(pc + static_cast<uint64_t>(d.imm), false, 0); return true; }
            need_flags();
            conditional(x86_cond(d.cond), pc + static_cast<uint64_t>(d.imm), pc + 4);
            return true;
        case InstClass::CBZ: case InstClass::CBNZ: {
            const int g = xzr(d.rt);
            if (in_memory(g)) op_memory_imm(7, g, 0, d.sf); else { const int r = use(g); rr(0x85, r, r, d.sf); }
            conditional(d.cls == InstClass::CBZ ? 4 : 5, pc + static_cast<uint64_t>(d.imm), pc + 4);
            return true;
        }
        case InstClass::TBZ: case InstClass::TBNZ: {
            const int g = xzr(d.rt), bit = static_cast<int>(d.imm_u & 63);
            if (in_memory(g)) {  // test byte
                u8(0xF6); cpu_operand(0, slot(g) + bit / 8); u8(1 << (bit & 7));
                conditional(d.cls == InstClass::TBZ ? 4 : 5, pc + static_cast<uint64_t>(d.imm), pc + 4);
                return true;
            }
            const int r = use(g);
            rexb(bit > 31, 0, 0, r); u8(0x0F); u8(0xBA); u8(0xC0 | 4 << 3 | (r & 7)); u8(bit);
            conditional(d.cls == InstClass::TBZ ? 3 : 2, pc + static_cast<uint64_t>(d.imm), pc + 4);
            return true;
        }
        case InstClass::BR: case InstClass::BLR: case InstClass::RET: {
            fetch(RAX, xzr(d.rn));
            if (d.cls == InstClass::BLR) { const int r = result(30); constant(r, pc + 4); done(30); }
            exit_indirect(d.cls == InstClass::BLR ? ring : 0, d.cls == InstClass::RET);
            return true;
        }
        case InstClass::LDAR: {
            const int n = use(d.rn), g = xzr(d.rt);
            if (d.size) { rexb(false, 0, 0, n, n >= 4); u8(0xF6); u8(0xC0 | (n & 7)); u8((1 << d.size) - 1); fault_jump(5); host_flags = false; }  // aligned only
            const Address a = address(n, static_cast<int32_t>(d.disp), 1 << d.size);
            const int r = result(g);
            load(r, a, 0, d.size, d.opc_ls & 2, !(d.opc_ls & 1));
            done(g);
            return true;
        }
        case InstClass::MRS_SYS: {
            if (d.rt == 31) return true;
            const int r = result(d.rt);
            if (d.sys == SystemOp::CONSTANT) constant(r, d.imm_u);
            else load_cpu(r, d.sys == SystemOp::TPIDR ? TPIDR_OFF : TPIDRRO_OFF);
            done(d.rt);
            return true;
        }
        case InstClass::SVC: case InstClass::SVC_IMM:
            sync();
            build.has_svc = jit.unchainable_end_ = true;
            build.chain_patch_off = jit.code_buf_used_;
            if (!jit.mt_active()) jit.emit_slot_nop5();
            resync();
            u8(0xB0); u8(at << 2 | kQuickSyscall);  // mov al
            return true;
        case InstClass::FMOV_VD1: store_cpu(use(xzr(d.rn)), vhi_off(d.rd)); return true;
        case InstClass::FMOV_RVD1: if (d.rd != 31) { load_cpu(result(d.rd), vhi_off(d.rn)); done(d.rd); } return true;
        case InstClass::CLZ: case InstClass::RBIT: case InstClass::REV: case InstClass::REV32: return one_source(d);
        case InstClass::FP_SCALAR: return scalar_float(d.raw);
        case InstClass::SIMD_DP: return vector(d.raw);
        default: return memory(d);
    }
}

// Behind the last exit, which falls into it: the call, then for the stub how many granules back the block begins, and its pc. Then the
// ways out of its accesses (the interpreter runs that instruction) and out of its entry, each with its EAX.
void FrostJIT::QuickCompiler::tail(size_t begin, uint8_t* promote) {
    const uint8_t* const call = c;
    if (tail_jump) land8(tail_jump);
    u8(0xE8); u32(static_cast<uint32_t>(static_cast<int64_t>(jit.core_->quick_tail_) - static_cast<int64_t>(here() + 4)));
    u8(static_cast<int>(here() / kQuickGranule - begin / kQuickGranule));
    u64(start);
    const auto leave = [&](int al) {
        u8(0xB0); u8(al);  // mov al
        if (const int64_t rel = call - (c + 2); rel >= -128) { u8(0xEB); u8(static_cast<int>(rel)); }
        else { u8(0xE9); u32(static_cast<uint32_t>(call - (c + 4))); }
    };
    int last = -1;
    size_t stub = 0;
    for (int i = 0; i < n_faults; ++i) {
        const Fault& f = faults[i];
        if (f.inst != last) {
            last = f.inst;
            stub = here();
            leave(f.inst << 2 | kQuickFault);
        }
        if (f.jump) { const int32_t rel = static_cast<int32_t>(jit.code_buf_ + stub - f.jump); std::memcpy(f.jump - 4, &rel, 4); }
        else jit.fault_sites_[f.site].store((jit.fault_sites_[f.site].load(std::memory_order_relaxed) & ~uint64_t(0xFFFFFFFF)) | stub, std::memory_order_relaxed);
    }
    const int32_t rel = static_cast<int32_t>(c - promote);
    std::memcpy(promote - 4, &rel, 4);
    leave(kQuickPromote);
}

// The same call and data for a Lean block that counts in quick_budgets_ (emit_carry_trip_stub).
bool FrostJIT::emit_near_trip(uint64_t start_pc) {
    const size_t data = code_buf_used_ + 7, granules = data / kQuickGranule - near_budget_at_ / kQuickGranule;
    if (granules > UINT8_MAX) return false;
    emit_byte(0xB0); emit_byte(kQuickPromote);  // mov al
    emit_byte(0xE8); emit_u32(core_->quick_tail_ - static_cast<uint32_t>(data));
    emit_byte(static_cast<uint8_t>(granules));
    emit_u64(start_pc);
    while (code_buf_used_ - near_budget_at_ < kQuickGranule && !code_buf_overflow_) emit_byte(0xCC);
    return true;
}

bool FrostJIT::QuickCompiler::run() {
    // More than 64 of the longest instructions, their exits and the block's own can take.
    if (!jit.ensure_code_space(8192)) return false;
    if (!decode_block()) return false;
    find_dead_stores();
    std::memset(host_of, -1, sizeof host_of);
    std::memset(guest_in, -1, sizeof guest_in);
    resync();
    const size_t begin = here();
    build.block_start = build.chain_entry_publish = begin;
    int32_t* const budget = jit.core_->quick_budgets_ + begin / kQuickGranule;
    *budget = static_cast<int32_t>(dbg().carry_after);
    taken = jit.core_->quick_taken_ + begin / kQuickGranule;
    *taken = 0;
    const auto budget_from = [&](const uint8_t* end) { return static_cast<uint32_t>(reinterpret_cast<uint8_t*>(budget) - end); };
    u8(0x83); u8(0x2D); u32(budget_from(c + 5)); u8(1);      // sub dword [rip + budget], 1
    u8(0x0F); u8(0x8E); u32(0);                              // jle promote
    uint8_t* const promote = c;
    sync();
    jit.emit_guest_stat(static_cast<uint32_t>(count));
    resync();
    for (at = 0; at < count; ++at) emit(insts[at]);
    if (!ended) exit_to(pc_of(count), false, 0);
    build.epilogue_off = build.recovery_start = here();
    tail(begin, promote);
    while (here() - begin < kQuickGranule) u8(0xCC);
    sync();
    build.instr_count = build.ir_block.count = count;
    build.ir_block.ends_with_branch = ended && !build.has_svc;
    build.cur_pc = pc_of(count);
    jit.core_->quick_blocks.fetch_add(1, std::memory_order_relaxed);
    jit.core_->quick_insts.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
    jit.core_->quick_bytes.fetch_add(here() - begin, std::memory_order_relaxed);
    return true;
}

size_t FrostJIT::quick_budget_bytes() const {
    return dbg().quick_start ? code_buf_limit_ / kQuickGranule * (2 * sizeof(int32_t) + (dbg().regions ? sizeof(QuickVote) : 0)) : 0;
}

// Emits the whole block, or nothing. Only a block that Carry may take over later: this code is slower than a Lean block's.
bool FrostJIT::compile_quick(BlockBuild& b) {
    if (!core_->quick_leave_ || recording_ || !b.lean_first || b.carry_hot || !shared_entry() || dbg().no_chain || dbg().jit_slow_stores ||
        dbg().need_store_pc() || bifrost::CoreDebugFlags::in_ranges(dbg().block_trace, b.start_pc) ||
        (!dbg().no_native_libc && b.emu.native_libc_kind(b.start_pc) != NativeLibcKind::None))
        return false;
    defer_guards_ = true;  // use_cold_stubs
    const bool compiled = QuickCompiler(*this, b).run();
    defer_guards_ = false;
    if (compiled) note_profile_sections(b.block_start, b.epilogue_off, b.recovery_start);
    else block_words_.clear();
    return compiled;
}

// What every such block shares, behind the other shared stubs (emit_cold_stubs).
void FrostJIT::emit_quick_stubs() {
    if (!quick_budgets_) return;
    const auto bytes = [&](std::initializer_list<int> list) { for (const int b : list) emit_byte(static_cast<uint8_t>(b)); };
    const auto lea_rip = [&](int modrm, int rex_byte, const void* to) {
        bytes({rex_byte, 0x8D, modrm});
        emit_u32(static_cast<uint32_t>(static_cast<const uint8_t*>(to) - (code_buf_ + code_buf_used_ + 4)));
    };
    const size_t tail = code_buf_used_;  // called by a block's tail (QuickCompiler::tail); EAX = a QuickExit and a distance
    static_assert(kQuickLeave == 0 && kQuickFault == 1 && kQuickPromote == 2 && kQuickSyscall == 3);
    bytes({0x5A});                    // pop rdx: the data behind the call
    bytes({0x48, 0x8B, 0x4A, 0x01});  // mov rcx, [rdx+1]: the block's pc
    bytes({0xA8, 0x01});              // test al, 1
    const size_t inside = emit_jcc_rel8_placeholder(5);
    bytes({0xA8, 0x02});              // test al, 2
    const size_t promotes = emit_jcc_rel8_placeholder(5);
    bytes({0x48, 0x98, 0x48, 0x01, 0xC8});  // cdqe; add rax, rcx
    const size_t leave = code_buf_used_;    // RAX = the next pc
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_frame_return(true);
    patch_jcc_rel8(inside, static_cast<int8_t>(code_buf_used_ - (inside + 2)));
    bytes({0x89, 0xC2, 0x0F, 0xB6, 0xC0, 0x83, 0xE0, 0xFC, 0x48, 0x01, 0xC8});  // mov edx, eax; movzx eax, al; and eax, -4; add rax, rcx
    bytes({0xF6, 0xC2, 0x02});        // test dl, 2
    const size_t syscalls = emit_jcc_rel8_placeholder(5);
    const size_t fault = emit_jmp_rel32_placeholder();
    patch_jmp_rel32(fault, static_cast<int32_t>(static_cast<int64_t>(fault_exit_stub_) - static_cast<int64_t>(fault + 5)));
    patch_jcc_rel8(promotes, static_cast<int8_t>(code_buf_used_ - (promotes + 2)));
    // The budget: the block's first granule is the tail's less the count in front of the pc.
    bytes({0x0F, 0xB6, 0x32});        // movzx esi, byte [rdx]
    lea_rip(0x05, 0x4C, code_buf_);   // lea r8, [rip + the code buffer]
    bytes({0x4C, 0x29, 0xC2, 0x48, 0xC1, 0xEA, __builtin_ctzll(kQuickGranule), 0x48, 0x29, 0xF2});  // sub rdx, r8; shr rdx, 6; sub rdx, rsi
    lea_rip(0x35, 0x48, quick_budgets_);                      // lea rsi, [rip + the budgets]
    bytes({0x48, 0x8D, 0x34, 0x96, 0x48, 0x89, 0xCA});        // lea rsi, [rsi+rdx*4]; mov rdx, rcx
    emit_store(CPU_REG, PC_OFF, RDX);
    emit_mov_imm64(RDI, reinterpret_cast<uint64_t>(core_));
    emit_byte(0x48); emit_byte(0x83); emit_byte(0xE4); emit_byte(0xF0);  // and rsp, -16: the frame is left right after
    emit_call_abs(reinterpret_cast<void*>(&jit_carry_promote));
    emit_load(RAX, CPU_REG, PC_OFF);  // as at every exit
    emit_frame_return(true);
    patch_jcc_rel8(syscalls, static_cast<int8_t>(code_buf_used_ - (syscalls + 2)));  // RAX = the SVC's pc; as emit_call_native_svc
    emit_store(CPU_REG, PC_OFF, RAX);
    emit_load(RCX, CPU_REG, reg_off(8));
    emit_alu_imm(RCX, 7, THUNK_SVC_NUMBER);
    const size_t thunk = emit_jcc_rel8_placeholder(4);
    emit_store(CPU_REG, offsetof(CPU, jit_svc_pc), RAX);
    emit_frame_return(true);
    patch_jcc_rel8(thunk, static_cast<int8_t>(code_buf_used_ - (thunk + 2)));
    emit_mov_reg(RDX, RAX);
    emit_load_emu(RDI);
    emit_cpu_address(RSI);
    emit_byte(0x48); emit_byte(0x83); emit_byte(0xE4); emit_byte(0xF0);  // and rsp, -16
    emit_call_abs(reinterpret_cast<void*>(&jit_native_svc));
    emit_load(RAX, CPU_REG, PC_OFF);
    emit_frame_return(true);
    for (const bool mt : {false, true}) {
        quick_probe_[mt] = static_cast<uint32_t>(code_buf_used_);
        emit_indirect_branch_probe(0, mt);
        emit_store(CPU_REG, PC_OFF, RAX);
        emit_frame_return(true);
    }
    if (quick_votes_) {  // as emit_carry_target_sample: the candidate gains on a match, loses otherwise, and is replaced when it has no lead
        static_assert(offsetof(QuickVote, target) == 0 && offsetof(QuickVote, lead) == 8);
        quick_vote_ = static_cast<uint32_t>(code_buf_used_);
        bytes({0x48, 0x3B, 0x02, 0x75, 0x05});                 // cmp rax, [rdx]; jne other
        bytes({0x83, 0x42, 0x08, 0x01, 0xC3});                 // add dword [rdx+8], 1; ret
        bytes({0x83, 0x6A, 0x08, 0x01, 0x79, 0x0A});           // other: sub dword [rdx+8], 1; jns done
        bytes({0x48, 0x89, 0x02, 0xC7, 0x42, 0x08, 1, 0, 0, 0, 0xC3});  // mov [rdx], rax; mov dword [rdx+8], 1; done: ret
    }
    quick_tail_ = static_cast<uint32_t>(tail);
    quick_leave_ = static_cast<uint32_t>(leave);
}
}  // namespace arm64emu
