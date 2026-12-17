#include "LinuxDesktopEvent.hpp"
#include "DesktopRegistry.hpp"
#include "System/VFS/VFS.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace arm64emu {
namespace {
using namespace std::literals;
namespace fs = std::filesystem;
struct Launch {
    std::string applications, id, label;
};
pid_t owner = 0;
std::atomic_flag attempted;

Launch launch;

BifrostDesktopEntryV1 metadata(const Launch& job) {
    return {job.id.c_str(), job.label.c_str(), "/usr/bin/false",
            nullptr, nullptr, nullptr, nullptr, nullptr, 0};
}

std::string env_string(const char* key) {
    const char* value = std::getenv(key);
    return value ? value : "";
}

bool virtual_executable_path(std::string_view path) {
    while (path.starts_with("//")) path.remove_prefix(1);
    return path == "/proc"sv || path.starts_with("/proc/"sv) ||
           path == "/dev"sv || path.starts_with("/dev/"sv);
}

std::string stable_id(std::string_view path) {
    // Stable FNV-1a-128; the writable registry never receives the path.
    __uint128_t hash = (__uint128_t(0x6c62272e07bb0142ULL) << 64) | 0x62b821756295c58dULL;
    constexpr __uint128_t prime = (__uint128_t(1) << 88) | 0x13b;
    for (unsigned char byte : path) hash = (hash ^ byte) * prime;
    char id[64];
    snprintf(id, sizeof(id), "org.bifrostemu.Bare.p%016llx%016llx",
             static_cast<unsigned long long>(hash >> 64), static_cast<unsigned long long>(hash));
    return id;
}

std::string label_for(std::string_view name) {
    std::string label;
    for (unsigned char c : name) {
        if (label.size() >= 48) break;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '-' || c == '_') label.push_back(c);
        else if (!label.empty() && label.back() != ' ') label.push_back(' ');
    }
    if (!label.empty() && label.back() == ' ') label.pop_back();
    return label.empty() ? "Linux app" : label;
}
} // namespace

void prepare_linux_desktop_event(int executable_fd, std::string_view launch_path) noexcept try {
    static constexpr const char* hints[]{"SDL_APP_ID", "SDL_VIDEO_WAYLAND_WMCLASS", "SDL_VIDEO_X11_WMCLASS"};
    if (geteuid() == 0 || getuid() != geteuid() || getgid() != getegid() ||
        env_string("ASGARD_DESKTOP_ENTRIES") == "0" ||
        (env_string("DISPLAY").empty() && env_string("WAYLAND_DISPLAY").empty()) ||
        env_string("GIO_LAUNCHED_DESKTOP_FILE_PID") == std::to_string(getpid())) return;
    for (const char* hint : hints) if (std::getenv(hint)) return;
    auto root = env_string("XDG_DATA_HOME");
    if (!root.starts_with('/')) {
        root = env_string("HOME");
        if (!root.starts_with('/')) return;
        root += "/.local/share";
    }
    launch.applications = (fs::path(root) / "applications").string();
    // Linux exposes the same open file the loader read. A symlink used to
    // launch it aliases the target, and equal names in different roots don't
    // share an ID. Never use a guest path or data to choose a host location.
    if (virtual_executable_path(fs::path(launch_path).lexically_normal().native())) return;
    struct stat st {};
    if (fstat(executable_fd, &st) != 0 || !S_ISREG(st.st_mode)) return;
    std::error_code error;
    const auto path = fs::read_symlink("/proc/self/fd/" + std::to_string(executable_fd), error);
    if (error || !path.is_absolute() || virtual_executable_path(path.native()) ||
        path.native().ends_with(" (deleted)")) return;
    using yggdrasil::Yggdrasil;
    if (Yggdrasil::sandbox_inside_root() && !Yggdrasil::path_inside_root(path.c_str())) return;
    launch.id = stable_id(path.native());
    launch.label = label_for(path.filename().native());
    const auto entry = metadata(launch);
    if (!desktop_bare_identity_available(launch.applications.c_str(), &entry)) return;
    owner = getpid();
    // SDL2 captures these at video initialization. All file creation is deferred
    // until the host has successfully created a visible SDL window.
    for (const char* hint : hints) setenv(hint, launch.id.c_str(), 0);
} catch (...) {
    // Desktop metadata must not block an otherwise valid launch.
}

void linux_desktop_window_opened(const char* video_backend) {
    if (!owner || getpid() != owner || !video_backend ||
        (video_backend != "wayland"sv && video_backend != "x11"sv) ||
        attempted.test_and_set(std::memory_order_relaxed)) return;
    try {
        auto work = std::make_unique<Launch>(launch);
        pthread_attr_t attr;
        if (pthread_attr_init(&attr)) return;
        const bool detached = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0;
        // The worker must inherit a mask that cannot catch guest-directed
        // process signals. Do not block synchronous faults or host aborts.
        sigset_t blocked, saved;
        sigfillset(&blocked);
        for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS, SIGABRT})
            sigdelset(&blocked, sig);
        if (detached && !pthread_sigmask(SIG_BLOCK, &blocked, &saved)) {
            pthread_t worker;
            auto* data = work.release();
            if (pthread_create(&worker, &attr, [](void* raw) -> void* {
                std::unique_ptr<Launch> job(static_cast<Launch*>(raw));
                const auto entry = metadata(*job);
                // One best-effort registration, outside SDL and the frame path,
                // no child process and no guest-memory or cgroup changes.
                bifrost_desktop_publish_v1(job->applications.c_str(), &entry);
                return nullptr;
            }, data)) delete data;
            if (pthread_sigmask(SIG_SETMASK, &saved, nullptr)) std::terminate();
        }
        pthread_attr_destroy(&attr);
    } catch (...) {
        // A missing label must not keep an otherwise working app from opening.
    }
}

} // namespace arm64emu
