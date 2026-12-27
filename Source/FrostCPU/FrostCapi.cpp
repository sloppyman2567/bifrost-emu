// FrostCapi.cpp — C wrapper around frost::CPU (Include/FrostJIT/frost_cpu.h).
#include "FrostJIT/frost_cpu.h"
#include "FrostJIT/FrostCPU.hpp"
#include <memory>
#include <utility>

struct frost_cpu {
    std::unique_ptr<frost::CPU> impl;
};

extern "C" {
const char* frost_cpu_version(void) { return FROST_VERSION_STRING; }
uint64_t frost_cpu_features(void) {
    return FROST_FEAT_LSE | FROST_FEAT_CRC32 | FROST_FEAT_AES | FROST_FEAT_PMULL | FROST_FEAT_SHA1 | FROST_FEAT_SHA256 |
           FROST_FEAT_SHA512 | FROST_FEAT_SHA3 | FROST_FEAT_RDM | FROST_FEAT_DOTPROD | FROST_FEAT_FP16 | FROST_FEAT_FHM |
           FROST_FEAT_FCMA | FROST_FEAT_JSCVT | FROST_FEAT_LRCPC | FROST_FEAT_LRCPC2 | FROST_FEAT_FLAGM |
           FROST_FEAT_FLAGM2 | FROST_FEAT_FRINTTS;
}

frost_cpu* frost_cpu_new(void) {
    try { return new frost_cpu{std::make_unique<frost::CPU>()}; }
    catch (...) { return nullptr; }
}
frost_cpu* frost_cpu_create_vcpu(frost_cpu* sibling) {
    if (!sibling) return nullptr;
    try {
        auto cpu = sibling->impl->create_vcpu();
        return cpu ? new frost_cpu{std::move(cpu)} : nullptr;
    } catch (...) { return nullptr; }
}
void frost_cpu_free(frost_cpu* cpu) { delete cpu; }

int frost_cpu_before_fork(frost_cpu* cpu) { return cpu && cpu->impl->before_fork(); }
void frost_cpu_after_fork_parent(frost_cpu* cpu) { if (cpu) cpu->impl->after_fork_parent(); }
void frost_cpu_after_fork_child(frost_cpu* cpu) { if (cpu) cpu->impl->after_fork_child(); }

int frost_cpu_map(frost_cpu* cpu, uint64_t addr, uint64_t size, uint8_t prot) {
    return cpu && cpu->impl->map(addr, size, prot);
}
int frost_cpu_map_shared(frost_cpu* cpu, uint64_t addr, uint64_t size, int fd, uint64_t offset, uint8_t prot) {
    try { return cpu && cpu->impl->map_shared(addr, size, fd, offset, prot); }
    catch (...) { return 0; }
}
const void* frost_cpu_host_read_ptr(const frost_cpu* cpu, uint64_t addr, size_t len) {
    return cpu ? cpu->impl->host_read_ptr(addr, len) : nullptr;
}
void* frost_cpu_host_write_ptr(frost_cpu* cpu, uint64_t addr, size_t len) {
    return cpu ? cpu->impl->host_write_ptr(addr, len) : nullptr;
}
int frost_cpu_unmap(frost_cpu* cpu, uint64_t addr, uint64_t size) {
    return cpu && cpu->impl->unmap(addr, size);
}
int frost_cpu_protect(frost_cpu* cpu, uint64_t addr, uint64_t size, uint8_t prot) {
    return cpu && cpu->impl->protect(addr, size, prot);
}
int frost_cpu_write(frost_cpu* cpu, uint64_t addr, const void* data, size_t len) {
    return cpu && cpu->impl->write(addr, data, len);
}
int frost_cpu_read(frost_cpu* cpu, uint64_t addr, void* out, size_t len) {
    return cpu && cpu->impl->read(addr, out, len);
}
void frost_cpu_invalidate(frost_cpu* cpu, uint64_t addr, uint64_t size) {
    if (cpu) cpu->impl->invalidate(addr, size);
}
void frost_cpu_reset(frost_cpu* cpu) { if (cpu) cpu->impl->reset(); }

int frost_cpu_run(frost_cpu* cpu) {
    return cpu ? static_cast<int>(cpu->impl->run()) : static_cast<int>(frost::ExitReason::None);
}
int frost_cpu_run_budget(frost_cpu* cpu, uint64_t budget) {
    return cpu ? static_cast<int>(cpu->impl->run(budget)) : static_cast<int>(frost::ExitReason::None);
}
int frost_cpu_step(frost_cpu* cpu) {
    return cpu ? static_cast<int>(cpu->impl->step()) : static_cast<int>(frost::ExitReason::None);
}
void frost_cpu_stop(frost_cpu* cpu) { if (cpu) cpu->impl->stop(); }
int frost_cpu_exit_reason(const frost_cpu* cpu) {
    return cpu ? static_cast<int>(cpu->impl->exit_reason()) : static_cast<int>(frost::ExitReason::None);
}
uint64_t frost_cpu_fault_address(const frost_cpu* cpu) { return cpu ? cpu->impl->fault_address() : 0; }

uint16_t frost_cpu_trap_immediate(const frost_cpu* cpu) { return cpu ? cpu->impl->trap_immediate() : 0; }

void frost_cpu_set_pc(frost_cpu* cpu, uint64_t pc) { if (cpu) cpu->impl->set_pc(pc); }
uint64_t frost_cpu_get_pc(const frost_cpu* cpu) { return cpu ? cpu->impl->get_pc() : 0; }
void frost_cpu_set_sp(frost_cpu* cpu, uint64_t sp) { if (cpu) cpu->impl->set_sp(sp); }
uint64_t frost_cpu_get_sp(const frost_cpu* cpu) { return cpu ? cpu->impl->get_sp() : 0; }
void frost_cpu_set_x(frost_cpu* cpu, unsigned reg, uint64_t value) {
    if (cpu) cpu->impl->set_x(reg, value);
}
uint64_t frost_cpu_get_x(const frost_cpu* cpu, unsigned reg) {
    return cpu ? cpu->impl->get_x(reg) : 0;
}
void frost_cpu_set_nzcv(frost_cpu* cpu, uint32_t nzcv) { if (cpu) cpu->impl->set_nzcv(nzcv); }
uint32_t frost_cpu_get_nzcv(const frost_cpu* cpu) { return cpu ? cpu->impl->get_nzcv() : 0; }

void frost_cpu_get_state(const frost_cpu* cpu, frost_cpu_state* out) {
    if (!cpu || !out) return;
    frost::CpuState state{};
    cpu->impl->get_state(state);
    for (int i = 0; i < 31; ++i) out->x[i] = state.x[i];
    out->sp = state.sp;
    out->pc = state.pc;
    out->nzcv = state.nzcv;
    for (int i = 0; i < 32; ++i) {
        out->v[i][0] = state.v[i][0];
        out->v[i][1] = state.v[i][1];
    }
    out->fpcr = state.fpcr;
    out->fpsr = state.fpsr;
    out->tpidr_el0 = state.tpidr_el0;
    out->tpidrro_el0 = state.tpidrro_el0;
}

void frost_cpu_set_state(frost_cpu* cpu, const frost_cpu_state* in) {
    if (!cpu || !in) return;
    frost::CpuState state{};
    for (int i = 0; i < 31; ++i) state.x[i] = in->x[i];
    state.sp = in->sp;
    state.pc = in->pc;
    state.nzcv = in->nzcv;
    for (int i = 0; i < 32; ++i) {
        state.v[i][0] = in->v[i][0];
        state.v[i][1] = in->v[i][1];
    }
    state.fpcr = in->fpcr;
    state.fpsr = in->fpsr;
    state.tpidr_el0 = in->tpidr_el0;
    state.tpidrro_el0 = in->tpidrro_el0;
    cpu->impl->set_state(state);
}
} // extern "C"
