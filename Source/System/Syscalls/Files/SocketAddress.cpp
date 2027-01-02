// SocketAddress.cpp — see SocketAddress.hpp.
#include "System/Syscalls/Files/SocketAddress.hpp"
#include "System/VFS/VFS.hpp"
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace arm64emu {
using yggdrasil::Yggdrasil;
namespace {
constexpr socklen_t kPath = offsetof(sockaddr_un, sun_path);
// A zero byte makes a name abstract. The root's hash follows it.
const std::string& prefix() {
    static const std::string value = [] {
        uint64_t hash = 0xcbf29ce484222325;
        for (const unsigned char c : Yggdrasil::sandbox_root_path()) hash = (hash ^ c) * 0x100000001b3;
        std::string bytes("\0B", 2);
        bytes.append(reinterpret_cast<const char*>(&hash), sizeof(hash));
        return bytes;
    }();
    return value;
}
// The host's form of an abstract address; its length, or 0 if the name is too long with the prefix.
socklen_t host_abstract(const sockaddr_storage& guest, socklen_t length, sockaddr_storage& host) {
    const char* name = reinterpret_cast<const sockaddr_un&>(guest).sun_path + 1;
    const size_t size = length - kPath - 1;
    auto& out = reinterpret_cast<sockaddr_un&>(host);
    if (prefix().size() + size > sizeof(out.sun_path)) return 0;
    out.sun_family = AF_UNIX;
    std::memcpy(out.sun_path, prefix().data(), prefix().size());
    std::memcpy(out.sun_path + prefix().size(), name, size);
    return static_cast<socklen_t>(kPath + prefix().size() + size);
}
}  // namespace

SocketDestination::~SocketDestination() { if (file_ >= 0) ::close(file_); }

int SocketDestination::set(const void* address, size_t length) {
    if (length > sizeof(storage_)) return EINVAL;
    std::memcpy(&storage_, address, length);
    size_ = static_cast<socklen_t>(length);
    if (length <= kPath || storage_.ss_family != AF_UNIX || !Yggdrasil::sandbox_inside_root()) return 0;
    auto& name = reinterpret_cast<sockaddr_un&>(storage_);
    if (!name.sun_path[0]) {
        if (!Yggdrasil::android_guest()) return 0;
        const sockaddr_storage guest = storage_;
        size_ = host_abstract(guest, size_, storage_);
        return size_ ? 0 : ENAMETOOLONG;
    }
    const std::string path(name.sun_path, strnlen(name.sun_path, length - kPath));
    struct stat st;
    file_ = Yggdrasil::open_confined_path(AT_FDCWD, path, true);
    if (file_ >= 0 && ::fstat(file_, &st) == 0 && S_ISSOCK(st.st_mode)) {
        // By descriptor: the name could lead elsewhere by now.
        size_ = static_cast<socklen_t>(kPath + 1 + snprintf(name.sun_path, sizeof(name.sun_path), "/proc/self/fd/%d", file_));
        return 0;
    }
    if (!Yggdrasil::android_guest()) return 0;
    return file_ < 0 ? errno : ECONNREFUSED;
}

bool is_app_abstract(const sockaddr_storage& address, socklen_t length) {
    return Yggdrasil::android_guest() && Yggdrasil::sandbox_inside_root() && length >= kPath && address.ss_family == AF_UNIX &&
           (length == kPath || !reinterpret_cast<const sockaddr_un&>(address).sun_path[0]);
}

int bind_abstract(int fd, const sockaddr_storage& address, socklen_t length) {
    sockaddr_storage host{};
    if (length > kPath) {
        const socklen_t size = host_abstract(address, length, host);
        if (!size) { errno = ENAMETOOLONG; return -1; }
        return ::bind(fd, reinterpret_cast<sockaddr*>(&host), size);
    }
    // No name at all: Linux picks five hex digits that are free (unix(7), autobind).
    for (int attempt = 0; attempt < 1000; ++attempt) {
        uint32_t number = 0;
        if (::getrandom(&number, sizeof(number), 0) != sizeof(number)) return -1;
        sockaddr_storage guest{};
        auto& name = reinterpret_cast<sockaddr_un&>(guest);
        name.sun_family = AF_UNIX;
        snprintf(name.sun_path + 1, 6, "%05x", number & 0xFFFFF);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&host), host_abstract(guest, kPath + 6, host)) == 0) return 0;
        if (errno != EADDRINUSE) return -1;
    }
    errno = ENOSPC;
    return -1;
}

socklen_t guest_socket_address(void* address, socklen_t length) {
    if (!Yggdrasil::android_guest() || length < kPath + prefix().size()) return length;
    auto* bytes = static_cast<char*>(address);
    sa_family_t family;
    std::memcpy(&family, bytes, sizeof(family));
    if (family != AF_UNIX || std::memcmp(bytes + kPath, prefix().data(), prefix().size()) != 0) return length;
    const size_t dropped = prefix().size() - 1;  // the zero byte stays
    std::memmove(bytes + kPath + 1, bytes + kPath + prefix().size(), length - kPath - prefix().size());
    return static_cast<socklen_t>(length - dropped);
}
}  // namespace arm64emu
