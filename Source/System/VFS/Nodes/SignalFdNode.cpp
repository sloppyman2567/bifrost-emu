#include "System/VFS/Nodes/SignalFdNode.hpp"
#include "System/Core/Emulator.hpp"
#include <cerrno>
#include <poll.h>
#include <sys/mman.h>
#include <sys/signalfd.h>

namespace arm64emu::yggdrasil {
struct SignalFdNode::Description {
    std::atomic<uint64_t> mask;
    std::atomic<int> flags;
};

std::shared_ptr<SignalFdNode> SignalFdNode::create(uint64_t mask, int flags) {
    int pipe[2];
    if (::pipe2(pipe, O_CLOEXEC | O_NONBLOCK) != 0) return {};
    void* mapping = ::mmap(nullptr, sizeof(Description), PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        const int error = errno;
        ::close(pipe[0]);
        ::close(pipe[1]);
        errno = error;
        return {};
    }
    auto* desc = new (mapping) Description{mask, O_RDWR | (flags & O_NONBLOCK)};
    return std::shared_ptr<SignalFdNode>(new SignalFdNode(pipe[0], pipe[1], desc));
}

SignalFdNode::~SignalFdNode() {
    if (wake_read_ >= 0) ::close(wake_read_);
    if (wake_write_ >= 0) ::close(wake_write_);
    ::munmap(desc_, sizeof(Description));
}
int SignalFdNode::flags() const { return desc_->flags.load(); }
void SignalFdNode::set_flags(int flags) { desc_->flags.store(flags); }
void SignalFdNode::set_mask(uint64_t mask) { desc_->mask.store(mask); }
int SignalFdNode::fstat(struct stat* out) {
    if (::fstat(wake_read_, out) != 0) return -errno;
    // The private wake pipe must not appear as a guest FIFO. Anonymous
    // descriptor inodes report permission bits but no regular file type.
    out->st_mode = S_IRUSR | S_IWUSR;
    return 0;
}
ssize_t SignalFdNode::lseek(int64_t, int) { return -ESPIPE; }
ssize_t SignalFdNode::write(uint64_t, const void*, size_t) { return -EINVAL; }
ssize_t SignalFdNode::read(uint64_t off, void*, size_t) { return off == UINT64_MAX ? -EINVAL : -ESPIPE; }

void SignalFdNode::refresh(uint64_t pending) {
    const bool ready = (pending & desc_->mask.load()) != 0;
    if (ready == ready_ || wake_read_ < 0) return;
    char byte = 0;
    ssize_t result;
    do {
        result = ready ? ::write(wake_write_, &byte, sizeof(byte))
                       : ::read(wake_read_, &byte, sizeof(byte));
    } while (result < 0 && errno == EINTR);
    if (result == 1 || (result < 0 && errno == EAGAIN)) ready_ = ready;
}

void SignalFdNode::after_fork_child() {
    // Linux does not expose the parent's pending signals in the child's
    // inherited signalfd. An epoll that was already watching the parent's
    // backing descriptor is not retargeted implicitly.
    int pipe[2] = {-1, -1};
    (void)::pipe2(pipe, O_CLOEXEC | O_NONBLOCK);
    ::close(wake_read_);
    ::close(wake_write_);
    wake_read_ = pipe[0];
    wake_write_ = pipe[1];
    ready_ = false;
}

static signalfd_siginfo format(const CPU::PendingSig& signal, Emulator& emu) {
    static_assert(sizeof(signalfd_siginfo) == 128);
    signalfd_siginfo out{};
    out.ssi_signo = signal.signo;
    out.ssi_code = signal.si_code;
    if (signal.caller_siginfo) {
        out.ssi_errno = signal.child_status;
        out.ssi_pid = static_cast<uint32_t>(signal.fault_addr);
        out.ssi_uid = static_cast<uint32_t>(signal.fault_addr >> 32);
        out.ssi_int = signal.sender_pid;
        out.ssi_ptr = static_cast<uint32_t>(signal.sender_pid) |
                      (static_cast<uint64_t>(signal.sender_uid) << 32);
    } else if (signal.si_code == SI_TIMER_EMU) {
        out.ssi_tid = signal.timer_id;
        out.ssi_overrun = signal.timer_overrun;
        out.ssi_int = static_cast<int32_t>(signal.fault_addr);
        out.ssi_ptr = signal.fault_addr;
    } else if (signal.signo == BIFROST_SIGCHLD && signal.si_code > 0) {
        out.ssi_pid = signal.sender_pid;
        out.ssi_uid = signal.sender_uid;
        out.ssi_status = signal.child_status;
    } else {
        // Plain kernel-style signals carry the sender's guest identity.
        out.ssi_pid = signal.sender_pid ? signal.sender_pid : emu.vfs().process_ids().pid;
        out.ssi_uid = signal.sender_pid ? signal.sender_uid : emu.vfs().process_uid();
    }
    return out;
}

void SignalFdNode::read_guest(Emulator& emu, CPU& cpu, uint64_t addr, uint64_t count) {
    const ReadSpan span{addr, count};
    read_spans(emu, cpu, std::span(&span, 1), count);
}

void SignalFdNode::readv_guest(Emulator& emu, CPU& cpu, uint64_t iov, uint64_t iov_count) {
    if (!iov_count || iov_count > 1024) {
        cpu.regs[0] = iov_count ? static_cast<uint64_t>(-EINVAL) : 0;
        return;
    }
    std::vector<ReadSpan> spans;
    spans.reserve(iov_count);
    uint64_t count = 0;
    try {
        for (uint64_t i = 0; i < iov_count; ++i) {
            const uint64_t addr = emu.mem().load<uint64_t>(iov + i * 16);
            const uint64_t length = emu.mem().load<uint64_t>(iov + i * 16 + 8);
            if (length > INT64_MAX - count) { cpu.regs[0] = static_cast<uint64_t>(-EINVAL); return; }
            if (length) spans.push_back({addr, length});
            count += length;
        }
    } catch (...) {
        cpu.regs[0] = static_cast<uint64_t>(-EFAULT);
        return;
    }
    if (!count) { cpu.regs[0] = 0; return; }
    read_spans(emu, cpu, spans, count);
}

void SignalFdNode::read_spans(Emulator& emu, CPU& cpu, std::span<const ReadSpan> spans, uint64_t count) {
    auto result = [&](int64_t value) { cpu.regs[0] = static_cast<uint64_t>(value); };
    if (count < sizeof(signalfd_siginfo)) { result(-EINVAL); return; }
    bool signaled = false;
    const uint64_t original_fd = cpu.regs[0];
    size_t span_index = 0;
    uint64_t span_offset = 0;
    for (;;) {
        const uint64_t mask = desc_->mask.load();
        size_t bytes = 0;
        CPU::PendingSig signal{};
        while (bytes < 128 * sizeof(signalfd_siginfo) && count - bytes >= sizeof(signalfd_siginfo) &&
               emu.take_signalfd_signal(cpu, mask, signal)) {
            const auto record = format(signal, emu);
            try {
                const auto* data = reinterpret_cast<const uint8_t*>(&record);
                for (size_t copied = 0; copied < sizeof(record);) {
                    const auto& span = spans[span_index];
                    const size_t part = std::min<uint64_t>(span.count - span_offset, sizeof(record) - copied);
                    emu.mem().write(span.addr + span_offset, data + copied, part);
                    copied += part;
                    span_offset += part;
                    if (span_offset == span.count) { ++span_index; span_offset = 0; }
                }
            } catch (...) {
                emu.refresh_signalfds();
                result(bytes ? static_cast<int64_t>(bytes) : -EFAULT);
                return;
            }
            bytes += sizeof(record);
        }
        emu.refresh_signalfds();
        if (bytes) { result(static_cast<int64_t>(bytes)); return; }
        if (flags() & O_NONBLOCK) { result(-EAGAIN); return; }
        if (wake_read_ < 0) { result(-EMFILE); return; }

        struct pollfd pfd{wake_read_, POLLIN, 0};
        // Sharing this descriptor between tasks can indicate that *another*
        // task has a matching thread-directed signal. It cannot be dequeued
        // here, and we must neither clear its wakeup nor busy-loop on it.
        const int ready = signaled ? ::poll(nullptr, 0, 1) : ::poll(&pfd, 1, recheck_ms);
        signaled = ready > 0;
        if (ready > 0) continue;
        if (ready < 0 && errno != EINTR) { result(-errno); return; }
        // signalfd_read_iter returns ERESTARTSYS on unrelated guest signals.
        if (emu.handle_restartable_eintr(cpu, original_fd)) return;
    }
}
}  // namespace arm64emu::yggdrasil
