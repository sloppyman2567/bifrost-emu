// PersistentCache.cpp — storage of the experimental cross-launch JIT cache.
//
// <cache>/<app>/<fingerprint>/main.bin holds compacted records followed by a
// key-sorted index that lookups binary-search in place; the record found is
// read with pread, never mapped (fault-around would keep 64 KiB around every
// read resident in the process and its fork children). Each process appends
// what it records (and batched touches of records it used) to its own
// seg-<pid>-<n>.bin, holding a shared flock on it while it lives. A starting
// process scans only the segments; once they reach kCompactBytes or an
// eighth of main.bin it merges the ones no process holds (a process locks
// its segment before writing the header) into a new main.bin
// in the background (one compactor at a time: an exclusive flock on `lock`).
// Merging keeps the newest record per code location and evicts by
// generation (the last compaction that saw a record used) to stay within the
// application's budget; directories of other fingerprints (older builds) are
// removed first, when a process opens the cache and after a merge. Record
// checksums are checked when a record is used (valid) and when it is merged.
// The cache stays off unless its directories belong to the user, are
// writable by nobody else and support flock.
#include "FrostJIT/Runtime/PersistentCache.hpp"
#include <algorithm>
#include <array>
#include <nmmintrin.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
namespace arm64emu {
namespace {
struct CacheFileHeader {
    static constexpr uint32_t kMagic = 0x31434a42;  // "BJC1"
    static constexpr uint32_t kVersion = 6;  // CRC32C records; main index includes record lengths; ST self-loop slot is a je
    uint32_t magic, version;
    uint64_t fingerprint_hi, fingerprint_lo;
    uint32_t generation, reserved;
    uint64_t index_offset, index_count;  // main.bin only
};
static_assert(sizeof(CacheFileHeader) == 48);
struct TouchEntry { uint64_t file_key, file_offset; uint8_t mt, pad[7]; };
static_assert(sizeof(TouchEntry) == 24);
constexpr uint64_t kCompactBytes = 4ull << 20;
constexpr uint16_t kRememberedCarry = 1;  // checksummed native header's reserved bits
constexpr uint32_t kCarryHistoryLimit = 4096;
constexpr uint32_t kCarryReplayLimit = 128;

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
void remove_tree(const std::string& path) {
    if (DIR* dir = opendir(path.c_str())) {
        while (dirent* e = readdir(dir)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            const std::string child = path + "/" + e->d_name;
            struct stat st{};
            if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(child);
            else unlink(child.c_str());
        }
        closedir(dir);
    }
    rmdir(path.c_str());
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
// Removes the directories of other codegen fingerprints (older builds),
// oldest first, until the application uses at most `limit` bytes.
void prune_other_fingerprints(const std::string& app_dir, const std::string& own_dir, uint64_t limit) {
    if (tree_bytes(app_dir) <= limit) return;
    std::vector<std::pair<int64_t, std::string>> others;
    if (DIR* dir = opendir(app_dir.c_str())) {
        while (dirent* e = readdir(dir)) {
            const std::string path = app_dir + "/" + e->d_name;
            if (e->d_name[0] == '.' || path == own_dir) continue;
            struct stat st{};
            if (lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                others.emplace_back(static_cast<int64_t>(st.st_mtim.tv_sec), path);
        }
        closedir(dir);
    }
    std::sort(others.begin(), others.end());
    for (const auto& o : others) {
        if (tree_bytes(app_dir) <= limit) break;
        remove_tree(o.second);
    }
}
std::vector<std::pair<int64_t, std::string>> segments_by_age(const std::string& dir_path) {
    std::vector<std::pair<int64_t, std::string>> out;
    if (DIR* dir = opendir(dir_path.c_str())) {
        while (dirent* e = readdir(dir)) {
            const std::string name = e->d_name;
            if (name.rfind("seg-", 0) != 0 || name.size() < 9 || name.compare(name.size() - 4, 4, ".bin")) continue;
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

PersistentCache* PersistentCache::open(uint64_t fp_hi, uint64_t fp_lo, const std::string& program) {
    if (configured_mode() == Mode::Off) return nullptr;
    std::lock_guard<std::mutex> lock(g_open_mu);
    if (g_cache) return g_fp_hi == fp_hi && g_fp_lo == fp_lo ? g_cache : nullptr;
    if (g_open_failed) return nullptr;
    auto* cache = new PersistentCache();  // lives with the process (exit flush, forks)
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
    // Segments and merging rely on flock; some network filesystems lack it.
    {
        const int fd = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const bool locks = fd >= 0 && (flock(fd, LOCK_SH | LOCK_NB) == 0 || errno == EWOULDBLOCK);
        if (fd >= 0) ::close(fd);
        if (!locks) {
            fprintf(stderr, "[JIT] disk cache: off (no file locking in %s)\n", dir_.c_str());
            return false;
        }
    }
    pid_ = getpid();
    // Other builds' directories go before this process records anything:
    // left until the background merge, they would count against the budget
    // and drop what this run records. Leave a quarter free for a new build.
    prune_other_fingerprints(app_dir_, dir_, budget_ - budget_ / 4);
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
            for_each_record(m.data, sizeof(CacheFileHeader), m.size, false, [&](const CacheRecordHeader* r) {
                if (r->kind == kRecordNative)
                    entries.push_back({{index_key(r->file_key, r->file_offset, r->mt != 0), file, r->size,
                                        static_cast<uint64_t>(reinterpret_cast<const uint8_t*>(r) - m.data)},
                                       entries.size()});
                else if (mode_ == Mode::On && r->kind == kRecordCarry &&
                         carry_hints_.size() < kCarryHistoryLimit && valid(r)) {
                    const auto* t = reinterpret_cast<const TouchEntry*>(r + 1);
                    const size_t n = (r->size - sizeof *r) / sizeof *t;
                    for (size_t i = 0; i < n && carry_hints_.size() < kCarryHistoryLimit; ++i)
                        carry_hints_.insert(index_key(t[i].file_key, t[i].file_offset, t[i].mt != 0));
                }
            });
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

// Reads the record at `offset` of a cache file of `size` bytes into the calling thread's buffer, or nullptr when no
// whole record is there.
// The index length avoids a separate header read. Treat it only as a hint: bound
// the allocation, then check the actual header before exposing any bytes.
static const CacheRecordHeader* read_record(uint64_t input_id, int fd, uint64_t offset, uint64_t size, uint32_t bytes) {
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
        constexpr size_t kReadAhead = 8192;
        const size_t want = adjacent && bytes < kReadAhead ? std::min<uint64_t>(kReadAhead, size - offset) : bytes;
        window = {};
        if (buffer.size() < want) buffer.resize(want);
        size_t done = 0;
        while (done < bytes) {
            const ssize_t n = pread(fd, buffer.data() + done, want - done, static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return nullptr;
            done += static_cast<size_t>(n);
        }
        window = {input_id, fd, offset, 0, done};
    }
    window.next = offset + bytes;
    const auto* r = reinterpret_cast<const CacheRecordHeader*>(buffer.data() + (offset - window.start));
    return r->magic == CacheRecordHeader::kMagic && r->size == bytes ? r : nullptr;
}

const CacheRecordHeader* PersistentCache::find(uint64_t file_key, uint64_t file_offset, bool mt) const {
    const uint64_t key = index_key(file_key, file_offset, mt);
    const CacheRecordHeader* r = nullptr;
    auto seg = std::lower_bound(segment_index_.begin(), segment_index_.end(), key,
                                [](const SegmentEntry& e, uint64_t k) { return e.key < k; });
    if (seg != segment_index_.end() && seg->key == key) {
        r = read_record(input_id_, segment_fds_[seg->file].first, seg->offset,
                        segment_fds_[seg->file].second, seg->size);
    } else if (main_count_) {
        const IndexEntry* e = std::lower_bound(main_index_, main_index_ + main_count_, key,
                                               [](const IndexEntry& x, uint64_t k) { return x.key < k; });
        if (e != main_index_ + main_count_ && e->key == key && e->offset >= sizeof(CacheFileHeader))
            r = read_record(input_id_, main_fd_, e->offset,
                            reinterpret_cast<const uint8_t*>(main_index_) - main_, e->size);
    }
    if (!r || r->file_key != file_key || r->file_offset != file_offset || (r->mt != 0) != mt) return nullptr;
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
    pending_.insert(pending_.end(), record.begin(), record.end());
    start_writer_locked();
    if (pending_.size() >= (256u << 10)) wake_.notify_one();
}

// Only records older than main.bin's generation need a touch: everything the
// last compaction kept as recently used already carries it. A record is used
// once per process unless its code is invalidated, so duplicates are rare
// and harmless; no per-process set of used records is kept.
void PersistentCache::note_use(const CacheRecordHeader* used) {
    if (main_generation_ && used->generation >= main_generation_) return;
    std::lock_guard<std::mutex> lock(mu_);
    TouchEntry t{used->file_key, used->file_offset, used->mt, {}};
    const auto* p = reinterpret_cast<const uint8_t*>(&t);
    pending_touches_.insert(pending_touches_.end(), p, p + sizeof t);
    start_writer_locked();
}

void PersistentCache::note_carry(uint64_t file_key, uint64_t file_offset, bool mt) {
    if (mode_ != Mode::On) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (carry_noted_ >= kCarryHistoryLimit) return;
    ++carry_noted_;
    const TouchEntry t{file_key, file_offset, uint8_t(mt), {}};
    const auto* bytes = reinterpret_cast<const uint8_t*>(&t);
    pending_carry_.insert(pending_carry_.end(), bytes, bytes + sizeof t);
    start_writer_locked();
}

bool PersistentCache::prefer_carry(const CacheRecordHeader& used) {
    if (carry_replays_.load(std::memory_order_relaxed) >= kCarryReplayLimit) return false;
    if (!(used.reserved & kRememberedCarry) &&
        !carry_hints_.count(index_key(used.file_key, used.file_offset, used.mt != 0))) return false;
    // The disk-cache compiler is serialized, including this admission.
    carry_replays_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The segment's header counts too, before the segment exists.
bool PersistentCache::would_exceed_budget_locked(size_t bytes) const {
    const uint64_t header = segment_fd_ < 0 ? sizeof(CacheFileHeader) : 0;
    return usage_base_ + written_ + in_flight_ + header + pending_.size() + bytes > budget_;
}

void PersistentCache::append_touches_locked(std::vector<uint8_t>& touches, CacheRecordKind kind) {
    if (touches.empty()) return;
    std::vector<uint8_t> record(sizeof(CacheRecordHeader));
    record.insert(record.end(), touches.begin(), touches.end());
    touches.clear();
    auto* h = reinterpret_cast<CacheRecordHeader*>(record.data());
    *h = CacheRecordHeader{};
    h->magic = CacheRecordHeader::kMagic;
    h->kind = kind;
    h->size = static_cast<uint32_t>(record.size());
    h->checksum = checksum(record.data(), record.size());
    if (would_exceed_budget_locked(record.size())) return;
    pending_.insert(pending_.end(), record.begin(), record.end());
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
        CacheFileHeader h{CacheFileHeader::kMagic, CacheFileHeader::kVersion, fp_hi_, fp_lo_, 0, 0, 0, 0};
        if (!write_all(fd, &h, sizeof h)) { ::close(fd); unlink(path.c_str()); return false; }
        segment_fd_ = fd;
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
        append_touches_locked(pending_carry_, kRecordCarry);
        append_touches_locked(pending_touches_, kRecordTouch);
        batch.swap(pending_);
        if (batch.empty() || !open_segment_locked()) return;
        in_flight_ = batch.size();
    }
    const bool written = write_all(segment_fd_, batch.data(), batch.size());
    std::lock_guard<std::mutex> lock(mu_);
    in_flight_ = 0;
    if (written) written_ += batch.size();
}

void PersistentCache::flush_all() {
    if (g_cache) g_cache->flush();
}

// The child has no writer thread and must not append to the parent's
// segment: it opens its own if it records anything (after exec, typically).
void PersistentCache::after_fork_child() {
    PersistentCache* c = g_cache;
    if (c->segment_fd_ >= 0) ::close(c->segment_fd_);
    c->segment_fd_ = -1;
    c->pending_.clear();
    c->pending_touches_.clear();
    c->pending_carry_.clear();
    c->carry_noted_ = 0;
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
        struct Kept { const CacheRecordHeader* record; uint32_t generation; bool carry = false; uint64_t sequence; };
        uint64_t sequence = 0;
        std::unordered_map<uint64_t, Kept> newest;
        std::unordered_map<uint64_t, bool> touched;
        for (const auto& s : sources) {
            if (!header_matches(s.file.data, s.file.size, fp_hi_, fp_lo_)) continue;
            const auto* h = reinterpret_cast<const CacheFileHeader*>(s.file.data);
            const size_t end = s.main && h->index_offset >= sizeof *h && h->index_offset <= s.file.size
                ? h->index_offset : s.file.size;
            for_each_record(s.file.data, sizeof(CacheFileHeader), end, true, [&](const CacheRecordHeader* r) {
                if (r->kind == kRecordTouch || r->kind == kRecordCarry) {
                    const size_t n = (r->size - sizeof *r) / sizeof(TouchEntry);
                    const auto* t = reinterpret_cast<const TouchEntry*>(r + 1);
                    for (size_t i = 0; i < n; ++i) {
                        bool& carry = touched[index_key(t[i].file_key, t[i].file_offset, t[i].mt != 0)];
                        carry |= r->kind == kRecordCarry;
                    }
                    return;
                }
                if (r->kind != kRecordNative) return;
                newest[index_key(r->file_key, r->file_offset, r->mt != 0)] = Kept{r, s.main ? r->generation : next, false, sequence++};
            });
        }
        std::vector<std::pair<uint64_t, Kept>> order(newest.begin(), newest.end());
        for (auto& item : order) {
            const auto t = touched.find(item.first);
            if (t == touched.end()) continue;
            item.second.generation = next;
            item.second.carry = t->second;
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
            CacheFileHeader h{CacheFileHeader::kMagic, CacheFileHeader::kVersion, fp_hi_, fp_lo_, next, 0, 0, 0};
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
                if (item.second.carry) w->reserved |= kRememberedCarry;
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
    if (const uint32_t n = carry_replays_.load(std::memory_order_relaxed))
        fprintf(stderr, "[JIT] disk Carry history: %u shorter entry budgets\n", n);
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
    fprintf(stderr, "[JIT] disk cache: hits=%llu misses=%llu rejected=%llu recorded=%llu (%.1f MiB) "
                    "unrecordable=%llu verify_mismatches=%llu verify_other_shape=%llu over_budget=%llu "
                    "typed=%llu typed_mismatches=%llu indexed=%zu+%zu dir=%s\n",
            (unsigned long long)hits.load(), (unsigned long long)misses.load(),
            (unsigned long long)rejected.load(), (unsigned long long)recorded.load(),
            double(recorded_bytes.load()) / (1024.0 * 1024.0), (unsigned long long)unrecordable.load(),
            (unsigned long long)verify_mismatches.load(), (unsigned long long)verify_other_shape.load(),
            (unsigned long long)dropped_over_budget.load(), (unsigned long long)typed.load(),
            (unsigned long long)typed_mismatches.load(), main_count_, segment_index_.size(), dir_.c_str());
}
} // namespace arm64emu
