// SocketAddress.hpp — where a guest's Unix socket address leads on the host.
//
// With BIFROST_ROOT, a socket file in the root is reached through its own descriptor. Any other path is the host's for a Linux
// program, which finds the X server and the sound server that way; for an Android app it doesn't exist, so an app can't talk to
// the desktop's services. An app's abstract names, which the host keeps in one list for every program, get a prefix of its root.
#pragma once
#include <sys/socket.h>

namespace arm64emu {
// The address to connect or send to.
class SocketDestination {
public:
    SocketDestination() = default;
    ~SocketDestination();
    SocketDestination(const SocketDestination&) = delete;
    SocketDestination& operator=(const SocketDestination&) = delete;
    // `address` as the guest gave it. 0 or an errno.
    int set(const void* address, size_t length);
    sockaddr* get() { return reinterpret_cast<sockaddr*>(&storage_); }
    socklen_t size() const { return size_; }
private:
    sockaddr_storage storage_{};
    socklen_t size_ = 0;
    int file_ = -1;  // the socket in the root, while the address is used
};
// True for an address without a path in an Android app: bind_abstract gives it its host name.
bool is_app_abstract(const sockaddr_storage& address, socklen_t length);
// bind(2) for such an address. 0, or -1 with errno set.
int bind_abstract(int fd, const sockaddr_storage& address, socklen_t length);
// An address from the host as the guest may see it, in place. Its new length.
socklen_t guest_socket_address(void* address, socklen_t length);
}  // namespace arm64emu
