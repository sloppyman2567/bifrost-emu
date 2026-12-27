// BranchSystem.cpp — branch/system instruction handlers, extracted
// from Interpreter.cpp.
//
// split out of Interpreter.cpp. This file holds the
// B, BL, Bcond, CBZ, CBNZ, TBZ, TBNZ, BR, BLR, RET, SVC_IMM, BRK_IMM,
// HLT_IMM, CLREX_INST, HINT, MRS_SYS, MSR_SYS cases of the dispatch
// switch, extracted into interp_execute_branch() for readability. The main
// switch in Interpreter.cpp dispatches to this function.
//
// No behavior change — pure file split. Host access goes through the
// ExecutionContext (guest memory, syscall, signal delivery and halt).
#include "Interpreter/Core/Interpreter.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/SignalAbi.hpp"
#include "Interpreter/Decoder/Decoder.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
namespace arm64emu {
// interp_execute_branch — handle branch and system instruction classes.
//
// Called from interp_execute() for:
//   InstClass::B, BL, Bcond, CBZ, CBNZ, TBZ, TBNZ, BR, BLR, RET,
//   InstClass::SVC_IMM, BRK_IMM, HLT_IMM, CLREX_INST, HINT,
//   InstClass::MRS_SYS, MSR_SYS
//
// The signature mirrors execute() (inst + next_pc + cpu + d) for
// consistency. `inst` is currently only used by the SVC debug path
// (indirectly via d.raw), but kept for symmetry with interp_execute_fp().
void interp_execute_branch(ExecutionContext& ctx, uint32_t inst, uint64_t& next_pc, CPU& cpu,
                           const DecodedInst& d) {
    Memory& mem = ctx.mem();
    (void)inst;  // raw bits are available via d.raw; inst kept for API symmetry
    switch (d.cls) {
        case InstClass::B:
        case InstClass::BL: {
            bool link = (d.cls == InstClass::BL);
            if (link) cpu.regs[30] = cpu.pc + 4;
            next_pc = cpu.pc + d.imm;
            return;
        }
        case InstClass::Bcond: {
            if (cond_true(d.cond, cpu.nzcv()))
                next_pc = cpu.pc + d.imm;
            return;
        }
        case InstClass::CBZ:
        case InstClass::CBNZ: {
            uint64_t v = d.sf ? cpu.regs[d.rt] : static_cast<uint32_t>(cpu.regs[d.rt]);
            bool is_zero = (v == 0);
            bool taken = (d.cls == InstClass::CBZ) ? is_zero : !is_zero;
            if (taken) next_pc = cpu.pc + d.imm;
            return;
        }
        case InstClass::TBZ:
        case InstClass::TBNZ: {
            uint64_t v = cpu.regs[d.rt];
            bool bit_set = (v >> d.imm_u) & 1;
            bool taken = (d.cls == InstClass::TBZ) ? !bit_set : bit_set;
            if (taken) next_pc = cpu.pc + d.imm;
            return;
        }
        case InstClass::BR:
            next_pc = Memory::untagged_address(cpu.regs[d.rn]);
            return;
        case InstClass::BLR:
            // Capture the target before writing LR: BLR X30 is legal and
            // used by ART nterp to call a method's quick entry point.
            next_pc = Memory::untagged_address(cpu.regs[d.rn]);
            cpu.regs[30] = cpu.pc + 4;
            return;
        case InstClass::RET:
            // RET Rn branches to regs[Rn]. Rn==31 (XZR) is encodable and
            // branches to address 0 (regs[31] is always 0) — do NOT fall
            // back to LR here; the IR path also emits BR regs[31].
            next_pc = Memory::untagged_address(cpu.regs[d.rn]);
            return;
        // ── System ────────────────────────────────────────────────
        case InstClass::SVC_IMM:
            // Supervisor call: invoke the Linux AArch64 syscall layer.
            // The syscall number is in x8; args are in x0..x5; result
            // goes back into x0. The SVC immediate is ignored (Linux
            // doesn't use it).
            {
                // Advance cpu.pc to the return address (the instruction
                // after SVC) BEFORE calling the syscall handler. This
                // matters for signal delivery. A syscall returning
                // EINTR saves that return PC, not the SVC address.
                // The shared handler can separately save the SVC PC and
                // original X0 for a Linux restartable syscall.
                //
                // The check `cpu.pc != old_pc` below still works for
                // detecting syscalls that change PC (execve, sigreturn):
                // we save old_pc as the SVC address, set cpu.pc to
                // SVC+4, call syscall(). If the syscall changes cpu.pc
                // (e.g., to the new entry point for execve), the check
                // sees cpu.pc != SVC+4 and propagates the new PC.
                uint64_t old_pc = cpu.pc;
                uint64_t return_pc = old_pc + 4;
                cpu.pc = return_pc;
                ctx.syscall(cpu);
                if (cpu.pc != return_pc) {
                    // Syscall changed PC (execve, rt_sigreturn, or
                    // signal delivery) — propagate to next_pc so
                    // step() doesn't overwrite it.
                    next_pc = cpu.pc;
                } else {
                    // Normal syscall — cpu.pc is at return_pc.
                    // next_pc was set to old_pc + 4 by step(), which
                    // equals return_pc, so no update needed.
                }
            }
            return;
        case InstClass::BRK_IMM: {
            // BRK #imm16 → forced SIGTRAP/TRAP_BRKPT with si_addr and the
            // saved pc at the BRK itself (Linux do_el0_brk64; QEMU
            // EXCP_BKPT). A handler resumes wherever it sets the pc; the
            // default disposition ends the whole process by SIGTRAP.
            if (ctx.raise_signal(cpu, BIFROST_SIGTRAP, TRAP_BRKPT_EMU, cpu.pc)) {
                next_pc = cpu.pc;
                return;
            }
            next_pc = cpu.pc;
            uint16_t imm = (d.raw >> 5) & 0xFFFF;
            if (ctx.brk_verbose()) {
                fprintf(stderr, "[emu] BRK #%u at pc=0x%llx (terminating)\n",
                        imm, static_cast<unsigned long long>(cpu.pc));
                fflush(stderr);
            }
            // shared crash path: short line always via report_crash,
            // full regs detail only with crash flags.
            if (imm == 1000) {
                report_crash(cpu, mem, "brk #1000", cpu.regs[0], nullptr);
            }
            // Debug aid: when musl's a_crash() fires (BRK #1000),
            // dump registers + chunk header so we can see what
            // malloc/free was unhappy about. x0 typically holds
            // the chunk pointer in musl's mallocng sanity path.
            if (imm == 1000 && (dbg().trace_crash || dbg().crash_dump)) {
                fprintf(stderr, "[emu] regs at BRK #1000:\n");
                for (int i = 0; i < 31; i++) {
                    fprintf(stderr, "  x%d=0x%llx", i,
                            (unsigned long long)cpu.regs[i]);
                    if ((i & 3) == 3) fprintf(stderr, "\n");
                }
                fprintf(stderr, "  sp=0x%llx pc=0x%llx\n",
                        (unsigned long long)cpu.sp,
                        (unsigned long long)cpu.pc);
                // Try to dump chunk header at [x6-8 .. x6+24]
                // (x6 holds the original x0 in the crash path,
                // since the crash function does mov x6, x0).
                uint64_t chunk = cpu.regs[6];
                if (chunk > 0x1000) {
                    uint8_t buf[64];
                    try {
                        mem.read(chunk - 16, buf, 64);
                        fprintf(stderr, "  [x6-16 .. x6+48]:");
                        for (int i = 0; i < 64; i++) {
                            if ((i & 15) == 0) fprintf(stderr, "\n   ");
                            fprintf(stderr, " %02x", buf[i]);
                        }
                        fprintf(stderr, "\n");
                    } catch (...) {
                        fprintf(stderr, "  (chunk unreadable)\n");
                    }
                    // Also dump the page containing x6, in 64-byte
                    // chunks, to see the surrounding mallocng state.
                    uint64_t page = chunk & ~0xFFFULL;
                    fprintf(stderr, "  page @0x%llx:\n",
                            (unsigned long long)page);
                    for (int row = 0; row < 64; row++) {
                        uint8_t line[16];
                        try {
                            mem.read(page + row * 16, line, 16);
                            fprintf(stderr, "   %03llx:",
                                    (unsigned long long)(row * 16));
                            for (int i = 0; i < 16; i++) {
                                fprintf(stderr, " %02x", line[i]);
                            }
                            fprintf(stderr, "  ");
                            for (int i = 0; i < 16; i++) {
                                unsigned char c = line[i];
                                fprintf(stderr, "%c",
                                        (c >= 32 && c < 127) ? c : '.');
                            }
                            fprintf(stderr, "\n");
                        } catch (...) {
                            fprintf(stderr, "   (page unreadable from row %d)\n", row);
                            break;
                        }
                    }
                }
                // Dump stack: 16 uint64_t values starting at sp.
                // The saved x30 (caller of FuncB) is at [sp+32]
                // in the crash path. This lets us trace back.
                uint64_t sp_v = cpu.sp;
                fprintf(stderr, "  stack @0x%llx (16 entries):\n",
                        (unsigned long long)sp_v);
                for (int i = 0; i < 16; i++) {
                    uint64_t v = 0;
                    try {
                        mem.read(sp_v + i * 8, &v, 8);
                    } catch (...) { v = 0; }
                    fprintf(stderr, "   [sp+0x%02x] 0x%llx\n",
                            i * 8, (unsigned long long)v);
                }
                // ── Guest call stack (AArch64 x29 frame chain) ─────
                // Standard frame record: [fp+0] = caller's fp, [fp+8] = LR.
                fprintf(stderr, "  call stack:\n");
                uint64_t fp_v = cpu.regs[29];
                fprintf(stderr, "   #0  pc=0x%llx lr=0x%llx\n",
                        (unsigned long long)cpu.pc,
                        (unsigned long long)cpu.regs[30]);
                for (int fr = 1; fr < 32; fr++) {
                    if (fp_v == 0 || fp_v == 0xffffffffffffffffULL) break;
                    uint64_t next_fp = 0, lr = 0;
                    try { mem.read(fp_v, &next_fp, 8); } catch (...) { break; }
                    try { mem.read(fp_v + 8, &lr, 8); } catch (...) { break; }
                    fprintf(stderr, "   #%d  fp=0x%llx lr=0x%llx\n",
                            fr, (unsigned long long)fp_v,
                            (unsigned long long)lr);
                    if (next_fp <= fp_v && next_fp != 0) break;  // stack grows down
                    fp_v = next_fp;
                }
                fflush(stderr);
            }
            return;
        }
        case InstClass::HLT_IMM: {
            // HLT #imm16 — used by some baremetal demos as an exit
            // instruction. We treat the immediate as the exit code.
            uint16_t imm = (d.raw >> 5) & 0xFFFF;
            cpu.running = false;
            cpu.exit_code = imm;
            ctx.halt(cpu, imm);
            return;
        }
        case InstClass::CLREX_INST:
            // Clear the local exclusive monitor. (Per ARM ARM, only
            // STXR and CLREX clear the monitor. Branches used to do
            // it in earlier versions of this emulator but that was
            // a bug — see the beta.1 changelog entry.)
            cpu.excl_clear();
            return;
        case InstClass::HINT:
            if (is_data_memory_barrier(d.raw))
                std::atomic_thread_fence(std::memory_order_seq_cst);
            // The remaining hints have no modeled scheduling/cache effect.
            return;
        case InstClass::MRS_SYS: {
            uint64_t val = 0;
            switch (d.sys) {
                case SystemOp::TPIDR:    val = cpu.tpidr_el0; break;
                case SystemOp::TPIDRRO:  val = cpu.tpidrro_el0; break;
                case SystemOp::NZCV:     val = cpu.nzcv(); break;
                case SystemOp::FPCR:     val = cpu.fpcr; break;
                case SystemOp::FPSR:     val = cpu.fpsr; break;
                case SystemOp::DIT:      val = uint64_t(cpu.dit) << kDitBit; break;
                case SystemOp::SSBS:     val = uint64_t(cpu.ssbs) << kSsbsBit; break;
                case SystemOp::CONSTANT: val = d.imm_u; break;
                case SystemOp::COUNTER: {
                    timespec now{};
                    ::clock_gettime(CLOCK_MONOTONIC, &now);
                    val = static_cast<uint64_t>(now.tv_sec) * kCounterHz + static_cast<uint64_t>(now.tv_nsec);
                    break;
                }
                default: throw DecodeError(cpu.pc, d.raw);
            }
            if (d.rt != 31) cpu.regs[d.rt] = val;
            return;
        }
        case InstClass::MSR_SYS: {
            const uint64_t v = !d.is_register ? d.imm_u : (d.rt == 31) ? 0 : cpu.regs[d.rt];
            switch (d.sys) {
                case SystemOp::TPIDR: cpu.tpidr_el0 = v; return;
                case SystemOp::NZCV:  cpu.set_nzcv(static_cast<uint32_t>(v)); return;
                case SystemOp::FPCR:  cpu.fpcr = static_cast<uint32_t>(v); return;
                case SystemOp::FPSR:  cpu.fpsr = static_cast<uint32_t>(v); return;
                case SystemOp::DIT:   cpu.dit = (v >> kDitBit) & 1; return;
                case SystemOp::SSBS:  cpu.ssbs = (v >> kSsbsBit) & 1; return;
                case SystemOp::ZERO_BLOCK: {
                    static constexpr uint8_t zeros[kZvaBlock] = {};
                    mem.write(v & ~(kZvaBlock - 1), zeros, sizeof(zeros));
                    return;
                }
                case SystemOp::CACHE_LINE:
                    // The guest modified code and is publishing it. Drop JIT
                    // translations so the new bytes execute. The DC forms
                    // invalidate conservatively too (rare). One 64-byte line
                    // (CTR_EL0 IminLine=4).
                    ctx.invalidate_code(v & ~63ULL, 64, false);
                    return;
                case SystemOp::CFINV: cpu.set_flag_c(!cpu.flag_c()); return;
                case SystemOp::AXFLAG: {
                    const bool z = cpu.flag_z(), c = cpu.flag_c(), o = cpu.flag_v();
                    cpu.set_flag_n(false);
                    cpu.set_flag_z(z || o);
                    cpu.set_flag_c(c && !o);
                    cpu.set_flag_v(false);
                    return;
                }
                case SystemOp::XAFLAG: {
                    const bool z = cpu.flag_z(), c = cpu.flag_c();
                    cpu.set_flag_n(!c && !z);
                    cpu.set_flag_z(z && c);
                    cpu.set_flag_c(c || z);
                    cpu.set_flag_v(!c && z);
                    return;
                }
                default: throw DecodeError(cpu.pc, d.raw);
            }
        }
        default:
            // Not a branch/system class — should never be called here.
            // The dispatcher in Interpreter.cpp only routes branch/system
            // cases to interp_execute_branch(); reaching this default is a logic bug.
            break;
    }
}
} // namespace arm64emu
