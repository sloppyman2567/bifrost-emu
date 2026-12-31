// InterfaceIoctls.hpp — network interface queries on a host socket.
//
// Bionic's getifaddrs (SIOCGIFFLAGS for apps, which may not send
// RTM_GETLINK), if_nametoindex (SIOCGIFINDEX) and if_indextoname
// (SIOCGIFNAME) query interfaces through struct ifreq ioctls on an
// AF_INET socket. Without them libcore's NetworkInterface drops every
// interface (index 0) and getNetworkInterfaces() returns null. The guest
// already sees the host's interfaces through netlink, so these answer from
// the host socket for the same interfaces.
//
// Only "get" requests whose argument is one self-contained struct ifreq are
// marshalled; struct ifreq is 40 bytes with the same layout on AArch64 and
// x86-64 Linux (LP64). SIOCGIFCONF, which lists the interfaces with an IPv4
// address into the caller's array of them, goes through a host buffer. Other
// requests carrying a pointer (SIOCETHTOOL, SIOCDEVPRIVATE) and every "set"
// request stay unhandled (-ENOTTY).
#pragma once
#include "System/Memory/Memory.hpp"
#include "System/VFS/Nodes/Node.hpp"
#include <algorithm>
#include <cstdint>
#include <errno.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <vector>
namespace arm64emu::yggdrasil {
namespace ioctl_num {
    // Linux UAPI include/uapi/linux/sockios.h
    constexpr uint32_t REQ_SIOCGIFNAME    = 0x8910;  // ifindex -> name
    constexpr uint32_t REQ_SIOCGIFCONF    = 0x8912;  // every interface with an address
    constexpr uint32_t REQ_SIOCGIFFLAGS   = 0x8913;
    constexpr uint32_t REQ_SIOCGIFADDR    = 0x8915;
    constexpr uint32_t REQ_SIOCGIFDSTADDR = 0x8917;
    constexpr uint32_t REQ_SIOCGIFBRDADDR = 0x8919;
    constexpr uint32_t REQ_SIOCGIFNETMASK = 0x891B;
    constexpr uint32_t REQ_SIOCGIFMTU     = 0x8921;
    constexpr uint32_t REQ_SIOCGIFHWADDR  = 0x8927;
    constexpr uint32_t REQ_SIOCGIFINDEX   = 0x8933;  // name -> ifindex
    constexpr uint32_t REQ_SIOCGIFTXQLEN  = 0x8942;
}  // namespace ioctl_num

static_assert(sizeof(struct ifreq) == 40, "guest struct ifreq is 40 bytes (LP64)");

// dev_ifconf (net/core/dev_ioctl.c): fills as many whole entries as fit and reports their size; without an array, the size all need.
inline int list_interfaces(int host_fd, uint64_t argp, Memory& mem) {
    struct { int32_t length, padding; uint64_t entries; } guest;
    static_assert(sizeof(guest) == sizeof(struct ifconf), "guest struct ifconf is 16 bytes (LP64)");
    constexpr int32_t kMost = 1 << 20;
    try { mem.read(argp, &guest, sizeof(guest)); } catch (const EmuError&) { return -EFAULT; }
    std::vector<char> entries(guest.entries ? std::clamp(guest.length, 0, kMost) : 0);
    char none;  // an array without room is not the same question as no array
    struct ifconf list {};
    list.ifc_len = static_cast<int>(entries.size());
    list.ifc_buf = !guest.entries ? nullptr : entries.empty() ? &none : entries.data();
    if (::ioctl(host_fd, ioctl_num::REQ_SIOCGIFCONF, &list) < 0) return -errno;
    try {
        if (guest.entries && list.ifc_len > 0) mem.write(guest.entries, entries.data(), list.ifc_len);
        mem.write(argp, &list.ifc_len, sizeof(int32_t));
    } catch (const EmuError&) { return -EFAULT; }
    return 0;
}

// Returns the host ioctl's result (0 or -errno), or Node::IOCTL_NOT_HANDLED.
inline int dispatch_interface_ioctl(int host_fd, uint32_t request, uint64_t argp, Memory& mem) {
    switch (request) {
        case ioctl_num::REQ_SIOCGIFCONF:
            return list_interfaces(host_fd, argp, mem);
        case ioctl_num::REQ_SIOCGIFNAME:
        case ioctl_num::REQ_SIOCGIFFLAGS:
        case ioctl_num::REQ_SIOCGIFADDR:
        case ioctl_num::REQ_SIOCGIFDSTADDR:
        case ioctl_num::REQ_SIOCGIFBRDADDR:
        case ioctl_num::REQ_SIOCGIFNETMASK:
        case ioctl_num::REQ_SIOCGIFMTU:
        case ioctl_num::REQ_SIOCGIFHWADDR:
        case ioctl_num::REQ_SIOCGIFINDEX:
        case ioctl_num::REQ_SIOCGIFTXQLEN:
            break;
        default:
            return Node::IOCTL_NOT_HANDLED;
    }
    if (argp == 0) return -EFAULT;
    struct ifreq ifr;
    mem.read(argp, &ifr, sizeof(ifr));
    if (::ioctl(host_fd, request, &ifr) < 0) return -errno;
    mem.write(argp, &ifr, sizeof(ifr));
    return 0;
}
}  // namespace arm64emu::yggdrasil
