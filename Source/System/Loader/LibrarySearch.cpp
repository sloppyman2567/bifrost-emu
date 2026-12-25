// LibrarySearch.cpp — the guest ld.so's library directories, and a walk over DT_NEEDED that finds what is missing.
#include "System/Loader/LibrarySearch.hpp"
#include "System/VFS/VFS.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <elf.h>
#include <fcntl.h>
#include <set>
#include <sstream>
#include <unistd.h>

namespace arm64emu {
namespace {

void split_paths(const std::string& list, std::vector<std::string>& out) {
    std::stringstream stream(list);
    for (std::string dir; std::getline(stream, dir, ':');)
        if (!dir.empty()) out.push_back(dir);
}

struct ElfNeeds {
    bool valid = false;
    std::string interpreter, soname, rpath, runpath;
    std::vector<std::string> needed;
};

// Reads only the headers, the dynamic section and its strings. The file is untrusted: every range is checked by the read itself.
class ElfFile {
public:
    explicit ElfFile(const std::string& path)
        : fd_(yggdrasil::Yggdrasil::open_host_fd(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) {}
    ~ElfFile() { if (fd_ >= 0) ::close(fd_); }
    ElfFile(const ElfFile&) = delete;
    ElfFile& operator=(const ElfFile&) = delete;

    bool header(Elf64_Ehdr& ehdr) const {
        return read(0, &ehdr, sizeof ehdr) && !std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) &&
               ehdr.e_ident[EI_CLASS] == ELFCLASS64 && ehdr.e_ident[EI_DATA] == ELFDATA2LSB && ehdr.e_machine == EM_AARCH64;
    }
    ElfNeeds needs() const {
        ElfNeeds out;
        Elf64_Ehdr ehdr;
        if (!header(ehdr) || ehdr.e_phentsize != sizeof(Elf64_Phdr)) return out;
        std::vector<Elf64_Phdr> segments(ehdr.e_phnum);
        if (segments.empty() || !read(ehdr.e_phoff, segments.data(), segments.size() * sizeof(Elf64_Phdr))) return out;
        out.valid = true;
        std::vector<Elf64_Dyn> dynamic;
        for (const Elf64_Phdr& segment : segments) {
            if (segment.p_type == PT_INTERP) out.interpreter = text(segment.p_offset);
            if (segment.p_type != PT_DYNAMIC || segment.p_filesz > kMaxDynamic) continue;
            dynamic.resize(segment.p_filesz / sizeof(Elf64_Dyn));
            if (!read(segment.p_offset, dynamic.data(), dynamic.size() * sizeof(Elf64_Dyn))) dynamic.clear();
        }
        uint64_t strings = 0;
        for (const Elf64_Dyn& entry : dynamic) {
            if (entry.d_tag == DT_NULL) break;
            if (entry.d_tag != DT_STRTAB) continue;
            for (const Elf64_Phdr& segment : segments)
                if (segment.p_type == PT_LOAD && entry.d_un.d_ptr >= segment.p_vaddr &&
                    entry.d_un.d_ptr - segment.p_vaddr < segment.p_filesz)
                    strings = segment.p_offset + (entry.d_un.d_ptr - segment.p_vaddr);
        }
        if (!strings) return out;
        for (const Elf64_Dyn& entry : dynamic) {
            if (entry.d_tag == DT_NULL) break;
            if (entry.d_tag == DT_NEEDED) out.needed.push_back(text(strings + entry.d_un.d_val));
            if (entry.d_tag == DT_SONAME) out.soname = text(strings + entry.d_un.d_val);
            if (entry.d_tag == DT_RPATH) out.rpath = text(strings + entry.d_un.d_val);
            if (entry.d_tag == DT_RUNPATH) out.runpath = text(strings + entry.d_un.d_val);
        }
        return out;
    }

private:
    static constexpr uint64_t kMaxDynamic = 1 << 20;
    bool read(uint64_t offset, void* out, size_t size) const {
        return fd_ >= 0 && offset <= INT64_MAX && ::pread(fd_, out, size, static_cast<off_t>(offset)) == static_cast<ssize_t>(size);
    }
    std::string text(uint64_t offset) const {
        char buf[4096];
        const ssize_t n = fd_ >= 0 && offset <= INT64_MAX ? ::pread(fd_, buf, sizeof buf, static_cast<off_t>(offset)) : -1;
        return n > 0 ? std::string(buf, ::strnlen(buf, static_cast<size_t>(n))) : std::string();
    }
    int fd_;
};

// The directories of a DT_RPATH or DT_RUNPATH, with $ORIGIN as the directory of the file that has it.
void add_run_paths(std::string list, const std::string& file, std::vector<std::string>& out) {
    const size_t slash = file.rfind('/');
    const std::string origin = slash == std::string::npos ? "." : slash ? file.substr(0, slash) : "/";
    for (const char* token : {"${ORIGIN}", "$ORIGIN"})
        for (size_t at = 0; (at = list.find(token, at)) != std::string::npos; at += origin.size())
            list.replace(at, std::strlen(token), origin);
    split_paths(list, out);
}

// musl's loader is its libc, and answers these names itself.
bool in_musl_libc(const std::string& name) {
    for (const char* part : {"libc.", "libpthread.", "librt.", "libm.", "libdl.", "libutil.", "libxnet."})
        if (name.rfind(part, 0) == 0) return true;
    return false;
}

}  // namespace

std::vector<std::string> guest_library_dirs() {
    std::vector<std::string> dirs;
    if (const char* list = getenv("LD_LIBRARY_PATH")) split_paths(list, dirs);
    for (const char* dir : {"/lib64", "/usr/lib64", "/lib", "/usr/lib", "/usr/lib/aarch64-linux-gnu"}) dirs.push_back(dir);
    const int fd = yggdrasil::Yggdrasil::open_host_fd("/etc/ld.so.conf", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return dirs;
    FILE* conf = fdopen(fd, "r");
    if (!conf) { ::close(fd); return dirs; }
    char line[4096];
    while (fgets(line, sizeof line, conf)) {
        std::string text(line);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (!text.empty() && text[0] == '/') dirs.push_back(text);
    }
    fclose(conf);
    return dirs;
}

bool is_guest_library(const std::string& path) {
    Elf64_Ehdr ehdr;
    return ElfFile(path).header(ehdr);
}

MissingLibraries find_missing_libraries(const std::string& program, const std::function<bool(const std::string&)>& host_backed) {
    MissingLibraries out;
    const ElfNeeds main = ElfFile(program).needs();
    out.dynamic = !main.interpreter.empty();
    out.musl = main.interpreter.find("ld-musl") != std::string::npos;
    if (!out.dynamic) return out;
    const std::vector<std::string> system = guest_library_dirs();
    // ld.so matches a needed name against what it has loaded before it searches, by file name and DT_SONAME.
    std::set<std::string> known;
    struct Object { std::string path; ElfNeeds elf; };
    std::deque<Object> queue{{program, main}};
    while (!queue.empty()) {
        const Object object = std::move(queue.front());
        queue.pop_front();
        std::vector<std::string> dirs;
        if (!object.elf.runpath.empty()) {
            add_run_paths(object.elf.runpath, object.path, dirs);
        } else {
            add_run_paths(object.elf.rpath, object.path, dirs);
            if (main.runpath.empty()) add_run_paths(main.rpath, program, dirs);
        }
        dirs.insert(dirs.end(), system.begin(), system.end());
        for (const std::string& name : object.elf.needed) {
            if (name.empty() || !known.insert(name).second || (out.musl && in_musl_libc(name))) continue;
            std::string found;
            if (name.find('/') != std::string::npos) {
                if (is_guest_library(name)) found = name;
            } else {
                for (const std::string& dir : dirs)
                    if (is_guest_library(dir + "/" + name)) { found = dir + "/" + name; break; }
            }
            if (found.empty()) {
                if (!host_backed(name)) out.names.push_back(name);
                continue;
            }
            Object next{found, ElfFile(found).needs()};
            if (!next.elf.soname.empty()) known.insert(next.elf.soname);
            queue.push_back(std::move(next));
        }
    }
    return out;
}

}  // namespace arm64emu
