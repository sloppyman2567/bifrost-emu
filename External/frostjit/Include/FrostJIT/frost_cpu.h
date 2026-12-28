// frost_cpu.h — C API for the standalone FrostJIT ARM64 CPU library.
#ifndef FROST_CPU_H
#define FROST_CPU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The CPU core's own version (FrostJIT, the interpreter and this API), separate from Bifrost's. */
#define FROST_VERSION_MAJOR 1
#define FROST_VERSION_MINOR 5
#define FROST_VERSION_PATCH 2
#define FROST_VERSION_STRING "1.5.2"

/* The linked library's FROST_VERSION_STRING, to compare with the header a program was built with. */
const char* frost_cpu_version(void);

/* The optional Arm features whose instructions the linked library runs, as FROST_FEAT_* bits (Arm's FEAT_* names).
 * Tell guest programs about as many of them as you like. The base instruction set (with floating point and SIMD) is not
 * listed. Neither are DIT, SSBS, SB, DPB and DPB2: their instructions run, but what they promise about timing,
 * speculation or persistent memory is not kept. */
uint64_t frost_cpu_features(void);
#define FROST_FEAT_LSE (UINT64_C(1) << 0)
#define FROST_FEAT_CRC32 (UINT64_C(1) << 1)
#define FROST_FEAT_AES (UINT64_C(1) << 2)
#define FROST_FEAT_PMULL (UINT64_C(1) << 3)
#define FROST_FEAT_SHA1 (UINT64_C(1) << 4)
#define FROST_FEAT_SHA256 (UINT64_C(1) << 5)
#define FROST_FEAT_SHA512 (UINT64_C(1) << 6)
#define FROST_FEAT_SHA3 (UINT64_C(1) << 7)
#define FROST_FEAT_RDM (UINT64_C(1) << 8)
#define FROST_FEAT_DOTPROD (UINT64_C(1) << 9)
#define FROST_FEAT_FP16 (UINT64_C(1) << 10)
#define FROST_FEAT_FHM (UINT64_C(1) << 11)
#define FROST_FEAT_FCMA (UINT64_C(1) << 12)
#define FROST_FEAT_JSCVT (UINT64_C(1) << 13)
#define FROST_FEAT_LRCPC (UINT64_C(1) << 14)
#define FROST_FEAT_LRCPC2 (UINT64_C(1) << 15)
#define FROST_FEAT_FLAGM (UINT64_C(1) << 16)
#define FROST_FEAT_FLAGM2 (UINT64_C(1) << 17)
#define FROST_FEAT_FRINTTS (UINT64_C(1) << 18)

typedef struct frost_cpu frost_cpu;

typedef enum frost_exit_reason {
    FROST_EXIT_NONE = 0,
    FROST_EXIT_STOPPED,
    FROST_EXIT_BUDGET_EXPIRED,
    FROST_EXIT_SUPERVISOR_CALL,
    FROST_EXIT_BREAKPOINT,
    FROST_EXIT_MEMORY_FAULT,
    FROST_EXIT_ILLEGAL_INSTRUCTION,
    FROST_EXIT_HALT
} frost_exit_reason;

#define FROST_PROT_READ 1
#define FROST_PROT_WRITE 2
#define FROST_PROT_EXEC 4
#define FROST_PROT_READ_WRITE (FROST_PROT_READ | FROST_PROT_WRITE)
#define FROST_PROT_READ_EXEC (FROST_PROT_READ | FROST_PROT_EXEC)
#define FROST_PROT_READ_WRITE_EXEC (FROST_PROT_READ | FROST_PROT_WRITE | FROST_PROT_EXEC)

typedef struct frost_cpu_state {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint32_t nzcv;
    uint64_t v[32][2];
    uint32_t fpcr;
    uint32_t fpsr;
    uint64_t tpidr_el0;
    uint64_t tpidrro_el0;
} frost_cpu_state;

frost_cpu* frost_cpu_new(void);
/* Fresh registers, shared memory and translations. Returns NULL if busy.
 * Run different vCPUs on different threads. Free each handle independently. */
frost_cpu* frost_cpu_create_vcpu(frost_cpu* sibling);
void frost_cpu_free(frost_cpu* cpu);

/* Around a host fork() that the child goes on from without exec. Other vCPUs may be running. Call these on the forking
 * thread, for one vCPU of each address space, while none of that thread's own runs is in progress:
 *   if (frost_cpu_before_fork(cpu)) { pid = fork(); if (pid == 0) frost_cpu_after_fork_child(cpu);
 *                                     else frost_cpu_after_fork_parent(cpu); }   (a failed fork too)
 * Between them, call nothing else on that address space from this thread. before_fork returns 0, with nothing held, if
 * the address space stays busy for 3 seconds. The child keeps memory and translations. frost_cpu_map memory is copied,
 * frost_cpu_map_shared memory stays shared. The threads that ran the other vCPUs do not exist in the child: free those
 * handles there, or set their whole state before running them. */
int frost_cpu_before_fork(frost_cpu* cpu);
void frost_cpu_after_fork_parent(frost_cpu* cpu);
void frost_cpu_after_fork_child(frost_cpu* cpu);

/* Use vacant 4 KiB pages. Stop sibling vCPUs before host memory changes.
 * The last shared page may be partly past the end of the file, later pages may not.
 * If the file gets shorter, the lost pages fault in the guest and frost_cpu_read/write fail;
 * a borrowed pointer to them raises SIGBUS in the host.
 * Borrowed pointers expire on protect, unmap or destruction of the last vCPU.
 * Invalidate code after direct writes. */
int frost_cpu_map_shared(frost_cpu* cpu, uint64_t addr, uint64_t size, int fd, uint64_t offset, uint8_t prot);
const void* frost_cpu_host_read_ptr(const frost_cpu* cpu, uint64_t addr, size_t len);
void* frost_cpu_host_write_ptr(frost_cpu* cpu, uint64_t addr, size_t len);
int frost_cpu_map(frost_cpu* cpu, uint64_t addr, uint64_t size, uint8_t prot);
int frost_cpu_unmap(frost_cpu* cpu, uint64_t addr, uint64_t size);
int frost_cpu_protect(frost_cpu* cpu, uint64_t addr, uint64_t size, uint8_t prot);
int frost_cpu_write(frost_cpu* cpu, uint64_t addr, const void* data, size_t len);
int frost_cpu_read(frost_cpu* cpu, uint64_t addr, void* out, size_t len);
void frost_cpu_invalidate(frost_cpu* cpu, uint64_t addr, uint64_t size);
void frost_cpu_reset(frost_cpu* cpu);

int frost_cpu_run(frost_cpu* cpu);
int frost_cpu_run_budget(frost_cpu* cpu, uint64_t budget);
int frost_cpu_step(frost_cpu* cpu);
void frost_cpu_stop(frost_cpu* cpu);
int frost_cpu_exit_reason(const frost_cpu* cpu);
uint64_t frost_cpu_fault_address(const frost_cpu* cpu);
/* imm16 for SVC, BRK or HLT, otherwise zero. SVC and HLT advance PC, BRK retains it. */
uint16_t frost_cpu_trap_immediate(const frost_cpu* cpu);

void frost_cpu_set_pc(frost_cpu* cpu, uint64_t pc);
uint64_t frost_cpu_get_pc(const frost_cpu* cpu);
void frost_cpu_set_sp(frost_cpu* cpu, uint64_t sp);
uint64_t frost_cpu_get_sp(const frost_cpu* cpu);
void frost_cpu_set_x(frost_cpu* cpu, unsigned reg, uint64_t value);
uint64_t frost_cpu_get_x(const frost_cpu* cpu, unsigned reg);
void frost_cpu_set_nzcv(frost_cpu* cpu, uint32_t nzcv);
uint32_t frost_cpu_get_nzcv(const frost_cpu* cpu);
void frost_cpu_get_state(const frost_cpu* cpu, frost_cpu_state* out);
void frost_cpu_set_state(frost_cpu* cpu, const frost_cpu_state* in);

#ifdef __cplusplus
}
#endif

#endif
