// Ioctl.cpp — ioctl() syscall.
//
// rewritten to dispatch via Node::ioctl(). Previously
// this file had a big if-else chain on the request code (TIOCGWINSZ,
// FBIOGET_*, TCGETS, etc.) and guessed the fd type. Now each Node
// subclass owns its ioctls:
//   - FbNode::ioctl()      handles FBIOGET_VSCREENINFO/FSCREENINFO
//   - HostNode::ioctl()    handles TIOCGWINSZ/TCGETS/TCSETS/FIONREAD +
//                          pass-through for anything else
//   - StdioNode::ioctl()   same as HostNode (delegates to fd 0/1/2)
//   - MemfdNode/DirNode/etc. return IOCTL_NOT_HANDLED → -ENOTTY
//
// The syscall layer just calls node->ioctl(request, argp, mem). If it
// returns Node::IOCTL_NOT_HANDLED, we return -ENOTTY to the guest.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/Signals.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/VFS/VFS.hpp"
#include "System/VFS/Nodes/Node.hpp"
#include "System/VFS/Nodes/TerminalIoctls.hpp"
#include "System/Graphics/Display/Graphics.hpp"
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
namespace arm64emu {
int64_t syscall_ioctls(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    auto& mem_ = emu.mem();
    auto& fds_ = emu.fds();
    switch (num) {
        case 29: { // ioctl(fd, request, argp) — AArch64 syscall 29
            auto node = fds_.get(static_cast<int>(a0));
            if (!node) {
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EBADF));
                return 0;
            }
            if (node->flags() & O_PATH) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EBADF)); return 0; }
            // FIOCLEX/FIONCLEX change the descriptor's close-on-exec flag on any fd type, as Linux
            // does before any driver sees the request. The flag lives in the guest FdTable.
            const uint32_t request = static_cast<uint32_t>(a1);
            if (request == yggdrasil::ioctl_num::REQ_FIOCLEX ||
                request == yggdrasil::ioctl_num::REQ_FIONCLEX) {
                fds_.set_cloexec(static_cast<int>(a0), request == yggdrasil::ioctl_num::REQ_FIOCLEX);
                cpu.regs[0] = 0;
                return 0;
            }
            // A host-identity process (fork child, Binder-realm app) has real session ids, so its
            // terminal's session is the host's answer; the PID-1 model answers 1 in the terminal helper.
            if (static_cast<uint32_t>(a1) == yggdrasil::ioctl_num::REQ_TIOCGSID &&
                emu.vfs().process_ids().pid != 1 && node->host_fd() >= 0) {
                pid_t session = 0;
                if (::ioctl(node->host_fd(), TIOCGSID, &session) < 0) {
                    cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-errno));
                    return 0;
                }
                try { mem_.store<int32_t>(a2, static_cast<int32_t>(session)); }
                catch (...) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EFAULT)); return 0; }
                cpu.regs[0] = 0;
                return 0;
            }
            // The foreground group is the host's as well, so Ctrl+C reaches the job a shell put there. The host never stops the
            // emulator for changing it from the background: its SIGTTOU disposition isn't the guest's.
            if ((request == yggdrasil::ioctl_num::REQ_TIOCGPGRP || request == yggdrasil::ioctl_num::REQ_TIOCSPGRP) &&
                a2 != 0 && !emu.android_runtime() && emu.vfs().process_ids().pid != 1 && node->host_fd() >= 0) {
                pid_t group = 0;
                int r;
                if (request == yggdrasil::ioctl_num::REQ_TIOCSPGRP) {
                    try { group = static_cast<pid_t>(mem_.load<uint32_t>(a2)); }
                    catch (...) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EFAULT)); return 0; }
                    if (group < 0) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)); return 0; }
                    if (::isatty(node->host_fd()) && emu.debugger().group_members(group).empty()) {
                        cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EPERM));
                        return 0;
                    }
                    sigset_t ttou, saved;
                    sigemptyset(&ttou);
                    sigaddset(&ttou, SIGTTOU);
                    pthread_sigmask(SIG_BLOCK, &ttou, &saved);
                    r = ::ioctl(node->host_fd(), TIOCSPGRP, &group) < 0 ? -errno : 0;
                    pthread_sigmask(SIG_SETMASK, &saved, nullptr);
                } else {
                    r = ::ioctl(node->host_fd(), TIOCGPGRP, &group) < 0 ? -errno : 0;
                    if (r == 0) {
                        try { mem_.store<int32_t>(a2, static_cast<int32_t>(group)); }
                        catch (...) { r = -EFAULT; }
                    }
                }
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
                return 0;
            }
            // Dispatch to the Node. Each Node subclass implements
            // ioctl() for the requests it understands; everything else
            // returns Node::IOCTL_NOT_HANDLED, which we translate to
            // -ENOTTY (the POSIX "Inappropriate ioctl for device" error).
            const bool covered = mem_.host_covers_missing();
            int r = node->ioctl_thread(static_cast<uint32_t>(a1), a2, mem_, cpu, fds_);
            if (covered && !mem_.host_covers_missing()) emu.require_jit_guards();  // a userfaultfd registration the host refused
            if (r == yggdrasil::Node::IOCTL_NOT_HANDLED) {
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-ENOTTY));
            } else if (r < 0) {
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(r));
            } else {
                cpu.regs[0] = static_cast<uint64_t>(r);
            }
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
    return 0;
}
} // namespace arm64emu
