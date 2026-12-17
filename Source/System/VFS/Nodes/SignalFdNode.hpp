#pragma once
#include "System/VFS/Nodes/Node.hpp"
#include <span>

namespace arm64emu { class Emulator; }

namespace arm64emu::yggdrasil {

// A signalfd's data stays in the emulated task/process signal queues. This
// pipe carries a readiness token only; no host signal mask is changed.
class SignalFdNode final : public Node {
public:
    // Host-to-guest notifications are queued before the guest decoder
    // drains them. An EINTR alone is not a wake protocol: the host signal
    // can arrive just before entering a wait or on another thread.
    static constexpr int recheck_ms = 20;
    static std::shared_ptr<SignalFdNode> create(uint64_t mask, int flags);
    ~SignalFdNode() override;

    int host_fd() const override { return wake_read_; }
    int flags() const override;
    void set_flags(int flags) override;
    bool seekable() const override { return false; }
    ssize_t lseek(int64_t, int) override;
    int fstat(struct stat* out) override;
    ssize_t read(uint64_t, void*, size_t) override;
    ssize_t write(uint64_t, const void*, size_t) override;
    void set_mask(uint64_t mask);
    void refresh(uint64_t pending);  // called under Emulator's thread-list lock
    void after_fork_child();        // detach notification from the parent's pending set

    // Copy records to the guest only after dequeuing a signal it can consume.
    // Leaves the syscall result or interrupt frame in cpu.
    void read_guest(Emulator& emu, CPU& cpu, uint64_t addr, uint64_t count);
    void readv_guest(Emulator& emu, CPU& cpu, uint64_t iov, uint64_t iov_count);

private:
    struct ReadSpan { uint64_t addr, count; };
    void read_spans(Emulator& emu, CPU& cpu, std::span<const ReadSpan> spans, uint64_t count);
    struct Description;   // mask and file status flags are shared across fork
    SignalFdNode(int rd, int wr, Description* desc) : wake_read_(rd), wake_write_(wr), desc_(desc) {}
    int wake_read_ = -1, wake_write_ = -1;
    Description* desc_;
    bool ready_ = false;
};
}  // namespace arm64emu::yggdrasil
