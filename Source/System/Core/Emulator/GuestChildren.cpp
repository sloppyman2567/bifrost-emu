// GuestChildren.cpp — guest child lifetimes. Host libraries also create child
// processes, so never install the guest's SIG_IGN/SA_NOCLDWAIT on the host.
#include "System/Core/Emulator.hpp"
#include <algorithm>
#include <sys/wait.h>

namespace arm64emu {

bool Emulator::linux_autoreaps_children() const {
    const auto action = signals_.lookup(BIFROST_SIGCHLD);
    return action && (action->handler == 1 || (action->flags & SA_NOCLDWAIT_EMU));
}

void Emulator::retire_linux_child_locked(pid_t pid, bool discarded) {
    // A waiter can return before the queued host SIGCHLD is drained. Keep enough
    // retired children to classify that notification, without growing the registry.
    recently_reaped_linux_children_[recently_reaped_linux_child_++ % HostSignalQueue::CAPACITY] = {pid, discarded};
    if (discarded && (linux_child_observers_.contains(0) || linux_child_observers_.contains(pid)))
        observed_discarded_linux_children_.insert(pid);
    linux_children_.erase(pid);
}

bool Emulator::is_linux_guest_child(pid_t pid) {
    if (pid <= 0) return false;
    std::lock_guard<std::mutex> lk(linux_children_mu_);
    return linux_children_.contains(pid) ||
           std::any_of(recently_reaped_linux_children_.begin(), recently_reaped_linux_children_.end(),
                       [pid](const auto& child) { return child.pid == pid; });
}

void Emulator::sweep_linux_children_locked(bool autoreap) {
    for (auto it = linux_children_.begin(); it != linux_children_.end();) {
        const auto current = it++;
        if (current->second) continue;
        const pid_t pid = current->first;
        siginfo_t info{};
        // Nonblocking and PID-specific: coalescing SIGCHLD still cleans up all
        // exited guest children, without taking a host-only child's status.
        if (::waitid(P_PID, static_cast<id_t>(pid), &info,
                     WEXITED | WNOHANG | (autoreap ? 0 : WNOWAIT)) != 0 || !info.si_pid)
            continue;
        if (autoreap) retire_linux_child_locked(pid, true);
        else current->second = true;  // preserve already-waitable exits on action change
    }
}

int Emulator::install_guest_sigaction(int signo, uint64_t action, uint64_t old_action) {
    int result;
    {
        std::unique_lock<std::mutex> lk(linux_children_mu_, std::defer_lock);
        if (signo == BIFROST_SIGCHLD && action) {
            lk.lock();
            sweep_linux_children_locked(linux_autoreaps_children());
        }
        result = signals_.install(mem_, signo, action, old_action);
    }
    if (result == 0 && action) {
        const auto now = signals_.lookup(signo);
        const uint64_t handler = now ? now->handler : 0;
        if (handler == 1 || (handler == 0 && (signo == BIFROST_SIGCHLD || signo == BIFROST_SIGCONT ||
                                              signo == BIFROST_SIGURG || signo == BIFROST_SIGWINCH)))
            discard_pending_signal(signo);
    }
    return result;
}

bool Emulator::finish_linux_child_wait(pid_t pid, bool reaped) {
    std::lock_guard<std::mutex> lk(linux_children_mu_);
    const auto child = linux_children_.find(pid);
    if (child == linux_children_.end()) return !linux_child_discarded_locked(pid);
    const bool waitable = child->second || !linux_autoreaps_children();
    if (!waitable && !reaped) {
        // waitid(WNOWAIT) raced the SIGCHLD drain. Finish the automatic reap;
        // a no-wait child must not appear as a waitable zombie.
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid)
            retire_linux_child_locked(pid, true);
        // ECHILD can mean a concurrent consuming wait has the status and
        // still must classify it. Leave that wait its active registry entry.
        return false;
    }
    if (reaped) retire_linux_child_locked(pid, !waitable);
    else child->second = true;
    return waitable;
}

bool Emulator::linux_child_discarded_locked(pid_t pid) const {
    if (pid <= 0) return false;
    if (observed_discarded_linux_children_.contains(pid)) return true;
    for (size_t n = 0; n < HostSignalQueue::CAPACITY; ++n) {
        const auto& child = recently_reaped_linux_children_[
            (recently_reaped_linux_child_ - 1 - n) % HostSignalQueue::CAPACITY];
        if (child.pid == pid) return child.discarded;
    }
    return false;
}

bool Emulator::linux_child_wait_preserves_output(pid_t pid) {
    std::lock_guard<std::mutex> lk(linux_children_mu_);
    return linux_autoreaps_children() ||
           (!linux_children_.contains(pid) && linux_child_discarded_locked(pid));
}

void Emulator::begin_linux_child_observation(pid_t pid) {
    std::lock_guard<std::mutex> lk(linux_children_mu_);
    ++linux_child_observers_[pid];
}

void Emulator::end_linux_child_observation(pid_t pid) {
    std::lock_guard<std::mutex> lk(linux_children_mu_);
    auto it = linux_child_observers_.find(pid);
    if (--it->second) return;
    linux_child_observers_.erase(it);
    if (linux_child_observers_.contains(0)) return;
    if (pid > 0) observed_discarded_linux_children_.erase(pid);
    else std::erase_if(observed_discarded_linux_children_,
                       [&](pid_t child) { return !linux_child_observers_.contains(child); });
}

}  // namespace arm64emu
