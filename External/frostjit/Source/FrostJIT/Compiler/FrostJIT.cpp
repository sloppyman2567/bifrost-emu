// FrostJIT.cpp — FrostJIT: integer/memory/branch IR-op codegen + dispatch.
//
// split into multiple files for readability.
// further split — ALU/memory/branch cases extracted
//   from compile_ir_inst()'s switch into three sub-dispatchers
//   (compile_ir_{alu,mem,branch}) defined in CodeGen/Integer/{Arithmetic,Memory,Branch}.cpp.
//   This file holds:
//   - compile-time layout checks (CPU struct offsets)
//   - thread-local watchdog/hotness state
//   - compile_ir_inst() — the residual integer IR-op switch (NOP, ATOMIC,
//     LDXR/STXR/STLR_FAST, ADDS/SUBS, TST, CSINC/CSINV/CSNEG, BR,
//     ADCS/SBCS, MRS, MSR, SMULH/UMULH). FP/SIMD ops are delegated to
//     compile_ir_inst_fp_() (Dispatch.cpp); ALU/memory/branch ops
//     are delegated to compile_ir_{alu,mem,branch}().
//
// Other FrostJIT methods live in:
//   - InterpreterBridge.cpp        — jit_interp_step() extern "C" trampoline
//   - CallHelpers.cpp       — emit_fmov_helper, emit_call_interp
//   - Dispatch.cpp    — FP/SIMD IR-op codegen
//   - Arithmetic.cpp   — ALU/arithmetic IR-op codegen
//   - Memory.cpp   — memory IR-op codegen
//   - Branch.cpp— branch/call IR-op codegen
//   - Flags.cpp         — clobber_flags, materialize_flags_to_pstate
//   - BlockCompiler.cpp     — translate_block (ARM64 → x86)
//   - Dispatch.cpp      — run_block (block cache lookup + dispatch)
//   - X86Emitter.cpp       — x86 instruction emitters
//   - RegisterAllocator.cpp      — register allocator
//   - CodeCache.cpp         — block cache
//   - Profiler.cpp      — lifecycle + stats counters
//   - FrostRuntime.cpp      — host-independent bridge functions (Emulator glue is the host's)
//   - CpuFeatures.cpp      — host CPU feature detection
#include "FrostJIT/Runtime/Preemption.hpp"
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Compiler/BlockAnalysis.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "FrostJIT/Runtime/ExecutionContext.hpp"
#include "FrostJIT/IR/IR.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <pthread.h>
#include <sys/mman.h>
#include <unordered_map>
#include <vector>
namespace arm64emu {
// ── Chain-skip (default ON; BIFROST_NO_CHAIN_SKIP=1 opts out) ──────────
// Read once. Every block is emitted with a chain-skip entry point
// (BlockEntry.chain_entry) and a lease-style epilogue (chain slot before
// the callee-saved restore), so chain edges skip the predecessor's frame
// teardown AND the successor's prologue. BIFROST_CHAIN_SKIP=1 is still
// accepted (it means on).
bool FrostJIT::chain_skip_enabled() {
    static const bool on = !dbg().no_chain_skip;
    return on;
}
// ── Direct BL call env gate (default ON) ───────────────────────────────
// BL_CALL sites emit a patchable `call rel32` to the target block fn
// directly, skipping the jit_call_helper → lookup_call_target round-trip.
// BIFROST_NO_DIRECT_CALL=1 disables it (bisection / debugging).
// 2026-08-24: the completion guard has a KNOWN unfixed hole — a
// mid-callee block that ends at its own final BL whose continuation
// equals the OUTER caller's bl_pc+4 (tail-call shapes) passes
// `pc == x30 && pc == bl_pc+4` and resumes the caller while the callee
// is mid-body. NOT yet linked to a concrete guest failure (the vkQuake
// AllocBlock corruption reproduces with the direct call disabled too),
// but keep it in mind for miscompile hunts.
bool FrostJIT::direct_call_enabled() {
    static const bool on = !dbg().no_direct_call;
    return on;
}
// ── Compile-time layout checks ─────────────────────────────────────────
// The JIT hardcodes offsets into the CPU struct (REGS_OFF, SP_OFF, etc.)
// for direct memory access in generated x86 code. If the CPU struct layout
// ever changes, these static_asserts will catch it at compile time instead
// of producing silently-wrong JIT code.
static_assert(offsetof(CPU, regs)   == FrostJIT::REGS_OFF,   "CPU regs offset mismatch");
static_assert(offsetof(CPU, sp)     == FrostJIT::SP_OFF,     "CPU sp offset mismatch");
static_assert(offsetof(CPU, pc)     == FrostJIT::PC_OFF,     "CPU pc offset mismatch");
static_assert(offsetof(CPU, nzcv_host) == FrostJIT::NZCV_OFF, "CPU nzcv_host offset mismatch");
static_assert(offsetof(CPU, v)      == FrostJIT::V_OFF,      "CPU v offset mismatch");
static_assert(offsetof(CPU, v) % 16 == 0 && sizeof(VReg) == 16 && offsetof(VReg, hi) == 8,
              "each VReg is 16 aligned bytes, lo then hi");
static_assert(offsetof(CPU, fpcr)   == FrostJIT::FPCR_OFF,   "CPU fpcr offset mismatch");
static_assert(offsetof(CPU, fpsr)   == FrostJIT::FPSR_OFF,   "CPU fpsr offset mismatch");
// MRS/MSR TPIDR_EL0 / TPIDRRO_EL0 use these offsets as literals.
static_assert(offsetof(CPU, tpidr_el0)   == 808, "CPU tpidr_el0 offset mismatch");
static_assert(offsetof(CPU, tpidrro_el0) == 816, "CPU tpidrro_el0 offset mismatch");
// The JIT hardcodes element counts and sizes: regs[31] of 8 bytes and
// v[32] of 16 (vlo_off/vhi_off); a layout change must fail here, not in
// generated code.
static_assert(sizeof(CPU::regs) >= 31 * 8, "CPU::regs must hold 31 × 8-byte regs");
static_assert(sizeof(CPU::v) == 32 * 16, "CPU::v must be 32 × 16 bytes");
static_assert(sizeof(((CPU*)0)->regs[0]) == 8, "CPU reg element must be 8 bytes");
// ── Forward decls of slow-path helpers defined in X86Emitter.cpp ──────
// These are extern "C" so JIT-compiled code can call them by address
// without name-mangling concerns. The CPU* arg is used for SIGSEGV
// delivery when the memory access faults (UnmappedMemory).
//
// jit_interp_step() was moved to InterpreterBridge.cpp.
extern "C" {
    uint64_t jit_load_mem_slow(ExecutionContext* emu, CPU* cpu, uint64_t addr, int width);
    void     jit_store_mem_slow(ExecutionContext* emu, CPU* cpu, uint64_t addr, uint64_t val, int width);
}
} // namespace arm64emu
namespace arm64emu {
extern "C" uint64_t jit_call_helper(CPU* cpu, ExecutionContext* emu, uint64_t target_pc);
// ── Thread-local per-thread JIT state (Task 3: shared-JIT mode) ────────
// These are thread-local so that multiple threads sharing a single FrostJIT
// instance don't corrupt each other's watchdog/hotness counters. Each
// thread gets its own copy, initialized to the defaults.
thread_local uint64_t FrostJIT::tls_watchdog_last_pc_ = UINT64_MAX;
thread_local uint32_t FrostJIT::tls_watchdog_count_   = 0;
thread_local std::unordered_map<uint64_t, uint32_t> FrostJIT::tls_hot_pc_counts_;
thread_local FrostJIT::LastBlockCache FrostJIT::tls_last_block_;
thread_local uint64_t FrostJIT::tls_stat_exec_ = 0;
thread_local uint64_t FrostJIT::tls_stat_instr_ = 0;
thread_local FrostJIT::InlineCacheSet* FrostJIT::tls_inline_cache_ = nullptr;
thread_local uint32_t FrostJIT::tls_inline_cache_mask_ = 0;
thread_local uint32_t FrostJIT::tls_inline_cache_evictions_ = 0;
std::atomic<size_t> FrostJIT::inline_cache_bytes_{0};
std::atomic<uint64_t> FrostJIT::dispatch_caches_{0};
std::atomic<uint64_t> FrostJIT::cache_bumps_[6];
// The hot path reads a plain TLS pointer (no TLS-init call); a pthread key
// destructor frees the sets when a dispatching thread exits.
static pthread_key_t inline_cache_key() {
    static pthread_key_t key;
    static const int key_error = pthread_key_create(&key, [](void* sets) {
        // Key destructors run in the exiting thread, before its TLS is freed.
        FrostJIT::inline_cache_bytes_.fetch_sub((FrostJIT::tls_inline_cache_mask_ + 1) *
                                                sizeof(FrostJIT::InlineCacheSet), std::memory_order_relaxed);
        delete[] static_cast<FrostJIT::InlineCacheSet*>(sets);
    });
    (void)key_error;  // a failed key leaks the sets at thread exit, as before
    return key;
}
void FrostJIT::IblTable::resize(uint32_t count) {
    if (entries) inline_cache_bytes_.fetch_sub((mask + 1) * sizeof(IblEntry), std::memory_order_relaxed);
    delete[] entries;
    entries = new IblEntry[count];
    std::fill_n(entries, count, IblEntry{~0ULL, 0});
    inline_cache_bytes_.fetch_add(count * sizeof(IblEntry), std::memory_order_relaxed);
    mask = count - 1;
    pc_mask = mask << 2;
    epoch = &g_jit_preempt_epoch;
    replaced = 0;
}

FrostJIT::IblTable::~IblTable() {
    inline_cache_bytes_.fetch_sub((mask + 1) * sizeof(IblEntry), std::memory_order_relaxed);
    delete[] entries;
}

void FrostJIT::ensure_inline_cache() {
    if (tls_inline_cache_) return;
    tls_inline_cache_ = new InlineCacheSet[INLINE_CACHE_MIN_SETS];
    dispatch_caches_.fetch_add(1, std::memory_order_relaxed);  // rare: one per thread that dispatches
    tls_inline_cache_mask_ = INLINE_CACHE_MIN_SETS - 1;
    tls_inline_cache_evictions_ = 0;
    inline_cache_bytes_.fetch_add(INLINE_CACHE_MIN_SETS * sizeof(InlineCacheSet), std::memory_order_relaxed);
    pthread_setspecific(inline_cache_key(), tls_inline_cache_);
}
// Entries are only a cache of the block table, so growth starts empty.
void FrostJIT::grow_inline_cache() {
    const uint32_t sets = std::min<uint32_t>((tls_inline_cache_mask_ + 1) * 4, INLINE_CACHE_SETS);
    InlineCacheSet* grown = new InlineCacheSet[sets];
    inline_cache_bytes_.fetch_add((sets - (tls_inline_cache_mask_ + 1)) * sizeof(InlineCacheSet),
                                  std::memory_order_relaxed);
    delete[] tls_inline_cache_;
    tls_inline_cache_ = grown;
    tls_inline_cache_mask_ = sets - 1;
    tls_inline_cache_evictions_ = 0;
    pthread_setspecific(inline_cache_key(), tls_inline_cache_);
}
thread_local FrostJIT::DispatchStats FrostJIT::tls_dispatch_stats_;
// A fused group has one actual code range. Attribute the group's counters
// to its first guest PC without splitting it into different machine code.
template<class Emit>
auto FrostJIT::profile_ir(const IRInst& inst, bool grouped, Emit emit) {
    if (profile_sections_active_ && profile_body_begin_ == SIZE_MAX) profile_body_begin_ = code_buf_used_;
    if (!allocation_profile_active_ && !profile_sections_active_) return emit();
    const size_t begin = code_buf_used_;
    const auto before = regalloc_stats_;
    const uint64_t spills = vec_spills_, reloads = vec_reloads_, evictions = vec_evictions_;
    const auto result = emit();
    if (grouped && !result) return result;  // no match, ordinary emission follows
    regalloc_stats_t delta = regalloc_stats_;
    delta.spill_arm -= before.spill_arm; delta.spill_stack -= before.spill_stack;
    delta.reload_arm -= before.reload_arm; delta.reload_stack -= before.reload_stack;
    delta.evicts -= before.evicts; delta.rematerialized -= before.rematerialized;
    delta.rematerializable_spills_avoided -= before.rematerializable_spills_avoided;
    if (profile_sections_active_) {
        const bool spilled = delta.spill_arm + delta.spill_stack + delta.reload_arm + delta.reload_stack + delta.evicts +
                             (vec_spills_ - spills) + (vec_reloads_ - reloads) + (vec_evictions_ - evictions) != 0;
        profile_ranges_.push_back({begin, code_buf_used_, profile_op_kind(inst.op), spilled});
    }
    if (allocation_profile_active_) {
        InstructionEffects effects;
        const bool boundary = !instruction_effects(inst, effects) || effects.memory_operands;
        allocation_events_.push_back({inst.arm_pc, begin, code_buf_used_, unsigned(inst.op), delta,
            vec_spills_ - spills, vec_reloads_ - reloads, vec_evictions_ - evictions, boundary, grouped});
    }
    return result;
}

unsigned FrostJIT::compile_fp_group(const IRInst& inst, bool try_loop) {
    return profile_ir(inst, true, [&] {
        if (try_loop) {
            if (unsigned n = compile_fma_loop()) return n;
        }
        return compile_packed_fp_group();
    });
}

bool FrostJIT::compile_ir_inst(const IRInst& inst) {
    fp_hi_zeroed_vreg_ = -1;
    auto compile = [&]() {
        if (!vec_allocator_active_) return compile_ir_inst_body(inst);
        InstructionEffects effects;
        if (instruction_effects(inst, effects)) {
            if (effects.memory_operands) {
                // A guard that fails commits state and steps the instruction; with the cache switched off
                // below it would not publish the dirty pinned vectors. Emit it first, cache still active.
                if (inst.op == IROp::SIMD_STRUCT_MEM) {
                    emit_memory_guard(inst);
                    struct_guard_emitted_ = true;
                }
                for (int i = 0; i < vec_pinned_count_; ++i) {
                    const int v = vec_pinned_[i], xmm = vec_cache_[v];
                    const bool clobbered = (effects.xmm_clobbers >> xmm) & 1;
                    if (vec_valid_[v] && (vec_dirty_[v] || vec_written_this_block_[v]) &&
                        (clobbered || (effects.reads & (1u << v)))) vec_writeback_one(v);
                }
                vec_cache_active_ = false;
                const bool ends = compile_ir_inst_body(inst);
                vec_cache_active_ = true;
                for (int i = 0; i < vec_pinned_count_; ++i) {
                    const int v = vec_pinned_[i];
                    if ((effects.writes & (1u << v)) ||
                        ((effects.xmm_clobbers >> vec_cache_[v]) & 1))
                        vec_valid_[v] = vec_dirty_[v] = false;
                }
                return ends;
            }
            vec_prepare_operands(effects.reads | effects.recovery_reads, effects.writes);
            return compile_ir_inst_body(inst);
        }
        // Unknown effects may read/write any architectural vector and borrow
        // any XMM. Publish the loop core (including loop-carried writes), then
        // emit with memory authoritative. This is a boundary, not a block veto.
        vec_note_boundary(inst.op);
        vec_cache_writeback_all_pinned();
        vec_drop_dynamic();
        vec_cache_active_ = false;
        const bool ends = compile_ir_inst_body(inst);
        vec_cache_active_ = true;
        // The helper may have destroyed every XMM. Their memory homes are now
        // authoritative; reload fixed values only if a later instruction reads
        // them, rather than eagerly loading values about to be overwritten.
        for (int i = 0; i < vec_fixed_count_; ++i) vec_valid_[vec_pinned_[i]] = false;
        return ends;
    };
    return profile_ir(inst, false, compile);
}

bool FrostJIT::compile_ir_inst_body(const IRInst& inst) {
    if (fp_store_src_ >= 0) {
        // The deferred bridge's sole user is the store, at the same guest PC.
        const uint16_t src = static_cast<uint16_t>(fp_store_src_);
        fp_store_src_ = -1;
        const int xmm = (!vec_allocator_active_ || vec_valid_[src]) ? vec_xmm(src) : -1;
        if (inst.op == IROp::STORE_MEM && inst.src2 == fp_store_temp_ && xmm >= 0 &&
            compile_guarded_mem(inst, xmm)) return false;
        emit_fmov_helper(/*dir=*/1, /*field=*/0, src, src, fp_store_temp_);
    }
    if (compile_guarded_mem(inst)) return false;
    // An access without a deferred guard can reach the interpreter inline.
    if (inst.op == IROp::LOAD_MEM || inst.op == IROp::STORE_MEM)
        emit_carry_writes(cur_op_index_);
    emit_memory_guard(inst);
    // FP/SIMD ops are dispatched to
    // compile_ir_inst_fp_() (defined in Dispatch.cpp) before the
    // integer/memory/branch switch below. The FP handler sets
    // fp_handled_ to true if it recognized the op (regardless of
    // whether it ends the block), and returns the "ends_block" bool.
    // If fp_handled_ is false, the op is not an FP/SIMD op and we fall
    // through to the integer switch.
    fp_handled_ = false;
    bool ends_block = compile_ir_inst_fp_(inst);
    if (fp_handled_) return ends_block;
    // ALU / memory / branch cases are dispatched
    // to compile_ir_{alu,mem,branch}() (defined in CodeGen/Integer/*.cpp)
    // before the residual switch below. Each sub-dispatcher returns:
    //   -1 = not handled here (fall through to the next dispatcher)
    //    0 = handled, does NOT end the block (compile_ir_inst returns false)
    //    1 = handled AND ends the block (compile_ir_inst returns true)
    int ir_r;
    if ((ir_r = compile_ir_mem(inst))    >= 0) return ir_r == 1;
    if ((ir_r = compile_ir_alu(inst))    >= 0) return ir_r == 1;
    if ((ir_r = compile_ir_branch(inst)) >= 0) return ir_r == 1;
    switch (inst.op) {
        case IROp::NOP:
            return false;
        case IROp::CLEAR_EXCLUSIVE:
            // mov byte [cpu.excl_tag_valid], 0: no register, flag or XMM effect.
            emit_byte(0xC6); emit_modrm_disp(0, CPU_REG, offsetof(CPU, excl_tag_valid)); emit_byte(0);
            return false;
        case IROp::MEMORY_BARRIER:
            // x86 TSO never reorders load/load, load/store or store/store, so
            // DMB LD and DMB ST need no host instruction; the IR op still keeps
            // the optimizer from moving guest accesses across it. Only a younger
            // load passing an older store needs a fence. A locked read-modify-write
            // orders all loads and stores (Intel SDM: reads and writes are not
            // reordered with locked instructions) like MFENCE does for the
            // write-back memory guests see, at a quarter of the cost here; NOT
            // changes no flags, so lazy NZCV in RFLAGS survives. Linux's smp_mb()
            // is the same idea (lock addl $0,-4(%rsp)).
            if (inst.barrier_params().kind != BarrierKind::All) return false;
            emit_byte(0xF0);                                            // lock not qword [cpu.jit_fence_word]
            emit_byte(rex(true, false, false, CPU_REG >= 8));
            emit_byte(0xF7);
            emit_modrm_disp(2, CPU_REG, offsetof(CPU, jit_fence_word));
            return false;
        case IROp::ATOMIC: {
            // Native LSE atomics via x86 lock-prefixed instructions.
            // Fast path: access inside the reservation → lock op on
            // (window_base + addr). Slow path: outside it → CALL_INTERP,
            // which raises the fault.
            //
            // Operations (atom_op in inst.cond):
            //   CAS (≥0xC): lock cmpxchg
            //   SWP (0x8):   lock xchg
            //   LDADD (0x0): lock xadd (LD) / lock add (ST)
            //   STSET (0x3): lock or   (ST only)
            //   STCLR (0x1): lock and (ST only, ~src)
            //   LDSET/LDCLR/LDEOR (LD): CAS-loop
            //   SMAX/SMIN/UMAX/UMIN (4-7): CAS-loop with cmp+cmov
            //
            // inst.imm = ARM reg index (rt for non-CAS, rs for CAS) for
            //   slow-path result reload. (CAS desired value arrives in
            //   src2, not immr.)
            const AtomicParams ap = inst.atomic_params();
            uint8_t atom_op = ap.atom_op;
            bool is_load = ap.is_load;
            int w = ap.width;
            bool is_64 = (w == 8);
            bool is_16 = (w == 2);
            bool is_8 = (w == 1);
            // Byte forms use the even x86 opcode (r/m8) of each odd r/m16/32/64
            // opcode; a 32-bit op would rewrite the three neighbouring bytes.
            // Results are zero-extended to 64 bits: ARM writes
            // ZeroExtend(old), and a successful cmpxchg leaves RAX untouched
            // (including bits above the operand size).
            auto emit_zero_extend_rax = [&]() {
                if (is_8)       { emit_byte(0x0F); emit_byte(0xB6); emit_byte(0xC0); } // movzx eax, al
                else if (is_16) { emit_byte(0x0F); emit_byte(0xB7); emit_byte(0xC0); } // movzx eax, ax
                else if (!is_64) { emit_byte(0x89); emit_byte(0xC0); }                 // mov eax, eax
            };
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            flush_invalidate_host_regs(MEM_CLOBBER);
            // Load base address → RAX.
            load_vreg_to_reg(RAX, inst.src1);
            emit_untag_data_address(RAX);
            size_t jae_patch = 0;
            if (!memory_fault_stub_) {
                emit_window_limit(RDX, w);
                emit_cmp_reg(RAX, RDX);
                jae_patch = emit_jcc_rel32_placeholder(7); // JA → slow
            }
            // ── Fast path: direct window ──
            emit_add_reg(RAX, WIN_REG);  // RAX = window_base + addr
            // Load operand → RCX. For CAS, src2 = desired (rt). For others,
            // src2 = operand (rs). CAS also reads the current mapping of Rs.
            load_vreg_to_reg(RCX, inst.src2);  // RCX = desired (CAS) or operand
            // Helper: emit REX + opcode + modrm for a lock instruction.
            // reg = the register operand, base = RAX (host address).
            auto emit_lock_op = [&](uint8_t opcode, int reg) {
                register_memory_fault_site();
                emit_byte(0xF0);  // LOCK
                if (is_64) emit_byte(0x48);
                else if (is_16) emit_byte(0x66);
                emit_byte(is_8 ? opcode - 1 : opcode);
                emit_byte(modrm(0, reg & 7, RAX & 7));  // [rax], reg
            };
            auto emit_zero_extend_rcx = [&]() {
                if (is_8)       { emit_byte(0x0F); emit_byte(0xB6); emit_byte(0xC9); } // movzx ecx, cl
                else if (is_16) { emit_byte(0x0F); emit_byte(0xB7); emit_byte(0xC9); } // movzx ecx, cx
            };
            if (atom_op >= 0xC) {
                // CAS: lock cmpxchg [R9], RCX
                // x86 cmpxchg: if RAX == [mem], [mem]=RCX; else RAX = old.
                // ARM CAS: old=[Xn]; if old==Ws, [Xn]=Wt; Ws=old.
                // Map: RAX=Ws(expected from the current guest mapping), [mem]=Wt(RCX=desired).
                emit_mov_reg(R9, RAX);              // R9 = host addr
                // A self-loop may have rewritten Rs in a pin without updating cpu.regs.
                // In this operand position register 31 is XZR, not SP.
                if (ap.reg_idx == 31) emit_mov_imm32(RAX, 0);
                else load_vreg_to_reg(RAX, ap.reg_idx);
                // lock cmpxchg [R9], RCX
                register_memory_fault_site();
                emit_byte(0xF0);                    // LOCK
                if (is_16) emit_byte(0x66);         // operand-size prefix
                emit_byte(is_64 ? 0x49 : 0x41);     // REX must follow all legacy prefixes
                emit_byte(0x0F); emit_byte(is_8 ? 0xB0 : 0xB1);  // cmpxchg r/m, r
                emit_byte(0x09);                    // modrm(0, rcx, r9)
                emit_zero_extend_rax();
                if (is_load) {
                    store_reg_to_vreg(inst.dest, RAX);
                }
            } else if (atom_op == 0x8) {
                // SWP: lock xchg [RAX], RCX (RCX gets old value)
                emit_lock_op(0x87, RCX);
                emit_zero_extend_rcx();
                if (is_load) store_reg_to_vreg(inst.dest, RCX);
            } else if (atom_op == 0x0) {
                // LDADD/STADD
                if (is_load) {
                    // LDADD: lock xadd [RAX], RCX (RCX gets old value)
                    // XADD is a 2-byte opcode (0F C1) — can't use emit_lock_op.
                    register_memory_fault_site();
                    emit_byte(0xF0);  // LOCK
                    if (is_64) emit_byte(0x48);
                    else if (is_16) emit_byte(0x66);
                    emit_byte(0x0F); emit_byte(is_8 ? 0xC0 : 0xC1);  // xadd r/m, r
                    emit_byte(modrm(0, RCX & 7, RAX & 7));
                    emit_zero_extend_rcx();
                    if (!memory_fault_stub_) store_reg_to_vreg(inst.dest, RCX);
                } else {
                    // STADD: lock add [RAX], RCX
                    emit_lock_op(0x01, RCX);
                }
            } else if (atom_op == 0x3 && !is_load) {
                // STSET: lock or [RAX], RCX
                emit_lock_op(0x09, RCX);
            } else if (atom_op == 0x1 && !is_load) {
                // STCLR: lock and [RAX], ~RCX
                emit_not_reg(RCX);
                emit_lock_op(0x21, RCX);  // and r/m, r
            } else {
                // LDSET/LDCLR/LDEOR (LD variants): CAS-loop.
                //   R9 = addr
                //   RCX = src (operand, preserved across iterations)
                //   RDX = ~src (for LDCLR only; preserved across iterations)
                //   retry:
                //     RAX = [R9]                 ; reload old
                //     R8  = RAX                  ; copy old
                //     R8  = R8 OP RCX (or RDX)   ; recompute new from CURRENT old
                //     lock cmpxchg [R9], R8      ; if RAX == [R9], [R9]=R8
                //     jnz retry                  ; else RAX = [R9] (new old), retry
                //   dest = RAX (old value)
                //
                // R8 is recomputed from the CURRENT old value on every retry: on CAS failure RAX holds the new [mem], so a value
                // computed once before the loop would make the retrying cmpxchg write the ORIGINAL old OP src (silently wrong RMW
                // results for LDCLR/LDEOR/LDSET under multi-threaded contention).
                //
                // The AND/XOR/OR opcodes use REX 0x49 (W=1, R=0, B=1), so the reg field stays rcx and rm extends to r8:
                // `and r8, rcx`. REX 0x4D would set REX.R and encode `and r8, r9`, and R9 holds the host address, not the operand.
                emit_mov_reg(R9, RAX);  // R9 = host addr
                // For LDCLR, precompute ~src into RDX (preserved across iterations).
                // RDX is already invalidated above and clobbered by idiv; safe to use.
                if (atom_op == 0x1) {
                    // mov rdx, rcx (48 89 CA)
                    emit_byte(0x48); emit_byte(0x89); emit_byte(0xCA);
                    // not rdx — width-sensitive
                    if (is_16) emit_byte(0x66);
                    if (is_64) { emit_byte(0x48); emit_byte(0xF7); emit_byte(0xD2); }
                    else       {                  emit_byte(0xF7); emit_byte(0xD2); }
                    invalidate_host_regs(1u << RDX);
                }
                // SMAX/SMIN/UMAX/UMIN compare 64-bit sign/zero extensions of
                // both operands; cmpxchg then uses only the operand-size part.
                const bool is_minmax = atom_op >= 0x4 && atom_op <= 0x7;
                const bool is_signed = atom_op == 0x4 || atom_op == 0x5;
                if (is_minmax) {
                    if (is_signed) {
                        if (is_8)       { emit_byte(0x48); emit_byte(0x0F); emit_byte(0xBE); emit_byte(0xC9); } // movsx rcx, cl
                        else if (is_16) { emit_byte(0x48); emit_byte(0x0F); emit_byte(0xBF); emit_byte(0xC9); } // movsx rcx, cx
                        else if (!is_64) { emit_byte(0x48); emit_byte(0x63); emit_byte(0xC9); }                // movsxd rcx, ecx
                    } else if (!is_64) {
                        emit_zero_extend_rcx();
                        if (!is_8 && !is_16) { emit_byte(0x89); emit_byte(0xC9); }                             // mov ecx, ecx
                    }
                }
                // CAS loop start: reload old value from memory.
                size_t loop_start = code_buf_used_;
                // RAX = [R9], extended to 64 bits.
                register_memory_fault_site();
                if (is_64)            { emit_byte(0x49); emit_byte(0x8B); emit_byte(0x01); }               // mov rax, [r9]
                else if (is_minmax && is_signed) {
                    if (is_8)       { emit_byte(0x49); emit_byte(0x0F); emit_byte(0xBE); emit_byte(0x01); }  // movsx rax, byte [r9]
                    else if (is_16) { emit_byte(0x49); emit_byte(0x0F); emit_byte(0xBF); emit_byte(0x01); }  // movsx rax, word [r9]
                    else            { emit_byte(0x49); emit_byte(0x63); emit_byte(0x01); }                   // movsxd rax, [r9]
                }
                else if (is_8)        { emit_byte(0x41); emit_byte(0x0F); emit_byte(0xB6); emit_byte(0x01); } // movzx eax, byte [r9]
                else if (is_16)       { emit_byte(0x41); emit_byte(0x0F); emit_byte(0xB7); emit_byte(0x01); } // movzx eax, word [r9]
                else                  { emit_byte(0x41); emit_byte(0x8B); emit_byte(0x01); }               // mov eax, [r9]
                // R8 = RAX (mov r8, rax = 4C 8B C0)
                emit_byte(0x4C); emit_byte(0x8B); emit_byte(0xC0);
                // Compute new = R8 OP RCX (or R8 AND RDX for LDCLR).
                // REX: W=1 (64-bit) or 0 (32/16-bit), R=0 (reg = rcx/rdx, no extend), B=1 (rm = r8)
                //   → 0x49 for 64-bit, 0x41 for 32/16-bit
                // modrm: 11 001 000 = 0xC8 (reg=001=rcx, rm=000=r8-low-3) for XOR/OR
                // modrm: 11 010 000 = 0xD0 (reg=010=rdx, rm=000=r8-low-3) for LDCLR's AND
                switch (atom_op) {
                    case 0x1: // LDCLR: new = old & ~src = r8 & rdx
                        if (is_16) emit_byte(0x66);
                        if (is_64) emit_byte(0x49); else emit_byte(0x41);
                        emit_byte(0x21); emit_byte(0xD0);  // and r8, rdx
                        break;
                    case 0x2: // LDEOR: new = old ^ src = r8 ^ rcx
                        if (is_16) emit_byte(0x66);
                        if (is_64) emit_byte(0x49); else emit_byte(0x41);
                        emit_byte(0x31); emit_byte(0xC8);  // xor r8, rcx
                        break;
                    case 0x3: // LDSET: new = old | src = r8 | rcx
                        if (is_16) emit_byte(0x66);
                        if (is_64) emit_byte(0x49); else emit_byte(0x41);
                        emit_byte(0x09); emit_byte(0xC8);  // or r8, rcx
                        break;
                    default: {  // SMAX/SMIN/UMAX/UMIN: r8 = src when it wins
                        static constexpr uint8_t take_src[4] = {
                            0x4C,   // SMAX: old <  src (cmovl)
                            0x4F,   // SMIN: old >  src (cmovg)
                            0x42,   // UMAX: old <  src (cmovb)
                            0x47};  // UMIN: old >  src (cmova)
                        emit_byte(0x49); emit_byte(0x39); emit_byte(0xC8);   // cmp r8, rcx
                        emit_byte(0x4C); emit_byte(0x0F);
                        emit_byte(take_src[atom_op - 0x4]); emit_byte(0xC1); // cmovcc r8, rcx
                        break;
                    }
                }
                // lock cmpxchg [R9], R8
                // REX.WRB (0x4D) = W=1, R=1(reg→r8), B=1(rm→r9).
                register_memory_fault_site();
                emit_byte(0xF0);                    // LOCK
                if (is_16) emit_byte(0x66);
                emit_byte(is_64 ? 0x4D : 0x45);     // REX must follow all legacy prefixes
                emit_byte(0x0F); emit_byte(is_8 ? 0xB0 : 0xB1);  // cmpxchg r/m, r
                emit_byte(0x01);                    // modrm(0, r8, r9) = 00 000 001
                // jnz loop_start (retry if CAS failed)
                int32_t loop_rel = static_cast<int32_t>(loop_start - (code_buf_used_ + 6));
                emit_byte(0x0F); emit_byte(0x85); emit_u32(static_cast<uint32_t>(loop_rel));
                if (is_minmax && is_signed) emit_zero_extend_rax();
                if (is_load) {
                    store_reg_to_vreg(inst.dest, RAX);
                }
            }
            if (!memory_fault_stub_) {
                // Jump past slow path.
                size_t jmp_past = emit_jmp_rel32_placeholder();
                // ── Slow path: outside the reservation → CALL_INTERP ──
                size_t slow_path = code_buf_used_;
                patch_jcc_rel32(jae_patch, static_cast<int32_t>(slow_path - (jae_patch + 6)));
                emit_call_interp(inst.arm_pc, false);
                // Reload result: inst.imm = ARM reg index (rt for non-CAS,
                // rs for CAS). The interpreter wrote the old value there.
                if (is_load && inst.dest != 0) {
                    emit_load_arm(RAX, static_cast<int>(ap.reg_idx));
                    store_reg_to_vreg(inst.dest, RAX);
                }
                int32_t end_rel = static_cast<int32_t>(code_buf_used_ - (jmp_past + 5));
                patch_jmp_rel32(jmp_past, end_rel);
            }
            invalidate_host_regs(MEM_CLOBBER);
            // Recovery leaves the frame. Only a successful XADD reaches this point,
            // so the next guest write can consume the zero-extended old value in RCX.
            if (memory_fault_stub_ && atom_op == 0 && is_load) set_vreg_reg(inst.dest, RCX);
            return false;
        }
        case IROp::LDXR_FAST: {
            if (compile_llsc_native(inst)) return false;
            // Fast LDXR via C helper — bypasses interpreter decode.
            // Args: RDI=emu, RSI=cpu, RDX=addr, RCX=width
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            flush_invalidate_host_regs(MEM_CLOBBER);
            emit_mov_imm64(RAX, inst.arm_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_load_emu(RDI);
            emit_mov_reg(RSI, CPU_REG);
            load_vreg_to_reg(RDX, inst.src1);
            emit_mov_imm32(RCX, inst.llsc_width() | (inst.llsc_exclusive() ? 0 : 0x100));
            emit_push(WIN_REG);
            emit_call_aligned(&jit_ldxr, 1);
            emit_pop(WIN_REG);
            store_reg_to_vreg(inst.dest, RAX);
            invalidate_host_regs(MEM_CLOBBER);
            return false;
        }
        case IROp::STXR_FAST: {
            if (compile_llsc_native(inst)) return false;
            // Fast STXR via C helper — bypasses interpreter decode.
            // Args: RDI=emu, RSI=cpu, RDX=addr, RCX=val, R8=width
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            flush_invalidate_host_regs(MEM_CLOBBER);
            emit_mov_imm64(RAX, inst.arm_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_load_emu(RDI);
            emit_mov_reg(RSI, CPU_REG);
            load_vreg_to_reg(RDX, inst.src1);
            load_vreg_to_reg(RCX, inst.src2);
            emit_mov_imm32(R8, inst.llsc_width());
            emit_push(WIN_REG);
            emit_call_aligned(&jit_stxr, 1);
            emit_pop(WIN_REG);
            store_reg_to_vreg(inst.dest, RAX);
            invalidate_host_regs(MEM_CLOBBER);
            return false;
        }
        case IROp::STLR_FAST: {
            if (compile_llsc_native(inst)) return false;
            // Fast STLR via C helper — bypasses interpreter decode.
            // Args: RDI=emu, RSI=cpu, RDX=addr, RCX=val, R8=width
            clobber_flags();
            constexpr uint16_t MEM_CLOBBER = ALLOC_CALLER_SAVED_MASK;
            flush_invalidate_host_regs(MEM_CLOBBER);
            emit_mov_imm64(RAX, inst.arm_pc);
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_load_emu(RDI);
            emit_mov_reg(RSI, CPU_REG);
            load_vreg_to_reg(RDX, inst.src1);
            load_vreg_to_reg(RCX, inst.src2);
            emit_mov_imm32(R8, inst.llsc_width());
            emit_push(WIN_REG);
            emit_call_aligned(&jit_stlr, 1);
            emit_pop(WIN_REG);
            invalidate_host_regs(MEM_CLOBBER);
            return false;
        }
        case IROp::ADDS: case IROp::SUBS: {
            // ADD/SUB and CMP accept any GPRs. Keep cached operands in
            // place instead of spilling them through fixed RAX/RCX homes.
            // The op rewrites all of NZCV, so flags still held in the host are
            // dead: drop them rather than materializing them to pstate (nine
            // instructions that also clobber RAX/RCX/RDX). Every earlier reader
            // is already emitted, and an op that can fault or exit between a
            // setter and this one materialized them itself.
            flags_in_host_ = false;
            // A constant second operand (CMP/SUBS/ADDS with an immediate) folds
            // into the instruction: no register, no `mov r, imm`. The 32-bit
            // form takes the low 32 bits as they are; the 64-bit form needs the
            // value to survive imm32 sign extension. A folded CMN compares with -k.
            {
                const bool imm_sub = inst.op == IROp::SUBS;
                const bool imm_32 = inst.addsub_params().bits == 32;
                const bool imm_discard = (inst.dest == 0 && !pin_dest_active_) ||
                    (inst.dest > 32 && inst.dest < vreg_last_use_op_.size() &&
                     cur_op_index_ < kill_ops_ &&
                     vreg_last_use_op_[inst.dest] <= static_cast<int>(cur_op_index_));
                const bool cmn = !imm_sub && imm_discard;
                auto cit = jit_consts_.find(inst.src2);
                if (cit != jit_consts_.end() && inst.src1 != inst.src2 && inst.dest != inst.src2 &&
                    (!cmn || jit_analysis::can_fold_cmn(cit->second)) && vreg_last_use_this_op(inst.src2)) {
                    const int64_t c = static_cast<int64_t>(cit->second);
                    if (imm_32 || static_cast<int64_t>(static_cast<int32_t>(c)) == c) {
                        const int32_t imm = static_cast<int32_t>(cmn ? -c : c);
                        kill_vreg(inst.src2);
                        const int s1 = ensure_vreg(inst.src1);
                        int d = s1;
                        if (!imm_discard) {
                            if (inst.dest == inst.src1) d = s1;
                            else if (inst.src1 > 32 && vreg_last_use_this_op(inst.src1) &&
                                     !(pinned_host_regs_ & (1u << s1))) d = s1;
                            else if (const int pin = pin_for_dest(inst.dest, s1); pin >= 0) d = pin;
                            else d = alloc_reg_excluding(s1, -1);
                            if (d != s1) emit_mov_reg(d, s1);
                        }
                        if (const uint8_t prefix = rex(!imm_32, false, false, d >= 8); prefix != 0x40) emit_byte(prefix);
                        const int kind = imm_discard ? 7 : imm_sub ? 5 : 0;  // cmp / sub / add
                        if (imm >= -128 && imm <= 127) {
                            emit_byte(0x83); emit_byte(modrm(3, kind, d & 7)); emit_byte(static_cast<uint8_t>(imm));
                        } else {
                            emit_byte(0x81); emit_byte(modrm(3, kind, d & 7)); emit_u32(static_cast<uint32_t>(imm));
                        }
                        flags_in_host_ = true;
                        flags_match_pstate_ = false;
                        flags_from_sub_ = imm_sub || cmn;
                        if (!imm_discard) set_vreg_reg(inst.dest, d);
                        return false;
                    }
                }
            }
            const bool is_sub = inst.op == IROp::SUBS;
            const bool is_32bit = inst.addsub_params().bits == 32;
            if (lazy_load_vreg_ >= 0) {
                // The second operand is a register nothing else reads
                // (lazy_load_): CMP r, [cpu.regs]. The 32-bit form reads the
                // low half of the little-endian home.
                const bool discard = (inst.dest == 0 && !pin_dest_active_) ||
                    (inst.dest > 32 && inst.dest < vreg_last_use_op_.size() &&
                     cur_op_index_ < kill_ops_ &&
                     vreg_last_use_op_[inst.dest] <= static_cast<int>(cur_op_index_));
                if (is_sub && discard && inst.src2 == lazy_load_vreg_ && inst.src1 != inst.src2) {
                    const int arch = lazy_load_arch_;
                    lazy_load_vreg_ = -1;
                    const int a = ensure_vreg(inst.src1);
                    if (const uint8_t prefix = rex(!is_32bit, a >= 8, false, false); prefix != 0x40) emit_byte(prefix);
                    emit_byte(0x3B);  // cmp r, r/m
                    emit_modrm_disp(a, CPU_REG, REGS_OFF + 8 * arch);
                    flags_in_host_ = true;
                    flags_match_pstate_ = false;
                    flags_from_sub_ = true;
                    return false;
                }
                materialize_lazy_load();
            }
            int s1, s2;
            ensure_two_vregs(inst.src1, inst.src2, &s1, &s2);
            // CMP normally has an unused temporary destination in the IR.
            // Restrict this test to body liveness.
            const bool discard_result = (inst.dest == 0 && !pin_dest_active_) ||
                (inst.dest > 32 && inst.dest < vreg_last_use_op_.size() &&
                 cur_op_index_ < kill_ops_ &&
                 vreg_last_use_op_[inst.dest] <= static_cast<int>(cur_op_index_));
            auto consumable = [&](int v, int r) {
                return v > 32 && vreg_last_use_this_op(v) &&
                    !(pinned_host_regs_ & (1u << r));
            };
            int d = s1;
            if (!(is_sub && discard_result)) {
                if (!discard_result && inst.dest == inst.src1) d = s1;
                else if (!is_sub && !discard_result && inst.dest == inst.src2) d = s2;
                else if (consumable(inst.src1, s1)) d = s1;
                else if (!is_sub && consumable(inst.src2, s2)) d = s2;
                else if (const int pin = pin_for_dest(inst.dest, s1, s2); pin >= 0) d = pin;
                else d = alloc_reg_excluding(s1, s2 == s1 ? -1 : s2);
                // Addition may consume src2 in place; subtraction must
                // retain operand order, including equal-source aliases.
                if (!is_sub && d == s2) s2 = s1;
                else if (d != s1) emit_mov_reg(d, s1);
            }
            // A 32-bit ADD/SUB already zeroes the upper result bits. CMP
            // leaves the full input value untouched in either width.
            if (const uint8_t prefix = rex(!is_32bit, s2 >= 8, false, d >= 8); prefix != 0x40) emit_byte(prefix);
            emit_byte(is_sub ? (discard_result ? 0x39 : 0x29) : 0x01);
            emit_byte(modrm(3, s2 & 7, d & 7));
            flags_in_host_ = true;
            flags_match_pstate_ = false;
            flags_from_sub_ = is_sub;
            if (!discard_result) set_vreg_reg(inst.dest, d);
            else if (!is_sub) {
                // CMN consumed a scratch result; do not leave a mapping
                // claiming that the overwritten register still holds src1/2.
                int old = reg_vreg_[d];
                if (old >= 0) kill_vreg(old);
            }
            return false;
        }
        case IROp::TST: {
            const TstParams tp = inst.tst_params();
            // TEST reads its operands without modifying either mapping and
            // rewrites all of NZCV: held host flags are dead (see ADDS/SUBS).
            flags_in_host_ = false;
            if (cur_op_index_ > 0 && fold_ands_imm(cur_op_index_ - 1)) return false;
            auto cit = jit_consts_.find(inst.src2);
            const uint64_t mask = cit == jit_consts_.end() ? 0 : cit->second;
            const auto c = static_cast<int64_t>(mask);
            if (cit != jit_consts_.end() && inst.src1 != inst.src2 &&
                vreg_last_use_this_op(inst.src2) &&
                (!tp.sf || static_cast<int64_t>(static_cast<int32_t>(c)) == c)) {
                kill_vreg(inst.src2);
                const int src = ensure_vreg(inst.src1);
                const uint32_t imm = static_cast<uint32_t>(mask);
                // The byte result has the same Z and cannot set N only if
                // the mask excludes bit 7 as well as all higher bits.
                if (imm <= 0x7f) {
                    if (src >= 4) emit_byte(rex(false, false, false, src >= 8));
                    emit_byte(src == RAX ? 0xA8 : 0xF6);
                    if (src != RAX) emit_byte(modrm(3, 0, src & 7));
                    emit_byte(static_cast<uint8_t>(imm));
                } else {
                    if (tp.sf || src >= 8) emit_byte(rex(tp.sf, false, false, src >= 8));
                    emit_byte(src == RAX ? 0xA9 : 0xF7);
                    if (src != RAX) emit_byte(modrm(3, 0, src & 7));
                    emit_u32(imm);
                }
            } else {
                int s1, s2;
                ensure_two_vregs(inst.src1, inst.src2, &s1, &s2);
                emit_byte(rex(tp.sf, s2 >= 8, false, s1 >= 8));
                emit_byte(0x85);
                emit_byte(modrm(3, s2 & 7, s1 & 7));
            }
            flags_in_host_ = true;
            flags_match_pstate_ = false;
            flags_from_sub_ = false;
            return false;
        }
        case IROp::TST_ZERO: {
            // Should not be reached — CBZ/CBNZ now use BRCOND_ZERO.
            // Fallback: treat as TST(val, val).
            int s1 = ensure_vreg(inst.src1, RAX);
            emit_test_reg(s1, s1);
            flags_in_host_ = true;
            flags_match_pstate_ = false;
            flags_from_sub_ = false;
            return false;
        }
        // Defensive fallback: CSINC/CSINV/CSNEG are normally decomposed
        // to ADD+NOT+NEG + CSEL in Integer.cpp, so the JIT only sees
        // IROp::CSEL. If a future change re-emits these, fall back to the
        // interpreter (correct but slow) instead of crashing.
        case IROp::CSINC: case IROp::CSINV: case IROp::CSNEG: {
            emit_call_interp(inst.arm_pc, false);
            kill_vreg(inst.dest);
            {
                int d = alloc_reg();
                int rd = static_cast<int>(inst.csin_rd());
                emit_load_arm(d, rd);
                set_vreg_reg(inst.dest, d);
            }
            return false;
        }
        case IROp::BR: {
            int s = ensure_vreg(inst.src1, RAX);
            // BR always ends the block: commit the
            // architectural registers; scratch values, the target included, die
            // here and need no stack store. The target stays in s for the mov.
            flush_all_vregs_exit();
            if (s != RAX) emit_mov_reg(RAX, s);
            rax_holds_next_pc_ = true;
            unchainable_end_ = true;  // indirect branch — target is dynamic
            indirect_exit_ = true;    // ...but the IBL probe can still chain it
            return true;
        }
        case IROp::ADCS: case IROp::SBCS: {
            // Native ADCS/SBCS using x86 ADC/SBB.
            //   ADCS: dst = src1 + src2 + C, set flags
            //   SBCS: dst = src1 - src2 - 1 + C, set flags
            // x86 ADC: dst = dst + src + CF
            // x86 SBB: dst = dst - src - CF
            // ARM C = x86 CF for ADC (carry out).
            // ARM C = NOT x86 CF for SBB (NOT borrow).
            //
            // We must load the C flag from pstate into x86 CF first.
            // emit_load_flags_from_pstate yields SUB convention
            // (x86 CF = NOT ARM C), which SBCS uses directly; ADCS needs
            // ADD convention (x86 CF = ARM C), so it then emits cmc.
            bool is_sub = (inst.op == IROp::SBCS);
            bool is_32bit = (inst.addsub_params().bits == 32);
            // Load flags from pstate (we need CF in x86 CF).
            // If flags_in_host_, materialize first (to preserve pstate),
            // then we already have flags in host.
            if (flags_in_host_) {
                // Materialize to pstate (clobbers RAX/RCX/RDX).
                emit_pushfq();
                constexpr uint16_t FLAGS3a = (1u<<RAX)|(1u<<RCX)|(1u<<RDX);
                flush_dirty_host_regs(FLAGS3a);
                if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
                emit_popfq();
                invalidate_host_regs(FLAGS3a);
                // Host flags are in the convention indicated by flags_from_sub_.
                // For SBCS: need SUB convention (x86 CF = NOT ARM C).
                //   If flags_from_sub_=true: already SUB. OK.
                //   If flags_from_sub_=false: ADD convention. Need cmc.
                // For ADCS: need ADD convention (x86 CF = ARM C).
                //   If flags_from_sub_=false: already ADD. OK.
                //   If flags_from_sub_=true: SUB convention. Need cmc.
                if (is_sub && !flags_from_sub_) {
                    emit_byte(0xF5);  // cmc: ADD → SUB
                } else if (!is_sub && flags_from_sub_) {
                    emit_byte(0xF5);  // cmc: SUB → ADD
                }
            } else {
                // emit_load_flags_from_pstate only clobbers
                // RAX/RCX/RDX. Use targeted flush+invalidate to preserve
                // vregs cached in every other register.
                // No pushfq/popfq: the goal is to LOAD flags, and
                // popfq would restore the pre-load (garbage) flags.
                constexpr uint16_t FLAGS3 = (1u << RAX) | (1u << RCX) | (1u << RDX);
                flush_dirty_host_regs(FLAGS3);
                flush_scratch_host_regs(FLAGS3);
                emit_load_flags_from_pstate();
                // Normalize CF to SUB convention (x86 CF = NOT ARM C).
                invalidate_host_regs(FLAGS3);
                // For SBCS: CF is now NOT ARM C. Correct.
                // For ADCS: need ARM C. cmc to invert.
                if (!is_sub) {
                    emit_byte(0xF5);  // cmc: SUB → ADD
                }
            }
            // Force src1 into RAX, src2 into RCX (same pattern as SHL/ADDS).
            force_two_vregs_to(inst.src1, RAX, inst.src2, RCX);
            int s1 = RAX, s2 = RCX;
            int d;
            if (inst.dest == inst.src1 && inst.dest != 0) {
                d = s1;
                vreg_dirty_[inst.dest] = true;
                dirty_host_regs_ |= (1u << s1);  // maintain dirty-bitmask invariant
                vreg_last_use_[inst.dest] = ++regalloc_lru_counter_;
            } else if (inst.dest != 0) {
                // RCX holds src2 (an unmapped copy when src1 == src2), so
                // it must not become the destination the mov overwrites.
                const uint32_t saved_pins = pinned_host_regs_;
                pinned_host_regs_ |= 1u << s2;
                d = alloc_reg_for(inst.dest, s1);
                pinned_host_regs_ = saved_pins;
                if (d != s1) emit_mov_reg(d, s1);
            } else {
                d = s1;
            }
            if (is_32bit) {
                // 32-bit ADC/SBB already clears the destination's upper half.
                bool need_rex = (s2 >= 8) || (d >= 8);
                if (need_rex) emit_byte(rex(false, s2>=8, false, d>=8));
                if (is_sub) { emit_byte(0x19); emit_byte(modrm(3, s2&7, d&7)); }
                else        { emit_byte(0x11); emit_byte(modrm(3, s2&7, d&7)); }
            } else {
                if (is_sub) emit_sbb_reg(d, s2);
                else        emit_adc_reg(d, s2);
            }
            flags_in_host_ = true;
            flags_match_pstate_ = false;
            flags_from_sub_ = is_sub;  // SBB: ARM C = NOT CF; ADC: ARM C = CF
            if (inst.dest == 0) kill_vreg(inst.src1);
            return false;
        }
        // ── MRS — read system register ───────────────────────────────
        case IROp::MRS: {
            // inst.imm encodes the system register (op1/crn/crm/op2/op0).
            // We handle TPIDR_EL0, TPIDRRO_EL0, FPCR, FPSR, NZCV natively.
            // ID registers (CTR_EL0, DCZID_EL0, MIDR_EL1, MVFR*) return
            // fixed values matching the interpreter. Unknown registers
            // return 0.
            clobber_flags();  // xor d,d and emit_load don't preserve flags
            uint64_t sys = inst.mrs_idx();
            uint8_t op1 = (sys >> 16) & 0x7;
            uint8_t crn = (sys >> 12) & 0xF;
            uint8_t crm = (sys >> 8) & 0xF;
            uint8_t op2 = (sys >> 4) & 0x7;
            int d = alloc_reg_for(inst.dest, RAX);
            int32_t off = -1;
            uint64_t imm_val = 0;
            bool use_imm = false;
            if (op1 == 3 && crn == 13 && crm == 0 && op2 == 2) {
                off = 808;  // TPIDR_EL0
            } else if (op1 == 3 && crn == 13 && crm == 0 && op2 == 3) {
                off = 816;  // TPIDRRO_EL0
            } else if (op1 == 3 && crn == 4 && crm == 2 && op2 == 0) {
                // NZCV — the clobber_flags() above already stored the host flags to
                // pstate (after flushing dirty RAX/RCX/RDX vregs) and cleared
                // flags_in_host_, so nothing is pending here. A second
                // materialize would overwrite RAX before its dirty vreg is flushed.
                // nzcv_host → architectural bits 31:28. With C restored
                // (CF inverted) and only N15 Z14 C8 V0 kept, one multiply by
                // (1<<16)|(1<<21)|(1<<28) puts them at 31..28; the other
                // partial products land on distinct lower bits (or past bit
                // 31), so nothing carries into the field the mask keeps.
                flush_invalidate_host_regs(1u << RAX);
                int d2 = alloc_reg_for(inst.dest, RAX);
                emit_load32(RAX, CPU_REG, NZCV_OFF);
                emit_byte(0x35); emit_u32(kHostC);                     // xor eax, CF → C
                emit_byte(0x25); emit_u32(kHostN | kHostZ | kHostC | kHostV);  // and eax
                if (d2 >= 8) emit_byte(0x44);                          // REX.R
                emit_byte(0x69); emit_byte(modrm(3, d2 & 7, RAX));     // imul d2, eax, imm32
                emit_u32((1u << 16) | (1u << 21) | (1u << 28));
                // and r/m32, 0xF0000000 — 32-bit op (no REX.W) zero-extends.
                if (d2 >= 8) emit_byte(0x41);
                emit_byte(0x81); emit_byte(modrm(3, 4, d2 & 7));
                emit_u32(0xF0000000u);
                set_vreg_reg(inst.dest, d2);
                return false;
            } else if (op1 == 3 && crn == 4 && crm == 4 && op2 == 0) {
                off = FPCR_OFF;  // FPCR
            } else if (op1 == 3 && crn == 4 && crm == 4 && op2 == 1) {
                off = FPSR_OFF;  // FPSR
            } else if (op1 == 3 && crn == 0 && crm == 0 && op2 == 1) {
                imm_val = 0x8444C004; use_imm = true;  // CTR_EL0
            } else if (op1 == 3 && crn == 0 && crm == 0 && op2 == 7) {
                imm_val = (1u << 4); use_imm = true;  // DCZID_EL0 (no DC ZVA)
            } else if (op1 == 3 && crn == 0 && crm == 0 && op2 == 0) {
                imm_val = 0x410FD080; use_imm = true;  // MIDR_EL1 (Cortex-A72)
            } else if (op1 == 3 && crn == 0 && crm == 0 && op2 == 5) {
                imm_val = 0x10110222; use_imm = true;  // MVFR0_EL1
            } else if (op1 == 3 && crn == 0 && crm == 0 && op2 == 6) {
                imm_val = 0x12122211; use_imm = true;  // MVFR1_EL1
            } else if (op1 == 3 && crn == 0 && crm == 2 && op2 == 0) {
                imm_val = 0x00000022; use_imm = true;  // ID_AA64PFR0_EL1
            } else if (op1 == 3 && crn == 0 && crm == 2 && op2 == 2) {
                imm_val = 0x00000000; use_imm = true;  // ID_AA64MMFR0_EL1
            } else if (op1 == 3 && crn == 0 && crm == 2 && op2 == 4) {
                imm_val = 0x00000000; use_imm = true;  // ID_AA64ISAR0_EL1
            }
            if (off >= 0) {
                // FPCR/FPSR/PSTATE are uint32_t fields — use emit_load32
                // to avoid leaking the adjacent CPU member (e.g. `running`,
                // `exit_code`) into the high 32 bits of the destination.
                // The leak previously caused `mrs x0, nzcv` to return
                // 0x1_a8000000 instead of 0xa0000000 (the high 0x1 was
                // the `running=true` byte just past pstate).
                if (op1 == 3 && crn == 4 &&
                    ((crm == 4 && (op2 == 0 || op2 == 1)) ||  // FPCR/FPSR
                     (crm == 2 && op2 == 0)))                  // NZCV
                    emit_load32(d, CPU_REG, off);
                else
                    emit_load(d, CPU_REG, off);
            } else if (use_imm) {
                if (imm_val <= 0xFFFFFFFFULL) {
                    emit_mov_imm32_zext(d, static_cast<uint32_t>(imm_val));
                } else {
                    emit_mov_imm64(d, imm_val);
                }
            } else {
                // Unknown system register — return 0.
                emit_byte(rex(true, false, false, d >= 8));
                emit_byte(0x31); emit_byte(modrm(3, d & 7, d & 7));  // xor d, d
            }
            set_vreg_reg(inst.dest, d);
            return false;
        }
        // ── MSR — write system register ──────────────────────────────
        case IROp::MSR: {
            uint64_t sys = inst.msr_idx();
            uint8_t op1 = (sys >> 16) & 0x7;
            uint8_t crn = (sys >> 12) & 0xF;
            uint8_t crm = (sys >> 8) & 0xF;
            uint8_t op2 = (sys >> 4) & 0x7;
            if (op1 == 3 && crn == 4 && crm == 2 && op2 == 0) {
                // NZCV comes from src1. An interpreter fallback reads
                // cpu.regs[rt] instead, which is stale once optimize_ir
                // drops rt's STORE_REG because a later instruction in the
                // block overwrites rt (`msr nzcv, x2; add x2, x1, #248`
                // set NZCV from the old x2). Architectural bits 31:28 →
                // nzcv_host: after `shr 28`, a multiply by 0x1081 copies bit
                // k to k+12, k+7 and k (all twelve products distinct, so no
                // carries); the mask keeps N15 Z14 C8 V0 and C is inverted.
                clobber_flags();  // pending host flags land in nzcv_host first
                flush_invalidate_host_regs((1u << RAX) | (1u << RCX));
                load_vreg_to_reg(RAX, inst.src1);
                emit_byte(0xC1); emit_byte(0xE8); emit_byte(28);       // shr eax, 28
                emit_byte(0x69); emit_byte(0xC0); emit_u32(0x1081);    // imul eax, eax, 0x1081
                emit_byte(0x25); emit_u32(kHostN | kHostZ | kHostC | kHostV);  // and eax
                emit_byte(0x35); emit_u32(kHostC);                     // xor eax, C → CF
                emit_store32(CPU_REG, NZCV_OFF, RAX);
                return false;
            }
            // Cache maintenance (crn 7) never reaches here: the translator
            // emits CALL_INTERP so the interpreter hook sees rt in cpu.regs.
            int s = ensure_vreg(inst.src1, RAX);
            int32_t off = -1;
            if (op1 == 3 && crn == 13 && crm == 0 && op2 == 2) {
                off = 808;  // TPIDR_EL0
            } else if (op1 == 3 && crn == 4 && crm == 4 && op2 == 0) {
                off = FPCR_OFF;
            } else if (op1 == 3 && crn == 4 && crm == 4 && op2 == 1) {
                off = FPSR_OFF;
            }
            if (off >= 0) {
                // FPCR/FPSR are 32-bit CPU fields. A 64-bit FPSR store
                // overwrites the adjacent TPIDR_EL0 and breaks guest TLS.
                if (off == FPCR_OFF || off == FPSR_OFF)
                    emit_store32(CPU_REG, off, s);
                else
                    emit_store(CPU_REG, off, s);
            } else {
                // Unknown system register — treat as NOP (discard the
                // write). Much faster than CALL_INTERP.
            }
            return false;
        }
        // ── SMULH / UMULH — 128-bit high-half multiply ──────────────
        case IROp::SMULH:
        case IROp::UMULH: {
            // x86 mul: RDX:RAX = RAX * r/m64 (unsigned)
            // x86 imul: RDX:RAX = RAX * r/m64 (signed, one-operand form)
            // Result high 64 bits in RDX.
            clobber_flags(false, true);
            // Either operand can supply RAX. Keep the other in its current
            // register, including RDX: MUL reads it before writing the high half.
            int lhs, rhs;
            ensure_two_vregs(inst.src1, inst.src2, &lhs, &rhs);
            if (rhs == RAX) std::swap(lhs, rhs);
            // Spills leave the physical inputs intact. A last-use scratch
            // needs no spill, but a forwarded value may have later readers.
            for (int reg : {RAX, RDX}) {
                const int v = reg_vreg_[reg];
                if (v > 32 && !(pinned_host_regs_ & (1u << reg)) && vreg_last_use_this_op(v))
                    kill_vreg(v);
            }
            flush_invalidate_host_regs(integer_scratch(inst.op));
            if (lhs != RAX) emit_mov_reg(RAX, lhs);
            emit_byte(rex(true, false, false, rhs >= 8));
            emit_byte(0xF7);
            emit_byte(modrm(3, inst.op == IROp::UMULH ? 4 : 5, rhs & 7));
            // Result is in RDX (high 64 bits)
            int d = alloc_reg_for(inst.dest, RDX);
            if (d != RDX) emit_mov_reg(d, RDX);
            set_vreg_reg(inst.dest, d);
            return false;
        }
        // Call the block at a REGISTER target via jit_call_helper, then
        // continue the block. Same as BL_CALL but the target comes from
        // src1 (the BLR's rn register) instead of an immediate.
        case IROp::BLR_CALL: {
            flush_all_vregs();
            if (flags_in_host_) {
                if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
                flags_in_host_ = false;
                invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
            }
            if (vreg_home_[31] >= 0 && vreg_dirty_[31]) {
                evict_vreg(31);
            }
            // ── Cache guard ─────────────────────────────────────────
            // The callee (jit_call_helper → the target block) may clobber
            // ANY XMM3-15 and ANY cpu.v_lo entry. Write the pinned FP/vec
            // regs back before the call and reload them after, so the
            // cache stays authoritative. Lo-only in fp-cache mode (the
            // writeback/prologue branch on fp_cache_active_).
            // Flush pinned regs written ANYWHERE in the block, not just the
            // statically-dirty set: a pinned FP reg written AFTER this call
            // in the IR (loop-carried accumulator) is clean at this codegen
            // point but dirty at runtime on the next self-loop iteration —
            // skipping its flush makes the post-call reload read a stale
            // cpu.v_lo entry.
            if (vec_cache_active_) vec_cache_writeback_all_pinned();
            // RAX = target (from the ARM reg / vreg src1 — after the flush
            // it's in cpu.regs[src1] or its stack slot).
            load_vreg_to_reg(RAX, inst.src1);
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_call_depth_guard();
            emit_load(RAX, CPU_REG, PC_OFF);
            emit_mov_reg(RDI, CPU_REG);
            emit_load_emu(RSI);
            emit_mov_reg(RDX, RAX);  // RDX = target_pc
            emit_push(WIN_REG);
            // Guest NZCV is in cpu.pstate; the callee owns its result.
            // No pending host flags survive this architectural call.
            emit_call_aligned(&jit_call_helper, /*num_pushed=*/1, /*preserve_flags=*/false);
            // jit_call_helper leaves cpu.pc at its return PC and returns
            // that same value. Keep the explicit pre-call PC store above for
            // accurate guest state during dispatch, but don't copy the
            // return value back over the field after the helper already set it.
            emit_pop(WIN_REG);
            emit_call_depth_leave();
            invalidate_all_vregs();
            emit_call_stop_guard();
            if (vec_cache_active_) vec_emit_prologue_loads();
            return false;  // does NOT end the block
        }
        // Call the target block via jit_call_helper, then continue the block.
        case IROp::BL_CALL: {
            const BlParams bp = inst.bl_params();
            // Flush ALL dirty vregs to cpu.regs[]/stack BEFORE the call.
            flush_all_vregs();
            // Materialize host flags to pstate if valid (callee may read pstate).
            if (flags_in_host_) {
                if (!host_flags_match_pstate()) emit_materialize_flags(flags_from_sub_);
                flags_in_host_ = false;
                invalidate_host_regs((1u<<RAX)|(1u<<RCX)|(1u<<RDX));
            }
            // Force-evict SP (vreg 31) if dirty — the callee needs correct SP.
            if (vreg_home_[31] >= 0 && vreg_dirty_[31]) {
                evict_vreg(31);
            }
            // ── Cache guard ─────────────────────────────────────────
            // Same writeback+reload as BLR_CALL: the callee may clobber any
            // XMM3-15 / cpu.v_lo entry, so the pinned regs are flushed before
            // the call and reloaded after it. Flush regs written anywhere in
            // the block — a reg written after this call in the IR (loop-carried
            // accumulator in a self-loop block) is statically clean here but
            // dirty at runtime on the next iteration (see vec_cache_writeback_all_pinned).
            if (vec_cache_active_) vec_cache_writeback_all_pinned();
            // Set cpu.pc = target_pc so the callee's chain/self-loop logic works.
            emit_mov_imm_to_rax(bp.target);
            emit_store(CPU_REG, PC_OFF, RAX);
            emit_call_depth_guard();
            // Set args: RDI = cpu, RSI = emu, RDX = target_pc.
            emit_mov_reg(RDI, CPU_REG);
            emit_load_emu(RSI);
            emit_mov_imm64(RDX, bp.target);  // RDX = target_pc (use imm64 for >4GB)
            // Save WIN_REG (R10, caller-saved) before the call.
            // emit_call_abs clobbers RAX (to load the function address),
            // so we can't save RAX across the call. The return value
            // (next PC) will be in RAX after the call — we must NOT
            // overwrite it with a pop.
            // MT code keeps the callee in a revocable data cell (an empty cell
            // reads as this site's slow path), so no stale address is embedded.
            if (direct_call_enabled()) {
                // ── Direct BL call ─────────────────────────────────
                // Emit a patchable `call rel32` slot instead of routing
                // through jit_call_helper → lookup_call_target. Once the
                // target block translates, the slot is patched to call its
                // fn directly (a normal SysV-ABI function: RDI=cpu,
                // RSI=emu, returns the next pc in RAX). The block fn
                // preserves RBX/RBP/R12-15 itself and R10 is saved below,
                // so the caller's live state survives the direct call.
                // Until patched, the slot dispatches through slow_path
                // (jit_call_helper) — identical semantics to the old path.
                // Alignment: WIN_REG plus 16 bytes of padding keep the
                // direct target AND slow_path at RSP%16==0 at their call
                // site (body-entry RSP%16==8). No flags are saved: guest
                // NZCV is in cpu.pstate and `add rsp` below clobbers the
                // host flags anyway, while a PUSHF/POPF pair costs 11 and
                // 37 macro-ops on Zen 3 (Agner Fog's instruction tables).
                emit_push(WIN_REG);
                emit_sub_rsp_imm8(16);
                size_t call_slot = code_buf_used_;
                MtEdge* call_edge = nullptr;
                if (mt_active()) {
                    call_edge = create_chain_edge(bp.target, true, call_slot);
                    emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(call_edge->target.word.get()));
                    note_host_reloc(HostReloc::Edge, static_cast<uint32_t>(mt_edges_.size() - 1 - record_edge_mark_));
                    emit_byte(0xFF); emit_byte(0x10);  // call qword [rax]
                } else {
                    call_slot = emit_call_rel32_placeholder();
                }
                // resume (reached by the direct call's `ret` AND by
                // slow_path's `ret`): restore the aligned frame.
                emit_add_rsp_imm8(16);
                emit_pop(WIN_REG);
                emit_call_depth_leave();
                size_t jmp_past = emit_jmp_rel32_placeholder();  // skip slow_path
                // slow_path: dispatch through jit_call_helper. Entered at
                // RSP%16==8 (after the slot's call pushed a return addr);
                // `sub rsp,8` makes the helper call aligned. `ret` pops the
                // slot's return address back into resume.
                size_t slow_off = code_buf_used_;
                emit_sub_rsp_imm8(8);
                emit_mov_imm64(RAX, reinterpret_cast<uint64_t>(jit_call_helper));
                note_host_reloc(HostReloc::Image);
                emit_byte(0xFF); emit_byte(0xD0);  // call rax
                block_calls_out_ = true;
                emit_add_rsp_imm8(8);
                emit_ret();
                patch_jmp_rel32(jmp_past,
                    static_cast<int32_t>(code_buf_used_ - (jmp_past + 5)));
                // Slot initially targets slow_path; override to the block fn
                // when already translated, else record for later patching
                // (end of the target's translate_block).
                uint64_t (*tfn)(CPU*, ExecutionContext*) = with_table([&](const FrostJIT& t) {
                    const auto it = t.blocks_.find(bp.target);
                    return it == t.blocks_.end() ? nullptr : it->second.fn;
                });
                if (call_edge) {
                    call_edge->target.cold = reinterpret_cast<uint64_t>(code_buf_ + slow_off);
                    call_edge->target.word->store(call_edge->target.cold, std::memory_order_relaxed);
                    if (tfn) call_edge->target.store(reinterpret_cast<uint64_t>(tfn), std::memory_order_relaxed);
                } else {
                    patch_call_rel32(call_slot, code_buf_ + slow_off);
                    direct_call_sites_[bp.target].emplace_back(call_slot, slow_off);
                    call_site_end_ = std::max(call_site_end_, call_slot + 1);
                    if (tfn) {
                        patch_call_rel32(call_slot, reinterpret_cast<const uint8_t*>(tfn));
                    } else {
                        if (pending_call_sites_.size() > 1000000) pending_call_sites_.clear();
                        pending_call_sites_[bp.target].push_back(call_slot);
                    }
                }
            } else {
                // Original path: call jit_call_helper (target not yet
                // translated or BIFROST_NO_DIRECT_CALL=1 bisection gate).
                emit_push(WIN_REG);
                // Guest NZCV is in cpu.pstate; the callee owns its result.
                // No pending host flags survive this architectural call.
                emit_call_aligned(&jit_call_helper, /*num_pushed=*/1, /*preserve_flags=*/false);
                // The helper already leaves cpu.pc at its return/stop PC.
                // Match BLR_CALL: preserve RAX and avoid copying that PC again.
                emit_pop(WIN_REG);
                emit_call_depth_leave();
                // Invalidate ALL cache mappings after the call.
                // The callee may have modified ANY cpu.regs[] entry (x0-x30, sp).
                invalidate_all_vregs();
                emit_call_stop_guard();
                if (vec_cache_active_) vec_emit_prologue_loads();
                return false;  // does NOT end the block
            }
            // ── Callee-completion guard ─────────────────────────────
            // The direct call runs the WHOLE callee only while every block
            // on its path is chained. If a chain slot still targets a
            // not-yet-translated block (e.g. a fall-through edge the first
            // call never took), the callee's fn returns EARLY — right
            // after its entry block — with cpu.pc pointing MID-CALLEE and
            // the callee's frame still pushed on the guest stack. Resuming
            // the caller natively then skips the rest of the callee and
            // corrupts sp/pc (the observed DecodeError-at-pc=0 crash).
            //
            // COMPLETE ⟺ cpu.pc == x30 AND x30 == bl_pc + 4: the callee's
            // exit block does BR x30 to the CALLER's continuation, storing
            // it into cpu.pc. The naive cpu.pc == x30 test alone is NOT
            // sufficient — a mid-callee block that ends at its final BL
            // (the MAX_BL_CALL_PER_BLOCK=2 cap sets chain_target_pc_ =
            // bl_pc+4, and x30 is that same bl_pc+4) returns EARLY with
            // cpu.pc == x30 when the continuation block isn't translated
            // yet. The guard then falsely resumes the caller while the
            // callee is mid-body with its frame still pushed (the observed
            // fmt_fp 0x1dd0 frame leak → printf_core reads x30=[wrong
            // sp+80]=0 → DecodeError pc=0). Pinning cpu.pc to the caller's
            // actual continuation (bl_pc+4) rules that collision out.
            // When incomplete, restore this block's frame and `ret` to the
            // C dispatcher — it reads cpu.pc (the mid-callee address) and
            // continues the callee, translating/chaining the missing
            // blocks on demand. This unwinds correctly through nested
            // direct calls too: each level's post_call sees cpu.pc != its
            // own continuation and also unwinds, so control reaches the
            // dispatcher.
            emit_call_stop_guard();
            emit_load(RCX, CPU_REG, REGS_OFF + 30 * 8);  // rcx = x30
            emit_load(RAX, CPU_REG, PC_OFF);             // rax = cpu.pc
            emit_cmp_reg(RAX, RCX);                      // cpu.pc == x30?
            size_t jne_incomplete = emit_jcc_rel32_placeholder(5); // JNE → INCOMPLETE
            emit_mov_imm64(RCX, inst.arm_pc + 4);        // rcx = bl continuation
            emit_cmp_reg(RAX, RCX);                      // cpu.pc == bl_pc+4?
            size_t jne_incomplete2 = emit_jcc_rel32_placeholder(5);
            // ── COMPLETE: cpu.pc == x30 == the caller's continuation ──
            // Invalidate ALL cache mappings after the call. The callee may
            // have modified ANY cpu.regs[] entry (x0-x30, sp).
            invalidate_all_vregs();
            if (vec_cache_active_) vec_emit_prologue_loads();
            size_t jmp_resume_done = emit_jmp_rel32_placeholder();  // skip INCOMPLETE
            // ── INCOMPLETE ──────────────────────────────────────────
            // Return to the C dispatcher. The ret pops the dispatcher's
            // return address even when this block was entered via a chain
            // edge (the whole chain shares the chain root's single return
            // address), and cpu.pc is already the mid-callee pc. The
            // block's cached vregs/vecs were flushed before the call, so
            // nothing is lost by skipping the epilogue.
            size_t incomplete_off = code_buf_used_;
            emit_byte(0x48); emit_byte(0x89); emit_byte(0xEC); // mov rsp, rbp
            emit_pop(R15); emit_pop(R14); emit_pop(R13);
            emit_pop(R12); emit_pop(RBP); emit_pop(RBX);
            emit_ret();
            patch_jcc_rel32(jne_incomplete,
                static_cast<int32_t>(incomplete_off - (jne_incomplete + 6)));
            patch_jcc_rel32(jne_incomplete2,
                static_cast<int32_t>(incomplete_off - (jne_incomplete2 + 6)));
            patch_jmp_rel32(jmp_resume_done,
                static_cast<int32_t>(code_buf_used_ - (jmp_resume_done + 5)));
            return false;  // does NOT end the block
        }
        default:
            emit_call_interp(inst.arm_pc, false);
            return false;
    }
}
} // namespace arm64emu
