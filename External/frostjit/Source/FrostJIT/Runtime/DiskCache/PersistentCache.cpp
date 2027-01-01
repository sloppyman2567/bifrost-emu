// PersistentCache.cpp — storage of the experimental cross-launch JIT cache.
//
// <cache>/<app>/<fingerprint>/main.bin holds compacted records followed by a
// key-sorted index that lookups binary-search in place; the record found, and
// those after it that next() is asked for, are read with pread, never mapped (fault-around would keep 64 KiB around every
// read resident in the process and its fork children). Each process appends
// what it records (and batched touches of records it used) to its own
// seg-<pid>-<n>.bin, holding a shared flock on it while it lives. A starting
// process reads only the segments' index records, or a whole segment when its
// process died while writing; once they reach kCompactBytes or an
// eighth of main.bin it merges the ones no process holds (a process locks
// its segment before writing the header) into a new main.bin
// in the background (one compactor at a time: an exclusive flock on `lock`).
// Merging keeps the newest record per code location and evicts by
// generation (the last compaction that saw a record used) to stay within the
// application's budget; directories of other fingerprints (older builds) are
// removed first, when a process opens the cache and after a merge. Opening
// also cleans up after every other application (clean_up). A process holds a
// shared flock on its directory, which keeps both away from it. Record
// checksums are checked when a record is used (valid) and when it is merged.
// The cache stays off unless its directories belong to the user, are
// writable by nobody else and support flock.
#include "FrostJIT/Runtime/DiskCache/PersistentCache.hpp"
#include "FrostJIT/Runtime/DiskCache/CacheRecorder.hpp"
#include "System/Core/TranslationTimes.hpp"
#include <algorithm>
#include <array>
#include <nmmintrin.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
namespace arm64emu {
namespace {
struct CacheFileHeader {
    static constexpr uint32_t kMagic = 0x31434a42;  // "BJC1"
    static constexpr uint32_t kVersion = 8;  // packed records, no self-loops, shared stubs
    uint32_t magic, version;
    uint64_t fingerprint_hi, fingerprint_lo;
    uint32_t generation, build;  // build: PersistentCache::build_, 0 from Bifrost 2.2.3 and older
    uint64_t index_offset, index_count;  // main.bin only
};
static_assert(sizeof(CacheFileHeader) == 48);
struct TouchEntry { uint64_t file_key, file_offset; uint8_t mt, pad[7]; };
static_assert(sizeof(TouchEntry) == 24);
// The last bytes of an index record, and of a segment whose last write was completed.
struct IndexTrailer { uint64_t record_offset, previous; uint32_t magic, count; };
static_assert(sizeof(IndexTrailer) == 24);
constexpr uint32_t kIndexTrailerMagic = 0x31584a42;  // "BJX1"
constexpr uint64_t kCompactBytes = 4ull << 20;

std::mutex g_open_mu;
PersistentCache* g_cache = nullptr;
bool g_open_failed = false;
uint64_t g_fp_hi = 0, g_fp_lo = 0;
std::mutex g_io_mu;  // serializes segment writes; held across fork
// A segment smaller than its header may be one a process has just created
// and not yet locked; only one this old is abandoned.
constexpr int64_t kAbandonedSegmentNs = 60ll * 1000000000;

std::string sanitize(const std::string& name) {
    std::string out;
    for (char c : name) out += (isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') ? c : '_';
    if (out.size() > 96) out.resize(96);
    return out.empty() ? std::string("app") : out;
}
bool make_dirs(const std::string& path) {
    for (size_t at = 1; at <= path.size(); ++at) {
        if (at != path.size() && path[at] != '/') continue;
        const std::string part = path.substr(0, at);
        if (mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) return false;
    }
    return true;
}
bool write_all(int fd, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (size) {
        const ssize_t n = ::write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n; size -= static_cast<size_t>(n);
    }
    return true;
}
uint64_t tree_bytes(const std::string& path) {
    DIR* dir = opendir(path.c_str());
    if (!dir) return 0;
    uint64_t total = 0;
    while (dirent* e = readdir(dir)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        const std::string child = path + "/" + e->d_name;
        struct stat st{};
        if (lstat(child.c_str(), &st) != 0) continue;
        total += S_ISDIR(st.st_mode) ? tree_bytes(child) : static_cast<uint64_t>(st.st_size);
    }
    closedir(dir);
    return total;
}
// The cache holds code this process executes, so every directory on the way
// to it must be the user's own and writable by nobody else. A symlinked base
// (a cache on another disk) is judged by the directory it names.
bool private_dir(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
           !(st.st_mode & (S_IWGRP | S_IWOTH));
}
bool header_matches(const uint8_t* data, size_t size, uint64_t fp_hi, uint64_t fp_lo) {
    if (size < sizeof(CacheFileHeader)) return false;
    const auto* h = reinterpret_cast<const CacheFileHeader*>(data);
    return h->magic == CacheFileHeader::kMagic && h->version == CacheFileHeader::kVersion &&
           h->fingerprint_hi == fp_hi && h->fingerprint_lo == fp_lo;
}
// Records in [begin, end) of a mapped file, in order, until the first that
// is malformed (a crash mid-append, a damaged file). `checked` also
// verifies checksums; lookups check them only for records they use.
template <class F> void for_each_record(const uint8_t* data, size_t begin, size_t end, bool checked, F&& visit) {
    size_t at = begin;
    while (at + sizeof(CacheRecordHeader) <= end) {
        const auto* r = reinterpret_cast<const CacheRecordHeader*>(data + at);
        if (r->magic != CacheRecordHeader::kMagic || r->size < sizeof(CacheRecordHeader) || r->size % 8 ||
            r->size > end - at || (checked && !PersistentCache::valid(r)))
            return;
        visit(r);
        at += r->size;
    }
}
struct Mapped {
    const uint8_t* data = nullptr;
    size_t size = 0;
    int fd = -1;
};
Mapped map_readonly(const std::string& path, int lock_mode) {
    Mapped m;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return m;
    if (lock_mode && flock(fd, lock_mode) != 0) { ::close(fd); return m; }
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size < static_cast<off_t>(sizeof(CacheFileHeader))) { ::close(fd); return m; }
    void* p = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) { ::close(fd); return m; }
    m.data = static_cast<const uint8_t*>(p);
    m.size = static_cast<size_t>(st.st_size);
    m.fd = fd;
    return m;
}
// ── Cleanup ───────────────────────────────────────────────────────────
// What all applications may use together, and how long the code of another build is kept after its last use.
constexpr uint64_t kTotalBytes = 8ull << 30, kTotalMaxBytes = 64ull << 30;  // BIFROST_JIT_DISK_CACHE_TOTAL_KB: default and most
constexpr int64_t kOtherBuildSeconds = 7 * 24 * 3600;

bool is_segment(const std::string& name) {
    return name.size() >= 9 && name.compare(0, 4, "seg-") == 0 && name.compare(name.size() - 4, 4, ".bin") == 0;
}
bool is_cache_file(const std::string& name) {
    return name == "main.bin" || name == "main.bin.tmp" || name == "lock" || is_segment(name);
}
bool is_fingerprint(const std::string& name) {
    return name.size() == 32 && name.find_first_not_of("0123456789abcdef") == std::string::npos;
}
std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> names;
    if (DIR* dir = opendir(path.c_str())) {
        while (dirent* e = readdir(dir))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.emplace_back(e->d_name);
        closedir(dir);
    }
    return names;
}
// One <app>/<fingerprint> directory. Every process that opens it sets its time (init). The cache can be placed in any
// directory, so one with a file the cache does not write is somebody else's: neither counted nor deleted.
struct Stored {
    std::string dir;
    int64_t used = 0;
    uint64_t bytes = 0;
};
void add_stored(const std::string& app_dir, std::vector<Stored>& out) {
    for (const std::string& name : list_dir(app_dir)) {
        struct stat st{};
        const std::string dir = app_dir + "/" + name;
        if (!is_fingerprint(name) || lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        const std::vector<std::string> files = list_dir(dir);
        if (!std::all_of(files.begin(), files.end(), is_cache_file)) continue;
        out.push_back({dir, static_cast<int64_t>(st.st_mtim.tv_sec), tree_bytes(dir)});
    }
}
void oldest_first(std::vector<Stored>& stored) {
    std::sort(stored.begin(), stored.end(), [](const Stored& a, const Stored& b) { return a.used < b.used; });
}
// The build that wrote a directory's files; 0 when none says (Bifrost 2.2.3 and older, or nothing recorded yet).
uint32_t build_of(const std::string& dir) {
    for (const std::string& name : list_dir(dir)) {
        if (name != "main.bin" && !is_segment(name)) continue;
        const int fd = ::open((dir + "/" + name).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        CacheFileHeader h{};
        const bool whole = pread(fd, &h, sizeof h, 0) == static_cast<ssize_t>(sizeof h);
        ::close(fd);
        if (whole && h.magic == CacheFileHeader::kMagic && h.build) return h.build;
    }
    return 0;
}
// Deletes a stored directory unless a process uses it: one that has it open holds a shared flock on it (hold_dir), and
// one of Bifrost 2.2.3 or older on the segment it writes.
bool remove_unused(const std::string& path) {
    const int dir = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return false;
    bool unused = flock(dir, LOCK_EX | LOCK_NB) == 0;
    const std::vector<std::string> names = list_dir(path);
    std::vector<int> held{dir};
    for (size_t i = 0; unused && i < names.size(); ++i) {
        const int fd = is_cache_file(names[i])
            ? openat(dir, names[i].c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
        if (fd >= 0) held.push_back(fd);
        unused = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
    }
    if (unused) {
        for (const std::string& name : names) unlinkat(dir, name.c_str(), 0);
        unused = rmdir(path.c_str()) == 0;
        rmdir(path.substr(0, path.find_last_of('/')).c_str());  // the application's, when this was its last
    }
    for (int fd : held) ::close(fd);
    return unused;
}
// Opens a directory, made if it is missing, with a shared flock that keeps remove_unused away. -1: no locking there.
int hold_dir(const std::string& path) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        // Another process may be removing it: wait for that, then make it again.
        const int fd = make_dirs(path) ? ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
        if (fd < 0) continue;
        int locked;
        do locked = flock(fd, LOCK_SH); while (locked != 0 && errno == EINTR);
        struct stat held{}, named{};
        if (locked == 0 && fstat(fd, &held) == 0 && stat(path.c_str(), &named) == 0 && held.st_ino == named.st_ino &&
            held.st_dev == named.st_dev) return fd;
        ::close(fd);
        if (locked != 0) return -1;
    }
    return -1;
}
// Removes the directories of other codegen fingerprints (older builds, other switches),
// oldest first, until the application uses at most `limit` bytes.
void prune_other_fingerprints(const std::string& app_dir, const std::string& own_dir, uint64_t limit) {
    uint64_t total = tree_bytes(app_dir);
    if (total <= limit) return;
    std::vector<Stored> stored;
    add_stored(app_dir, stored);
    oldest_first(stored);
    for (const Stored& s : stored) {
        if (total <= limit) break;
        if (s.dir != own_dir && remove_unused(s.dir)) total -= s.bytes;
    }
}
std::vector<std::pair<int64_t, std::string>> segments_by_age(const std::string& dir_path) {
    std::vector<std::pair<int64_t, std::string>> out;
    if (DIR* dir = opendir(dir_path.c_str())) {
        while (dirent* e = readdir(dir)) {
            const std::string name = e->d_name;
            if (!is_segment(name)) continue;
            struct stat st{};
            if (stat((dir_path + "/" + name).c_str(), &st) == 0)
                out.emplace_back(static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec, name);
        }
        closedir(dir);
    }
    std::sort(out.begin(), out.end());
    return out;
}
} // namespace

PersistentCache::Mode PersistentCache::configured_mode() {
    static const Mode mode = [] {
        const char* v = getenv("BIFROST_JIT_DISK_CACHE");
        if (!v || !*v) return Mode::Off;
        if (!strcmp(v, "verify")) return Mode::Verify;
        if (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false")) return Mode::Off;
        return Mode::On;
    }();
    return mode;
}

// CRC32C covers every byte, including zero in place of the checksum itself.
// This catches disk corruption, not tampering: the private directory is still required.
namespace {
uint32_t crc_portable(uint32_t crc, const uint8_t* data, size_t n) {
    static constexpr auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < t.size(); ++i) {
            uint32_t v = i;
            for (int bit = 0; bit < 8; ++bit) v = (v >> 1) ^ (v & 1 ? 0x82f63b78u : 0);
            t[i] = v;
        }
        return t;
    }();
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 255] ^ (crc >> 8);
    return crc;
}

__attribute__((target("sse4.2")))
uint32_t crc_native(uint32_t crc, const uint8_t* data, size_t n) {
    while (n >= 8) {
        uint64_t word;
        memcpy(&word, data, sizeof word);
        crc = _mm_crc32_u64(crc, word);
        data += 8;
        n -= 8;
    }
    while (n--) crc = _mm_crc32_u8(crc, *data++);
    return crc;
}
}  // namespace

uint32_t PersistentCache::checksum(const uint8_t* record, size_t size) {
    static const auto update = __builtin_cpu_supports("sse4.2") ? crc_native : crc_portable;
    constexpr size_t at = offsetof(CacheRecordHeader, checksum);
    constexpr uint8_t zeros[4]{};
    if (size < at + sizeof zeros) return 0;
    uint32_t crc = update(~0u, record, at);
    crc = update(crc, zeros, sizeof zeros);
    return ~update(crc, record + at + sizeof zeros, size - at - sizeof zeros);
}
bool PersistentCache::valid(const CacheRecordHeader* r) {
    return checksum(reinterpret_cast<const uint8_t*>(r), r->size) == r->checksum;
}

uint64_t PersistentCache::index_key(uint64_t file_key, uint64_t file_offset, bool mt) {
    uint64_t k = file_key ^ (file_offset * 0x9e3779b97f4a7c15ULL) ^ (mt ? 0x5bd1e995ULL : 0);
    k ^= k >> 31; k *= 0xbf58476d1ce4e5b9ULL; k ^= k >> 29;
    return k;
}

PersistentCache* PersistentCache::open(uint64_t fp_hi, uint64_t fp_lo, uint32_t build, const std::string& program) {
    if (configured_mode() == Mode::Off) return nullptr;
    std::lock_guard<std::mutex> lock(g_open_mu);
    if (g_cache) return g_fp_hi == fp_hi && g_fp_lo == fp_lo ? g_cache : nullptr;
    if (g_open_failed) return nullptr;
    auto* cache = new PersistentCache();  // lives with the process (exit flush, forks)
    cache->build_ = build;
    if (!cache->init(fp_hi, fp_lo, program)) {
        delete cache;
        g_open_failed = true;
        return nullptr;
    }
    g_fp_hi = fp_hi; g_fp_lo = fp_lo;
    g_cache = cache;
    std::atexit(flush_all);
    pthread_atfork([] { g_io_mu.lock(); if (g_cache) g_cache->mu_.lock(); },
                   [] { if (g_cache) g_cache->mu_.unlock(); g_io_mu.unlock(); },
                   [] { if (g_cache) { g_cache->mu_.unlock(); after_fork_child(); } g_io_mu.unlock(); });
    return cache;
}

bool PersistentCache::init(uint64_t fp_hi, uint64_t fp_lo, const std::string& program) {
    mode_ = configured_mode();
    fp_hi_ = fp_hi; fp_lo_ = fp_lo;
    std::string base;
    if (const char* d = getenv("BIFROST_JIT_DISK_CACHE_DIR"); d && d[0] == '/') base = d;
    else if (const char* x = getenv("XDG_CACHE_HOME"); x && x[0] == '/') base = std::string(x) + "/bifrost/jit";
    else if (const char* h = getenv("HOME"); h && h[0] == '/') base = std::string(h) + "/.cache/bifrost/jit";
    else return false;
    if (const char* mb = getenv("BIFROST_JIT_DISK_CACHE_MB")) {
        const unsigned long long v = strtoull(mb, nullptr, 10);
        if (v >= 1 && v <= 1u << 20) budget_ = v << 20;
    }
    // Finer than a test fixture's whole recording, which is under 1 MiB.
    if (const char* kb = getenv("BIFROST_JIT_DISK_CACHE_KB")) {
        const unsigned long long v = strtoull(kb, nullptr, 10);
        if (v >= 1 && v <= 1u << 30) budget_ = v << 10;
    }
    total_ = kTotalBytes;
    if (const char* kb = getenv("BIFROST_JIT_DISK_CACHE_TOTAL_KB")) {
        const unsigned long long v = strtoull(kb, nullptr, 10);
        if (v >= 1) total_ = std::min<uint64_t>(v, kTotalMaxBytes >> 10) << 10;
    }
    budget_ = std::min(budget_, total_);
    // The application: the Android package (Asgard sets it for every process
    // of a session), else the guest program's name and a hash of its path.
    std::string app;
    if (const char* a = getenv("BIFROST_JIT_CACHE_APP"); a && *a) app = a;
    else if (!program.empty()) {
        uint32_t h = 2166136261u;
        for (unsigned char c : program) h = (h ^ c) * 16777619u;
        char suffix[16];
        snprintf(suffix, sizeof(suffix), "-%08x", h);
        app = program.substr(program.find_last_of('/') + 1) + suffix;
    } else app = "default";
    app_dir_ = base + "/" + sanitize(app);
    char fp[40];
    snprintf(fp, sizeof(fp), "%016llx%016llx", (unsigned long long)fp_hi, (unsigned long long)fp_lo);
    dir_ = app_dir_ + "/" + fp;
    if (!make_dirs(dir_)) {
        fprintf(stderr, "[JIT] disk cache: cannot create %s: %s\n", dir_.c_str(), strerror(errno));
        return false;
    }
    for (const std::string* path : {&base, &app_dir_, &dir_}) {
        if (private_dir(*path)) continue;
        fprintf(stderr, "[JIT] disk cache: off (%s must be owned by this user and not writable by others)\n",
                path->c_str());
        return false;
    }
    // Segments, merging and the cleanup rely on flock; some network filesystems lack it.
    dir_fd_ = hold_dir(dir_);
    if (dir_fd_ < 0) {
        fprintf(stderr, "[JIT] disk cache: off (no file locking in %s)\n", dir_.c_str());
        return false;
    }
    futimens(dir_fd_, nullptr);  // last used now: reading records changes nothing in the directory
    pid_ = getpid();
    // Other builds' directories go before this process records anything:
    // left until the background merge, they would count against the budget
    // and drop what this run records. Leave a quarter free for a new build.
    prune_other_fingerprints(app_dir_, dir_, budget_ - budget_ / 4);
    clean_up(base);
    usage_base_ = tree_bytes(app_dir_);
    load_index();
    // A process that exits mid-merge wastes it, so only processes that run a
    // while (games, not each command a script starts) merge.
    if (segment_bytes_ >= kCompactBytes || (segment_bytes_ && segment_bytes_ >= main_size_ / 8) ||
        usage_base_ > budget_) {
        const char* delay = getenv("BIFROST_JIT_DISK_CACHE_COMPACT_DELAY");
        const unsigned seconds = delay ? static_cast<unsigned>(strtoul(delay, nullptr, 10)) : 15;
        std::thread([this, seconds] { if (seconds) sleep(seconds); compact(); }).detach();
    }
    return true;
}

// Every application's stored code: what other builds left behind goes a week after its last use, and all of it together
// stays within total_, the longest unused first. Budgets alone don't bound it: an application's own cleanup runs only
// when it starts, and some never start again.
void PersistentCache::clean_up(const std::string& base) {
    const uint64_t limit = total_;
    // One process at a time: a second one would count what the first is deleting and delete more to make up for it.
    const int lock_fd = ::open((base + "/.cleanup").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) return;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) { ::close(lock_fd); return; }
    std::vector<Stored> stored;
    for (const std::string& app : list_dir(base)) {
        struct stat st{};
        const std::string path = base + "/" + app;
        if (lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) add_stored(path, stored);
    }
    oldest_first(stored);
    uint64_t total = 0, own = 0;
    for (const Stored& s : stored) {
        total += s.bytes;
        if (s.dir.compare(0, app_dir_.size() + 1, app_dir_ + "/") == 0) own += s.bytes;
    }
    // Leave this application room to grow to its budget, or a quarter of the limit.
    const uint64_t goal = limit - std::min(limit / 4, budget_ - std::min(budget_, own));
    const int64_t week_ago = static_cast<int64_t>(time(nullptr)) - kOtherBuildSeconds;
    for (const Stored& s : stored) {
        if (s.dir == dir_) continue;
        const bool left_behind = s.used < week_ago && build_of(s.dir) != build_;
        if ((left_behind || total > goal) && remove_unused(s.dir)) {
            total -= s.bytes;
            if (s.dir.compare(0, app_dir_.size() + 1, app_dir_ + "/") == 0) own -= s.bytes;
        }
    }
    // What is in use stays, so there can be less room than the budget. Code already stored is not dropped for that.
    const uint64_t others = total - own;
    budget_ = std::min(budget_, std::max(own, limit > others ? limit - others : 0));
    flock(lock_fd, LOCK_UN);
    ::close(lock_fd);
}

void PersistentCache::load_index() {
    // Opening a cache is serialized by g_open_mu. An fd can be reused
    // across opens; never let a thread retain a read window from a previous one.
    static uint64_t next_input_id = 0;
    input_id_ = ++next_input_id;
    Mapped main = map_readonly(dir_ + "/main.bin", 0);
    if (main.data && header_matches(main.data, main.size, fp_hi_, fp_lo_)) {
        const auto* h = reinterpret_cast<const CacheFileHeader*>(main.data);
        if (h->index_offset >= sizeof(CacheFileHeader) && h->index_offset <= main.size &&
            h->index_offset % alignof(IndexEntry) == 0 &&
            h->index_count <= (main.size - h->index_offset) / sizeof(IndexEntry)) {
            main_ = main.data;
            main_size_ = main.size;
            main_fd_ = main.fd;
            main_index_ = reinterpret_cast<const IndexEntry*>(main.data + h->index_offset);
            main_count_ = h->index_count;
            main_generation_ = h->generation;
        }
    }
    if (main.data && !main_) { munmap(const_cast<uint8_t*>(main.data), main.size); ::close(main.fd); }
    std::vector<std::pair<SegmentEntry, size_t>> entries;  // with arrival order: later wins
    for (const auto& s : segments_by_age(dir_)) {
        Mapped m = map_readonly(dir_ + "/" + s.second, 0);
        if (!m.data) continue;
        if (header_matches(m.data, m.size, fp_hi_, fp_lo_)) {
            const auto file = static_cast<uint32_t>(segment_fds_.size());
            segment_fds_.push_back({m.fd, m.size});  // kept open: records are read with pread
            segment_bytes_ += m.size;
            std::vector<IndexEntry> listed;
            if (!read_segment_index(m.fd, m.size, listed)) {  // a process died while writing
                listed.clear();
                for_each_record(m.data, sizeof(CacheFileHeader), m.size, false, [&](const CacheRecordHeader* r) {
                    if (r->kind == kRecordNative)
                        listed.push_back({index_key(r->file_key, r->file_offset, r->mt != 0),
                                          static_cast<uint64_t>(reinterpret_cast<const uint8_t*>(r) - m.data), r->size, 0});
                });
            }
            for (const IndexEntry& e : listed) entries.push_back({{e.key, file, e.size, e.offset}, entries.size()});
        } else {
            ::close(m.fd);
        }
        munmap(const_cast<uint8_t*>(m.data), m.size);
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.first.key != b.first.key ? a.first.key < b.first.key : a.second < b.second;
    });
    for (size_t i = 0; i < entries.size(); ++i)
        if (i + 1 == entries.size() || entries[i + 1].first.key != entries[i].first.key)
            segment_index_.push_back(entries[i].first);
}

// A segment's native records from its chain of index records, last batch first in the file and oldest first in `out`.
// False: the chain is broken somewhere and the segment has to be read. An entry is a hint: find checks the record.
bool PersistentCache::read_segment_index(int fd, uint64_t size, std::vector<IndexEntry>& out) {
    std::vector<std::vector<IndexEntry>> batches;
    std::vector<uint8_t> record;
    for (uint64_t end = size; end > sizeof(CacheFileHeader);) {
        IndexTrailer t;
        if (end < sizeof(CacheFileHeader) + sizeof(CacheRecordHeader) + sizeof t ||
            pread(fd, &t, sizeof t, static_cast<off_t>(end - sizeof t)) != static_cast<ssize_t>(sizeof t) ||
            t.magic != kIndexTrailerMagic || t.record_offset < sizeof(CacheFileHeader) || t.record_offset >= end ||
            t.previous >= t.record_offset)
            return false;
        const uint64_t bytes = sizeof(CacheRecordHeader) + uint64_t(t.count) * sizeof(IndexEntry) + sizeof t;
        if (bytes != end - t.record_offset) return false;
        record.resize(bytes);
        if (pread(fd, record.data(), bytes, static_cast<off_t>(t.record_offset)) != static_cast<ssize_t>(bytes)) return false;
        const auto* h = reinterpret_cast<const CacheRecordHeader*>(record.data());
        if (h->magic != CacheRecordHeader::kMagic || h->kind != kRecordIndex || h->size != bytes || !valid(h)) return false;
        const auto* e = reinterpret_cast<const IndexEntry*>(h + 1);
        batches.emplace_back(e, e + t.count);
        end = t.previous;
    }
    for (auto batch = batches.rbegin(); batch != batches.rend(); ++batch) out.insert(out.end(), batch->begin(), batch->end());
    return true;
}

// `bytes` bytes at `offset` of a cache file of `size` bytes in the calling thread's buffer, or nullptr. A read takes `ahead` bytes
// if the file has them, for what is asked for next.
static const uint8_t* read_file(uint64_t input_id, int fd, uint64_t offset, uint64_t size, uint32_t bytes, uint32_t ahead) {
    thread_local std::vector<uint8_t> buffer;
    if (fd < 0 || offset < sizeof(CacheFileHeader) || offset % 8 || offset > size ||
        bytes < sizeof(CacheRecordHeader) || bytes % 8 || bytes > size - offset || bytes > (16u << 20))
        return nullptr;
    // The cache keeps each input descriptor open for its lifetime. Read
    // ahead only after adjacent requests, never on a scattered first hit.
    // Cached bytes still undergo every header, checksum and guest check.
    struct Window {
        uint64_t input_id = 0;
        int fd = -1;
        uint64_t start = 0, next = 0;
        size_t length = 0;
    };
    thread_local Window window;
    const bool same = window.input_id == input_id && window.fd == fd;
    const bool adjacent = same && window.next == offset;
    if (!same || offset < window.start || offset + bytes > window.start + window.length) {
        const size_t want = adjacent && bytes < ahead ? std::min<uint64_t>(ahead, size - offset) : bytes;
        window = {};
        if (buffer.size() < want) buffer.resize(want);
        size_t done = 0;
        const TranslationWait reading(TranslationPart::SavedFile);
        while (done < bytes) {
            const ssize_t n = pread(fd, buffer.data() + done, want - done, static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return nullptr;
            done += static_cast<size_t>(n);
        }
        window = {input_id, fd, offset, 0, done};
    }
    window.next = offset + bytes;
    return buffer.data() + (offset - window.start);
}
constexpr uint32_t kReadAhead = 8192, kGroupReadAhead = 32768;
// The record at `offset`, or nullptr when no whole record is there.
// The index length avoids a separate header read. Treat it only as a hint: bound
// the allocation, then check the actual header before exposing any bytes.
static const CacheRecordHeader* read_record(uint64_t input_id, int fd, uint64_t offset, uint64_t size, uint32_t bytes,
                                            uint32_t ahead = kReadAhead) {
    const auto* r = reinterpret_cast<const CacheRecordHeader*>(read_file(input_id, fd, offset, size, bytes, ahead));
    return r && r->magic == CacheRecordHeader::kMagic && r->size == bytes ? r : nullptr;
}

const CacheRecordHeader* PersistentCache::next(Place& place) const {
    while (place.offset < place.end) {
        const uint64_t at = place.offset;
        const auto* h = reinterpret_cast<const CacheRecordHeader*>(
            read_file(input_id_, place.fd, at, place.end, sizeof(CacheRecordHeader), kGroupReadAhead));
        if (!h || h->magic != CacheRecordHeader::kMagic || h->size < sizeof(CacheRecordHeader)) break;
        const uint32_t size = h->size;
        const bool native = h->kind == kRecordNative;
        place.offset = at + size;
        if (!native) continue;
        if (const CacheRecordHeader* r = read_record(input_id_, place.fd, at, place.end, size, kGroupReadAhead)) return r;
        break;
    }
    place = {};
    return nullptr;
}

const CacheRecordHeader* PersistentCache::find(uint64_t file_key, uint64_t file_offset, bool mt, Place* place) const {
    const uint64_t key = index_key(file_key, file_offset, mt);
    const CacheRecordHeader* r = nullptr;
    Place at;
    auto seg = std::lower_bound(segment_index_.begin(), segment_index_.end(), key,
                                [](const SegmentEntry& e, uint64_t k) { return e.key < k; });
    if (seg != segment_index_.end() && seg->key == key) {
        at = {segment_fds_[seg->file].first, seg->offset, segment_fds_[seg->file].second};
        r = read_record(input_id_, at.fd, at.offset, at.end, seg->size);
    } else if (main_count_) {
        const IndexEntry* e = std::lower_bound(main_index_, main_index_ + main_count_, key,
                                               [](const IndexEntry& x, uint64_t k) { return x.key < k; });
        if (e != main_index_ + main_count_ && e->key == key && e->offset >= sizeof(CacheFileHeader)) {
            at = {main_fd_, e->offset, static_cast<uint64_t>(reinterpret_cast<const uint8_t*>(main_index_) - main_)};
            r = read_record(input_id_, at.fd, at.offset, at.end, e->size);
        }
    }
    if (!r || r->file_key != file_key || r->file_offset != file_offset || (r->mt != 0) != mt) return nullptr;
    if (place) *place = {at.fd, at.offset + r->size, at.end};
    return r;
}

void PersistentCache::submit(std::vector<uint8_t> record) {
    if (record.size() < sizeof(CacheRecordHeader) || record.size() % 8) return;
    auto* h = reinterpret_cast<CacheRecordHeader*>(record.data());
    h->magic = CacheRecordHeader::kMagic;
    h->size = static_cast<uint32_t>(record.size());
    h->checksum = 0;
    h->checksum = checksum(record.data(), record.size());
    std::lock_guard<std::mutex> lock(mu_);
    if (would_exceed_budget_locked(record.size())) {
        dropped_over_budget.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    recorded.fetch_add(1, std::memory_order_relaxed);
    recorded_bytes.fetch_add(record.size(), std::memory_order_relaxed);
    pending_index_.push_back({index_key(h->file_key, h->file_offset, h->mt != 0), pending_.size(), h->size, 0});
    pending_.insert(pending_.end(), record.begin(), record.end());
    start_writer_locked();
    if (pending_.size() >= (256u << 10)) wake_.notify_one();
}

// Only records older than main.bin's generation need a touch: everything the
// last compaction kept as recently used already carries it, and a segment's
// records (generation 0) are new to the next one. A record is used
// once per process unless its code is invalidated, so duplicates are rare
// and harmless; no per-process set of used records is kept.
void PersistentCache::note_use(const CacheRecordHeader* used) {
    if (!used->generation || used->generation >= main_generation_) return;
    const auto lock = lock_for_translation<std::unique_lock<std::mutex>>(mu_, TranslationPart::SavedCode);
    TouchEntry t{used->file_key, used->file_offset, used->mt, {}};
    const auto* p = reinterpret_cast<const uint8_t*>(&t);
    pending_touches_.insert(pending_touches_.end(), p, p + sizeof t);
    start_writer_locked();
}

// The segment's header counts too, before the segment exists.
bool PersistentCache::would_exceed_budget_locked(size_t bytes) const {
    const uint64_t header = segment_fd_ < 0 ? sizeof(CacheFileHeader) : 0;
    const uint64_t index = sizeof(CacheRecordHeader) + (pending_index_.size() + 1) * sizeof(IndexEntry) + sizeof(IndexTrailer);
    return usage_base_ + written_ + in_flight_ + header + pending_.size() + bytes + index > budget_;
}

void PersistentCache::append_touches_locked() {
    if (pending_touches_.empty()) return;
    std::vector<uint8_t> record(sizeof(CacheRecordHeader));
    record.insert(record.end(), pending_touches_.begin(), pending_touches_.end());
    pending_touches_.clear();
    auto* h = reinterpret_cast<CacheRecordHeader*>(record.data());
    *h = CacheRecordHeader{};
    h->magic = CacheRecordHeader::kMagic;
    h->kind = kRecordTouch;
    h->size = static_cast<uint32_t>(record.size());
    h->checksum = checksum(record.data(), record.size());
    if (would_exceed_budget_locked(record.size())) return;
    pending_.insert(pending_.end(), record.begin(), record.end());
}

// Ends the batch in pending_ with the list of its native records; the segment is open.
void PersistentCache::append_index_locked() {
    const uint64_t at = segment_size_ + pending_.size();
    const size_t bytes = sizeof(CacheRecordHeader) + pending_index_.size() * sizeof(IndexEntry) + sizeof(IndexTrailer);
    for (IndexEntry& e : pending_index_) e.offset += segment_size_;
    pending_.resize(pending_.size() + bytes);
    auto* h = reinterpret_cast<CacheRecordHeader*>(pending_.data() + pending_.size() - bytes);
    *h = CacheRecordHeader{};
    h->magic = CacheRecordHeader::kMagic;
    h->kind = kRecordIndex;
    h->size = static_cast<uint32_t>(bytes);
    if (!pending_index_.empty()) memcpy(h + 1, pending_index_.data(), pending_index_.size() * sizeof(IndexEntry));
    const IndexTrailer t{at, last_index_, kIndexTrailerMagic, static_cast<uint32_t>(pending_index_.size())};
    memcpy(reinterpret_cast<uint8_t*>(h) + bytes - sizeof t, &t, sizeof t);
    h->checksum = checksum(reinterpret_cast<const uint8_t*>(h), bytes);
    last_index_ = at + bytes;
    pending_index_.clear();
}

void PersistentCache::start_writer_locked() {
    if (writer_started_) return;
    writer_started_ = true;
    stop_ = false;
    writer_ = std::thread([this] { writer_loop(); });
    writer_.detach();  // flush_all writes what is left at exit
}

bool PersistentCache::open_segment_locked() {
    if (segment_fd_ >= 0) return true;
    for (unsigned n = 0; n < 1000; ++n) {
        const std::string path = dir_ + "/seg-" + std::to_string(pid_) + "-" + std::to_string(n) + ".bin";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0) { if (errno == EEXIST) continue; return false; }
        // A live segment: compaction leaves it alone. Locked before its
        // header is written, so a segment with a header is never unlocked.
        if (flock(fd, LOCK_SH) != 0) { ::close(fd); unlink(path.c_str()); return false; }
        CacheFileHeader h{CacheFileHeader::kMagic, CacheFileHeader::kVersion, fp_hi_, fp_lo_, 0, build_, 0, 0};
        if (!write_all(fd, &h, sizeof h)) { ::close(fd); unlink(path.c_str()); return false; }
        segment_fd_ = fd;
        segment_size_ = sizeof h;
        last_index_ = 0;
        written_ += sizeof h;
        return true;
    }
    return false;
}

void PersistentCache::writer_loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            wake_.wait_for(lock, std::chrono::seconds(2), [this] { return stop_ || pending_.size() >= (256u << 10); });
            if (stop_) return;
        }
        flush();
    }
}

void PersistentCache::flush() {
    std::lock_guard<std::mutex> io(g_io_mu);
    std::vector<uint8_t> batch;
    {
        std::lock_guard<std::mutex> lock(mu_);
        append_touches_locked();
        if (pending_.empty()) return;
        if (!open_segment_locked()) { pending_.clear(); pending_index_.clear(); return; }
        append_index_locked();
        batch.swap(pending_);
        in_flight_ = batch.size();
    }
    const bool written = write_all(segment_fd_, batch.data(), batch.size());
    std::lock_guard<std::mutex> lock(mu_);
    in_flight_ = 0;
    if (written) {
        written_ += batch.size();
        segment_size_ += batch.size();
    } else {  // a partial write: its end is unknown, so what follows goes to a new segment
        ::close(segment_fd_);
        segment_fd_ = -1;
    }
}

void PersistentCache::flush_all() {
    CacheRecorder::finish();
    if (g_cache) g_cache->flush();
}

// The child has no writer thread and must not append to the parent's
// segment: it opens its own if it records anything (after exec, typically).
void PersistentCache::after_fork_child() {
    PersistentCache* c = g_cache;
    if (c->segment_fd_ >= 0) ::close(c->segment_fd_);
    c->segment_fd_ = -1;
    c->pending_.clear();
    c->pending_index_.clear();
    c->pending_touches_.clear();
    c->usage_base_ += c->written_ + c->in_flight_;  // the parent's segment is on disk, or will be
    c->written_ = c->in_flight_ = 0;
    c->writer_started_ = false;
    c->pid_ = getpid();
}

void PersistentCache::compact() {
    const int lock_fd = ::open((dir_ + "/lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) return;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) { ::close(lock_fd); return; }
    struct Source { Mapped file; std::string path; bool main; };
    std::vector<Source> sources;
    if (Mapped m = map_readonly(dir_ + "/main.bin", 0); m.data) sources.push_back({m, dir_ + "/main.bin", true});
    for (const auto& s : segments_by_age(dir_)) {
        const std::string path = dir_ + "/" + s.second;
        // A segment that a live process holds is still growing.
        Mapped m = map_readonly(path, LOCK_EX | LOCK_NB);
        if (m.data) { sources.push_back({m, path, false}); continue; }
        struct stat st{};
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 && fstat(fd, &st) == 0 &&
            st.st_size < static_cast<off_t>(sizeof(CacheFileHeader)) &&
            now - (static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec) > kAbandonedSegmentNs)
            unlink(path.c_str());  // empty and abandoned
        if (fd >= 0) ::close(fd);
    }
    uint32_t generation = 0;
    bool merged_segment = false;
    for (const auto& s : sources) {
        if (!header_matches(s.file.data, s.file.size, fp_hi_, fp_lo_)) continue;
        if (s.main) generation = reinterpret_cast<const CacheFileHeader*>(s.file.data)->generation;
        else merged_segment = true;
    }
    uint64_t usage;
    {
        std::lock_guard<std::mutex> lock(mu_);
        usage = usage_base_ + written_;
    }
    if (merged_segment || usage > budget_) {
        const uint32_t next = generation + 1;
        struct Kept { const CacheRecordHeader* record; uint32_t generation; uint64_t sequence; };
        uint64_t sequence = 0;
        std::unordered_map<uint64_t, Kept> newest;
        std::unordered_set<uint64_t> touched;
        for (const auto& s : sources) {
            if (!header_matches(s.file.data, s.file.size, fp_hi_, fp_lo_)) continue;
            const auto* h = reinterpret_cast<const CacheFileHeader*>(s.file.data);
            const size_t end = s.main && h->index_offset >= sizeof *h && h->index_offset <= s.file.size
                ? h->index_offset : s.file.size;
            for_each_record(s.file.data, sizeof(CacheFileHeader), end, true, [&](const CacheRecordHeader* r) {
                if (r->kind == kRecordTouch) {
                    const size_t n = (r->size - sizeof *r) / sizeof(TouchEntry);
                    const auto* t = reinterpret_cast<const TouchEntry*>(r + 1);
                    for (size_t i = 0; i < n; ++i) touched.insert(index_key(t[i].file_key, t[i].file_offset, t[i].mt != 0));
                    return;
                }
                if (r->kind != kRecordNative) return;
                newest[index_key(r->file_key, r->file_offset, r->mt != 0)] = Kept{r, s.main ? r->generation : next, sequence++};
            });
        }
        std::vector<std::pair<uint64_t, Kept>> order(newest.begin(), newest.end());
        for (auto& item : order) {
            if (touched.count(item.first)) item.second.generation = next;
        }
        // Keep equal-age records in recording order for sequential reuse.
        // Only the lookup index needs to be sorted by hash.
        std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
            return a.second.generation != b.second.generation ? a.second.generation > b.second.generation
                                                              : a.second.sequence < b.second.sequence;
        });
        // Don't evict a quarter of a stable working set just to recompile
        // it after each merge. Reserve a sixteenth for new writes. Grow that
        // reserve by the excess when over budget, up to a quarter, so one
        // extra record never causes a sudden mass eviction.
        uint64_t total = sizeof(CacheFileHeader);
        for (const auto& item : order) total += item.second.record->size + sizeof(IndexEntry);
        const uint64_t excess = total > budget_ ? total - budget_ : 0;
        const uint64_t keep_bytes = budget_ - std::min(budget_ / 4, budget_ / 16 + excess);
        const std::string tmp = dir_ + "/main.bin.tmp";
        const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        bool ok = out >= 0;
        std::vector<IndexEntry> index;
        if (ok) {
            CacheFileHeader h{CacheFileHeader::kMagic, CacheFileHeader::kVersion, fp_hi_, fp_lo_, next, build_, 0, 0};
            ok = write_all(out, &h, sizeof h);
            uint64_t at = sizeof h;
            // Merge writes go through a bounded batch, just like the segment writer.
            // Keep record order and offsets identical without issuing one write per block.
            constexpr size_t kBatchBytes = 256u << 10;
            std::vector<uint8_t> batch;
            batch.reserve(kBatchBytes);
            for (const auto& item : order) {
                const CacheRecordHeader* r = item.second.record;
                if (!ok || at + r->size + (index.size() + 1) * sizeof(IndexEntry) > keep_bytes) break;
                if (!batch.empty() && r->size > kBatchBytes - batch.size()) {
                    ok = write_all(out, batch.data(), batch.size());
                    batch.clear();
                    if (!ok) break;
                }
                const size_t begin = batch.size();
                const auto* bytes = reinterpret_cast<const uint8_t*>(r);
                batch.insert(batch.end(), bytes, bytes + r->size);
                auto* w = reinterpret_cast<CacheRecordHeader*>(batch.data() + begin);
                w->generation = item.second.generation;
                w->checksum = 0;
                w->checksum = checksum(batch.data() + begin, r->size);
                if (batch.size() >= kBatchBytes) {
                    ok = write_all(out, batch.data(), batch.size());
                    batch.clear();
                }
                index.push_back({item.first, at, r->size, 0});
                at += r->size;
            }
            ok = ok && (batch.empty() || write_all(out, batch.data(), batch.size()));
            std::sort(index.begin(), index.end(), [](const IndexEntry& a, const IndexEntry& b) { return a.key < b.key; });
            h.index_offset = at;
            h.index_count = index.size();
            ok = ok && write_all(out, index.data(), index.size() * sizeof(IndexEntry)) &&
                 pwrite(out, &h, sizeof h, 0) == static_cast<ssize_t>(sizeof h) && fsync(out) == 0;
            ::close(out);
        }
        if (ok && rename(tmp.c_str(), (dir_ + "/main.bin").c_str()) == 0) {
            for (const auto& s : sources) if (!s.main) unlink(s.path.c_str());
        } else {
            unlink(tmp.c_str());
        }
    }
    for (const auto& s : sources) { munmap(const_cast<uint8_t*>(s.file.data), s.file.size); ::close(s.file.fd); }
    prune_other_fingerprints(app_dir_, dir_, budget_);
    // What is on disk now, less this process's own segment, which written_ counts.
    {
        const uint64_t on_disk = tree_bytes(app_dir_);
        std::lock_guard<std::mutex> lock(mu_);
        usage_base_ = on_disk > written_ ? on_disk - written_ : 0;
    }
    flock(lock_fd, LOCK_UN);
    ::close(lock_fd);
}

void PersistentCache::dump_stats() const {
    static const char* const kinds[kFailureKinds] = {"capture", "span", "bias", "shape", "field", "host-address",
                                                     "bytes", "edges", "faults", "deps", "entry", "other"};
    std::string why;
    for (int i = 0; i < kFailureKinds; ++i)
        if (const uint64_t n = unrecordable_by[i].load(std::memory_order_relaxed))
            why += std::string(why.empty() ? "" : " ") + kinds[i] + "=" + std::to_string(n);
    if (!why.empty()) fprintf(stderr, "[JIT] disk cache unrecordable: %s\n", why.c_str());
    // How much of the cache files this process holds resident: the Rss of main.bin's mapping (the index; records are
    // read, not mapped) in /proc/self/smaps. mincore would report the page cache instead.
    uint64_t mapped = main_ ? main_size_ : 0, resident = 0;
    if (FILE* smaps = fopen("/proc/self/smaps", "re")) {
        char line[512];
        bool ours = false;
        while (fgets(line, sizeof line, smaps)) {
            unsigned long long start = 0, end = 0;
            if (sscanf(line, "%llx-%llx ", &start, &end) == 2) {  // a mapping's header; fields are "Name: value"
                ours = main_ && reinterpret_cast<uintptr_t>(main_) == start;
            } else if (ours && !strncmp(line, "Rss:", 4)) {
                resident += strtoull(line + 4, nullptr, 10) << 10;
            }
        }
        fclose(smaps);
    }
    fprintf(stderr, "[JIT] disk cache files: mapped=%.1f MiB resident=%.1f MiB\n",
            double(mapped) / (1024.0 * 1024.0), double(resident) / (1024.0 * 1024.0));
    fprintf(stderr, "[JIT] disk cache: hits=%llu ahead=%llu misses=%llu rejected=%llu recorded=%llu (%.1f MiB) "
                    "unrecordable=%llu verify_mismatches=%llu verify_other_shape=%llu over_budget=%llu "
                    "typed=%llu typed_mismatches=%llu indexed=%zu+%zu dir=%s\n",
            (unsigned long long)hits.load(), (unsigned long long)ahead.load(), (unsigned long long)misses.load(),
            (unsigned long long)rejected.load(), (unsigned long long)recorded.load(),
            double(recorded_bytes.load()) / (1024.0 * 1024.0), (unsigned long long)unrecordable.load(),
            (unsigned long long)verify_mismatches.load(), (unsigned long long)verify_other_shape.load(),
            (unsigned long long)dropped_over_budget.load(), (unsigned long long)typed.load(),
            (unsigned long long)typed_mismatches.load(), main_count_, segment_index_.size(), dir_.c_str());
}
} // namespace arm64emu
