// EventIO.cpp — event and readiness descriptors:
//   - eventfd2 (19), epoll_create1/epoll_ctl/epoll_pwait (20-22)
//   - pselect6/ppoll (72, 73)
//   - timerfd_create/settime/gettime (85-87)
//   - inotify_init1/add_watch/rm_watch (26-28), signalfd4 (74)
//   - memfd_create (279)
//
// Host fds are wrapped in HostNode and registered in the FdTable, so
// close() releases them and guest/host descriptor numbers stay
// independent. epoll_pwait honors the guest sigmask.
#include "System/Core/BlockingSyscall.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Syscalls/Files/FilesInternal.hpp"
#include "System/Syscalls/Process/WaitMask.hpp"
#include "System/VFS/VFS.hpp"
#include "System/VFS/Nodes/HostNode.hpp"
#include "System/VFS/Nodes/AudioNode.hpp"
#include "System/VFS/Nodes/SignalFdNode.hpp"
#include <climits>
#include <chrono>
#include <mutex>
#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <vector>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>
namespace arm64emu {
// epoll_ctl by guest descriptor (see Node::epoll_watches). Like ::epoll_ctl, -1 and errno on failure.
static int epoll_control(Emulator& emu, int epoll_fd, int operation, int guest_fd, epoll_event* event) {
    const auto epoll = emu.fds().get(epoll_fd), node = emu.fds().get(guest_fd);
    const int set = epoll ? epoll->host_fd() : -1, shared = node ? node->host_fd() : -1;
    if (set < 0 || shared < 0) return ::epoll_ctl(set, operation, shared, event);  // the host names the error
    std::lock_guard<std::mutex> lock(emu.fds().epoll_mutex());
    auto& watches = node->epoll_watches;
    bool shared_used = false;
    auto found = watches.end();
    for (auto watch = watches.begin(); watch != watches.end();) {
        const auto in = watch->epoll.lock();
        if (!in) {  // that set is gone
            if (watch->own_host_fd >= 0) ::close(watch->own_host_fd);
            watch = watches.erase(watch);
            continue;
        }
        if (in == epoll) {
            if (watch->own_host_fd < 0) shared_used = true;
            if (watch->guest_fd == guest_fd) found = watch;
        }
        ++watch;
    }
    if (found != watches.end()) {
        const int own = found->own_host_fd, result = ::epoll_ctl(set, operation, own < 0 ? shared : own, event);
        if (operation == EPOLL_CTL_DEL && result == 0) {
            if (own >= 0) ::close(own);
            watches.erase(found);
        }
        return result;
    }
    // Without a watch here the set may still have one that another process made: ask the host.
    if (operation != EPOLL_CTL_ADD) {
        if (shared_used) { errno = ENOENT; return -1; }
        return ::epoll_ctl(set, operation, shared, event);
    }
    const int own = shared_used ? ::fcntl(shared, F_DUPFD_CLOEXEC, 0) : -1;
    if (shared_used && own < 0) return -1;
    const int result = ::epoll_ctl(set, operation, own < 0 ? shared : own, event);
    if (result == 0) watches.push_back({epoll, guest_fd, own});
    else if (own >= 0) { const int error = errno; ::close(own); errno = error; }
    return result;
}
// epoll_pwait and epoll_pwait2: waits, and sets the guest's result.
void epoll_wait_for_guest(Emulator& emu, CPU& cpu, uint64_t epoll, uint64_t events, uint64_t max_events, int timeout_ms,
                          uint64_t mask, uint64_t mask_size) {
    auto& mem_ = emu.mem();
    int epfd = resolve_sock_fd(emu, epoll);
    struct epoll_event evs[256];
    int maxev = static_cast<int>(max_events);
    if (maxev > 256) maxev = 256;
    if (maxev < 0) maxev = 0;
    WaitMask wait_mask(cpu);
    if (const int error = wait_mask.set_from(mem_, mask, mask_size)) { ret_err(error); return; }
    bool let_in = wait_mask.lets_in(emu);
    int n;
    int remaining = timeout_ms;
    const bool guest_sigfds = emu.has_linux_signalfds();
    const auto start = remaining > 0 ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    bool final_probe = remaining == 0;
    for (;;) {
        int slice = remaining;
        if (guest_sigfds) {
            emu.refresh_signalfds();
            constexpr int recheck = yggdrasil::SignalFdNode::recheck_ms;
            slice = remaining < 0 ? recheck : std::min(remaining, recheck);
        }
        n = static_cast<int>(blocking_syscall(SYS_epoll_pwait, epfd, evs, maxev, let_in ? 0 : slice, nullptr, 8));
        if (n == 0 && let_in) {
            ret_err(EINTR);
            if (deliver_unblocked_pending(emu, cpu)) return;
            let_in = false;  // it was ignored
            continue;
        }
        if (n > 0 || (n < 0 && errno != EINTR) || (n == 0 && (!guest_sigfds || final_probe))) break;
        // An unrelated active host thread can receive the SIGCHLD;
        // the emulator's guest queue still has to be drained.
        ret_err(EINTR);
        if (emu.handle_eintr(cpu)) return;
        if (remaining > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            remaining = static_cast<int>(std::max<int64_t>(0, timeout_ms - elapsed));
            final_probe = remaining == 0;
        }
    }
    if (n < 0) { ret_errno(); return; }
    if (n > 0) {
        for (int i = 0; i < n; i++) {
            uint64_t p = events + static_cast<uint64_t>(i) * 16;
            try {
                mem_.store<uint32_t>(p, evs[i].events);
                mem_.store<uint64_t>(p + 8, evs[i].data.u64);
            } catch (...) { ret_err(EFAULT); return; }
        }
    }
    ret_host(n);
}
int64_t syscall_event_io(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    uint64_t a3 = cpu.regs[3], a4 = cpu.regs[4], a5 = cpu.regs[5];
    (void)a3; (void)a4; (void)a5;
    auto& mem_ = emu.mem();
    auto& fds_ = emu.fds();
    switch (num) {
        case 19: { // eventfd2(count, flags) — aarch64 syscall 19
            int hfd = ::eventfd(static_cast<unsigned int>(a0), static_cast<int>(a1));
            if (hfd < 0) { ret_errno(); return 0; }
            int gfd = register_host_fd(emu, hfd, O_RDWR, a1 & O_CLOEXEC);  // EFD_CLOEXEC
            if (sys_dbg().xtrace)
                fprintf(stderr, "[FDLIFE] t%d eventfd2 hfd=%d gfd=%d\n", cpu.tid, hfd, gfd);
            ret_host(gfd);
            return 0;
        }
        case 20: { // epoll_create1(flags) — aarch64 syscall 20
            int hfd = ::epoll_create1(static_cast<int>(a0));
            if (hfd < 0) { ret_errno(); return 0; }
            int gfd = register_host_fd(emu, hfd, O_RDWR, a0 & O_CLOEXEC);  // EPOLL_CLOEXEC
            if (sys_dbg().xtrace)
                fprintf(stderr, "[FDLIFE] t%d epoll_create1 hfd=%d gfd=%d\n", cpu.tid, hfd, gfd);
            ret_host(gfd);
            return 0;
        }
        case 21: { // epoll_ctl(epfd, op, fd, event) — aarch64 syscall 21
            // struct epoll_event: { uint32_t events; epoll_data_t data; }
            // epoll_data_t is a union with uint64_t as the largest member.
            // AArch64 aligns data to 8 bytes (size 16); only x86 packs it.
            struct epoll_event ev{};
            // Linux ignores the event pointer for DEL, including NULL and
            // inaccessible addresses. Android Looper uses NULL on disposal.
            if (a1 != EPOLL_CTL_DEL) {
                ev.events = mem_.load<uint32_t>(a3);
                ev.data.u64 = mem_.load<uint64_t>(a3 + 8);
            }
            int r = epoll_control(emu, static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
                                  a1 == EPOLL_CTL_DEL ? nullptr : &ev);
            if (r < 0) { ret_errno(); return 0; }
            ret_host(0);
            return 0;
        }
        case 22: // epoll_pwait(epfd, events, maxevents, timeout, sigmask, sigsetsize)
            epoll_wait_for_guest(emu, cpu, a0, a1, a2, static_cast<int>(a3), a4, a5);
            return 0;
        case 72: { // pselect6(nfds, rfds, wfds, efds, ts, sig) — aarch64 72
            // Delegate to host select. FD sets are bitmaps (1024 bits = 128 bytes).
            int nfds = static_cast<int>(a0);
            struct timeval tv;
            struct timeval* tvp = nullptr;
            if (a4) {  // pselect6 takes a timespec (nanoseconds); host select a timeval (microseconds)
                tv.tv_sec  = (time_t)mem_.load<uint64_t>(a4);
                tv.tv_usec = (suseconds_t)(mem_.load<uint64_t>(a4 + 8) / 1000);
                tvp = &tv;
            }
            WaitMask wait_mask(cpu);
            if (a5) {  // { const sigset_t* mask; size_t size; }
                if (const int error = wait_mask.set_from(mem_, mem_.load<uint64_t>(a5), mem_.load<uint64_t>(a5 + 8))) { ret_err(error); return 0; }
            }
            bool let_in = wait_mask.lets_in(emu);
            const bool signal_wait = a1 && emu.has_linux_signalfds() &&
                                     (!tvp || (tv.tv_sec >= 0 && tv.tv_usec >= 0 && tv.tv_usec < 1'000'000));
            const auto begin = signal_wait ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const auto select_us = std::chrono::microseconds(signal_wait && tvp
                ? std::min<int64_t>(tv.tv_sec, INT64_MAX / 1'000'000 - 1) * 1'000'000 + tv.tv_usec
                : 0);
            bool final_probe = false;
            int r;
            fd_set rfds, wfds, efds;
            int max_hfd = 0;
            bool closed = false;
            auto fill_set = [&](uint64_t addr, fd_set* set, int* maxfd_out) {
                if (!addr) return;
                for (int fd = 0; fd < nfds && fd < FD_SETSIZE; fd++) {
                    if (mem_.load<uint8_t>(addr + fd/8) & (1 << (fd%8))) {
                        int hfd = resolve_sock_fd(emu, fd);
                        closed |= hfd < 0 && !emu.fds().get(fd);
                        if (hfd >= 0 && hfd < FD_SETSIZE) {
                            FD_SET(hfd, set);
                            if (hfd > *maxfd_out) *maxfd_out = hfd;
                        }
                    }
                }
            };
            while (true) {
                // Rebuild fd_sets each iteration — select modifies them
                // in place, so on EINTR retry we need fresh copies.
                FD_ZERO(&rfds); FD_ZERO(&wfds); FD_ZERO(&efds);
                max_hfd = 0;
                fill_set(a1, &rfds, &max_hfd);
                fill_set(a2, &wfds, &max_hfd);
                fill_set(a3, &efds, &max_hfd);
                if (closed) { ret_err(EBADF); return 0; }
                struct timeval slice{};
                if (signal_wait) {
                    constexpr auto recheck = std::chrono::milliseconds(yggdrasil::SignalFdNode::recheck_ms);
                    auto interval = std::chrono::duration_cast<std::chrono::microseconds>(recheck);
                    if (tvp) {
                        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - begin);
                        interval = std::clamp(select_us - elapsed, std::chrono::microseconds::zero(), interval);
                    }
                    final_probe = !interval.count();
                    slice.tv_usec = interval.count();
                    emu.refresh_signalfds();
                }
                if (let_in) {
                    struct timeval now{};
                    r = static_cast<int>(blocking_syscall(SYS_select, max_hfd + 1, a1 ? &rfds : nullptr, a2 ? &wfds : nullptr,
                                                          a3 ? &efds : nullptr, &now));
                    if (r != 0) break;
                    ret_err(EINTR);
                    if (deliver_unblocked_pending(emu, cpu)) return 0;
                    let_in = false;  // it was ignored
                    continue;
                }
                r = static_cast<int>(blocking_syscall(SYS_select, max_hfd + 1, a1 ? &rfds : nullptr, a2 ? &wfds : nullptr,
                                                      a3 ? &efds : nullptr, signal_wait ? &slice : tvp));
                if (r > 0 || (r == 0 && (!signal_wait || final_probe)) || (r < 0 && errno != EINTR)) break;
                ret_err(EINTR);
                if (emu.handle_eintr(cpu)) return 0;  // handler will run
                // Without signalfds, select maintains the original time left in tv.
            }
            const int wait_errno = errno;  // -1 is EPERM to the guest: a failure returns -errno
            if (r >= 0) {
                auto write_back = [&](uint64_t addr, fd_set* set) {
                    std::vector<uint8_t> buf(128, 0);
                    for (int fd = 0; fd < nfds && fd < FD_SETSIZE; fd++) {
                        int hfd = resolve_sock_fd(emu, fd);
                        if (hfd >= 0 && hfd < FD_SETSIZE && FD_ISSET(hfd, set))
                            buf[fd/8] |= (1 << (fd%8));
                    }
                    mem_.write(addr, buf.data(), 128);
                };
                if (a1) write_back(a1, &rfds);
                if (a2) write_back(a2, &wfds);
                if (a3) write_back(a3, &efds);
            }
            if (r < 0) ret_err(wait_errno);
            else ret_host(r);
            return 0;
        }
        case 73: { // ppoll(fds, nfds, ts, sigmask) — aarch64 syscall 73
            // previously missing — toybox's `sh` calls
            // ppoll() to wait for input on stdin, and the -ENOSYS fallback
            // sent it into a busy-wait loop. Forward to host poll(2) with
            // a millisecond timeout derived from the timespec.
            int nfds = static_cast<int>(a1);
            std::vector<struct pollfd> pfds(nfds);
            std::vector<std::shared_ptr<yggdrasil::AudioNode>> audio_nodes(nfds);
            bool virtual_audio = false;
            bool signal_wait = false;
            const bool may_have_signalfd = emu.has_linux_signalfds();
            for (int i = 0; i < nfds; i++) {
                const int guest_fd = mem_.load<int>(a0 + static_cast<uint64_t>(i) * 8);
                auto node = emu.fds().get(guest_fd);
                audio_nodes[i] = std::dynamic_pointer_cast<yggdrasil::AudioNode>(node);
                if (may_have_signalfd) signal_wait |= dynamic_cast<yggdrasil::SignalFdNode*>(node.get()) != nullptr;
                virtual_audio |= static_cast<bool>(audio_nodes[i]);
                // A closed descriptor is POLLNVAL, which the host reports for a number that is never open.
                pfds[i].fd      = node || guest_fd < 0 ? resolve_sock_fd(emu, guest_fd) : INT_MAX;
                pfds[i].events  = mem_.load<int16_t>(a0 + static_cast<uint64_t>(i) * 8 + 4);
                pfds[i].revents = 0;
            }
            if (sys_dbg().ppoll) {
                fprintf(stderr, "[PPOLL t%d] nfds=%d to=%lds%dms pc=0x%llx x30=0x%llx", cpu.tid, nfds,
                        a2 ? mem_.load<uint64_t>(a2) : -1,
                        a2 ? (int)(mem_.load<uint64_t>(a2 + 8)) : -1,
                        static_cast<unsigned long long>(cpu.pc),
                        static_cast<unsigned long long>(cpu.regs[30]));
                for (int i = 0; i < nfds && i < 16; i++)
                    fprintf(stderr, " f%d:%d/0x%x", i, pfds[i].fd, pfds[i].events);
                fprintf(stderr, "\n");
                if (nfds > 0 && sys_dbg().ppoll_peek) {
                    for (int i = 0; i < nfds && i < 4; i++) {
                        int hfd = pfds[i].fd;
                        if (hfd < 0) continue;
                        uint8_t pb[64] = {0};
                        ssize_t pn = ::recv(hfd, pb, sizeof(pb), MSG_PEEK | MSG_DONTWAIT);
                        fprintf(stderr, "[PPOLLPEEK t%d pre %d (hfd=%d) pending=%zd first=%02x%02x%02x%02x\n",
                                cpu.tid, i, hfd, pn, pb[0], pb[1], pb[2], pb[3]);
                    }
                }
            }
            int timeout_ms = -1;
            if (a2) {
                uint64_t sec  = mem_.load<uint64_t>(a2);
                uint64_t nsec = mem_.load<uint64_t>(a2 + 8);
                if (sec == 0 && nsec == 0) timeout_ms = 0;
                else { uint64_t ms = (sec > 2000000ULL) ? 2000000000ULL : sec * 1000; ms += nsec / 1000000; timeout_ms = (ms > 2000000000ULL) ? 2000000000 : static_cast<int>(ms); }
            }
            WaitMask wait_mask(cpu);
            if (const int error = wait_mask.set_from(mem_, a3, a4)) { ret_err(error); return 0; }
            bool let_in = wait_mask.lets_in(emu);
            int r;
            const auto poll_start = std::chrono::steady_clock::now();
            int remaining_ms = timeout_ms;
            bool final_poll = false;
            while (true) {
                int wait_ms = remaining_ms;
                if (virtual_audio) {
                    bool ready = false;
                    for (int i = 0; i < nfds; ++i)
                        if (audio_nodes[i] && audio_nodes[i]->poll_events(pfds[i].events)) ready = true;
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - poll_start).count();
                    wait_ms = ready ? 0 : timeout_ms < 0 ? 5 :
                              static_cast<int>(std::min<int64_t>(5, std::max<int64_t>(0, timeout_ms - elapsed)));
                }
                if (signal_wait) {
                    constexpr int recheck = yggdrasil::SignalFdNode::recheck_ms;
                    wait_ms = wait_ms < 0 ? recheck : std::min(wait_ms, recheck);
                    emu.refresh_signalfds();
                }
                r = static_cast<int>(blocking_syscall(SYS_poll, pfds.data(), nfds, let_in ? 0 : wait_ms));
                if (r == 0 && let_in) {
                    ret_err(EINTR);
                    if (deliver_unblocked_pending(emu, cpu)) return 0;
                    let_in = false;  // it was ignored
                    continue;
                }
                if (signal_wait && r == 0 && !final_poll) {
                    ret_err(EINTR);
                    if (emu.handle_eintr(cpu)) return 0;
                    if (timeout_ms >= 0) {
                        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - poll_start).count();
                        remaining_ms = static_cast<int>(std::max<int64_t>(0, timeout_ms - elapsed));
                        final_poll = remaining_ms == 0;
                    }
                    if (!virtual_audio) continue;
                }
                if (r >= 0 && virtual_audio) {
                    r = 0;
                    for (int i = 0; i < nfds; ++i) {
                        if (audio_nodes[i]) pfds[i].revents |= audio_nodes[i]->poll_events(pfds[i].events);
                        if (pfds[i].revents) ++r;
                    }
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - poll_start).count();
                    if (!r && (timeout_ms < 0 || elapsed < timeout_ms)) continue;
                }
                if (r >= 0 || errno != EINTR) break;
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINTR));
                if (emu.handle_eintr(cpu)) return 0;  // handler will run
                // No guest handler ran (a host-only signal): Linux keeps waiting for the rest of the timeout.
                if (timeout_ms > 0) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - poll_start).count();
                    if (elapsed >= timeout_ms) { r = 0; break; }
                    remaining_ms = static_cast<int>(timeout_ms - elapsed);
                }
            }
            const int wait_errno = errno;  // -1 is EPERM to the guest: a failure returns -errno
            for (int i = 0; i < nfds; i++) {
                mem_.store<int16_t>(a0 + static_cast<uint64_t>(i) * 8 + 6, pfds[i].revents);
            }
            if (sys_dbg().ppoll) {
                fprintf(stderr, "[PPOLL t%d] ret=%d", cpu.tid, r);
                for (int i = 0; i < nfds && i < 16; i++)
                    if (pfds[i].revents)
                        fprintf(stderr, " f%d:%d/0x%x", i, pfds[i].fd, pfds[i].revents);
                fprintf(stderr, "\n");
                if (nfds > 0 && sys_dbg().ppoll_peek) {
                    for (int i = 0; i < nfds && i < 4; i++) {
                        int hfd = pfds[i].fd;
                        if (hfd < 0) continue;
                        uint8_t pb[64] = {0};
                        ssize_t pn = ::recv(hfd, pb, sizeof(pb), MSG_PEEK | MSG_DONTWAIT);
                        fprintf(stderr, "[PPOLLPEEK t%d post %d (hfd=%d) pending=%zd first=%02x%02x%02x%02x\n",
                                cpu.tid, i, hfd, pn, pb[0], pb[1], pb[2], pb[3]);
                    }
                }
            }
            if (r < 0) ret_err(wait_errno);
            else ret_host(r);
            return 0;
        }
        case 85: { // timerfd_create(clockid, flags) — aarch64 syscall 85
            int hfd = ::timerfd_create(static_cast<int>(a0), static_cast<int>(a1));
            if (hfd < 0) { ret_errno(); return 0; }
            int gfd = register_host_fd(emu, hfd, O_RDWR, a1 & O_CLOEXEC);  // TFD_CLOEXEC
            if (sys_dbg().xtrace)
                fprintf(stderr, "[FDLIFE] t%d timerfd_create hfd=%d gfd=%d\n", cpu.tid, hfd, gfd);
            ret_host(gfd);
            return 0;
        }
        case 86: { // timerfd_settime(fd, flags, new, old) — aarch64 syscall 86
            if (!a2) { ret_err(EFAULT); return 0; }
            struct itimerspec newv;
            struct itimerspec oldv;
            newv.it_interval.tv_sec  = static_cast<time_t>(mem_.load<uint64_t>(a2));
            newv.it_interval.tv_nsec = static_cast<long>(mem_.load<uint64_t>(a2 + 8));
            newv.it_value.tv_sec     = static_cast<time_t>(mem_.load<uint64_t>(a2 + 16));
            newv.it_value.tv_nsec    = static_cast<long>(mem_.load<uint64_t>(a2 + 24));
            const auto valid = [](const struct timespec& t) { return t.tv_sec >= 0 && t.tv_nsec >= 0 && t.tv_nsec < 1000000000; };
            if ((static_cast<uint32_t>(a1) & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) || !valid(newv.it_value) ||
                !valid(newv.it_interval)) { ret_err(EINVAL); return 0; }  // before the descriptor, as Linux does
            int hfd = resolve_sock_fd(emu, a0);
            if (hfd < 0) { ret_err(EBADF); return 0; }
            int r = ::timerfd_settime(hfd, static_cast<int>(a1), &newv, a3 ? &oldv : nullptr);
            if (r < 0) { ret_errno(); return 0; }
            if (a3) {
                mem_.store<uint64_t>(a3, static_cast<uint64_t>(oldv.it_interval.tv_sec));
                mem_.store<uint64_t>(a3 + 8, static_cast<uint64_t>(oldv.it_interval.tv_nsec));
                mem_.store<uint64_t>(a3 + 16, static_cast<uint64_t>(oldv.it_value.tv_sec));
                mem_.store<uint64_t>(a3 + 24, static_cast<uint64_t>(oldv.it_value.tv_nsec));
            }
            ret_host(r);
            return 0;
        }
        case 87: { // timerfd_gettime(fd, curr) — aarch64 syscall 87
            int hfd = resolve_sock_fd(emu, a0);
            if (hfd < 0) { ret_err(EBADF); return 0; }
            struct itimerspec cur;
            int r = ::timerfd_gettime(hfd, &cur);
            if (r < 0) { ret_errno(); return 0; }
            if (a1) {
                mem_.store<uint64_t>(a1, static_cast<uint64_t>(cur.it_interval.tv_sec));
                mem_.store<uint64_t>(a1 + 8, static_cast<uint64_t>(cur.it_interval.tv_nsec));
                mem_.store<uint64_t>(a1 + 16, static_cast<uint64_t>(cur.it_value.tv_sec));
                mem_.store<uint64_t>(a1 + 24, static_cast<uint64_t>(cur.it_value.tv_nsec));
            }
            ret_host(r);
            return 0;
        }
        // ── inotify_init1 (syscall 26) ───────────────────────────────
        // AArch64 syscall numbers 75/76/77 are vmsplice/splice/tee, NOT inotify. The inotify numbers per
        // asm-generic/unistd.h are:
        //   26 = inotify_init1
        //   27 = inotify_add_watch
        //   28 = inotify_rm_watch
        case 26: { // inotify_init1(flags)
            int fd = ::inotify_init1(static_cast<int>(a0));
            if (fd < 0) { ret_errno(); return 0; }
            // Guest descriptors are allocated independently from host fds.
            // Wrap this fd so later inotify calls resolve the guest number
            // and close() releases the host descriptor through FdTable.
            int guest_fd = fds_.allocate(std::make_shared<yggdrasil::HostNode>(
                fd, O_RDONLY | (static_cast<int>(a0) & O_NONBLOCK)));
            if (a0 & O_CLOEXEC) fds_.set_cloexec(guest_fd, true);  // IN_CLOEXEC
            ret_host(static_cast<uint64_t>(guest_fd));
            return 0;
        }
        // ── inotify_add_watch (syscall 27) ───────────────────────────
        case 27: { // inotify_add_watch(fd, pathname, mask)
            auto node = fds_.get(static_cast<int>(a0));
            int host_fd = node ? node->host_fd() : -1;
            if (host_fd < 0) { ret_err(EBADF); return 0; }
            std::string path = Yggdrasil::read_path(mem_, a1);
            const uint32_t mask = static_cast<uint32_t>(a2);
            int wd;
            if (Yggdrasil::path_confined(AT_FDCWD, path)) {
                // Watch exactly the confined file: through its O_PATH fd's
                // magic link, or (IN_DONT_FOLLOW) the name in its confined
                // parent directory.
                if (mask & IN_DONT_FOLLOW) {
                    auto pd = Yggdrasil::open_parent(AT_FDCWD, path);
                    if (!pd.valid()) { ret_errno(); return 0; }
                    const std::string at = pd.fd == AT_FDCWD
                        ? pd.base : Yggdrasil::proc_fd_path(pd.fd) + "/" + pd.base;
                    wd = ::inotify_add_watch(host_fd, at.c_str(), mask);
                } else {
                    ScopedHostFd target(Yggdrasil::open_confined_path(AT_FDCWD, path, true));
                    wd = target.fd < 0 ? -1
                        : ::inotify_add_watch(host_fd, Yggdrasil::proc_fd_path(target.fd).c_str(), mask);
                }
            } else {
                wd = ::inotify_add_watch(host_fd, Yggdrasil::remap_path(path).c_str(), mask);
            }
            if (wd < 0) { ret_errno(); return 0; }
            ret_host(static_cast<uint64_t>(wd));
            return 0;
        }
        // ── inotify_rm_watch (syscall 28) ────────────────────────────
        case 28: { // inotify_rm_watch(fd, wd)
            auto node = fds_.get(static_cast<int>(a0));
            int host_fd = node ? node->host_fd() : -1;
            if (host_fd < 0) { ret_err(EBADF); return 0; }
            int r = ::inotify_rm_watch(host_fd, static_cast<int>(a1));
            if (r < 0) { ret_errno(); return 0; }
            ret_host(0);
            return 0;
        }
        // ── signalfd4 (syscall 74) ────────────────────────────────────
        case 74: { // signalfd4(fd, mask, sizemask, flags)
            if (a2 != sizeof(uint64_t) || (a3 & ~(SFD_CLOEXEC | SFD_NONBLOCK))) {
                ret_err(EINVAL); return 0;
            }
            if (!a1) { ret_err(EFAULT); return 0; }
            uint64_t mask;
            try { mask = mem_.load<uint64_t>(a1); }
            catch (...) { ret_err(EFAULT); return 0; }
            mask &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            const int guest_fd = static_cast<int>(a0);
            if (guest_fd != -1) {
                auto any = fds_.get(guest_fd);
                if (!any) { ret_err(EBADF); return 0; }
                auto fd = std::dynamic_pointer_cast<yggdrasil::SignalFdNode>(any);
                if (!fd) { ret_err(EINVAL); return 0; }
                fd->set_mask(mask);
                emu.refresh_signalfds();
                ret_host(guest_fd);
                return 0;
            }
            auto fd = yggdrasil::SignalFdNode::create(mask, static_cast<int>(a3));
            if (!fd) { ret_errno(); return 0; }
            const int created = fds_.allocate(fd);
            if (created < 0) { ret_host(created); return 0; }
            if (a3 & SFD_CLOEXEC) fds_.set_cloexec(created, true);
            emu.register_signalfd(fd);
            ret_host(created);
            return 0;
        }
        case 279: { // memfd_create(name, flags) — AArch64 279
            // Forward to host memfd_create. Used by glibc tmpfile(),
            // Rust memmap, Wayland, Chrome IPC.
            // Read the name string from guest memory.
            std::string name;
            if (a0 != 0) {
                try {
                    for (size_t i = 0; i < 256; i++) {
                        uint8_t c = mem_.load<uint8_t>(a0 + i);
                        if (c == 0) break;
                        name.push_back(static_cast<char>(c));
                    }
                } catch (...) { ret_err(EFAULT); return 0; }
            }
            int hfd = static_cast<int>(::syscall(SYS_memfd_create, name.c_str(),
                                static_cast<unsigned int>(a1)));
            if (hfd < 0) { ret_errno(); return 0; }
            int gfd = register_host_fd(emu, hfd, O_RDWR, a1 & 1);  // MFD_CLOEXEC
            ret_host(gfd);
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
    return 0;
}
} // namespace arm64emu
