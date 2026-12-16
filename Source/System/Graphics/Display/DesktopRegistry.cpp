#include "DesktopRegistry.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace std::literals;
constexpr size_t max_entry = 65536;
constexpr auto bare_prefix = "org.bifrostemu.Bare.p"sv;

struct Fd {
    explicit Fd(int fd) : fd(fd) {}
    ~Fd() { if (fd >= 0) close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int fd;
};
constexpr int dir_flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY;

std::string_view view(const char* value) {
    return value ? value : "";
}

bool letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool alnum(char c) {
    return letter(c) || (c >= '0' && c <= '9');
}

bool explicit_id(std::string_view id) {
    // Same dotted grammar and escaped systemd length as bifrost-app. User
    // IDs can start a component with '_', but never with a digit or hyphen.
    if (id.size() > 200) return false;
    size_t unit_bytes = 0;
    bool first = true, dotted = false;
    for (char c : id) {
        if (first) {
            if (!letter(c) && c != '_') return false;
            first = false;
        } else if (c == '.') {
            first = dotted = true;
        } else if (!alnum(c) && c != '_' && c != '-') {
            return false;
        }
        unit_bytes += c == '-' ? 4 : 1;
    }
    return dotted && !first && unit_bytes <= 200;
}

bool android_package_id(std::string_view package) {
    // The original desktop adapter permits a digit or '_' at the start of
    // non-first package components. Do not apply the Linux CLI's grammar here.
    if (package.empty() || package.size() > 240 || !letter(package.front())) return false;
    bool dotted = false, first = true;
    for (char c : package) {
        if (c == '.') {
            if (first) return false;
            first = dotted = true;
        } else if (alnum(c) || c == '_') {
            first = false;
        } else return false;
    }
    return dotted && !first;
}

std::string escape(std::string_view value) {
    std::string result;
    for (unsigned char c : value) {
        if (c == '\\') result.push_back('\\');
        result.push_back(c < 32 || c == 127 ? ' ' : static_cast<char>(c));
    }
    return result;
}

bool bare_id(std::string_view value) {
    if (!value.starts_with(bare_prefix) || value.size() != bare_prefix.size() + 32) return false;
    value.remove_prefix(bare_prefix.size());
    return std::ranges::all_of(value, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

struct Rendered {
    std::string id, text, package, state;
};

Rendered render(const BifrostDesktopEntryV1* fields) {
    if (!fields) return {};
    auto id = view(fields->id);
    const auto package = view(fields->android_package), state = view(fields->android_state);
    if (!package.empty() || !state.empty()) {
        if (!android_package_id(package) || state.empty() || id != "asgard-" + std::string(package))
            return {};
    } else if (!explicit_id(id)) return {};
    for (const char* field : {fields->name, fields->exec, fields->icon, fields->comment,
                             fields->categories, fields->android_package, fields->android_state})
        if (view(field).size() > 8192) return {};
    const auto command = view(fields->exec);
    if (command.empty() || command.find_first_of("\r\n") != command.npos) return {};
    Rendered result;
    result.id = id;
    auto& text = result.text;
    text = "[Desktop Entry]\nType=Application\nVersion=1.5\nName=" + escape(view(fields->name)) + "\n";
    if (!view(fields->comment).empty()) text += "Comment=" + escape(fields->comment) + "\n";
    text += "Exec=";
    text += command;
    text += "\nTerminal=false\n";
    if (!view(fields->categories).empty()) text += "Categories=" + escape(fields->categories) + "\n";
    text += "StartupWMClass=" + result.id + "\n";
    if (!fields->visible) text += "NoDisplay=true\n";
    if (!view(fields->icon).empty()) text += "Icon=" + escape(fields->icon) + "\n";
    if (!package.empty()) {
        result.package = "X-Asgard-Package=" + escape(package);
        result.state = "X-Asgard-State=" + escape(state);
        text += result.package + "\n" + result.state + "\n";
    } else if (bare_id(id)) {
        text += "X-Bifrost-BareIdentity=1\n";
    }
    if (text.size() > max_entry) return {};
    return result;
}

bool owns_dir(int fd) {
    struct stat status;
    return fd >= 0 && !fstat(fd, &status) && S_ISDIR(status.st_mode) &&
           status.st_uid == geteuid() && !(status.st_mode & (S_IWGRP | S_IWOTH));
}

enum class Entry { Missing, Identical, Owned, Foreign };

Entry status(int dir, const std::string& name, const Rendered& record) {
    Fd file(openat(dir, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.fd < 0) return errno == ENOENT ? Entry::Missing : Entry::Foreign;
    struct stat st;
    if (fstat(file.fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || st.st_size > static_cast<off_t>(max_entry) ||
        (record.package.empty() && st.st_uid != geteuid())) return Entry::Foreign;
    std::string text(static_cast<size_t>(st.st_size) + 1, '\0');
    ssize_t n = read(file.fd, text.data(), text.size());
    if (n != st.st_size) return Entry::Foreign;
    text.resize(n);
    if (text == record.text) return Entry::Identical;
    if (record.package.empty()) return Entry::Foreign;
    bool package = false, state = false;
    for (auto pending = std::string_view(text); !pending.empty();) {
        auto end = pending.find('\n');
        auto line = pending.substr(0, end);
        if (line.ends_with('\r')) line.remove_suffix(1);
        package |= (line == record.package);
        state |= (line == record.state);
        pending.remove_prefix(end == pending.npos ? pending.size() : end + 1);
    }
    return package && state ? Entry::Owned : Entry::Foreign;
}

bool below_bare_limit(int dir) {
    int fd = openat(dir, ".", dir_flags);
    if (fd < 0) return false;
    DIR* stream = fdopendir(fd);
    if (!stream) { close(fd); return false; }
    unsigned count = 0, visited = 0;
    bool ok = true;
    for (;;) {
        errno = 0;
        auto* entry = readdir(stream);
        if (!entry) { ok = !errno; break; }
        auto name = std::string_view(entry->d_name);
        if (++visited > 4096 ||
            (name.ends_with(".desktop") && bare_id(name.substr(0, name.size() - 8)) && ++count >= 128)) {
            ok = false;
            break;
        }
    }
    closedir(stream);
    return ok;
}

int write_record(int dir, const Rendered& record) {
    auto name = record.id + ".desktop";
    auto existing = status(dir, name, record);
    if (existing == Entry::Identical) return 1;
    if (existing == Entry::Foreign) return 0;
    const bool bare = record.package.empty();
    if (bare && !below_bare_limit(dir)) return 0;
    static std::atomic_uint64_t serial{0};
    auto temp = ".bifrost-desktop-" + std::to_string(getpid()) + "-" +
                std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
    Fd out(openat(dir, temp.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (out.fd < 0) return -errno;
    struct Temp {
        int dir;
        const std::string& name;
        ~Temp() { unlinkat(dir, name.c_str(), 0); }
    } cleanup{dir, temp};
    for (auto remainder = std::string_view(record.text); !remainder.empty();) {
        ssize_t n = write(out.fd, remainder.data(), remainder.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -errno : -EIO;
        remainder.remove_prefix(static_cast<size_t>(n));
    }
    if (bare) {
        if (!linkat(dir, temp.c_str(), dir, name.c_str(), 0)) return 1;
        return errno == EEXIST ? int(status(dir, name, record) == Entry::Identical) : -errno;
    }
    // Preserve Asgard's atomic updates, but re-check the ownership markers
    // just before replacing; a concurrent manual entry is left alone.
    existing = status(dir, name, record);
    if (existing == Entry::Identical) return 1;
    if (existing == Entry::Foreign) return 0;
    return renameat(dir, temp.c_str(), dir, name.c_str()) ? -errno : 1;
}

int open_bare_root(std::string_view path, const Rendered& record, const BifrostDesktopEntryV1* fields) {
    if (!bare_id(record.id) || fields->visible || view(fields->exec) != "/usr/bin/false" ||
        geteuid() == 0 || getuid() != geteuid() || getgid() != getegid() ||
        !path.starts_with('/') || !path.ends_with("/applications")) return -1;
    auto parent = std::string(path.substr(0, path.size() - "/applications"sv.size()));
    return open(parent.c_str(), dir_flags | O_NOFOLLOW);
}

int publish(const char* location, const BifrostDesktopEntryV1* fields) {
    auto path = view(location);
    if (!path.starts_with('/')) return -EINVAL;
    const auto record = render(fields);
    if (record.text.empty()) return -EINVAL;
    if (!record.package.empty()) {
        Fd dir(open(location, dir_flags));
        return dir.fd < 0 ? -errno : write_record(dir.fd, record);
    }
    Fd root(open_bare_root(path, record, fields));
    if (!owns_dir(root.fd)) return -EPERM;
    if (mkdirat(root.fd, "applications", 0755) && errno != EEXIST) return -errno;
    Fd dir(openat(root.fd, "applications", dir_flags | O_NOFOLLOW));
    return owns_dir(dir.fd) ? write_record(dir.fd, record) : -EPERM;
}
} // namespace

extern "C" __attribute__((visibility("default"))) int
bifrost_desktop_render_v1(const BifrostDesktopEntryV1* entry, char* output, size_t capacity) {
    try {
        auto text = render(entry).text;
        if (text.empty()) return -EINVAL;
        if (output && capacity > text.size()) std::memcpy(output, text.c_str(), text.size() + 1);
        return static_cast<int>(text.size());
    } catch (...) {
        return -ENOMEM;
    }
}

extern "C" __attribute__((visibility("default"))) int
bifrost_desktop_publish_v1(const char* applications, const BifrostDesktopEntryV1* entry) {
    try { return publish(applications, entry); }
    catch (...) { return -ENOMEM; }
}

bool desktop_bare_identity_available(const char* applications, const BifrostDesktopEntryV1* entry) {
    try {
        const auto record = render(entry);
        if (record.text.empty() || !record.package.empty()) return false;
        Fd root(open_bare_root(view(applications), record, entry));
        if (!owns_dir(root.fd)) return false;
        Fd dir(openat(root.fd, "applications", dir_flags | O_NOFOLLOW));
        if (dir.fd < 0) return errno == ENOENT;
        return owns_dir(dir.fd) && status(dir.fd, record.id + ".desktop", record) != Entry::Foreign;
    } catch (...) {
        return false;
    }
}
