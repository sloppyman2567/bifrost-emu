// CacheRecording.cpp — Lean translations that later processes reuse
// (BIFROST_JIT_DISK_CACHE; storage in PersistentCache.cpp).
//
// A record calls the shared stubs (emit_cold_stubs) like any other block: it names each by number, and every process has its own
// copy to point the call at.
//
// A thread that misses compiles the block as usual; the recorder's thread (CacheRecorder.cpp) then calls
// record_block. A recording compile (recording_) is a Lean compile that publishes
// nothing. Its 64-bit immediates are logged, the sites that
// embed host addresses name them (note_host_reloc) and constants take the
// imm64 form (wide_guest_pc). A closed set of blocks can label
// every relocation directly. For all others and
// in verify mode compile again with a page-aligned PC bias (compile_pc_bias_:
// fetches subtract the bias). Outside the logged fields both compiles must emit the
// same bytes, and every field must be a constant, a declared host address,
// a guest PC (it moved by the bias) or a code address (it moved by the
// distance between the two copies). Edges, fault sites, instruction words
// and dead-flag dependencies must agree up to the bias as well. Anything
// else leaves the block unrecorded: a missed dependency costs a cache
// entry, never a wrong translation in a later process. Self-loops are left out:
// a loop can stay in its block for the whole run, so it gets the ordinary compile at once.
//
// A later process finds the record by file and offset, checks the words
// (and dependency words) now at that address, relocates it to the address
// the file is mapped at now and publishes it like a fresh compile. A recorded block is slower than an
// ordinary one, so with Carry on it counts its entries and is compiled again once it is hot.
#include "FrostJIT/Compiler/FrostJIT.hpp"
#include "FrostJIT/Runtime/DiskCache/CacheRecorder.hpp"
#include "FrostJIT/Runtime/DiskCache/PersistentCache.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "Interpreter/Decoder/Decoder.hpp"
#include "FrostJIT/Runtime/Host/ExecutionContext.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <link.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
namespace arm64emu {
extern "C" void jit_interp_step(ExecutionContext* emu, CPU* cpu);
namespace {
// The guest PC bias of the proof compile: page aligned, moves values across
// the 4 GiB boundary and mixes bits so a non-linear use of a PC shows.
constexpr uint64_t kOracleBias = 0x1234567000ULL;
static_assert((kOracleBias & 0xfff) == 0);

// Why a block stays unrecorded (PersistentCache::unrecordable_by).
enum RecordFailure : int {
    kRecordOk = -1, kFailCapture = 0, kFailSpan, kFailBias, kFailShape, kFailField, kFailHostAddress,
    kFailBytes, kFailEdges, kFailFaults, kFailDeps, kFailEntry, kFailOther,
};
enum class Reloc : uint8_t { GuestPc = 1, CodeAbs, Image, JitObject, Window, PageFlags, Edge, Stub, RecordPc };
constexpr unsigned kRelocKindBits = 4;

// A record's body, as build_record and install_cached hold it. On disk every number is a variable-length integer
// (Packer), offsets are distances from the previous one, and the words and the code follow as they are.
struct RelocRecord { uint32_t offset; Reloc kind; uint32_t edge; int64_t value; };
struct EdgeRecord { uint32_t slot_off, cold_off; int64_t target_rel; bool cold_entry; };
struct FaultRecord { uint32_t site_off, stub_off; };
struct DepRecord { int64_t pc_rel; uint32_t count; };
struct NativeBody {
    uint32_t code_bytes = 0, word_count = 0, dep_words = 0, flags = 0, call_interp_count = 0;
    uint32_t chain_entry_off = 0, chain_patch_off = 0, taken_chain_patch_off = 0;
    int64_t chain_target_rel = 0, taken_target_rel = 0;
    std::vector<RelocRecord> relocs;
    std::vector<EdgeRecord> edges;
    std::vector<FaultRecord> faults;
    std::vector<DepRecord> deps;
};
constexpr size_t kRelocBytes = 8, kStubBytes = 4, kRecordPcBytes = 6;  // an imm64, and the two narrower fields
constexpr size_t reloc_bytes(Reloc kind) {
    return kind == Reloc::Stub ? kStubBytes : kind == Reloc::RecordPc ? kRecordPcBytes : kRelocBytes;
}
struct Packer {
    std::vector<uint8_t>& out;
    void u(uint64_t v) { for (; v >= 0x80; v >>= 7) out.push_back(uint8_t(v | 0x80)); out.push_back(uint8_t(v)); }
    void i(int64_t v) { u((uint64_t(v) << 1) ^ uint64_t(v >> 63)); }
    void bytes(const void* p, size_t n) { const auto* b = static_cast<const uint8_t*>(p); out.insert(out.end(), b, b + n); }
};
struct Unpacker {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    uint64_t u() {
        uint64_t v = 0;
        for (unsigned shift = 0; p < end && shift < 64; shift += 7) {
            const uint8_t b = *p++;
            v |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    uint32_t u32() { const uint64_t v = u(); if (v > UINT32_MAX) ok = false; return uint32_t(v); }
    int64_t i() { const uint64_t v = u(); return int64_t(v >> 1) ^ -int64_t(v & 1); }
    // How many entries follow: each takes a byte at least, so a damaged count cannot ask for more than the record holds.
    uint32_t count() { const uint32_t n = u32(); if (n > size_t(end - p)) ok = false; return ok ? n : 0; }
    const uint8_t* bytes(size_t n) {
        if (!ok || n > size_t(end - p)) { ok = false; return end; }
        const uint8_t* at = p;
        p += n;
        return at;
    }
};
void pack_body(const NativeBody& b, Packer& out) {
    out.u(b.code_bytes); out.u(b.word_count); out.u(b.flags); out.u(b.call_interp_count);
    out.u(uint32_t(b.chain_entry_off + 1)); out.u(b.chain_patch_off); out.u(b.taken_chain_patch_off);
    out.i(b.chain_target_rel); out.i(b.taken_target_rel);
    out.u(b.relocs.size()); out.u(b.edges.size()); out.u(b.faults.size()); out.u(b.deps.size());
    uint32_t at = 0;
    for (const RelocRecord& r : b.relocs) {
        out.u(uint64_t(r.offset - at) << kRelocKindBits | uint64_t(r.kind));
        if (r.kind == Reloc::Edge) out.u(r.edge); else out.i(r.value);
        at = r.offset;
    }
    for (const EdgeRecord& e : b.edges) { out.u(e.slot_off); out.u(uint64_t(e.cold_off) << 1 | e.cold_entry); out.i(e.target_rel); }
    at = 0;
    for (const FaultRecord& f : b.faults) { out.u(f.site_off - at); out.u(f.stub_off); at = f.site_off; }
    for (const DepRecord& d : b.deps) { out.i(d.pc_rel); out.u(d.count); }
}
bool unpack_body(NativeBody& b, Unpacker& in) {
    b.code_bytes = in.u32(); b.word_count = in.u32(); b.flags = in.u32(); b.call_interp_count = in.u32();
    b.chain_entry_off = in.u32() - 1; b.chain_patch_off = in.u32(); b.taken_chain_patch_off = in.u32();
    b.chain_target_rel = in.i(); b.taken_target_rel = in.i();
    const uint32_t relocs = in.count(), edges = in.count(), faults = in.count(), deps = in.count();
    b.relocs.clear(); b.edges.clear(); b.faults.clear(); b.deps.clear();
    b.dep_words = 0;
    uint64_t at = 0;
    for (uint32_t i = 0; in.ok && i < relocs; ++i) {
        const uint64_t v = in.u();
        RelocRecord r{0, Reloc(v & ((1u << kRelocKindBits) - 1)), 0, 0};
        at += v >> kRelocKindBits;
        if (at > UINT32_MAX) return false;
        r.offset = uint32_t(at);
        if (r.kind == Reloc::Edge) r.edge = in.u32(); else r.value = in.i();
        b.relocs.push_back(r);
    }
    for (uint32_t i = 0; in.ok && i < edges; ++i) {
        EdgeRecord e{};
        e.slot_off = in.u32();
        const uint64_t cold = in.u();
        if (cold >> 33) return false;
        e.cold_off = uint32_t(cold >> 1); e.cold_entry = cold & 1;
        e.target_rel = in.i();
        b.edges.push_back(e);
    }
    at = 0;
    for (uint32_t i = 0; in.ok && i < faults; ++i) {
        at += in.u32();
        if (at > UINT32_MAX) return false;
        b.faults.push_back({uint32_t(at), in.u32()});
    }
    uint64_t dep_words = 0;
    for (uint32_t i = 0; in.ok && i < deps; ++i) {
        DepRecord d{in.i(), 0};
        d.count = in.u32();
        dep_words += d.count;
        b.deps.push_back(d);
    }
    if (dep_words > UINT32_MAX / 4) return false;
    b.dep_words = uint32_t(dep_words);
    return in.ok;
}
constexpr uint32_t kEndsWithBranch = 1, kHasSvc = 2, kHasCall = 4, kHasTakenSlot = 16,
    kVerifiedOnce = 32, kReadsPstate = 64, kSkipsFlagStore = 128, kHasChainTarget = 256, kHasTakenTarget = 512, kUnguarded = 1024;

// The object holding the JIT: base, extent and GNU build-id.
struct Image { uintptr_t base = 0, lo = 0, hi = 0; std::string build_id; };
const Image& own_image() {
    static const Image image = [] {
        Image out;
        const uintptr_t probe = reinterpret_cast<uintptr_t>(&jit_interp_step);
        struct Ctx { uintptr_t probe; Image* out; } ctx{probe, &out};
        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) -> int {
            auto* c = static_cast<Ctx*>(data);
            uintptr_t lo = UINTPTR_MAX, hi = 0;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD) continue;
                lo = std::min<uintptr_t>(lo, info->dlpi_addr + ph.p_vaddr);
                hi = std::max<uintptr_t>(hi, info->dlpi_addr + ph.p_vaddr + ph.p_memsz);
            }
            if (c->probe < lo || c->probe >= hi) return 0;
            c->out->base = info->dlpi_addr; c->out->lo = lo; c->out->hi = hi;
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                const auto* p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
                const auto* end = p + ph.p_memsz;
                while (p + 12 <= end) {
                    uint32_t namesz, descsz, type;
                    memcpy(&namesz, p, 4); memcpy(&descsz, p + 4, 4); memcpy(&type, p + 8, 4);
                    const uint8_t* name = p + 12;
                    const uint8_t* desc = name + ((namesz + 3) & ~3u);
                    if (desc + descsz > end) break;
                    if (type == 3 /* NT_GNU_BUILD_ID */ && namesz == 4 && !memcmp(name, "GNU", 4))
                        c->out->build_id.assign(reinterpret_cast<const char*>(desc), descsz);
                    p = desc + ((descsz + 3) & ~3u);
                }
            }
            return 1;
        }, &ctx);
        return out;
    }();
    return image;
}

// Every BIFROST_* switch the JIT or DebugFlags reads, listed by the build
// from the sources (the Makefile's JIT_SWITCHES rule). Their values are part
// of the codegen fingerprint: a switch that changes generated code then
// changes the cache directory; one that does not merely costs a separate one.
constexpr const char* kCodegenSwitches[] = {
#include "JitCodegenSwitches.inc"
};

// Whether a value addresses a page this process has mapped. Both compiles of
// a block run in one process, so a heap or shared-library address that no
// emitter declared (note_host_reloc) looks like a constant to build_record;
// stored, it would point at something else in a later process.
bool host_mapped(uint64_t v) {
    static const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    if (v < 0x10000 || v >= (1ull << 57)) return false;  // below mmap_min_addr, above any user address
    unsigned char resident;
    if (mincore(reinterpret_cast<void*>(v & ~(page - 1)), 1, &resident) == 0) return true;
    return errno != ENOMEM;  // anything but "not mapped" counts as mapped
}

struct Hash128 {
    uint64_t a = 0xcbf29ce484222325ULL, b = 0x84222325cbf29ce4ULL;
    void bytes(const void* data, size_t n) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) { a = (a ^ p[i]) * 0x100000001b3ULL; b = (b ^ p[i]) * 0x1000193ULL + 0x9e37; }
    }
    void str(const std::string& s) { const uint64_t n = s.size(); bytes(&n, 8); bytes(s.data(), s.size()); }
    void u64(uint64_t v) { bytes(&v, 8); }
};

// Returns the calling thread's scratch copy of a record's body: an install allocates nothing once warm.
NativeBody& body_scratch() { static thread_local NativeBody body; return body; }
} // namespace

bool FrostJIT::read_code_snapshot(uint64_t at, void* out, size_t bytes) const {
    return code_snapshot_->read(window_base_ + at, out, bytes);
}
uint32_t FrostJIT::fetch_code(uint64_t guest_pc) const {
    const uint64_t at = fetch_address(guest_pc);
    if (!code_snapshot_) return guest_memory_->fetch_inst(at);
    uint32_t word;
    constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
    if (at > guest_memory_->window_size() - sizeof word) throw UnmappedMemory(at, false);
    const uint8_t flags = guest_memory_->direct_page_flags()[at / Memory::PAGE_SIZE].load(std::memory_order_acquire);
    if ((flags & (need | Memory::GUEST_PAGE_UFFD_MISSING)) != need || !read_code_snapshot(at, &word, sizeof word))
        throw UnmappedMemory(at, false);
    return word;
}

// ── Emitter hooks ──────────────────────────────────────────────────────
void FrostJIT::note_host_reloc(HostReloc kind, uint32_t edge) {
    if (!recording_) return;
    if (record_fields_.empty() || record_fields_.back().offset + 8 != code_buf_used_) {
        record_unrecordable_ = true;  // not the field just emitted (overflow, misuse)
        return;
    }
    record_fields_.back().kind = kind;
    record_fields_.back().edge = edge;
}
bool FrostJIT::wide_guest_pc(uint64_t value) const {
    // Every value a 32-bit form could hold may be a guest PC of a block mapped
    // below 4 GiB, so all of them take the imm64 form; larger values have no
    // shorter form. The choice depends on the value alone: the same code
    // records the same bytes wherever a process maps it (verify compares
    // records across processes), and a constant costs only a longer encoding.
    return recording_ && value >= 0x10000 && value <= 0xFFFFFFFFull;
}

// ── Setup ──────────────────────────────────────────────────────────────
bool FrostJIT::disk_cache_ready(ExecutionContext& emu) {
    // An instance kept across a data TBI change (no fresh JIT could replace it) stops using the cache it
    // opened: its records belong to the other setting.
    if (disk_cache_checked_) return disk_cache_ != nullptr && disk_cache_tbi_ == data_tbi();
    disk_cache_checked_ = true;
    disk_cache_tbi_ = data_tbi();
    if (PersistentCache::configured_mode() == PersistentCache::Mode::Off) return false;
    // Translations these switches shape carry state no record describes.
    static const bool leaf_inline = dbg().enable_leaf_inline;
    static const bool malloc_interp = dbg().malloc_interp;
    const char* why = dbg().jit_verify ? "BIFROST_JIT_VERIFY is set"
        : leaf_inline ? "leaf inlining is enabled" : malloc_interp ? "BIFROST_MALLOC_INTERP is set"
        : !dbg().block_trace.empty() ? "BIFROST_BLOCK_TRACE is set" : !guest_memory_ || !window_base_
        ? "no guest window" : own_image().hi == 0 ? "the JIT's own image is unknown" : nullptr;
    if (why) {
        fprintf(stderr, "[JIT] disk cache: off (%s)\n", why);
        return false;
    }
    Hash128 h;
    const Image& image = own_image();
    if (!image.build_id.empty()) h.str(image.build_id);
    else {  // no build-id note: the image's own bytes identify the build
        h.u64(image.hi - image.lo);
        h.bytes(reinterpret_cast<const void*>(image.lo), std::min<uintptr_t>(image.hi - image.lo, 64u << 20));
    }
    const uint32_t build = static_cast<uint32_t>(h.a ^ h.a >> 32) | 1;  // before the settings, which one build has several of
    h.bytes(&cpu_features_, sizeof cpu_features_);
    h.u64(guest_memory_->window_size());
    h.u64((chain_skip_enabled() ? 1 : 0) | (direct_call_enabled() ? 2 : 0) | (wex_enabled_ ? 4 : 0) |
          (no_fma3_ ? 8 : 0) | (no_avx2_ ? 16 : 0) | (data_tbi() ? 32 : 0) | (block_stats_ ? 64 : 0) |
          (guest_memory_->late_tag_strip() ? 128 : 0));
    h.u64(CODE_BUF_SIZE);
    for (const char* name : kCodegenSwitches) {
        const char* v = getenv(name);
        h.str(name); h.str(v ? std::string("=") + v : std::string());
    }
    disk_cache_ = PersistentCache::open(h.a, h.b, build, emu.elf_path());
    return disk_cache_ != nullptr;
}

// ── Recording ──────────────────────────────────────────────────────────
void FrostJIT::start_record_compile() {
    record_fields_.clear();
    record_edge_mark_ = mt_edges_.size();
    record_call_end_ = call_site_end_;
    record_needs_proof_ = false;
    record_unrecordable_ = false;
    record_unguarded_ = false;
}

// The proof compile's guest PC shift; 0 when the shifted block would leave the window.
static uint64_t oracle_bias(uint64_t start_pc, uint64_t window) {
    if (start_pc + kOracleBias + (1ull << 32) < window) return kOracleBias;
    return start_pc >= kOracleBias + (1ull << 32) ? 0 - kOracleBias : 0;
}

void FrostJIT::capture_compile(CompileCapture& c, uint64_t start_pc, size_t block_start,
                               const BlockEntry& entry, bool inlined_leaf) {
    c.ok = !record_unrecordable_ && !inlined_leaf && !block_has_side_exit_ && !code_buf_overflow_ && call_site_end_ == record_call_end_ &&
           entry.fn && !entry.interp_only && !entry.has_selfloop_slot && entry.inlined_ranges().empty();
    c.unguarded = record_unguarded_;
    c.start_pc = start_pc;
    c.block_start = block_start;
    c.code.assign(code_buf_ + block_start, code_buf_ + code_buf_used_);
    c.fields.clear();
    c.fields.reserve(record_fields_.size());
    for (const RecordField& f : record_fields_) {
        const size_t width = f.kind == HostReloc::Stub ? kStubBytes : f.kind == HostReloc::RecordPc ? kRecordPcBytes : kRelocBytes;
        if (f.offset < block_start || f.offset + width > code_buf_used_) continue;
        // An edge field must hold the cell of the edge it names.
        if (f.kind == HostReloc::Edge && (record_edge_mark_ + f.edge >= mt_edges_.size() ||
            f.value != reinterpret_cast<uint64_t>(mt_edges_[record_edge_mark_ + f.edge]->target.word())))
            c.ok = false;
        c.fields.push_back({static_cast<uint32_t>(f.offset - block_start), f.value, f.kind, f.edge});
    }
    c.edges.clear();
    c.edges.reserve(mt_edges_.size() - record_edge_mark_);
    for (size_t i = record_edge_mark_; i < mt_edges_.size(); ++i) {
        const MtEdge& e = *mt_edges_[i];
        const uint64_t cold = e.target.cold;
        const uint64_t base = reinterpret_cast<uint64_t>(code_buf_) + block_start;
        // Only the block's own chain slots: a call cell keeps
        // state (its callee) that a record does not carry.
        if ((e.slot != entry.chain_patch_off &&
             !(entry.has_taken_chain_slot && e.slot == entry.taken_chain_patch_off)) ||
            cold < base || cold - base > c.code.size())
            c.ok = false;
        c.edges.push_back({static_cast<uint32_t>(e.slot - block_start), static_cast<uint32_t>(cold - base),
                           e.target_pc, e.cold_entry});
    }
    c.faults.clear();
    for (size_t chunk = block_start / kCodeChunk; fault_sites_ && chunk * kCodeChunk < code_buf_used_ && chunk < fault_chunk_count(); ++chunk) {
        const std::atomic<uint64_t>* sites = fault_sites_ + chunk * kFaultSitesPerChunk;
        const uint32_t count = fault_chunks_[chunk].count.load(std::memory_order_relaxed);
        // As in rewind_codegen, this block owns a contiguous suffix of
        // each touched chunk. Don't rescan every earlier block twice.
        uint32_t first = count;
        while (first && (sites[first - 1].load(std::memory_order_relaxed) >> 32) >= block_start) --first;
        c.faults.reserve(c.faults.size() + count - first);
        for (uint32_t i = first; i < count; ++i) {
            const uint64_t v = sites[i].load(std::memory_order_relaxed);
            const uint64_t site = v >> 32, stub = v & 0xffffffffu;
            if (stub < block_start) c.ok = false;
            c.faults.push_back({static_cast<uint32_t>(site - block_start), static_cast<uint32_t>(stub - block_start)});
        }
    }
    c.words = block_words_;
    c.deps.clear();
    for (const auto& d : flag_deps_scratch_) c.deps.push_back({d.pc, d.words});
    if (c.words.size() != static_cast<size_t>(entry.instr_count)) c.ok = false;
    c.entry = entry;
}

// Contiguous, terminal blocks only. PC-derived data is limited to ADR,
// ADRP and a terminal call's link address, all emitted as named imm64
// fields. Entry, fault and branch PCs use their existing relocations.
// In-block rel32 displacements cancel the block base. Counter slots use
// page-offset bits only.
// Reject even a numerically plausible PC unless its emitter named it.
bool FrostJIT::typed_shape(const CompileCapture& a) const {
    const auto& e = a.entry;
    if (record_needs_proof_ || !e.ends_with_branch || e.has_call || e.has_svc || e.call_interp_count ||
        e.reg_pass || a.words.empty() || a.words.size() != size_t(e.instr_count) ||
        a.code.size() > code_lease_end_ - code_buf_used_ || !chain_skip_enabled() ||
        dbg().need_store_pc() || dbg().no_chain || dbg().fault_trace) return false;
    using I = InstClass;
    static_assert(CPU::JIT_STAT_SLOTS * 4 <= Memory::PAGE_SIZE);
    const uint64_t end = a.start_pc + a.words.size() * 4;
    uint64_t branch = 0;
    std::vector<uint64_t> address_values;
    for (size_t i = 0; i < a.words.size(); ++i) {
        DecodedInst d;
        if (!decode(d, a.words[i]) || d.pc_relative || d.is_vec) return false;
        if (i + 1 == a.words.size()) {
            switch (d.cls) {
                case I::B: case I::BL: case I::Bcond: case I::CBZ: case I::CBNZ: case I::TBZ: case I::TBNZ:
                    branch = end - 4 + uint64_t(d.imm);
                    if (branch == a.start_pc || branch < 65536 || branch >= guest_memory_->window_size() ||
                        branch + record_bias_ < 65536 || branch + record_bias_ >= guest_memory_->window_size())
                        return false;
                    break;
                case I::RET: case I::BR: case I::BLR: break;
                default: return false;
            }
            break;
        }
        switch (d.cls) {
            case I::ADR: case I::ADRP: {
                const uint64_t pc = a.start_pc + i * 4;
                address_values.push_back((d.cls == I::ADRP ? pc & ~uint64_t{0xfff} : pc) + d.imm);
                break;
            }
            case I::ADD_IMM: case I::SUB_IMM: case I::ADDS_IMM: case I::SUBS_IMM:
            case I::ADD_REG: case I::SUB_REG: case I::ADDS_REG: case I::SUBS_REG:
            case I::AND_IMM: case I::ORR_IMM: case I::EOR_IMM: case I::ANDS_IMM:
            case I::AND_REG: case I::ORR_REG: case I::EOR_REG: case I::ANDS_REG:
            case I::MOVZ: case I::MOVK: case I::MOVN: case I::UBFM: case I::SBFM: case I::BFM:
            case I::LDR_IMM: case I::STR_IMM: case I::LDR_UNS: case I::STR_UNS:
            case I::LDR_REG: case I::STR_REG: case I::LDP: case I::STP:
            case I::LDRSW: case I::LDRSB: case I::LDRSH: case I::CSEL: case I::CSINC:
            case I::CSINV: case I::CSNEG: case I::CCMP: case I::CCMN: break;
            default: return false;
        }
    }
    auto target = [&](uint64_t pc) { return pc == end || (branch && pc == branch); };
    if ((e.chain_target_pc && !target(e.chain_target_pc)) ||
        (e.taken_chain_target_pc && !target(e.taken_chain_target_pc))) return false;
    for (const auto& edge : a.edges) if (!target(edge.target_pc)) return false;
    for (const auto& dep : a.deps) if (!target(dep.first)) return false;
    for (const auto& f : a.fields) {
        if (f.kind == HostReloc::None) return false;
        if (f.kind == HostReloc::GuestPc && !target(f.value) &&
            (f.value < a.start_pc || f.value >= end || (f.value & 3)) &&
            std::find(address_values.begin(), address_values.end(), f.value) == address_values.end()) return false;
    }
    return true;
}

// Compare against the shifted compile when supplied; otherwise trust only named fields.
int FrostJIT::build_record(const CompileCapture& a, const CompileCapture* proof, std::vector<uint8_t>& out) {
    if (!a.ok || (proof && !proof->ok)) return kFailCapture;
    if (proof && (a.code.size() != proof->code.size() || a.fields.size() != proof->fields.size() ||
        a.edges.size() != proof->edges.size() || a.faults.size() != proof->faults.size() ||
        a.words != proof->words || a.deps.size() != proof->deps.size())) return kFailShape;
    const uint64_t bias = proof ? proof->start_pc - a.start_pc : 0;
    const Image& image = own_image();
    const uint64_t self = reinterpret_cast<uint64_t>(this);
    const uint64_t window = reinterpret_cast<uint64_t>(window_base_);
    const uint64_t window_size = guest_memory_->window_size();
    const uint64_t flags = reinterpret_cast<uint64_t>(guest_memory_->direct_page_flags());
    const uint64_t code = reinterpret_cast<uint64_t>(code_buf_);
    auto host_address = [&](uint64_t v) {
        return (v >= image.lo && v < image.hi) || (v >= self && v < self + sizeof(*this)) ||
               // The JIT embeds no address inside guest memory but the base; window
               // limits (size - width) are constants that may fall in its range.
               (v + (64u << 10) >= window && v - window + (64u << 10) < (128u << 10)) ||
               (v >= flags && v - flags < window_size / Memory::PAGE_SIZE) ||
               (v >= code && v - code < code_buf_limit_);
    };
    NativeBody body;
    std::vector<RelocRecord>& relocs = body.relocs;
    relocs.reserve(a.fields.size());
    for (size_t i = 0; i < a.fields.size(); ++i) {
        const auto& fa = a.fields[i];
        const auto* other = proof ? &proof->fields[i] : nullptr;
        if (other && (fa.offset != other->offset || fa.kind != other->kind)) return kFailField;
        if (!other && fa.kind != HostReloc::Stub && fa.kind != HostReloc::RecordPc) {
            uint64_t encoded;
            if (size_t(fa.offset) + sizeof encoded > a.code.size()) return kFailField;
            memcpy(&encoded, a.code.data() + fa.offset, sizeof encoded);
            if (encoded != fa.value) return kFailField;
        }
        RelocRecord r{};
        r.offset = fa.offset;
        switch (fa.kind) {
            case HostReloc::GuestPc:
                if (!other) {
                    r.kind = Reloc::GuestPc;
                    r.value = int64_t(fa.value - a.start_pc);
                    break;
                }
                [[fallthrough]];  // the oracle infers this kind independently
            case HostReloc::None: {
                if (!other) return kFailField;
                const auto& fb = *other;
                const uint64_t code_delta = proof->block_start - a.block_start;
                if (fa.value == fb.value) {
                    // The guest window's reservation is skipped: the JIT embeds no
                    // address inside it but its base (host_address), and window limits
                    // (size - width) are constants that can fall into its range.
                    const bool in_window = fa.value >= window && fa.value - window < window_size;
                    if (host_address(fa.value) || (!in_window && host_mapped(fa.value)))
                        return kFailHostAddress;  // an undeclared host address
                    continue;  // a constant: compared as code bytes
                }
                if (fb.value - fa.value == bias) { r.kind = Reloc::GuestPc; r.value = int64_t(fa.value - a.start_pc); }
                else if (fb.value - fa.value == code_delta) {
                    r.kind = Reloc::CodeAbs;
                    r.value = int64_t(fa.value - (code + a.block_start));
                } else return kFailField;
                break;
            }
            case HostReloc::Stub: {
                // The jump must really go to the stub it names.
                uint32_t rel;
                if ((other && fa.value != other->value) || size_t(fa.offset) + sizeof rel > a.code.size()) return kFailField;
                memcpy(&rel, a.code.data() + fa.offset, sizeof rel);
                if (fa.value >= kStubs || uint32_t(a.block_start + fa.offset + kStubBytes + rel) != stub_offset(uint32_t(fa.value)))
                    return kFailField;
                r.kind = Reloc::Stub; r.value = int64_t(fa.value);
                break;
            }
            case HostReloc::RecordPc:
                // Only blocks with vector work have one, and those always get the proof compile.
                if (!other || other->value - fa.value != bias) return kFailField;
                r.kind = Reloc::RecordPc; r.value = int64_t(fa.value - a.start_pc);
                break;
            case HostReloc::Edge:
                if ((other && fa.edge != other->edge) || fa.edge >= a.edges.size()) return kFailEdges;
                r.kind = Reloc::Edge; r.edge = fa.edge;
                break;
            default: {
                if (other && fa.value != other->value) return kFailField;
                // A declared address must lie in what it names: an image
                // relocation to another library would move with the wrong base.
                const uint64_t v = fa.value;
                uint64_t base = 0;
                bool inside = false;
                switch (fa.kind) {
                    case HostReloc::Image:
                        r.kind = Reloc::Image; base = image.base; inside = v >= image.lo && v < image.hi; break;
                    case HostReloc::JitObject:
                        r.kind = Reloc::JitObject; base = self; inside = v >= self && v - self < sizeof(*this); break;
                    case HostReloc::Window:
                        r.kind = Reloc::Window; base = window; inside = v == window; break;
                    case HostReloc::PageFlags:
                        r.kind = Reloc::PageFlags; base = flags;
                        inside = v >= flags && v - flags < window_size / Memory::PAGE_SIZE; break;
                    default: return kFailOther;
                }
                if (!inside) return kFailHostAddress;
                r.value = int64_t(v - base);
            }
        }
        relocs.push_back(r);
    }
    // Relocations are in emission order. Compare every byte outside the
    // proven address fields, including constant immediates, in whole spans.
    size_t cursor = 0;
    for (const auto& r : relocs) {
        const size_t at = r.offset;
        const size_t width = reloc_bytes(r.kind);
        if (at < cursor || at + width > a.code.size()) return kFailField;
        if (proof && at > cursor && memcmp(a.code.data() + cursor, proof->code.data() + cursor, at - cursor)) return kFailBytes;
        cursor = at + width;
    }
    if (proof && cursor < a.code.size() && memcmp(a.code.data() + cursor, proof->code.data() + cursor, a.code.size() - cursor))
        return kFailBytes;
    std::vector<EdgeRecord>& edges = body.edges;
    edges.reserve(a.edges.size());
    for (size_t i = 0; i < a.edges.size(); ++i) {
        const auto& ea = a.edges[i];
        if (proof) {
            const auto& eb = proof->edges[i];
            if (ea.slot_off != eb.slot_off || ea.cold_off != eb.cold_off || ea.cold_entry != eb.cold_entry ||
                eb.target_pc - ea.target_pc != bias) return kFailEdges;
        }
        edges.push_back({ea.slot_off, ea.cold_off, int64_t(ea.target_pc - a.start_pc), ea.cold_entry});
    }
    const BlockEntry& ea = a.entry;
    const uint64_t ba = code + a.block_start;
    auto rel = [](const void* p, uint64_t base) { return p ? uint32_t(reinterpret_cast<uint64_t>(p) - base) : UINT32_MAX; };
    if (proof) {
        const auto& b = *proof;
        for (size_t i = 0; i < a.faults.size(); ++i)
            if (a.faults[i].first != b.faults[i].first || a.faults[i].second != b.faults[i].second) return kFailFaults;
        for (size_t i = 0; i < a.deps.size(); ++i)
            if (b.deps[i].first - a.deps[i].first != bias || a.deps[i].second != b.deps[i].second) return kFailDeps;
        const BlockEntry& eb = b.entry;
        if (a.unguarded != b.unguarded) return kFailEntry;
        const uint64_t bb = code + b.block_start;
        if (rel(reinterpret_cast<const void*>(ea.chain_entry), ba) != rel(reinterpret_cast<const void*>(eb.chain_entry), bb) ||
            ea.chain_patch_off - a.block_start != eb.chain_patch_off - b.block_start ||
            ea.has_taken_chain_slot != eb.has_taken_chain_slot ||
            (ea.has_taken_chain_slot && ea.taken_chain_patch_off - a.block_start != eb.taken_chain_patch_off - b.block_start) ||
            ea.instr_count != eb.instr_count || ea.call_interp_count != eb.call_interp_count ||
            ea.emitted_bytes != eb.emitted_bytes || ea.ends_with_branch != eb.ends_with_branch ||
            ea.has_svc != eb.has_svc || ea.has_call != eb.has_call || ea.verified_once != eb.verified_once ||
            ea.reads_pstate_before_set != eb.reads_pstate_before_set || ea.skips_dead_flag_store != eb.skips_dead_flag_store ||
            (ea.chain_target_pc == 0) != (eb.chain_target_pc == 0) ||
            (ea.chain_target_pc && eb.chain_target_pc - ea.chain_target_pc != bias) ||
            (ea.taken_chain_target_pc == 0) != (eb.taken_chain_target_pc == 0) ||
            (ea.taken_chain_target_pc && eb.taken_chain_target_pc - ea.taken_chain_target_pc != bias))
            return kFailEntry;
    }
    body.code_bytes = uint32_t(a.code.size());
    body.word_count = uint32_t(a.words.size());
    for (const auto& f : a.faults) body.faults.push_back({f.first, f.second});
    for (const auto& d : a.deps) body.deps.push_back({int64_t(d.first - a.start_pc), uint32_t(d.second.size())});
    body.chain_entry_off = rel(reinterpret_cast<const void*>(ea.chain_entry), ba);
    body.chain_patch_off = uint32_t(ea.chain_patch_off - a.block_start);
    body.taken_chain_patch_off = ea.has_taken_chain_slot ? uint32_t(ea.taken_chain_patch_off - a.block_start) : 0;
    body.call_interp_count = ea.call_interp_count;
    body.flags = (ea.ends_with_branch ? kEndsWithBranch : 0) | (ea.has_svc ? kHasSvc : 0) | (ea.has_call ? kHasCall : 0) |
                 (ea.has_taken_chain_slot ? kHasTakenSlot : 0) |
                 (ea.verified_once ? kVerifiedOnce : 0) | (ea.reads_pstate_before_set ? kReadsPstate : 0) |
                 (ea.skips_dead_flag_store ? kSkipsFlagStore : 0) | (ea.chain_target_pc ? kHasChainTarget : 0) |
                 (ea.taken_chain_target_pc ? kHasTakenTarget : 0) | (a.unguarded ? kUnguarded : 0);
    body.chain_target_rel = ea.chain_target_pc ? int64_t(ea.chain_target_pc - a.start_pc) : 0;
    body.taken_target_rel = ea.taken_chain_target_pc ? int64_t(ea.taken_chain_target_pc - a.start_pc) : 0;
    CacheRecordHeader h{};
    h.file_key = record_origin_.file_key;
    h.file_offset = record_origin_.file_offset;
    h.mt = mt_active() ? 1 : 0;
    h.kind = kRecordNative;
    out.clear();
    Packer pack{out};
    pack.bytes(&h, sizeof h);
    pack_body(body, pack);
    pack.bytes(a.words.data(), a.words.size() * 4);
    for (const auto& d : a.deps) pack.bytes(d.second.data(), d.second.size() * 4);
    pack.bytes(a.code.data(), a.code.size());
    // Canonical code: relocated fields hold no process-specific value.
    uint8_t* code_out = out.data() + out.size() - a.code.size();
    for (const auto& r : relocs) memset(code_out + r.offset, 0, reloc_bytes(r.kind));
    out.resize((out.size() + 7) & ~size_t{7});
    return kRecordOk;
}

bool FrostJIT::record_block(ExecutionContext& emu, PersistentCache& cache, CodeSnapshot& code, uint64_t start_pc,
                            uint64_t file_key, uint64_t file_offset, bool mt, std::vector<uint8_t>& out, uint64_t& span) {
    // A routine the host replaces has an entry of its own, which a record would leave out.
    if (data_tbi() != disk_cache_tbi_ || emu.native_libc_kind(start_pc) != NativeLibcKind::None) return false;
    disk_cache_ = &cache;
    code_snapshot_ = &code;
    record_origin_.file_key = file_key;
    record_origin_.file_offset = file_offset;
    record_bias_ = oracle_bias(start_pc, guest_memory_->window_size());
    mt_active_.store(mt, std::memory_order_relaxed);
    // Stubs of the recorder's own, only for the calls to them: a record names a stub by number (stub_id).
    if (!cold_stubs_ready_ && fault_sites_ && window_base_ && !dbg().fault_trace) emit_cold_stubs();
    const size_t code_mark = code_buf_used_;
    recording_ = true;
    int why;
    try { why = record_compiles(emu, start_pc, out, span); }
    catch (const std::exception&) { why = kFailCapture; }  // the code went away
    recording_ = false;
    compile_pc_bias_ = 0;
    rewind_codegen(code_mark);
    code_buf_overflow_ = false;
    code_budget_exhausted_ = false;
    record_fields_.clear();
    mt_edges_.clear();
    code_words_.clear();
    flag_dep_table_.clear();
    // Turned on or off meanwhile: the block belongs to neither setting.
    if (data_tbi() != disk_cache_tbi_) return false;
    if (why != kRecordOk) {
        cache.unrecordable.fetch_add(1, std::memory_order_relaxed);
        cache.unrecordable_by[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // verify keeps a record that matches; it replaces one that does not.
    return cache.mode() != PersistentCache::Mode::Verify || !verify_against_store(start_pc, out);
}

int FrostJIT::record_compiles(ExecutionContext& emu, uint64_t start_pc, std::vector<uint8_t>& out, uint64_t& span) {
    CompileCapture a;
    record_out_ = &a;
    start_record_compile();
    translate_block(emu, start_pc);
    if (!a.ok) return kFailCapture;
    // The proof compile at shifted guest PCs must stay inside the window.
    if (!record_bias_) return kFailBias;
    span = (a.words.size() - 1) * 4;
    const bool candidate = typed_shape(a) && build_record(a, nullptr, out) == kRecordOk;
    if (candidate) disk_cache_->typed.fetch_add(1, std::memory_order_relaxed);
    if (candidate && disk_cache_->mode() != PersistentCache::Mode::Verify) return kRecordOk;
    CompileCapture b;
    record_out_ = &b;
    compile_pc_bias_ = record_bias_;
    start_record_compile();
    translate_block(emu, start_pc + record_bias_);
    // The proof infers GuestPc from the independently compiled bytes,
    // not from the field's annotation. Never submit an unchecked
    // candidate in verify mode, including on a new cache.
    std::vector<uint8_t> checked;
    const int why = build_record(a, &b, checked);
    if (candidate && (why != kRecordOk || out != checked))
        disk_cache_->typed_mismatches.fetch_add(1, std::memory_order_relaxed);
    if (why == kRecordOk) out = std::move(checked);
    return why;
}

// verify: a stored record for this code must equal the fresh one (canonical
// form, so every relocated field is compared by what it refers to).
bool FrostJIT::verify_against_store(uint64_t start_pc, const std::vector<uint8_t>& fresh) {
    const CacheRecordHeader* stored = disk_cache_->find(record_origin_.file_key, record_origin_.file_offset, mt_active());
    if (!stored || stored->kind != kRecordNative || !PersistentCache::valid(stored)) return false;
    const size_t body = sizeof(CacheRecordHeader);
    if (stored->size == fresh.size() &&
        !memcmp(reinterpret_cast<const uint8_t*>(stored) + body, fresh.data() + body, fresh.size() - body)) {
        disk_cache_->hits.fetch_add(1, std::memory_order_relaxed);
        disk_cache_->note_use(stored);
        return true;
    }
    NativeBody a, b;
    for (auto [record, into] : {std::pair{stored, &a}, std::pair{reinterpret_cast<const CacheRecordHeader*>(fresh.data()), &b}}) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(record);
        Unpacker in{bytes + body, bytes + (record == stored ? stored->size : fresh.size())};
        unpack_body(*into, in);
    }
    // A block ends at the first already-known entry, so translations of the
    // same address can cover different instruction runs (compile order); both
    // are valid. Only translations of the same run must be identical. Whether accesses keep their gate depends on the
    // process (access_unguarded).
    if (a.word_count != b.word_count || ((a.flags ^ b.flags) & kUnguarded)) {
        disk_cache_->verify_other_shape.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (disk_cache_->verify_mismatches.fetch_add(1, std::memory_order_relaxed) < 20)
        fprintf(stderr, "[JIT] disk cache verify: record for pc=0x%llx (file offset 0x%llx) differs from a fresh compile "
                "(stored %u instrs/%u bytes, fresh %u instrs/%u bytes)\n",
                (unsigned long long)start_pc, (unsigned long long)record_origin_.file_offset,
                a.word_count, a.code_bytes, b.word_count, b.code_bytes);
    return false;
}

// ── Install ────────────────────────────────────────────────────────────
// A recorded `mov r11, word; jmp [r11]` (emit_edge_jump) becomes the direct jump a compile would have made. `imm` is the word's address
// field, with `room` bytes from there to the end of the block.
bool FrostJIT::make_direct_jump(MtEdge& edge, uint8_t* imm, size_t room) {
    static constexpr uint8_t load[] = {0x49, 0xBB}, jump[] = {0x41, 0xFF, 0x23};
    if (dbg().no_direct_jumps || room < 8 + sizeof(jump) || std::memcmp(imm - sizeof(load), load, sizeof(load)) != 0 ||
        std::memcmp(imm + 8, jump, sizeof(jump)) != 0)
        return false;
    uint8_t* at = imm - sizeof(load);
    std::memset(at, 0x90, sizeof(load) + 8 + sizeof(jump));
    while (!Rel32::fits(reinterpret_cast<uint64_t>(at + 1))) ++at;
    *at = 0xE9;
    edge.target.set_site(at + 1);
    return true;
}

uint64_t (*FrostJIT::install_cached(ExecutionContext& emu, uint64_t start_pc))(CPU*, ExecutionContext*) {
    Memory::CodeOrigin origin;
    // Match architectural ADRP's low 12 PC bits across all placements of
    // this file offset, independent of the host's page size.
    if (!guest_memory_->code_origin(start_pc, origin) || ((start_pc ^ origin.file_offset) & 0xfff))
        return nullptr;
    const bool mt = mt_active();
    auto miss = [&](std::atomic<uint64_t>& counter) {
        counter.fetch_add(1, std::memory_order_relaxed);
        CacheRecorder::want(*core_, emu, *disk_cache_, start_pc, origin.file_key, origin.file_offset, mt);
        return nullptr;
    };
    if (disk_cache_->mode() != PersistentCache::Mode::On) return miss(disk_cache_->misses);
    PersistentCache::Place place;  // past the record
    const CacheRecordHeader* h = disk_cache_->find(origin.file_key, origin.file_offset, mt, &place);
    if (!h || h->kind != kRecordNative) return miss(disk_cache_->misses);
    const uint64_t at = place.offset - h->size;
    uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
    const CachedBlock result = install_record(h, start_pc, fn);
    if (result == CachedBlock::Unusable) return miss(disk_cache_->rejected);
    if (result != CachedBlock::Installed) return nullptr;
    AheadState& a = ahead_;
    const uint64_t bias = start_pc - origin.file_offset;
    auto* known = std::find_if(a.origins, std::end(a.origins), [&](const auto& o) { return o.key == origin.file_key; });
    if (known == std::end(a.origins)) known = &a.origins[a.next_origin++ % AheadState::kOrigins];
    *known = {origin.file_key, bias};
    // A block that the last group had to leave out says nothing about where the program goes.
    if (a.last.fd == place.fd && a.first <= at && at < a.last.offset) return fn;
    // The next group (load_ahead) is twice as long as the last if the program went on about where that one ended. After a jump in
    // the file there is none, so a run in another order loads little in vain.
    constexpr uint64_t kNear = 1024;  // bytes, about three records
    const bool goes_on = a.last.fd == place.fd && a.last.offset <= at && at - a.last.offset <= kNear;
    a.group = goes_on ? std::min(kMaxAhead, std::max(1, 2 * a.group)) : 0;
    a.first = at;
    a.last = place;
    a.wanted = true;
    return fn;
}

// The blocks that the file holds after the one install_cached has just installed: a program mostly runs its code in the order it
// ran it in when the records were made, so each of them would come back here on its own a moment later. `publish` takes the block
// that was installed for a pc and says whether to go on. The caller knows that the translation it asked for is in the table.
template <class Publish> void FrostJIT::load_ahead(Publish&& publish) {
    if (!ahead_.wanted) return;
    ahead_.wanted = false;
    const bool mt = mt_active();
    for (int n = 0; n < ahead_.group; ++n) {
        // Never what makes a full code cache recycle or renew itself.
        if (core_->recycle_wanted() || core_->renewal_wanted() || code_lease_end_ - code_buf_used_ < kAheadRoom) return;
        const CacheRecordHeader* h = disk_cache_->next(ahead_.last);
        if (!h) return;
        const auto* from = std::find_if(ahead_.origins, std::end(ahead_.origins), [&](const auto& o) { return o.key == h->file_key; });
        if (from == std::end(ahead_.origins) || (h->mt != 0) != mt) continue;
        const uint64_t pc = h->file_offset + from->bias;
        Memory::CodeOrigin origin;
        if (!guest_memory_->code_origin(pc, origin) || origin.file_key != h->file_key || origin.file_offset != h->file_offset) continue;
        if (core_->block_starts_.may_contain(pc) || core_->carry_hot_starts_.may_contain(pc)) continue;  // it has been here
        uint64_t (*fn)(CPU*, ExecutionContext*) = nullptr;
        if (install_record(h, pc, fn) != CachedBlock::Installed) continue;
        disk_cache_->ahead.fetch_add(1, std::memory_order_relaxed);
        if (!publish(pc)) { ahead_.group = 0; return; }
    }
}

void FrostJIT::load_ahead_locked() {
    load_ahead([](uint64_t) { return true; });  // install_record has published it
}
void FrostJIT::load_ahead_shared(FrostJIT& compiler) {
    compiler.discard_staged();
    compiler.load_ahead([&](uint64_t pc) {
        compiler.prepare_publication(pc);
        BlockEntry entry = compiler.staged_entry_;
        lock_table();
        const bool raced = blocks_.count(pc) != 0;
        const bool stale = compiler.staged_entry_invalidated(pc);
        if (!raced && !stale) adopt_staged(compiler, pc, entry);
        blocks_mutex_.unlock();
        if (raced || stale) compiler.rewind_codegen(compiler.staged_start_);
        compiler.discard_staged();
        return !raced && !stale;  // raced: another thread is on the same way, and loads the rest
    });
}

FrostJIT::CachedBlock FrostJIT::install_record(const CacheRecordHeader* h, uint64_t start_pc,
                                               uint64_t (*&fn)(CPU*, ExecutionContext*)) {
    if (!PersistentCache::valid(h)) return CachedBlock::Unusable;  // damaged on disk
    NativeBody& body = body_scratch();
    Unpacker in{reinterpret_cast<const uint8_t*>(h + 1), reinterpret_cast<const uint8_t*>(h) + h->size};
    if (!unpack_body(body, in)) return CachedBlock::Unusable;
    const uint8_t* words = in.bytes(size_t(body.word_count) * 4);
    const uint8_t* dep_words = in.bytes(size_t(body.dep_words) * 4);
    const uint8_t* code = in.bytes(body.code_bytes);
    if (!in.ok || !body.word_count || !body.code_bytes || body.deps.size() > UINT16_MAX) return CachedBlock::Unusable;
    // The code at this address must be what was translated, and executable.
    auto words_match = [&](uint64_t pc, const uint8_t* expect, uint32_t count) {
        const uint64_t bytes = uint64_t(count) * 4, window = guest_memory_->window_size();
        if (!count || (pc & 3) || pc > window || bytes > window - pc) return false;
        const auto* flags = guest_memory_->direct_page_flags();
        constexpr uint8_t need = Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PROT_EXEC;
        for (uint64_t pg = pc / Memory::PAGE_SIZE; pg <= (pc + bytes - 1) / Memory::PAGE_SIZE; ++pg) {
            const uint8_t f = flags[pg].load(std::memory_order_acquire);
            if ((f & need) != need || (f & Memory::GUEST_PAGE_UFFD_MISSING)) return false;
        }
        // Through the reader that survives a file which another process has cut short: nobody may be about to run this code.
        uint8_t now[256];
        for (uint64_t at = 0; at < bytes; at += sizeof now) {
            const size_t part = std::min<uint64_t>(sizeof now, bytes - at);
            if (!guest_memory_->read_mapped_code(pc + at, now, part) || memcmp(now, expect + at, part) != 0) return false;
        }
        return true;
    };
    bool ok = words_match(start_pc, words, body.word_count);
    const uint8_t* dw = dep_words;
    for (size_t i = 0; ok && i < body.deps.size(); ++i) {
        ok = words_match(start_pc + uint64_t(body.deps[i].pc_rel), dw, body.deps[i].count);
        dw += size_t(body.deps[i].count) * 4;
    }
    if (!ok) return CachedBlock::Unusable;
    // Recorded without gates: only where a compile would leave them out too. Another process may have none of this one's
    // tagged addresses or uncovered missing pages, so the record stays as it is.
    if (body.flags & kUnguarded) {
        for (uint32_t i = 0; i < body.word_count; ++i)
            if (!access_unguarded(start_pc + uint64_t(i) * 4)) {
                disk_cache_->misses.fetch_add(1, std::memory_order_relaxed);
                return CachedBlock::NotHere;
            }
        // As a compile does: a host that needs the gates back asks for this count first (unguarded_access_count).
        core_->unguarded_accesses.fetch_add(1, std::memory_order_relaxed);
    }
    // A recorded block is a stand-in until it is hot: it counts its entries like a Lean block and is then compiled
    // again, with everything a recording has to leave out. The first relocation must end the recorded entry setup
    // (the window load in emit_entry_setup); a deferred PC stub at the end of the block is not a common entry
    // and must never be split.
    // The code is cheap to install, and a burst of compiles while an app loads costs more than it saves before the first
    // frame: without an explicit threshold it waits longer than a fresh Lean block does.
    static const bool explicit_after = std::getenv("BIFROST_CARRY_AFTER") != nullptr;
    const size_t setup = !body.relocs.empty() && body.relocs[0].kind == Reloc::Window ? size_t(body.relocs[0].offset) + kRelocBytes : 0;
    const bool count = dbg().carry && dbg().carry_after && !dbg().no_chain && chain_skip_enabled() &&
        setup && body.chain_entry_off < body.code_bytes && setup == body.chain_entry_off;
    // This JIT's blocks are entered through the shared setup (enter_), so the recorded one stays out.
    const bool bare = shared_entry();
    if (bare && (!setup || setup >= body.code_bytes)) return CachedBlock::Unusable;
    // Reserve the entry check and the out-of-line trip together. Still
    // check the actual writes below if either emitter grows.
    const size_t required = size_t(body.code_bytes) + (count ? 128 : 0);
    // A compiler or a recycling core continues in a fresh chunk, as a compile does.
    if (!ensure_code_space(required) &&
        !((core_ != this || recycles_code_) && code_lease_end_ - code_buf_used_ < kCodeChunk && take_code_lease() &&
          ensure_code_space(required)))
        return CachedBlock::NotHere;
    make_writable();
    const size_t entry_start = code_buf_used_;
    lean_budget_ = nullptr;
    lean_counts_ = count;
    near_budget_at_ = SIZE_MAX;
    loop_ticks_ = nullptr;
    carry_profile_ = nullptr;
    code_buf_overflow_ = false;
    // [setup, unless bare][entry check, if it counts][body]. Never splice inside the translated
    // body. Its branches, faults, edges and code addresses stay relative to
    // the same virtual block start; only the first window relocation is in
    // the setup. A patched direct edge enters at the check too.
    const uint32_t prefix = count || bare ? uint32_t(setup) : 0;
    if (!bare) {
        memcpy(code_buf_ + entry_start, code, prefix);
        code_buf_used_ += prefix;
    }
    const size_t check = code_buf_used_;
    if (count) {
        frame_return_off_ = SIZE_MAX;
        lean_entries_ = explicit_after ? static_cast<int32_t>(dbg().carry_after) : 5120;
        emit_carry_budget_check();
        if (code_buf_overflow_ || !ensure_code_space(body.code_bytes - prefix)) {
            rewind_codegen(entry_start);
            make_executable();
            return CachedBlock::NotHere;
        }
    }
    const size_t block_start = code_buf_used_ - prefix;
    uint8_t* dst = code_buf_ + block_start;
    memcpy(dst + prefix, code + prefix, body.code_bytes - prefix);
    code_buf_used_ += body.code_bytes - prefix;
    if (count) {
        emit_carry_trip_stub(start_pc);
        if (code_buf_overflow_) {
            rewind_codegen(entry_start);
            make_executable();
            return CachedBlock::NotHere;
        }
    }
    // Chain edges first: relocations name them.
    current_start_pc_ = start_pc;
    compile_edge_mark_ = mt_edges_.size();
    compiled_side_exits_.clear();
    const size_t edge_base = mt_edges_.size();
    for (const EdgeRecord& e : body.edges) {
        MtEdge* edge = create_chain_edge(start_pc + uint64_t(e.target_rel), e.cold_entry, block_start + e.slot_off);
        edge->target.cold = reinterpret_cast<uint64_t>(dst + e.cold_off);
    }
    const Image& image = own_image();
    for (size_t i = 0; i < body.relocs.size(); ++i) {
        const RelocRecord& r = body.relocs[i];
        const size_t width = reloc_bytes(r.kind);
        uint64_t v = 0;
        switch (r.kind) {
            case Reloc::RecordPc:
            case Reloc::GuestPc: v = start_pc + uint64_t(r.value); break;
            case Reloc::CodeAbs:
                if (r.value < int64_t(prefix)) { ok = false; break; }
                v = reinterpret_cast<uint64_t>(dst) + uint64_t(r.value);
                break;
            case Reloc::Image: v = image.base + uint64_t(r.value); break;
            case Reloc::JitObject: v = reinterpret_cast<uint64_t>(core_) + uint64_t(r.value); break;
            case Reloc::Window: v = reinterpret_cast<uint64_t>(window_base_) + uint64_t(r.value); break;
            case Reloc::PageFlags: v = reinterpret_cast<uint64_t>(guest_memory_->direct_page_flags()) + uint64_t(r.value); break;
            case Reloc::Stub:
                if (uint64_t(r.value) >= kStubs || !has_stub(uint32_t(r.value))) { ok = false; break; }
                v = uint32_t(stub_offset(uint32_t(r.value)) - (block_start + r.offset + kStubBytes));
                break;
            case Reloc::Edge: {
                if (r.edge >= body.edges.size() || r.offset < prefix || size_t(r.offset) + kRelocBytes > body.code_bytes) { ok = false; break; }
                MtEdge& edge = *mt_edges_[edge_base + r.edge];
                const bool direct = make_direct_jump(edge, dst + r.offset, body.code_bytes - r.offset);
                if (!direct) v = edge_word(edge);
                edge.target.store(0, std::memory_order_relaxed);
                if (direct) continue;
                break;
            }
            default: ok = false;
        }
        if (!ok || size_t(r.offset) + width > body.code_bytes || (i && r.offset < prefix)) { ok = false; break; }
        if (r.offset >= prefix) memcpy(dst + r.offset, &v, width);
        else if (!bare) memcpy(code_buf_ + entry_start + r.offset, &v, width);
    }
    for (const FaultRecord& f : body.faults) {
        if (!ok || f.site_off >= body.code_bytes || f.stub_off >= body.code_bytes) { ok = false; break; }
        append_fault_site(block_start + f.site_off, block_start + f.stub_off);
    }
    const size_t all_words = size_t(body.word_count) + body.dep_words;
    // Without recorded dependencies the dead-flag exits would go unchecked.
    const bool room = all_words <= code_words_.kMaxRun && code_words_.size() <= UINT32_MAX - 2 * code_words_.kMaxRun;
    if (!ok || code_buf_overflow_ || (!room && !body.deps.empty())) {  // drop what was appended
        rewind_codegen(entry_start);
        code_buf_overflow_ = false;
        mt_edges_.truncate(edge_base);
        make_executable();
        if (!ok) disk_cache_->rejected.fetch_add(1, std::memory_order_relaxed);
        return CachedBlock::NotHere;
    }
    BlockEntry entry;
    entry.fn = reinterpret_cast<uint64_t (*)(CPU*, ExecutionContext*)>(code_buf_ + entry_start);
    if (body.chain_entry_off != UINT32_MAX)
        entry.chain_entry = reinterpret_cast<uint64_t (*)(CPU*, ExecutionContext*)>(code_buf_ + (count ? check : block_start + body.chain_entry_off));
    entry.emitted_bytes = code_buf_used_ - entry_start;
    entry.chain_patch_off = uint32_t(block_start + body.chain_patch_off);
    entry.chain_target_pc = (body.flags & kHasChainTarget) ? start_pc + uint64_t(body.chain_target_rel) : 0;
    entry.has_taken_chain_slot = body.flags & kHasTakenSlot;
    entry.taken_chain_patch_off = entry.has_taken_chain_slot ? uint32_t(block_start + body.taken_chain_patch_off) : 0;
    entry.taken_chain_target_pc = (body.flags & kHasTakenTarget) ? start_pc + uint64_t(body.taken_target_rel) : 0;
    entry.instr_count = int(body.word_count);
    entry.call_interp_count = int(body.call_interp_count);
    entry.ends_with_branch = body.flags & kEndsWithBranch;
    entry.has_svc = body.flags & kHasSvc;
    entry.has_call = body.flags & kHasCall;
    entry.verified_once = body.flags & kVerifiedOnce;
    entry.reads_pstate_before_set = body.flags & kReadsPstate;
    entry.skips_dead_flag_store = body.flags & kSkipsFlagStore;
    // Instruction words and dead-flag dependencies, laid out as attach_code_words does.
    if (room) {
        entry.code_words_off = uint32_t(code_words_.append_run(words, body.word_count));
        entry.code_words_count = body.word_count;
        if (!body.deps.empty()) {
            entry.flag_deps_off = uint32_t(flag_dep_table_.size());
            entry.flag_deps_count = uint16_t(body.deps.size());
            const uint8_t* at = dep_words;
            for (const DepRecord& d : body.deps) {
                flag_dep_table_.push_back({start_pc + uint64_t(d.pc_rel), d.count, uint32_t(code_words_.append_run(at, d.count))});
                at += size_t(d.count) * 4;
            }
        }
    }
    disk_cache_->hits.fetch_add(1, std::memory_order_relaxed);
    disk_cache_->note_use(h);
    collect_edges(entry);
    if (staging_) {
        staged_entry_ = entry;
        staged_ = staged_linked_ = true;
    } else {
        publish_translation(start_pc, entry);
    }
    make_executable();
    fn = entry.fn;
    return CachedBlock::Installed;
}

void FrostJIT::append_fault_site(size_t site, size_t stub) {
    if (site >= code_lease_end_) { code_buf_overflow_ = true; return; }  // the next chunk's run is another compiler's
    const size_t c = site / kCodeChunk;
    FaultChunk& chunk = fault_chunks_[c];
    const uint32_t n = chunk.count.load(std::memory_order_relaxed);
    if (n >= kFaultSitesPerChunk) { code_buf_overflow_ = true; return; }
    const size_t index = c * kFaultSitesPerChunk + n;
    const uint64_t entry = (uint64_t(site) << 32) | stub;
    if (n == chunk.constructed) {
        new (fault_sites_ + index) std::atomic<uint64_t>(entry);
        ++chunk.constructed;
    } else {
        fault_sites_[index].store(entry, std::memory_order_relaxed);
    }
    chunk.count.store(n + 1, std::memory_order_release);
    ++fault_sites_added_;
    fault_last_site_ = index;
}
} // namespace arm64emu
