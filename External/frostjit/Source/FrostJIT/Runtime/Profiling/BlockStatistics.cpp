// BlockStatistics.cpp — what is counted and recorded about translated blocks.
//
// The execution counters blocks keep for -v and BIFROST_STATS_PERIOD, adding a thread's counters to the JIT's totals, and
// the code ranges BIFROST_PROF names its samples by (SampleProfile.hpp).
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/Profiling/SampleProfile.hpp"
#include <algorithm>
#include <cstddef>
#include <vector>
namespace arm64emu {
// -v / BIFROST_STATS_PERIOD: add one execution of the block to the CPU's counters. RBX is CPU_REG at both
// call sites and no GPR is needed, so only RFLAGS is clobbered: block entry has not loaded guest flags yet, and a self-loop back edge either carries no flags or has committed them.
void FrostJIT::emit_guest_stat(uint32_t instructions) {
    if (!block_stats_ || instructions == 0) return;
    const size_t slot = (current_start_pc_ >> 2) & (CPU::JIT_STAT_SLOTS - 1);
    emit_byte(0x48); emit_byte(0x81);  // add qword [rbx+disp], imm32
    emit_modrm_disp(0, CPU_REG, static_cast<int32_t>(offsetof(CPU, jit_stat_instr) + slot * sizeof(uint64_t)));
    emit_u32(instructions);
    emit_byte(0x48); emit_byte(0xFF);  // inc qword [rbx+disp]
    emit_modrm_disp(0, CPU_REG, static_cast<int32_t>(offsetof(CPU, jit_stat_blocks) + slot * sizeof(uint64_t)));
}

void FrostJIT::flush_stat_tls(CPU* cpu) {
    // Only a block prologue's emit_guest_stat() writes the CPU's slot arrays, and only when block_stats_
    // is on. With it off (the default) they are always zero: skip the 64 loads and the clear, which is
    // otherwise paid on every slow-path dispatch.
    if (block_stats_ && cpu) {
        const uint64_t live_instr = cpu->jit_stat_instr_total();
        const uint64_t live_blocks = cpu->jit_stat_blocks_total();
        if (live_instr | live_blocks) {
            blocks_executed.fetch_add(live_blocks, std::memory_order_relaxed);
            instructions_executed.fetch_add(live_instr, std::memory_order_relaxed);
            for (size_t i = 0; i < CPU::JIT_STAT_SLOTS; ++i) cpu->jit_stat_blocks[i] = cpu->jit_stat_instr[i] = 0;
        }
    }
    if (tls_stat_instr_) {
        instructions_executed.fetch_add(tls_stat_instr_, std::memory_order_relaxed);
        tls_stat_instr_ = 0;
    }
    tls_stat_exec_ = 0;
    if (dispatch_stats_enabled_ && (tls_dispatch_stats_.last | tls_dispatch_stats_.way0 |
        tls_dispatch_stats_.way1 | tls_dispatch_stats_.table | tls_dispatch_stats_.evictions |
        tls_dispatch_stats_.indirect | tls_dispatch_stats_.miss_empty | tls_dispatch_stats_.miss_half |
        tls_dispatch_stats_.miss_full)) {
        dispatch_last_hits_.fetch_add(tls_dispatch_stats_.last, std::memory_order_relaxed);
        dispatch_way0_hits_.fetch_add(tls_dispatch_stats_.way0, std::memory_order_relaxed);
        dispatch_way1_hits_.fetch_add(tls_dispatch_stats_.way1, std::memory_order_relaxed);
        dispatch_table_lookups_.fetch_add(tls_dispatch_stats_.table, std::memory_order_relaxed);
        dispatch_evictions_.fetch_add(tls_dispatch_stats_.evictions, std::memory_order_relaxed);
        dispatch_indirect_lookups_.fetch_add(tls_dispatch_stats_.indirect, std::memory_order_relaxed);
        dispatch_miss_empty_.fetch_add(tls_dispatch_stats_.miss_empty, std::memory_order_relaxed);
        dispatch_miss_half_.fetch_add(tls_dispatch_stats_.miss_half, std::memory_order_relaxed);
        dispatch_miss_full_.fetch_add(tls_dispatch_stats_.miss_full, std::memory_order_relaxed);
        tls_dispatch_stats_ = DispatchStats{};
    }
}

uint8_t FrostJIT::profile_op_kind(IROp op) {
    switch (op_info(op).kind) {
    case OpKind::State:  return PROF_STATE;
    case OpKind::Memory: return PROF_MEMORY;
    case OpKind::Alu:    return PROF_ALU;  // integer arithmetic, logic, shifts, moves, constants, conditional selects, division
    case OpKind::Flags:  return PROF_FLAGS;
    case OpKind::Branch: return PROF_BRANCH;
    case OpKind::Call:   return PROF_CALL;
    case OpKind::Vector: return PROF_FPSIMD;
    case OpKind::Other:  break;
    }
    return PROF_OTHER;
}

void FrostJIT::note_profile_sections(size_t begin, size_t hot_end, size_t cold_begin) {
    if (!profile_sections_active_ || code_buf_overflow_) return;
    const size_t body = std::min(profile_body_begin_ == SIZE_MAX ? hot_end : profile_body_begin_, hot_end);
    const uint64_t base = reinterpret_cast<uint64_t>(code_buf_);
    prof_note_block({base + begin, base + body, base + hot_end, base + cold_begin, base + code_buf_used_, current_start_pc_});
    std::vector<ProfRange> ranges;
    ranges.reserve(profile_ranges_.size());
    for (const ProfileRange& r : profile_ranges_) ranges.push_back({base + r.begin, base + r.end, r.op, r.spill});
    prof_note_ranges(ranges.data(), ranges.size());
}
} // namespace arm64emu
