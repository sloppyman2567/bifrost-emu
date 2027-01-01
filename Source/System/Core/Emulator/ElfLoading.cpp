// ElfLoading.cpp — Emulator lifecycle, ELF loading, run loop.
//
// This file implements the high-level "drive the emulator" logic:
//   - Constructor / destructor
//   - load_elf_file() — load an ELF, set up the initial stack + TLS
//   - run() — main interpreter/JIT dispatch loop with hang watchdog,
//     periodic signal draining, and SDL2 refresh hooks
//   - step() — decode-cache-aware single-instruction step (with tracing)
//   - Host signal handlers (SIGINT/SIGTERM/SIGCHLD/SIGWINCH → guest)
//
#include "System/Core/Emulator.hpp"
#include "System/Core/DebugFlags.hpp"
#include "Bifrost/Version.hpp"
#include "FrostJIT/Runtime/Host/HostHooks.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Core/CpuProfile.hpp"
#include "System/Core/FrameTrace.hpp"
#include "System/Core/WaitProfile.hpp"
#include "System/Core/Signals.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Loader/DynamicLinker.hpp"
#include "System/Graphics/Display/LinuxDesktopEvent.hpp"
#include "System/Graphics/Thunks/GraphicThunk.hpp"        // GraphicThunk full definition (for init/resolve)
#include "System/Android/Surface/Surface.hpp"// 2026-08: Android activity
#include "System/Audio/AudioThunk.hpp"  // AudioThunk
#include "System/Graphics/Thunks/DisplayThunk.hpp"// DisplayThunk
#include "System/VFS/Nodes/HostNode.hpp"  // wl fd publisher wraps duped host fds
#include <arpa/inet.h>
#include <cxxabi.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <climits>
#include <cstddef>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <typeinfo>
#include <vector>
namespace arm64emu {
namespace {
// A socket address for a `[stall]` line: `ip:port`, a unix path (`@name` when abstract), or `-` when there is none.
std::string describe_socket_address(const sockaddr_storage& a, socklen_t len) {
    char text[INET6_ADDRSTRLEN] = "?";
    if (a.ss_family == AF_INET) {
        const auto& in = reinterpret_cast<const sockaddr_in&>(a);
        ::inet_ntop(AF_INET, &in.sin_addr, text, sizeof(text));
        return std::string(text) + ":" + std::to_string(ntohs(in.sin_port));
    }
    if (a.ss_family == AF_INET6) {
        const auto& in = reinterpret_cast<const sockaddr_in6&>(a);
        ::inet_ntop(AF_INET6, &in.sin6_addr, text, sizeof(text));
        return "[" + std::string(text) + "]:" + std::to_string(ntohs(in.sin6_port));
    }
    if (a.ss_family == AF_UNIX) {
        const auto& un = reinterpret_cast<const sockaddr_un&>(a);
        const size_t path_len = len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0;
        if (!path_len || !un.sun_path[0]) return path_len > 1 ? "@" + std::string(un.sun_path + 1, path_len - 1) : "-";
        return std::string(un.sun_path, strnlen(un.sun_path, path_len));
    }
    return "-";
}

// What a guest descriptor is, for a `[stall]` line: a file's host path, a pipe, a socket with its type and addresses, or the
// class of a virtual node (Binder, memfd, ...). A host fd is named by the kernel, never assumed equal to the guest's number.
std::string describe_fd_node(const yggdrasil::Node& node) {
    const int host = node.host_fd();
    if (host < 0) {
        int status = 0;
        char* demangled = abi::__cxa_demangle(typeid(node).name(), nullptr, nullptr, &status);
        std::string name = status == 0 && demangled ? demangled : typeid(node).name();
        ::free(demangled);
        const size_t colon = name.rfind("::");
        return "virtual " + (colon == std::string::npos ? name : name.substr(colon + 2));
    }
    char link[PATH_MAX];
    const std::string proc = "/proc/self/fd/" + std::to_string(host);
    const ssize_t n = ::readlink(proc.c_str(), link, sizeof(link) - 1);
    const std::string target = n > 0 ? std::string(link, static_cast<size_t>(n)) : std::string("?");
    if (target.compare(0, 7, "socket:") != 0) return target;
    int type = 0, domain = 0;
    socklen_t len = sizeof(type);
    ::getsockopt(host, SOL_SOCKET, SO_TYPE, &type, &len);
    len = sizeof(domain);
    ::getsockopt(host, SOL_SOCKET, SO_DOMAIN, &domain, &len);
    const bool inet = domain == AF_INET || domain == AF_INET6;
    std::string kind = domain == AF_UNIX ? "unix " : domain == AF_NETLINK ? "netlink " : inet ? "" : "socket ";
    kind += type == SOCK_STREAM ? (inet ? "tcp" : "stream") : type == SOCK_DGRAM ? (inet ? "udp" : "dgram") :
            type == SOCK_SEQPACKET ? "seqpacket" : type == SOCK_RAW ? "raw" : "type " + std::to_string(type);
    sockaddr_storage local{}, peer{};
    socklen_t local_len = sizeof(local), peer_len = sizeof(peer);
    const bool has_local = ::getsockname(host, reinterpret_cast<sockaddr*>(&local), &local_len) == 0;
    const bool has_peer = ::getpeername(host, reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0;
    if (has_local && domain != AF_NETLINK) kind += " " + describe_socket_address(local, local_len);
    if (has_peer) kind += " -> " + describe_socket_address(peer, peer_len);
    return kind;
}
}  // namespace

// ── ELF loading ───────────────────────────────────────────────────────
// Read Android runtime images through the same confined VFS as guest opens.
std::vector<uint8_t> Emulator::read_android_elf(const std::string& guest_path) {
    int err = 0;
    auto node = vfs_.open(guest_path, O_RDONLY, 0, &err);
    if (!node) throw EmuError("cannot open Android runtime ELF " + guest_path +
                              ": " + strerror(err < 0 ? -err : ENOENT));
    struct stat st{};
    if (node->fstat(&st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 512LL * 1024 * 1024)
        throw EmuError("invalid or oversized Android runtime ELF " + guest_path);
    std::vector<uint8_t> bytes(static_cast<size_t>(st.st_size));
    size_t offset = 0;
    while (offset < bytes.size()) {
        ssize_t n = node->read(offset, bytes.data() + offset, bytes.size() - offset);
        if (n == -EINTR) continue;
        if (n <= 0) throw EmuError("short read of Android runtime ELF " + guest_path);
        offset += static_cast<size_t>(n);
    }
    return bytes;
}
// The loader copies ELF bytes; name its PT_LOAD pages in /proc/self/maps
// after the file, as the kernel names its own mappings (resolved path).
void Emulator::name_elf_segments(const ElfLoader::Loaded& image, const std::string& guest_path) {
    Memory::FileIdentity file;
    file.path = guest_path;
    int err = 0;
    if (auto node = vfs_.open(guest_path, O_RDONLY, 0, &err)) {
        struct stat st{};
        if (node->fstat(&st) == 0) {
            file.dev = st.st_dev;
            file.inode = st.st_ino;
        }
        std::string resolved;
        if (node->host_fd() >= 0 &&
            yggdrasil::Yggdrasil::fd_link_target(node->host_fd(), resolved) == 0)
            file.path = resolved;
    }
    for (const auto& segment : image.segments)
        mem_.name_image(segment.addr, segment.file_end - segment.addr, segment.offset, file);
}

std::string Emulator::record_executable_path(const std::string& path) {
    const std::string host_elf_path = yggdrasil::Yggdrasil::remap_path(path);
    char* resolved = ::realpath(host_elf_path.c_str(), nullptr);
    if (!resolved) return {};
    const std::string backing_path = resolved;
    free(resolved);
    record_executable_host_file(backing_path, path);
    return backing_path;
}
void Emulator::record_executable_host_file(const std::string& backing_path, const std::string& path) {
    elf_path_ = backing_path;
    const std::string mapped_root = yggdrasil::Yggdrasil::remap_path("/");
    if (mapped_root != "/") {
        if (char* root = ::realpath(mapped_root.c_str(), nullptr)) {
            const std::string prefix = std::string(root) == "/" ? "/" : std::string(root) + "/";
            if (elf_path_.compare(0, prefix.size(), prefix) == 0)
                elf_path_ = elf_path_.substr(prefix.size() - 1);
            else
                elf_path_ = path.front() == '/' ? path : "/" + path;
            free(root);
        }
    }
    vfs_.set_elf_path(elf_path_, backing_path);
}
// Read and validate a guest ELF interpreter (Linux dynamic linker or Android linker64) through the
// confined VFS with open_exec's execute-permission check. Returns 0 or a positive errno.
int Emulator::read_guest_interpreter(const std::string& path, std::vector<uint8_t>& data) {
    int error = 0;
    auto file = vfs_.open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0, &error);
    if (!file) return error < 0 ? -error : (error ? error : ENOENT);
    const int fd = file->host_fd();
    struct stat st{};
    if (fd < 0) return ELIBBAD;
    if (::fstat(fd, &st) != 0) return errno;
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) return ELIBBAD;
    const std::string fd_path = "/proc/self/fd/" + std::to_string(fd);
    if (::faccessat(AT_FDCWD, fd_path.c_str(), X_OK, AT_EACCESS) != 0) return errno;
    data.resize(static_cast<size_t>(st.st_size));
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::pread(fd, data.data() + offset, data.size() - offset, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? errno : EIO;
        offset += static_cast<size_t>(n);
    }
    try {
        ElfLoader::validate_interpreter(data);
    } catch (const EmuError&) {
        return ELIBBAD;
    }
    return 0;
}

ElfLoader::Loaded Emulator::load_linux_interpreter(const std::string& path, const std::vector<uint8_t>& data) {
    ElfLoader::Options options;
    options.apply_relocations = false;
    options.reserve_image = true;
    auto loaded = ElfLoader::load(mem_, data, options);
    name_elf_segments(loaded, path);
    return loaded;
}

void Emulator::load_elf_file(const std::string& path, std::vector<std::string>& argv) {
    load_initial_elf(path, argv, false);
}

void Emulator::load_initial_elf(const std::string& path, std::vector<std::string>& argv,
                                [[maybe_unused]] bool linux_desktop_event) {
    if (sys_dbg().tracy) {  // BIFROST_PROF=tracy[:TARGET]: this program, or an Android app's `--app PACKAGE`, may be the target
        std::string text = path;
        for (const auto& a : argv) text += ' ' + a;
        tracy_consider_process(text);
    }
    set_guest_code({  // a profile names the code it sampled (CpuProfile.hpp)
        [this] {
            std::vector<GuestCode::Block> list;
            jit_.for_each_live([&](FrostJIT* jit) {
                for (const FrostBlock& b : frost_blocks(*jit)) list.push_back({reinterpret_cast<uint64_t>(b.code), b.size, b.guest_pc});
            });
            return list;
        },
        [this] {
            std::vector<std::pair<uint64_t, uint64_t>> list;
            jit_.for_each_live([&](FrostJIT* jit) {
                const FrostCodeRange range = frost_code_range(*jit);
                list.emplace_back(reinterpret_cast<uint64_t>(range.base), reinterpret_cast<uint64_t>(range.base) + range.size);
            });
            return list;
        },
        [this] {
            std::vector<GuestCode::Mapping> list;
            for (const auto& view : mem_.mappings_snapshot())
                if (view.prot & 4) list.push_back({view.start, view.end, view.offset, view.file ? view.file->path : std::string()});
            return list;
        }});
    if (sys_dbg().benchmark_start) {
        ::unsetenv("BIFROST_BENCHMARK_START");  // this program only, not the ones it starts
        frame_trace::begin_with_program();
    }
    if (dbg().cpu_profile) {  // BIFROST_PROF: name the thread and the caller on a `[stall]` line (WaitProfile.hpp)
        wait_prof_set_describers(
            [this](int tid) { std::string name; find_task_comm(tid, name); return name; },
            [this](uint64_t address) { return describe_guest_address(*this, address); },
            [this](int fd) {
                const auto node = fds_.get(fd);
                return node ? describe_fd_node(*node) : std::string("closed");
            });
    }
    if (android_runtime_ && (!yggdrasil::Yggdrasil::sandbox_inside_root() ||
                            path.empty() || path.front() != '/'))
        throw EmuError("Android runtime bootstrap requires --rootfs and an absolute guest ELF path");
    // Page 0 is unmapped, as on Linux (mmap_min_addr). Only the deprecated built-in linker (--native-ld) needs it: it never
    // fills in _rtld_global's list of objects, and glibc's __libc_start_main reads the program's entry there (NULL + 0xa0).
    if (!android_runtime_ && !prefer_guest_linker_) mem_.map_range(0, Memory::PAGE_SIZE);
    elf_path_ = path;
    // Initialize the guest process name (comm) to the ELF basename.
    // This matches the Linux kernel behavior: the initial comm is the
    // executable's basename, truncated to 15 chars. prctl(PR_SET_NAME)
    // can override it later.
    {
        size_t slash = path.find_last_of('/');
        std::string base = (slash != std::string::npos) ? path.substr(slash + 1) : path;
        set_guest_comm(base);
    }
    vfs_.set_elf_path(path);
    // /proc/self/cmdline follows Linux get_mm_cmdline (fs/proc/base.c):
    // the argv block as it is now, or, when the guest overwrote its final
    // NUL (setproctitle), the string at arg_start_ within one page.
    vfs_.set_cmdline_provider([this]() -> std::string {
        std::string block;
        if (arg_start_ >= arg_end_) return block;
        try {
            uint8_t last = mem_.load<uint8_t>(arg_end_ - 1);
            const uint64_t length = last ? std::min<uint64_t>(Memory::PAGE_SIZE, arg_end_ - arg_start_)
                                         : arg_end_ - arg_start_;
            block.resize(length);
            mem_.read(arg_start_, block.data(), length);
            if (last) {
                size_t nul = block.find('\0');
                if (nul != std::string::npos) block.resize(nul + 1);
            }
        } catch (const EmuError&) {
            block.clear();
        }
        return block;
    });
    // Linux proc_pid_environ reads the original env_start/env_end memory,
    // not the host environment or libc's possibly replaced environ array.
    vfs_.set_environ_provider([this]() -> std::string {
        std::string block;
        if (env_start_ >= env_end_) return block;
        try {
            block.resize(env_end_ - env_start_);
            mem_.read(env_start_, block.data(), block.size());
        } catch (const EmuError&) {
            block.clear();
        }
        return block;
    });
    vfs_.set_graphics(&graphics_);
    vfs_.set_debug_status_provider([this](int tid, std::string& text) {
        return debugger_->status(tid, text);
    });
    vfs_.set_family_task_providers(
        [this](int pid) { return debugger_->process_tasks(pid); },
        [this](int pid, int tid, std::string& text) { return debugger_->status(tid, text, pid); });
    vfs_.set_process_providers(
        [this] { return debugger_->visible_processes(); },
        [this](int pid, const std::string& file, std::string& text) { return debugger_->process_file(pid, file, text); });
    vfs_.set_audio(&audio_);
    // /proc/self/mem: reads and writes of guest memory that fail where it is not mapped.
    vfs_.set_memory_access(
        [this](uint64_t addr, void* buf, size_t n) {
            try { mem_.read(addr, buf, n); return true; } catch (const EmuError&) { return false; }
        },
        [this](uint64_t addr, const void* buf, size_t n) {
            try { mem_.write(addr, buf, n); return true; } catch (const EmuError&) { return false; }
        });
    // /proc/self/maps lists every guest mapping as the kernel does: real
    // permissions, and file offset, device, inode and resolved path for
    // file-backed pages. The callback captures `this`; the Emulator outlives
    // the VFS. Bionic and glibc find the main stack as the first line that
    // contains the initial SP, so [stack] is split out of coalesced ranges.
    // The list is rebuilt only when the guest's mappings or the special ranges below change: a guest that reads
    // /proc/self/maps in a loop gets the same shared list, and `Yggdrasil` its cached text, until then.
    // Its lock is not one of the locks `fork_guest` holds, so it is only ever try-locked: a child forked while another
    // thread held it finds it locked for good and builds the list without caching, instead of hanging.
    struct MapsCache {
        std::mutex mu;
        Memory::MappingsSnapshot mappings;
        uint64_t brk_start = 0, brk = 0, vdso_base = 0, vdso_size = 0, stack_top = 0;
        yggdrasil::Yggdrasil::MapList list;
    };
    auto maps_cache = std::make_shared<MapsCache>();
    vfs_.set_maps_provider([this, maps_cache]() {
        const Memory::MappingsSnapshot mappings = mem_.mappings_snapshot();
        // Read once: the key stored with the list must be the values the list was built from.
        const uint64_t brk_start = brk_start_, brk = brk_, vdso_base = vdso_base_, vdso_size = vdso_size_,
                       stack_top = mem_.stack_top();
        {
            std::unique_lock<std::mutex> cache(maps_cache->mu, std::try_to_lock);
            if (cache.owns_lock() && maps_cache->mappings.same_list(mappings) &&
                maps_cache->brk_start == brk_start && maps_cache->brk == brk && maps_cache->vdso_base == vdso_base &&
                maps_cache->vdso_size == vdso_size && maps_cache->stack_top == stack_top)
                return maps_cache->list;
        }
        struct Special { uint64_t start, end; const char* name; };
        std::vector<Special> specials;
        if (brk_start > 0 && brk > brk_start)  // Linux omits an empty [heap]
            specials.push_back({brk_start, brk, "[heap]"});
        specials.push_back({stack_top - Memory::STACK_SIZE, stack_top, "[stack]"});
        if (vdso_base && vdso_size)
            specials.push_back({vdso_base, vdso_base + vdso_size, "[vdso]"});
        std::vector<yggdrasil::Yggdrasil::MapEntry> out;
        // A file's guest path is worked out once per identity, not once per line (it reads the environment).
        std::unordered_map<const Memory::FileIdentity*, std::string> labels;
        for (const auto& view : mappings) {
            std::vector<uint64_t> cuts{view.start, view.end};
            if (!view.file)
                for (const auto& special : specials)
                    for (uint64_t at : {special.start, special.end})
                        if (at > view.start && at < view.end) cuts.push_back(at);
            std::sort(cuts.begin(), cuts.end());
            for (size_t i = 0; i + 1 < cuts.size(); ++i) {
                yggdrasil::Yggdrasil::MapEntry e;
                e.start = cuts[i];
                e.end = cuts[i + 1];
                e.perms[0] = (view.prot & Memory::GUEST_PROT_READ) ? 'r' : '-';
                e.perms[1] = (view.prot & Memory::GUEST_PROT_WRITE) ? 'w' : '-';
                e.perms[2] = (view.prot & Memory::GUEST_PROT_EXEC) ? 'x' : '-';
                e.perms[3] = view.shared ? 's' : 'p';
                e.perms[4] = '\0';
                if (view.file) {
                    e.offset = view.offset + (e.start - view.start);
                    e.dev = view.file->dev;
                    e.inode = view.file->inode;
                    auto label = labels.find(view.file.get());
                    if (label == labels.end())
                        label = labels.emplace(view.file.get(), view.file->host_path
                                    ? yggdrasil::Yggdrasil::guest_view_of_host_path(view.file->path)
                                    : view.file->path).first;
                    e.label = label->second;
                } else {
                    for (const auto& special : specials)
                        if (special.start <= e.start && e.end <= special.end) e.label = special.name;
                }
                out.push_back(std::move(e));
            }
        }
        const yggdrasil::Yggdrasil::MapList list(
            std::make_shared<const std::vector<yggdrasil::Yggdrasil::MapEntry>>(std::move(out)));
        std::unique_lock<std::mutex> cache(maps_cache->mu, std::try_to_lock);
        if (cache.owns_lock()) {
            maps_cache->list = list;
            maps_cache->mappings = mappings;
            maps_cache->brk_start = brk_start;
            maps_cache->brk = brk;
            maps_cache->vdso_base = vdso_base;
            maps_cache->vdso_size = vdso_size;
            maps_cache->stack_top = stack_top;
        }
        return list;
    });
    vfs_.set_map_totals_provider([this] {
        const Memory::MappingTotals totals = mem_.mapping_totals();
        return yggdrasil::Yggdrasil::MapTotals{totals.pages, totals.text, totals.data};
    });
    vfs_.set_pagemap_provider([this](uint64_t first_page, size_t count, uint8_t* kinds) {
        mem_.page_kinds(first_page, count, kinds);
    });
    // Wire up guest cwd tracking. The host cwd is meaningless because
    // BIFROST_ROOT sandboxing decouples guest paths from host paths.
    // The guest starts at "/" by default; chdir/fchdir update this.
    vfs_.set_cwd_provider(
        [this]() -> std::string { return guest_cwd_; },
        [this](const std::string& p) -> bool {
            // Resolve relative paths against the current cwd.
            if (p.empty()) return false;
            if (p[0] == '/') {
                guest_cwd_ = p;
            } else {
                if (guest_cwd_.empty()) guest_cwd_ = "/";
                if (guest_cwd_.back() == '/') guest_cwd_.pop_back();
                guest_cwd_ += "/";
                guest_cwd_ += p;
            }
            // Normalize: collapse "." and ".." segments.
            std::vector<std::string> parts;
            std::stringstream ss(guest_cwd_);
            std::string seg;
            while (std::getline(ss, seg, '/')) {
                if (seg.empty() || seg == ".") continue;
                if (seg == "..") {
                    if (!parts.empty()) parts.pop_back();
                } else {
                    parts.push_back(seg);
                }
            }
            guest_cwd_ = "/";
            for (size_t i = 0; i < parts.size(); i++) {
                guest_cwd_ += parts[i];
                if (i + 1 < parts.size()) guest_cwd_ += "/";
            }
            return true;
        });
    // Wire up /proc/self/comm — returns the guest process name (set by
    // prctl PR_SET_NAME, defaults to ELF basename).
    vfs_.set_comm_provider([this]() -> std::string {
        return guest_comm();
    });
    vfs_.set_task_comm_hooks(
        [this](int tid, std::string& name) { return find_task_comm(tid, name); },
        [this](int tid, const std::string& name) { return set_task_comm(tid, name); });
    vfs_.set_task_list_provider([this] { return task_ids(); });
    // Open the ELF through the BIFROST_ROOT sandbox: `path` is the guest
    // path (what /proc/self/exe reports), so the host file is the remapped
    // "$BIFROST_ROOT/<path>". Relative paths pass through unchanged, so
    // existing `bifrost-emu Tests/Unit/foo.elf` invocations are untouched.
    // This keeps /proc/self/exe consistent with the guest's view of the
    // filesystem (Qt derives applicationDirPath from it).
    const std::string host_elf_path = yggdrasil::Yggdrasil::remap_path(path);
    FILE* f = android_runtime_ ? nullptr : fopen(host_elf_path.c_str(), "rb");
    if (!android_runtime_ && !f)
        throw EmuError("cannot open " + host_elf_path + ": " + strerror(errno));
    // Linux /proc/self/exe is absolute even when argv[0] is relative.
    // Keep argv/AT_EXECFN unchanged, and strip the sandbox's host prefix.
    if (const std::string backing_path = record_executable_path(path); !backing_path.empty()) {
        // A rootfs guest's relative paths must never reach the launcher's
        // directory. Diagnostic output paths (core and Bifrost switches) are made absolute first.
        (void)dbg();
        (void)sys_dbg();
        std::string cwd;
        if (int error = yggdrasil::Yggdrasil::enter_root_cwd(backing_path, cwd)) {
            if (f) fclose(f);
            throw EmuError("cannot enter BIFROST_ROOT: " + std::string(strerror(-error)));
        }
        if (!cwd.empty()) {
            guest_cwd_ = cwd;
        } else if (yggdrasil::Yggdrasil::sandbox_root_path().empty()) {
            // No sandbox: guest paths are host paths and relative ones follow the host cwd, so
            // that is the guest's cwd. Leaving "/" made getcwd lie, and a shell that builds an
            // absolute path from it (BusyBox `cd dir` -> chdir("/dir")) failed with ENOENT.
            char host_cwd[PATH_MAX];
            if (::getcwd(host_cwd, sizeof(host_cwd))) guest_cwd_ = host_cwd;
        }
    }

    std::vector<uint8_t> data;
    if (android_runtime_) {
        data = read_android_elf(path);
    } else {
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); throw EmuError("empty or invalid ELF"); }
    data.resize(sz);
    if (fread(data.data(), 1, sz, f) != static_cast<size_t>(sz)) {
        fclose(f); throw EmuError("short read on " + host_elf_path);
    }
#if defined(BIFROST_THUNK_HAVE_SDL2)
    // Only the outer Linux CLI enables desktop registration. Use the file
    // read above, not guest argv, a separately resolved name or a guest exec.
    if (linux_desktop_event) prepare_linux_desktop_event(fileno(f), path);
#endif
    fclose(f);
    }
    ElfLoader::Options load_options;
    load_options.apply_relocations = !android_runtime_;
    load_options.defer_relocations_to_interp = !android_runtime_ && prefer_guest_linker_;
    auto info = ElfLoader::load(mem_, data, load_options);
    guest_linker_ = load_options.defer_relocations_to_interp && !info.interp.empty();
    name_elf_segments(info, path);
    // An unstripped static executable defines its own memcpy/memmove/memset; record them for the host-native path.
    // Android guests use Bionic's linker as the guest linker, so this static-executable path does not apply to them.
    if (!android_runtime_) register_symtab_routines(native_libc_, data, info.base_addr);
    entry_ = info.entry;
    prog_entry_ = info.entry;  // save original entry for AT_ENTRY
    end_addr_ = info.end_addr;
    phdr_addr_ = info.phdr_addr;
    phnum_ = info.phnum;
    phent_ = info.phent;
    has_lse_ = info.has_lse;
    interp_base_ = 0;
    // Linux normally starts the ELF's interpreter. The built-in linker is an explicit
    // compatibility override. Android keeps its dedicated, confined Bionic path.
    uint64_t interp_base = 0;
    if (android_runtime_) {
        if (!info.interp.empty() && info.interp != "/system/bin/linker64" &&
            info.interp != "/apex/com.android.runtime/bin/linker64")
            throw EmuError("Android runtime bootstrap: " + path + " requests interpreter '" +
                           info.interp + "', not a Bionic linker64");
        if (!info.phdr_addr)
            throw EmuError("Android runtime ELF has no mapped program-header table");
        dyn_linker_.reset();
        if (info.interp.empty()) {
            // The kernel runs an image without PT_INTERP itself, with AT_BASE 0: a static Bionic
            // executable, or linker64 as the program (`linker64 PROGRAM ARGS`, which locates itself
            // from AT_PHDR; see __linker_init in bionic/linker/linker_main.cpp).
            entry_ = info.entry;
            interp_base_ = 0;
        } else {
            auto interpreter = read_android_elf(info.interp);
            ElfLoader::Options interpreter_options;
            interpreter_options.apply_relocations = false;
            interpreter_options.reserve_image = true;
            auto loaded = ElfLoader::load(mem_, interpreter, interpreter_options);
            if (!loaded.interp.empty())
                throw EmuError("Android linker64 must not itself require PT_INTERP");
            name_elf_segments(loaded, info.interp);
            entry_ = loaded.entry;
            interp_base_ = loaded.base_addr;
            has_lse_ = has_lse_ || loaded.has_lse;
        }
        // Guest shim DSOs resolve only explicit adapter exports. Bionic
        // continues to own all ELF relocation/TLS; no custom linker is made.
        if (auto* thunk = graphics_.thunk(); thunk && thunk->enabled()) {
            thunk->init(mem_);
            wire_thunk_glfw_cb_runner_();
            wire_thunk_sdl_thread_runner_();
        }
        if (auto* thunk = graphics_.display_thunk(); thunk && thunk->enabled())
            thunk->init(mem_);
        // The shared syscall dispatcher probes every thunk namespace.
        // An enabled but uninitialized audio thunk returns ENOSYS before
        // the dispatcher can reach an Android display symbol.
        // Wiring gives AAudio its host engine. Without dyn_linker_ the CPU
        // factory makes no guest TLS, so the pump stays off and the libaaudio
        // adapter's own Bionic thread runs data callbacks.
        if (auto* thunk = graphics_.audio_thunk(); thunk && thunk->enabled()) {
            thunk->init(mem_);
            wire_thunk_audio_runner_();
        }
        wire_thunk_android_runner_();
        if (verbose_) fprintf(stderr, "[android-runtime] %s base=0x%llx entry=0x%llx page_size=%llu\n",
            info.interp.empty() ? "no-interp image" : "linker64",
            static_cast<unsigned long long>(interp_base_),
            static_cast<unsigned long long>(entry_),
            static_cast<unsigned long long>(Memory::PAGE_SIZE));
    } else if (!info.interp.empty() && guest_linker_) {
        // Kernel-style exec: the guest ld.so (from the rootfs, so it matches
        // the libc it loads) relocates the program and its libraries, and
        // sets up TLS and the pthread descriptor. The program entry reaches
        // it through AT_ENTRY; AT_BASE is the interpreter's load address.
        std::vector<uint8_t> interpreter;
        if (const int error = read_guest_interpreter(info.interp, interpreter)) {
            std::string message = "cannot read guest interpreter '" + info.interp + "' for '" + path +
                                  "': " + strerror(error);
            if (error == ENOENT)
                message += "; run bifrost-emu --setup-rootfs or select a rootfs with the matching interpreter";
            throw EmuError(message);
        }
        auto loaded = load_linux_interpreter(info.interp, interpreter);
        entry_ = loaded.entry;
        interp_base_ = loaded.base_addr;
        has_lse_ = has_lse_ || loaded.has_lse;
        // dyn_linker_ stays null here; the block after this chain gives the
        // process the thunk/dlopen plumbing it gives static programs.
    } else if (!info.interp.empty()) {
        {
            fprintf(stderr, "bifrost-emu: the built-in Linux dynamic linker is deprecated; "
                            "omit --native-ld to run the guest's own linker.\n");
            dyn_linker_ = std::make_unique<DynamicLinker>(mem_);
            dyn_linker_->set_native_libc(&native_libc_);
            // ── Wire GraphicThunk into the dynamic linker ──
            // When BIFROST_THUNK_GRAPHICS=1 is set, the thunk forwards
            // guest GL/EGL/SDL2 calls to the host. We init the thunk
            // (allocates the guest trampoline page) and register a
            // resolver callback so the dynamic linker can populate the
            // global symbol table for graphic libraries that couldn't
            // be loaded from disk.
            //
            // We always wire the resolver (even if the thunk is
            // disabled) — when disabled, enumerate_symbols() returns 0
            // and the dynamic linker falls through to its existing
            // "library not found" path. This keeps the code path
            // uniform.
            if (auto* thunk = graphics_.thunk()) {
                if (thunk->enabled()) {
                    thunk->init(mem_);
                    wire_thunk_glfw_cb_runner_();
                    wire_thunk_sdl_thread_runner_();
                }
                // Capture the thunk pointer (not `this`) so the
                // callback doesn't depend on the Emulator's lifetime
                // beyond the thunk's. The thunk is owned by graphics_,
                // which is owned by the Emulator — they have the same
                // lifetime.
                GraphicThunk* thunk_ptr = thunk;
                dyn_linker_->set_thunk_resolver(
                    [thunk_ptr](const std::string& lib)
                        -> DynamicLinker::ThunkSymbolList {
                        DynamicLinker::ThunkSymbolList out;
                        if (!thunk_ptr->enabled()) return out;
                        thunk_ptr->enumerate_symbols(lib,
                            [&](const std::string& sym, uint64_t addr) {
                                out.emplace_back(sym, addr);
                            });
                        return out;
                    });
            }
            // also init AudioThunk and DisplayThunk if
            // enabled. They share the thunk syscall (0x1000) with
            // GraphicThunk; the dispatcher in HostCalls/Thunks.cpp tries each in
            // order. The dynamic linker's thunk_resolver_ is set to
            // GraphicThunk's enumerate_symbols, so audio/display symbols
            // need a different wiring path — we extend the resolver to
            // also consult the other thunks. (See set_thunk_resolver
            // extension below.)
            if (auto* athunk = graphics_.audio_thunk()) {
                if (athunk->enabled()) { athunk->init(mem_); wire_thunk_audio_runner_(true); }
            }
            if (auto* dthunk = graphics_.display_thunk()) {
                if (dthunk->enabled()) {
                    dthunk->init(mem_);
                    wire_thunk_wl_cb_runner_();
                    wire_thunk_wl_fd_publisher_();
                    dthunk->set_wl_fd_resolver([this](int gfd) -> int {
                        auto n = fds_.get(gfd);
                        if (!n) return -1;
                        return n->host_fd();
                    });
                }
            }
            // Extend the thunk resolver to consult all three thunks.
            // Each thunk has its own per-library symbol enumeration; we
            // merge their results so the dynamic linker sees the union.
            {
                GraphicThunk* gthunk = graphics_.thunk();
                AudioThunk*   athunk = graphics_.audio_thunk();
                DisplayThunk* dthunk = graphics_.display_thunk();
                dyn_linker_->set_thunk_resolver(
                    [gthunk, athunk, dthunk](const std::string& lib)
                        -> DynamicLinker::ThunkSymbolList {
                        DynamicLinker::ThunkSymbolList out;
                        auto add_all = [&](auto* t) {
                            if (!t || !t->enabled()) return;
                            t->enumerate_symbols(lib,
                                [&](const std::string& sym, uint64_t addr) {
                                    out.emplace_back(sym, addr);
                                });
                        };
                        add_all(gthunk);
                        add_all(athunk);
                        add_all(dthunk);
                        return out;
                });
                // vkQuake loads every Vulkan entry point through
                // SDL_Vulkan_GetVkGetInstanceProcAddr — GraphicThunk needs
                // the DisplayThunk's guest trampoline registry to answer it.
                if (gthunk && dthunk && dthunk->enabled()) {
                    gthunk->set_vk_proc_lookup([dthunk](const char* sym) {
                        return dthunk->resolve("libvulkan.so.1", sym);
                    });
                }
            }
            wire_thunk_android_runner_();
            // Register the ifunc resolver callback: the IRELATIVE handler must CALL the resolver, not store its address. The
            // resolver runs in a scratch CPU state (borrowing the caller's parked CPU, which hasn't been initialized yet during
            // startup link(); its real init happens later). The resolver is a small guest function that returns a function
            // pointer in X0; we run it via step until it RETs to a sentinel address, then capture X0.
            dyn_linker_->set_ifunc_resolver([this](CPU& cpu, uint64_t resolver_addr) -> uint64_t {
                if (resolver_addr == 0) return 0;
                // Borrow `cpu` as scratch — this is the CALLING thread's
                // parked CPU (cpu during startup link(), which is
                // still-uninitialized and idle). Save its architectural
                // state (regs, sp, pc, pstate, FP regs, TLS, sigmask) so we
                // don't disturb the caller's syscall context. We can't copy
                // the whole CPU struct because it has mutex + atomic members
                // that are non-copyable. The pending-queue state is
                // irrelevant — ifunc resolution runs at load time before
                // any signals can be pending.
                struct SavedState {
                    GuestRegs regs;
                    uint64_t sp, pc;
                    uint32_t pstate;
                    VReg v[32];
                    uint32_t fpcr, fpsr;
                    uint64_t tpidr_el0, tpidrro_el0;
                    uint64_t sigmask;
                    bool running;
                } saved;
                saved.regs = cpu.regs;
                saved.sp = cpu.sp;
                saved.pc = cpu.pc;
                saved.pstate = cpu.nzcv_host;
                std::memcpy(saved.v, cpu.v, sizeof(saved.v));
                saved.fpcr = cpu.fpcr;
                saved.fpsr = cpu.fpsr;
                saved.tpidr_el0 = cpu.tpidr_el0;
                saved.tpidrro_el0 = cpu.tpidrro_el0;
                saved.sigmask = cpu.sigmask;
                saved.running = cpu.running;
                auto restore = [&]() {
                    cpu.regs = saved.regs;
                    cpu.sp = saved.sp;
                    cpu.pc = saved.pc;
                    cpu.nzcv_host = saved.pstate;
                    std::memcpy(cpu.v, saved.v, sizeof(saved.v));
                    cpu.fpcr = saved.fpcr;
                    cpu.fpsr = saved.fpsr;
                    cpu.tpidr_el0 = saved.tpidr_el0;
                    cpu.tpidrro_el0 = saved.tpidrro_el0;
                    cpu.sigmask = saved.sigmask;
                    cpu.running = saved.running;
                };
                // Guarded scratch stack for the resolver ([GUARD][usable]
                // [GUARD], PROT_NONE guards): overflow faults loudly
                // instead of silently corrupting adjacent chunks. Reused
                // per host thread (keyed by owner so a second Emulator on
                // the same thread doesn't reuse an unmapped window);
                // allocating fresh here leaked 64 KiB + guards per call.
                static thread_local uint64_t scratch_stack = 0;
                static thread_local const Emulator* scratch_owner = nullptr;
                if (scratch_stack == 0 || scratch_owner != this) {
                    scratch_stack = mem_.mmap_alloc_callback_stack(64 * 1024);
                    scratch_owner = this;
                    if (scratch_stack == 0) { restore(); return 0; }
                }
                uint64_t stack_top = scratch_stack + 64 * 1024;
                // Sentinel return address — when PC == this, the resolver
                // has RET'd. Use 0x1000 (just above page 0, unmapped for
                // execution but a recognizable sentinel).
                constexpr uint64_t SENTINEL_LR = 0x1000;
                cpu.pc = resolver_addr;
                cpu.sp = stack_top;
                cpu.regs[30] = SENTINEL_LR;  // LR
                cpu.running = true;
                cpu.set_nzcv(0);
                // Run the resolver. Cap at 1M instructions to avoid
                // infinite loops in buggy resolvers.
                constexpr uint64_t IRESOLVER_LIMIT = 1'000'000;
                uint64_t steps = 0;
                try {
                    while (cpu.running && cpu.pc != SENTINEL_LR
                           && steps < IRESOLVER_LIMIT) {
                        step(cpu);
                        steps++;
                    }
                } catch (const std::exception& e) {
                    if (getenv("BIFROST_IFUNC_TRACE")) {
                        fprintf(stderr, "[%s] ifunc resolver at 0x%llx threw: %s\n",
                                CODENAME,
                                static_cast<unsigned long long>(resolver_addr),
                                e.what());
                    }
                    restore();
                    return 0;
                }
                uint64_t result = cpu.regs[0];
                if (steps >= IRESOLVER_LIMIT) {
                    if (getenv("BIFROST_IFUNC_TRACE")) {
                        fprintf(stderr, "[%s] ifunc resolver at 0x%llx ran >%llu "
                                "instructions; aborting (likely infinite loop)\n",
                                CODENAME,
                                static_cast<unsigned long long>(resolver_addr),
                                static_cast<unsigned long long>(IRESOLVER_LIMIT));
                    }
                    result = 0;
                }
                if (getenv("BIFROST_IFUNC_TRACE")) {
                    fprintf(stderr, "[%s] ifunc resolver at 0x%llx returned 0x%llx "
                            "(steps=%llu)\n",
                            CODENAME,
                            static_cast<unsigned long long>(resolver_addr),
                            static_cast<unsigned long long>(result),
                            static_cast<unsigned long long>(steps));
                }
                // Restore cpu to its pre-resolver state.
                restore();
                return result;
            });
            // dynamic linker can invoke DT_INIT_ARRAY entries (C++ static
            // constructors, glibc hooks, etc.). Uses the same borrow-CPU
            // pattern as the ifunc resolver, but doesn't capture X0 —
            // just runs the function until it RETs.
            dyn_linker_->set_init_runner([this](CPU& cpu, uint64_t fn_addr) {
                if (fn_addr == 0) return;
                // Save architectural state (same pattern as ifunc resolver).
                // `cpu` is the caller's parked CPU (cpu at startup).
                struct SavedState {
                    GuestRegs regs;
                    uint64_t sp, pc;
                    uint32_t pstate;
                    VReg v[32];
                    uint32_t fpcr, fpsr;
                    uint64_t tpidr_el0, tpidrro_el0;
                    uint64_t sigmask;
                    bool running;
                } saved;
                saved.regs = cpu.regs;
                saved.sp = cpu.sp;
                saved.pc = cpu.pc;
                saved.pstate = cpu.nzcv_host;
                std::memcpy(saved.v, cpu.v, sizeof(saved.v));
                saved.fpcr = cpu.fpcr;
                saved.fpsr = cpu.fpsr;
                saved.tpidr_el0 = cpu.tpidr_el0;
                saved.tpidrro_el0 = cpu.tpidrro_el0;
                saved.sigmask = cpu.sigmask;
                saved.running = cpu.running;
                auto restore = [&]() {
                    cpu.regs = saved.regs;
                    cpu.sp = saved.sp;
                    cpu.pc = saved.pc;
                    cpu.nzcv_host = saved.pstate;
                    std::memcpy(cpu.v, saved.v, sizeof(saved.v));
                    cpu.fpcr = saved.fpcr;
                    cpu.fpsr = saved.fpsr;
                    cpu.tpidr_el0 = saved.tpidr_el0;
                    cpu.tpidrro_el0 = saved.tpidrro_el0;
                    cpu.sigmask = saved.sigmask;
                    cpu.running = saved.running;
                };
                // before running init functions. Constructors and
                // __libc_early_init access TLS variables (e.g., ctype
                // tables, locale pointers) via TPIDR_EL0. Without this,
                // TLS variables are at wrong addresses and initialization
                // fails silently.
                if (dyn_linker_ && dyn_linker_->static_tls_size() > 0 &&
                    cpu.tpidr_el0 == 0) {
                    // Borrowed CPU has no TLS pointer yet (startup path —
                    // main_cpu_ is still default-initialized). Set it to the
                    // static TLS block. A parked guest thread (runtime dl*)
                    // already has its own per-thread TPIDR_EL0; leave it so
                    // the guest constructors see ITS TLS, not the main
                    // thread's.
                    // Variant-I: TP = base + libc_size (TCB header start).
                    cpu.tpidr_el0 = dyn_linker_->thread_pointer();
                    cpu.tpidrro_el0 = cpu.tpidr_el0;
                }
                // Guarded scratch stack for the constructor (PROT_NONE
                // guard pages both sides). Reused per host thread (see the
                // ifunc resolver above).
                static thread_local uint64_t scratch_stack = 0;
                static thread_local const Emulator* scratch_owner = nullptr;
                if (scratch_stack == 0 || scratch_owner != this) {
                    scratch_stack = mem_.mmap_alloc_callback_stack(64 * 1024);
                    scratch_owner = this;
                    if (scratch_stack == 0) { restore(); return; }
                }
                uint64_t stack_top = scratch_stack + 64 * 1024;
                constexpr uint64_t SENTINEL_LR = 0x1000;
                cpu.pc = fn_addr;
                cpu.sp = stack_top;
                cpu.regs[30] = SENTINEL_LR;
                cpu.running = true;
                cpu.set_nzcv(0);
                // Constructors may call libc functions (e.g., printf for
                // debug logging), which may themselves use atomics / TLS.
                // Cap at 10M instructions to avoid infinite loops in
                // buggy constructors.
                constexpr uint64_t INIT_LIMIT = 10'000'000;
                uint64_t steps = 0;
                try {
                    while (cpu.running && cpu.pc != SENTINEL_LR
                           && steps < INIT_LIMIT) {
                        step(cpu);
                        steps++;
                    }
                } catch (const std::exception& e) {
                    if (sys_dbg().dynlink_trace) {
                        fprintf(stderr, "[%s] init_array @ 0x%llx threw: %s\n",
                                CODENAME,
                                static_cast<unsigned long long>(fn_addr),
                                e.what());
                    }
                }
                if (steps >= INIT_LIMIT && sys_dbg().dynlink_trace) {
                    fprintf(stderr, "[%s] init_array @ 0x%llx ran >%llu "
                            "instructions; aborting (likely infinite loop)\n",
                            CODENAME,
                            static_cast<unsigned long long>(fn_addr),
                            static_cast<unsigned long long>(INIT_LIMIT));
                }
                restore();
            });
            // Argument-passing guest-call callback. Same borrow-CPU
            // pattern as init_runner_, but sets x0/x1/x2 before running
            // and returns x0. Used by dl_iterate_phdr (callback+data)
            // and dlopen init arrays (argc/argv/env). Step limit is
            // 50M (higher than init_runner_'s 10M) because dl_iterate_phdr
            // callbacks may do significant work (e.g., backtrace walking).
            dyn_linker_->set_guest_call_args([this](CPU& cpu,
                                                      uint64_t fn_addr,
                                                      uint64_t arg0,
                                                      uint64_t arg1,
                                                      uint64_t arg2) -> uint64_t {
                if (fn_addr == 0) return 0;
                struct SavedState {
                    GuestRegs regs;
                    uint64_t sp, pc;
                    uint32_t pstate;
                    VReg v[32];
                    uint32_t fpcr, fpsr;
                    uint64_t tpidr_el0, tpidrro_el0;
                    uint64_t sigmask;
                    bool running;
                } saved;
                saved.regs = cpu.regs;
                saved.sp = cpu.sp;
                saved.pc = cpu.pc;
                saved.pstate = cpu.nzcv_host;
                std::memcpy(saved.v, cpu.v, sizeof(saved.v));
                saved.fpcr = cpu.fpcr;
                saved.fpsr = cpu.fpsr;
                saved.tpidr_el0 = cpu.tpidr_el0;
                saved.tpidrro_el0 = cpu.tpidrro_el0;
                saved.sigmask = cpu.sigmask;
                saved.running = cpu.running;
                auto restore = [&]() {
                    cpu.regs = saved.regs;
                    cpu.sp = saved.sp;
                    cpu.pc = saved.pc;
                    cpu.nzcv_host = saved.pstate;
                    std::memcpy(cpu.v, saved.v, sizeof(saved.v));
                    cpu.fpcr = saved.fpcr;
                    cpu.fpsr = saved.fpsr;
                    cpu.tpidr_el0 = saved.tpidr_el0;
                    cpu.tpidrro_el0 = saved.tpidrro_el0;
                    cpu.sigmask = saved.sigmask;
                    cpu.running = saved.running;
                };
                // Set up TLS pointer (same as init_runner_). Only when the
                // borrowed CPU has none (startup). A parked guest thread
                // already has its own per-thread TPIDR_EL0.
                if (dyn_linker_ && dyn_linker_->static_tls_size() > 0 &&
                    cpu.tpidr_el0 == 0) {
                    cpu.tpidr_el0 = dyn_linker_->thread_pointer();
                    cpu.tpidrro_el0 = cpu.tpidr_el0;
                }
                // Reusable scratch stack (thread-local, one per guest thread). A fresh 64 KiB stack per call that is never freed would
                // march the heap into OOM for dl_iterate_phdr-heavy guests (dlopen_mt: 8 threads × callbacks × iterations), and a 0
                // return would put the guest stack at 0x10000 (wild writes). Mirrors the thread-local reuse in the static-ELF
                // guest_call_args_ below.
                static thread_local uint64_t scratch_stack = 0;
                static thread_local const Emulator* scratch_owner = nullptr;
                if (scratch_stack == 0 || scratch_owner != this) {
                    scratch_stack = mem_.mmap_alloc_callback_stack(64 * 1024);
                    scratch_owner = this;
                    if (scratch_stack == 0) return 0;
                }
                uint64_t stack_top = scratch_stack + 64 * 1024;
                constexpr uint64_t SENTINEL_LR = 0x1000;
                cpu.pc = fn_addr;
                cpu.sp = stack_top;
                cpu.regs[0] = arg0;
                cpu.regs[1] = arg1;
                cpu.regs[2] = arg2;
                cpu.regs[30] = SENTINEL_LR;
                cpu.running = true;
                cpu.set_nzcv(0);
                constexpr uint64_t CALL_LIMIT = 50'000'000;
                uint64_t steps = 0;
                uint64_t result = 0;
                try {
                    while (cpu.running && cpu.pc != SENTINEL_LR
                           && steps < CALL_LIMIT) {
                        step(cpu);
                        steps++;
                    }
                    result = cpu.regs[0];
                } catch (const std::exception& e) {
                    if (sys_dbg().dynlink_trace) {
                        fprintf(stderr, "[%s] guest_call @ 0x%llx threw: %s\n",
                                CODENAME,
                                static_cast<unsigned long long>(fn_addr),
                                e.what());
                    }
                    result = 0;
                }
                if (steps >= CALL_LIMIT && sys_dbg().dynlink_trace) {
                    fprintf(stderr, "[%s] guest_call @ 0x%llx ran >%llu "
                            "instructions; aborting\n",
                            CODENAME,
                            static_cast<unsigned long long>(fn_addr),
                            static_cast<unsigned long long>(CALL_LIMIT));
                    result = 0;
                }
                restore();
                return result;
            });
            if (!dyn_linker_->link(main_cpu_, data, info.base_addr, path, info.interp)) {
                // Nothing runs the guest ld.so here (--guest-ld chose that path before this
                // block), and the program is not relocated: stop with the reason.
                throw EmuError("native dynamic linking failed: " + dyn_linker_->error() + " for '" + path +
                               "' (--guest-ld runs the program's own ld.so instead)");
            } else {
                libc_single_threaded_addr_ =
                    dyn_linker_->libc_single_threaded_addr();
            }
            if (dyn_linker_ && dyn_linker_->static_tls_size() > 0) {
                // Set up TPIDR_EL0 using variant-I TLS layout (glibc AArch64):
                //   TP = static_tls_base + lib_size
                // The TCB header (tcbhead_t) is at [TP, TP + tcb_size).
                // Main exe TLS is at [TP + tcb_size, ...) (positive offset).
                // Lib TLS is at [TP - lib_size, TP) (negative offset).
                //
                // END of the block, variant-II). This broke local-exec TLS
                // access for the main exe — the hardcoded positive TPREL
                // offset landed in the wrong place. With variant-I, TP points
                // to the TCB header start (= base + lib_size).
                uint64_t tp = dyn_linker_->thread_pointer();
                main_cpu_.tpidr_el0 = tp;
                main_cpu_.tpidrro_el0 = tp;
                dyn_linker_->register_thread_tls_block(tp);
                if (verbose_) {
                    fprintf(stderr, "[%s] native dynlink: static TLS block "
                            "at 0x%llx (size %llu), TP=0x%llx (variant-I)\n",
                            CODENAME,
                            static_cast<unsigned long long>(dyn_linker_->static_tls_base()),
                            static_cast<unsigned long long>(dyn_linker_->static_tls_size()),
                            static_cast<unsigned long long>(tp));
                }
            }
            // Even with native dynlink, we still load the interpreter
            // (ld.so) because some programs call ld.so's _dl_*
            // functions directly. The interpreter's symbols are
            // available via the native linker's symbol table.
        }
        // Try to open the interpreter. Check common host paths for
        // aarch64 dynamic linkers (musl and glibc multiarch).
        std::vector<std::string> interp_paths = {
            info.interp,                                    // exact path from PT_INTERP
            "/usr/aarch64-linux-gnu" + info.interp,         // Debian/Ubuntu multiarch
            "/usr/lib/aarch64-linux-gnu" + info.interp,     // newer Debian multiarch
        };
        FILE* ifile = nullptr;
        std::string found_path;
        for (auto& ip : interp_paths) {
            ifile = fopen(ip.c_str(), "rb");
            if (ifile) { found_path = ip; break; }
        }
        if (ifile) {
            fseek(ifile, 0, SEEK_END);
            long isz = ftell(ifile);
            fseek(ifile, 0, SEEK_SET);
            if (isz <= 0) { fclose(ifile); throw EmuError("empty or invalid interpreter"); }
            std::vector<uint8_t> idata(isz);
            if (fread(idata.data(), 1, isz, ifile) != static_cast<size_t>(isz)) {
                fclose(ifile);
                throw EmuError("short read on interpreter");
            }
            fclose(ifile);
            // Load the interpreter at a high address to avoid conflicts.
            // 0x4000000000 (256 GiB) is above the low region and the heap.
            interp_base = 0x4000000000ULL;
            interp_base_ = interp_base;  // Save for AT_BASE in auxv.
            Memory::FileIdentity interp_file;
            interp_file.host_path = true;
            if (char* resolved = ::realpath(found_path.c_str(), nullptr)) {
                interp_file.path = resolved;
                free(resolved);
            } else {
                interp_file.path = found_path;
            }
            struct stat interp_stat{};
            if (::stat(interp_file.path.c_str(), &interp_stat) == 0) {
                interp_file.dev = interp_stat.st_dev;
                interp_file.inode = interp_stat.st_ino;
            }
            if (idata.size() >= 64 && idata[0] == 0x7f && idata[1] == 'E') {
                uint64_t i_phoff;
                uint16_t i_phnum, i_phentsize;
                memcpy(&i_phoff, idata.data() + 32, 8);
                memcpy(&i_phentsize, idata.data() + 54, 2);
                memcpy(&i_phnum, idata.data() + 56, 2);
                // The file is untrusted input: apply the same layout checks as ElfLoader::load.
                uint16_t i_machine;
                memcpy(&i_machine, idata.data() + 18, 2);
                if (i_machine != 183) throw EmuError("interpreter: not AArch64 ELF");
                if (i_phoff == 0 || i_phnum == 0) throw EmuError("interpreter: no program headers");
                if (i_phoff >= idata.size() || i_phentsize < 56)
                    throw EmuError("interpreter: bad program-header table layout");
                if (i_phnum > (idata.size() - i_phoff) / i_phentsize)
                    throw EmuError("interpreter: program-header table exceeds file size");
                for (int i = 0; i < i_phnum; i++) {
                    const uint8_t* pp = idata.data() + i_phoff + i * i_phentsize;
                    uint32_t p_type;
                    uint64_t p_offset, p_vaddr, p_filesz, p_memsz;
                    memcpy(&p_type, pp + 0, 4);
                    memcpy(&p_offset, pp + 8, 8);
                    memcpy(&p_vaddr, pp + 16, 8);
                    memcpy(&p_filesz, pp + 32, 8);
                    memcpy(&p_memsz, pp + 40, 8);
                    if (p_type != 1) continue;  // PT_LOAD
                    // As in ElfLoader::load, a pure BSS segment has no file range.
                    if (p_filesz > p_memsz ||
                        (p_filesz && (p_offset > idata.size() || p_filesz > idata.size() - p_offset)))
                        throw EmuError("interpreter: invalid PT_LOAD file range");
                    if (p_vaddr > UINT64_MAX - interp_base ||
                        p_memsz > UINT64_MAX - interp_base - p_vaddr)
                        throw EmuError("interpreter: PT_LOAD address overflow");
                    uint64_t addr = interp_base + p_vaddr;
                    if (!mem_.map_range(addr, p_memsz))
                        throw EmuError("interpreter: cannot map PT_LOAD");
                    if (p_filesz > 0) {
                        mem_.write(addr, idata.data() + p_offset, p_filesz);
                        mem_.name_image(addr, p_filesz, p_offset, interp_file);
                    }
                }
            }
        }
    }
    // Static binaries have no PT_INTERP, so the block above never runs —
    // but GraphicThunk / runtime dlopen (syscalls 0x1002/0x1003) still
    // need a DynamicLinker + thunk trampolines. Create a minimal one.
    if (!android_runtime_ && !dyn_linker_) {
        dyn_linker_ = std::make_unique<DynamicLinker>(mem_);
        dyn_linker_->set_native_libc(&native_libc_);
        if (auto* thunk = graphics_.thunk()) {
            if (thunk->enabled()) {
                thunk->init(mem_);
                wire_thunk_glfw_cb_runner_();
                wire_thunk_sdl_thread_runner_();
            }
        }
        if (auto* athunk = graphics_.audio_thunk()) {
            if (athunk->enabled()) { athunk->init(mem_); wire_thunk_audio_runner_(true); }
        }
        if (auto* dthunk = graphics_.display_thunk()) {
            if (dthunk->enabled()) {
                dthunk->init(mem_);
                wire_thunk_wl_cb_runner_();
                wire_thunk_wl_fd_publisher_();
                dthunk->set_wl_fd_resolver([this](int gfd) -> int {
                    auto n = fds_.get(gfd);
                    if (!n) return -1;
                    return n->host_fd();
                });
            }
        }
        GraphicThunk* gthunk = graphics_.thunk();
        AudioThunk*   athunk = graphics_.audio_thunk();
        DisplayThunk* dthunk = graphics_.display_thunk();
        dyn_linker_->set_thunk_resolver(
            [gthunk, athunk, dthunk](const std::string& lib)
                -> DynamicLinker::ThunkSymbolList {
                DynamicLinker::ThunkSymbolList out;
                auto add_all = [&](auto* t) {
                    if (!t || !t->enabled()) return;
                    t->enumerate_symbols(lib,
                        [&](const std::string& sym, uint64_t addr) {
                            out.emplace_back(sym, addr);
                        });
                };
                add_all(gthunk);
                add_all(athunk);
                add_all(dthunk);
                return out;
            });
        wire_thunk_android_runner_();
    }
    // brk starts just above the loaded image, page-aligned up
    brk_ = (info.end_addr + 0xFFF) & ~0xFFFULL;
    brk_start_ = brk_;
    // Set up the initial stack image (low region, below 1008 MiB); its
    // top carries per-process ASLR jitter.
    const uint64_t STACK_TOP = mem_.stack_top();
    const uint64_t STACK_SIZE = Memory::STACK_SIZE;
    uint64_t stack_base = STACK_TOP - STACK_SIZE;
    mem_.map_range(stack_base, STACK_SIZE + 4096);  // +1 page guard at top
    // load the embedded vDSO before building the stack so
    // AT_SYSINFO_EHDR can point to it. The vDSO provides
    // gettimeofday/clock_gettime/clock_getres/rt_sigreturn stubs.
    load_vdso();
    main_cpu_.sp = build_initial_stack(STACK_TOP, argv, info);
    // glibc's ld.so normally sets __environ during _dl_start_user; the
    // native dynlink path skips ld.so, so point __environ at the envp
    // array on the initial stack before the program's _start runs.
    if (dyn_linker_) {
        dyn_linker_->set_guest_environ(guest_envp_addr_);
        dyn_linker_->set_libc_stack_end(main_cpu_.sp);
    }
    // Pre-allocate a TLS scratch area and set TPIDR_EL0 to point into
    // its center. Many libc startup routines read TPIDR_EL0 before
    // __libc_setup_tls has set the real TCB. Pointing it to valid
    // zeroed memory prevents unmapped-read crashes.
    //
    // binaries, the dynamic linker already set TPIDR_EL0 to the static
    // TLS block (line ~507 above). Overwriting it here destroys libc's
    // TLS — libc reads errno, stdin/stdout/stderr FILE pointers, locale
    // pointers, etc. via TPIDR_EL0-relative loads. With the scratch
    // area, all those reads return 0, causing stdio functions to crash
    // (NULL vtable pointer → blr x16 with x16=0 → pc=0 → decode error).
    // The dynamic linker's TPIDR_EL0 is correct and must be preserved.
    //
    // Static binaries may still have a DynamicLinker for thunk/dlopen
    // support without a static TLS block — only skip scratch when the
    // linker actually installed a TLS TP.
    if (!android_runtime_ && (!dyn_linker_ || dyn_linker_->static_tls_size() == 0)) {
        if (main_cpu_.tpidr_el0 == 0) {
            const uint64_t TLS_SCRATCH_SIZE = 65536;  // 64 KiB
            uint64_t tls_scratch = mem_.mmap_alloc(TLS_SCRATCH_SIZE);
            main_cpu_.tpidr_el0 = tls_scratch + TLS_SCRATCH_SIZE / 2;
            main_cpu_.tpidrro_el0 = main_cpu_.tpidr_el0;
        }
    }
    main_cpu_.pc = entry_;
    main_cpu_.running = true;
    main_cpu_.tid = vfs_.self_pid();  // A process leader's TID equals its PID.
    main_cpu_.set_tid_address_ptr = 0;
}
}  // namespace arm64emu
