// RobustList.cpp — locks whose owner ends while it holds them (set_robust_list(2), Linux kernel/futex/core.c).
//
// A thread keeps a list of the robust locks it holds in its own memory. When it ends, the kernel marks each one FUTEX_OWNER_DIED and
// wakes a waiter, which then gets EOWNERDEAD from its C library. A guest thread that ends by itself does that here. One whose
// process is killed, or ends by another thread's exit_group, can't, and its list is gone with its memory: there a waiter in another
// process looks whether the owner is still alive (Emulator::take_over_dead_owner).
#include "System/Core/DebugFlags.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Core/GuestDebugger.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <climits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
namespace arm64emu {
long Emulator::wake_futex(uint64_t addr, int count) {
    if (volatile uint32_t* shared = sys_dbg().no_shared_futex ? nullptr : mem_.shared_futex_word(addr)) {
        const long woken = ::syscall(SYS_futex, shared, FUTEX_WAKE, count, nullptr, nullptr, 0);
        return woken > 0 ? woken : 0;
    }
    auto* slot = get_futex(addr);
    std::lock_guard<std::mutex> lock(slot->mu);
    const int woken = std::min(count, slot->waiters);
    slot->wake(woken);
    return woken;
}
// handle_futex_death: `pending` is list_op_pending, a lock the thread was just taking or giving back.
static bool owner_died(Emulator& emu, uint64_t addr, uint32_t tid, bool priority_inheritance, bool pending) {
    if (addr % sizeof(uint32_t)) return false;
    Memory& mem = emu.mem();
    for (;;) {
        const uint32_t value = mem.load<uint32_t>(addr);
        if ((value & FUTEX_TID_MASK) != tid) {
            // Given back already, but it ended before it could wake the next one.
            if (pending && !priority_inheritance && !value) emu.wake_futex(addr, 1);
            return true;
        }
        if (!mem.atomic_cas_32(addr, value, (value & FUTEX_WAITERS) | FUTEX_OWNER_DIED)) continue;
        if (!priority_inheritance && (value & FUTEX_WAITERS)) emu.wake_futex(addr, 1);
        return true;
    }
}
void Emulator::exit_robust_list(CPU& cpu) {
    const uint64_t head = cpu.robust_list_head;
    if (!head) return;
    cpu.robust_list_head = cpu.robust_list_len = 0;
    // The low bit of an entry marks a priority-inheritance lock. A bad pointer ends the walk, as in the kernel.
    try {
        uint64_t entry = mem_.load<uint64_t>(head);
        const uint64_t offset = mem_.load<uint64_t>(head + 8);
        const uint64_t pending = mem_.load<uint64_t>(head + 16);
        const auto tid = static_cast<uint32_t>(cpu.tid);
        bool good = true;
        for (int left = 2048 /* ROBUST_LIST_LIMIT */; good && left && (entry & ~1ULL) != head; --left) {
            const uint64_t next = mem_.load<uint64_t>(entry & ~1ULL);  // the lock's next owner may write to it at once
            if ((entry & ~1ULL) != (pending & ~1ULL)) good = owner_died(*this, (entry & ~1ULL) + offset, tid, entry & 1, false);
            entry = next;
        }
        if (pending & ~1ULL) owner_died(*this, (pending & ~1ULL) + offset, tid, pending & 1, true);
    } catch (const EmuError&) {}
    debugger_->set_robust(cpu, false);
}
bool Emulator::has_robust_owner(uint32_t value) const {
    // A waiter sets FUTEX_WAITERS before it sleeps, or the kernel would not wake it.
    return (value & (FUTEX_WAITERS | FUTEX_OWNER_DIED)) == FUTEX_WAITERS && (value & FUTEX_TID_MASK) &&
           debugger_->robust_owner(static_cast<int>(value & FUTEX_TID_MASK)) != GuestDebugger::Owner::Unknown;
}
bool Emulator::take_over_dead_owner(uint64_t addr, uint32_t value) {
    if (debugger_->robust_owner(static_cast<int>(value & FUTEX_TID_MASK)) != GuestDebugger::Owner::Dead) return false;
    try { return mem_.atomic_cas_32(addr, value, FUTEX_WAITERS | FUTEX_OWNER_DIED); }
    catch (const EmuError&) { return false; }
}
}  // namespace arm64emu
