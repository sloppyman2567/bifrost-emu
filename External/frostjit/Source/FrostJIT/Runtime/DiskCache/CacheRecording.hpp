// CacheRecording.hpp — what a recording compile notes, so that its code can be stored and relocated in a later process.
//
// Only the recorder's instance records (CacheRecording.cpp); in every other one recording_ stays false.
#pragma once
#include "FrostJIT/Runtime/CodeCache/BlockEntry.hpp"
#include "FrostJIT/Runtime/DiskCache/PersistentCache.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
namespace arm64emu {
class CodeSnapshot;
struct CacheRecordingState {
    // Stub is the rel32 of a call or jump to one of the shared stubs (emit_stub), RecordPc the 48-bit PC in a StateRecord; the
    // others are 64-bit immediates.
    enum class HostReloc : uint8_t { None, Image, JitObject, Window, PageFlags, Edge, GuestPc, Stub, RecordPc };
    struct RecordField {
        uint32_t offset;   // code-buffer offset of the field
        uint64_t value;
        HostReloc kind;
        uint32_t edge;     // index among this compile's edges (HostReloc::Edge)
    };
    bool recording_ = false;
    bool is_recorder_ = false;
    uint64_t compile_pc_bias_ = 0;   // guest PCs = fetch address + bias
    uint64_t record_bias_ = 0;       // the recorded block's proof-compile bias
    CodeSnapshot* code_snapshot_ = nullptr;  // where a recording compile reads guest code
    size_t record_edge_mark_ = 0;    // mt_edges_ size when the compile began
    std::vector<RecordField> record_fields_;
    // What one recording compile produced, relative to its block start.
    struct CompileCapture {
        struct Edge { uint32_t slot_off, cold_off; uint64_t target_pc; bool cold_entry; };
        bool ok = false;
        bool unguarded = false;
        uint64_t start_pc = 0;
        size_t block_start = 0;
        std::vector<uint8_t> code;
        std::vector<RecordField> fields;
        std::vector<Edge> edges;
        std::vector<std::pair<uint32_t, uint32_t>> faults;  // site, recovery stub
        std::vector<uint32_t> words;
        std::vector<std::pair<uint64_t, std::vector<uint32_t>>> deps;  // dead-NZCV successor streams
        BlockEntry entry;
    };
    // How many records after a block's own are loaded with it, and the part of the file the last group took (install_cached,
    // load_ahead).
    struct AheadState {
        PersistentCache::Place last;     // its end
        uint64_t first = 0;
        int group = 0;
        bool wanted = false;             // install_cached has just installed a block that a group may follow
        // The files the last blocks came from, and a block's guest address less its offset in there.
        struct Origin { uint64_t key = 0, bias = 0; };
        static constexpr unsigned kOrigins = 8;
        Origin origins[kOrigins];
        unsigned next_origin = 0;
    };
    AheadState ahead_;
    PersistentCache* disk_cache_ = nullptr;
    bool disk_cache_checked_ = false;
    bool disk_cache_tbi_ = false;  // data_tbi() in the opened cache's fingerprint
    struct { uint64_t file_key = 0, file_offset = 0; } record_origin_;
    size_t record_call_end_ = 0;
    bool record_needs_proof_ = false;  // a PC whose emitter is not eligible for typed recording
    bool record_unrecordable_ = false;
    bool record_unguarded_ = false;  // an access was compiled without its gate (access_unguarded)
    CompileCapture* record_out_ = nullptr;
};
} // namespace arm64emu
