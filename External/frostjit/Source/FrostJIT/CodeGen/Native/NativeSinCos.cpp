// NativeSinCos.cpp — sincosf of Android's Bionic, for angles that need no long reduction.
//
// 2D physics turns every body with one sincosf. Bionic's (Arm Optimized Routines, sincosf.c) is about 65 guest instructions whose table
// lookups and flag-dependent addresses translate badly; here it is about 40 of the host's. The host registers the routine only in builds
// whose code it has read and whose constants are the ones below (NativeLibc.hpp), so the same operations in the same order, each fused
// or not as in that code, give the same bits. The block that starts there begins with this entry, which does the call and returns as
// the routine's RET would, or changes nothing and falls into the block's own code. That runs for |x| below 2^-12, from 120 up, infinity
// and NaN, for a rounding mode other than to nearest, and for an address that is not accessible.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/NativeLibc.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace arm64emu {
namespace {
// Bionic's two tables, then what rounds to the nearest integer, ties away from zero: x + copysign(the largest double below 0.5, x), cut.
struct alignas(16) Constants {
    BionicSinCosTable tables = kBionicSinCos;
    uint64_t sign[2] = {uint64_t(1) << 63, uint64_t(1) << 63};
    uint64_t half[2] = {0x3fdfffffffffffff, 0x3fdfffffffffffff};
};
constexpr Constants kConstants;
static_assert(sizeof(BionicSinCosTable) == 2 * 0x70);
// Offsets in one table.
constexpr int kInversePi2 = 0x20, kPi2 = 0x28, kC0 = 0x30, kC1 = 0x38, kC2 = 0x40, kC3 = 0x48, kC4 = 0x50, kS1 = 0x58, kS2 = 0x60, kS3 = 0x68;
constexpr uint32_t kSmallest = 0x39800000, kEnd = 0x42f00000;  // 2^-12 and 120
constexpr uint32_t kRoundingMode = 3u << 22;                   // FPCR.RMode
}  // namespace

// Emitted at the chain entry, like emit_native_mutex_entry: RBX is the CPU, R10 the window, nothing is cached and the flags are free.
// RDX = the table, ECX = the quadrant, R9 and R8 = where the sine and the cosine go.
void FrostJIT::emit_native_sincosf_entry(uint64_t start_pc) {
    if (!has_fma3()) return;
    const bool gated = !access_unguarded(start_pc);
    std::vector<size_t> decline, sites;
    const auto decline_if = [&](uint8_t condition) { decline.push_back(emit_jcc_rel32_placeholder(condition)); };
    enum : int { None = 0, P66 = 1, PF3 = 2, PF2 = 3 };
    // op xmm[reg], xmm[left], xmm[right] and op xmm[reg], xmm[left], [rdx + offset]
    const auto op = [&](int map, int prefix, uint8_t opcode, int reg, int left, int right) {
        emit_vex3(map, map == 2, left, prefix, reg, right, true, opcode);
    };
    const auto op_table = [&](int map, int prefix, uint8_t opcode, int reg, int left, int offset) {
        emit_byte(0xC4); emit_byte(static_cast<uint8_t>(0xE0 | map));
        emit_byte(static_cast<uint8_t>((map == 2 ? 0x80 : 0) | ((~left & 15) << 3) | prefix));
        emit_byte(opcode); emit_modrm_disp(reg, RDX, offset);
    };
    const auto mul = [&](int reg, int left, int right) { op(1, PF2, 0x59, reg, left, right); };
    const auto fused = [&](int reg, int left, int right) { op(2, P66, 0xB9, reg, left, right); };                      // reg += left * right
    const auto fused_table = [&](int reg, int left, int offset) { op_table(2, P66, 0xB9, reg, left, offset); };
    const auto load_table = [&](int reg, int offset) { op_table(1, PF2, 0x10, reg, 0, offset); };

    emit_load32(RAX, CPU_REG, V_OFF);
    emit_byte(0x25); emit_u32(0x7fffffff);                                             // and eax, 0x7fffffff
    emit_byte(0x2D); emit_u32(kSmallest);                                              // sub eax, kSmallest
    emit_byte(0x3D); emit_u32(kEnd - kSmallest);                                       // cmp eax, kEnd - kSmallest
    decline_if(3);
    emit_byte(0xF7); emit_modrm_disp(0, CPU_REG, FPCR_OFF); emit_u32(kRoundingMode);   // test dword [cpu.fpcr], kRoundingMode
    decline_if(5);
    emit_mov_imm64(RDX, reinterpret_cast<uint64_t>(&kConstants));
    emit_byte(0xF3); emit_byte(0x0F); emit_byte(0x10); emit_modrm_disp(0, CPU_REG, V_OFF);  // movss xmm0, [cpu.v0]
    op(1, PF3, 0x5A, 0, 0, 0);                                                         // cvtss2sd: x
    // n = x * 2/pi to the nearest integer, and x less n * pi/2. Below pi/4, where Bionic skips this, n is 0 and x stays.
    op_table(1, PF2, 0x59, 1, 0, kInversePi2);
    op_table(1, P66, 0x54, 2, 1, offsetof(Constants, sign));                           // andpd
    op_table(1, P66, 0x56, 2, 2, offsetof(Constants, half));                           // orpd
    op(1, PF2, 0x58, 1, 1, 2);                                                         // addsd
    op(1, PF2, 0x2C, RCX, 0, 1);                                                       // cvttsd2si ecx
    op(1, PF2, 0x2A, 1, 0, RCX);                                                       // cvtsi2sd xmm1, ecx
    op_table(2, P66, 0xBD, 0, 1, kPi2);                                                // xmm0 -= n * pi/2
    // xmm1 = x with the quadrant's sign; RDX = the table of quadrants 0 and 1, or of 2 and 3.
    emit_byte(0x89); emit_byte(0xC8);                                                  // mov eax, ecx
    emit_byte(0x83); emit_byte(0xE0); emit_byte(3);                                    // and eax, 3
    emit_byte(0xC5); emit_byte(0xFB); emit_byte(0x59); emit_byte(0x0C); emit_byte(0xC2);  // vmulsd xmm1, xmm0, [rdx + rax * 8]
    emit_byte(0x83); emit_byte(0xE0); emit_byte(2);                                    // and eax, 2
    emit_byte(0x6B); emit_byte(0xC0); emit_byte(0x38);                                 // imul eax, eax, 0x70 / 2
    emit_byte(0x48); emit_byte(0x01); emit_byte(0xC2);                                 // add rdx, rax
    mul(0, 0, 0);                                                                      // x2
    mul(2, 1, 0);                                                                      // x3
    mul(3, 0, 0);                                                                      // x4
    load_table(4, kC0); fused_table(4, 0, kC1);
    load_table(5, kC3); fused_table(5, 0, kC4);
    load_table(6, kS2); fused_table(6, 0, kS3);
    fused_table(1, 2, kS1);
    mul(2, 0, 2);                                                                      // x5
    mul(0, 0, 3);                                                                      // x6
    fused_table(4, 3, kC2);
    fused(1, 2, 6);
    fused(4, 0, 5);
    op(1, PF2, 0x5A, 1, 1, 1);                                                         // cvtsd2ss: the sine's polynomial
    op(1, PF2, 0x5A, 4, 4, 4);                                                         // and the cosine's
    // In quadrants 1 and 3 each is the other's.
    emit_load_arm(R9, 0);
    emit_load_arm(R8, 1);
    for (const int address : {R9, R8}) {
        emit_untag_data_address(address, true);
        if (gated) decline_if(static_cast<uint8_t>(emit_window_bound_cmp(address, 4, R11, true)));
    }
    emit_byte(0xF6); emit_byte(0xC1); emit_byte(1);                                    // test cl, 1
    emit_byte(0x4C); emit_byte(0x89); emit_byte(0xC8);                                 // mov rax, r9
    emit_byte(0x4D); emit_byte(0x0F); emit_byte(0x45); emit_byte(0xC8);                // cmovnz r9, r8
    emit_byte(0x4C); emit_byte(0x0F); emit_byte(0x45); emit_byte(0xC0);                // cmovnz r8, rax
    // A fault ends in the guest's code, which makes both stores again and faults at its own pc.
    const auto store = [&](int address, int xmm) {
        op(1, P66, 0x7E, xmm, 0, RAX);                                                 // movd eax, xmm
        const uint64_t before = fault_sites_added_;
        memory_fault_stub_ = 1;  // patched below
        emit_store_mem(address, 0, RAX, 4, true);
        memory_fault_stub_ = 0;
        if (fault_sites_added_ != before) sites.push_back(fault_last_site_);
    };
    store(R9, 1);
    store(R8, 4);
    emit_native_return();

    const size_t faulted = emit_forget_native_fault();
    for (size_t jcc : decline) patch_jcc_rel32(jcc, static_cast<int32_t>(code_buf_used_ - (jcc + 6)));
    if (code_buf_overflow_) return;
    for (size_t site : sites) redirect_fault_site(site, faulted);
    core_->native_sincosf_entries.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace arm64emu
