// Interpreter.hpp — the ARM64 reference interpreter, independent of Bifrost.
//
// Every entry point takes an ExecutionContext (guest memory, syscall, signal
// and halt hooks), so the same interpreter serves Bifrost's Emulator and the
// standalone frost::CPU library.
#pragma once
#include <cstdint>
namespace arm64emu {
class CPU;
class ExecutionContext;
class Memory;
struct DecodedInst;
struct SimdDpFields;

void dump_decode_error(const CPU& cpu, const Memory& mem, uint32_t inst);

// One instruction: fetch (caller) and execute; next_pc starts at cpu.pc + 4.
void interp_execute(ExecutionContext& ctx, uint32_t inst, uint64_t& next_pc, CPU& cpu);
// Branch/system group (Source/Interpreter/Core/BranchSystem.cpp).
void interp_execute_branch(ExecutionContext& ctx, uint32_t inst, uint64_t& next_pc, CPU& cpu,
                           const DecodedInst& d);
// FP/SIMD group (Source/Interpreter/FloatSIMD/Dispatch.cpp).
void interp_execute_fp(ExecutionContext& ctx, uint32_t inst, uint64_t& next_pc, CPU& cpu,
                       const DecodedInst& d);

// SIMD_DP groups, run in order; the first that handles the instruction returns true.
bool interp_exec_simd_three(ExecutionContext& ctx, const SimdDpFields& f, CPU& cpu);
bool interp_exec_simd_misc(ExecutionContext& ctx, const SimdDpFields& f, CPU& cpu);
bool interp_exec_simd_imm(const SimdDpFields& f, CPU& cpu);
bool interp_exec_simd_arith(const SimdDpFields& f, CPU& cpu);
bool interp_exec_simd_dp_groups(ExecutionContext& ctx, const SimdDpFields& f, CPU& cpu);
// AdvSIMD scalar forms that are their vector operation on element 0.
bool interp_exec_simd_scalar_lane(ExecutionContext& ctx, uint32_t op, CPU& cpu);
void interp_exec_fp_scalar(ExecutionContext& ctx, const DecodedInst& d, CPU& cpu);
} // namespace arm64emu
