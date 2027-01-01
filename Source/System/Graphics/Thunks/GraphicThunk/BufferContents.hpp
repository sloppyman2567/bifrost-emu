// BufferContents.hpp — which bytes of a buffer object the thunk already has in guest memory.
//
// A map gives the guest a bounce (Dispatch.cpp). It has to start with the buffer's contents, and reading those back from the host's
// mapping is slow: that is the graphics card's memory, or system memory the CPU does not cache (64 KB took 15 and 150 us). After an
// unmap the bounce and the buffer are equal, and they stay so until something else writes the buffer. What can is either a call that
// says which bytes (glBufferSubData, glCopyBufferSubData, glBufferData), or the GPU, which needs the buffer bound where it can write:
// a buffer that was ever bound there is not followed any more.
#pragma once
#include <cstdint>
#include <iterator>
#include <map>
#include <string_view>

namespace arm64emu {

// Ranges [start, end) that never touch each other.
class ByteRanges {
public:
    void clear() { ranges_.clear(); }
    bool empty() const { return ranges_.empty(); }
    void add(uint64_t start, uint64_t end) {
        if (start >= end) return;
        auto it = ranges_.upper_bound(start);
        if (it != ranges_.begin() && std::prev(it)->second >= start) --it;
        if (it != ranges_.end() && it->first <= start && it->second >= end) return;
        while (it != ranges_.end() && it->first <= end) {
            start = start < it->first ? start : it->first;
            end = end > it->second ? end : it->second;
            it = ranges_.erase(it);
        }
        if (ranges_.size() >= kMost) ranges_.clear();  // scattered small maps: forgetting only costs a read
        ranges_.emplace(start, end);
    }
    void remove(uint64_t start, uint64_t end) {
        if (start >= end) return;
        auto it = ranges_.upper_bound(start);
        if (it != ranges_.begin()) --it;
        while (it != ranges_.end() && it->first < end) {
            const auto [from, to] = *it;
            if (to <= start) { ++it; continue; }
            it = ranges_.erase(it);
            if (from < start) ranges_.emplace(from, start);
            if (to > end) { ranges_.emplace(end, to); break; }
        }
    }
    // Calls missing(from, to) for every part of [start, end) that is in none of the ranges.
    template <class Missing>
    void gaps(uint64_t start, uint64_t end, Missing&& missing) const {
        auto it = ranges_.upper_bound(start);
        if (it != ranges_.begin()) --it;
        for (; start < end && it != ranges_.end() && it->first < end; ++it) {
            if (it->second <= start) continue;
            if (it->first > start) missing(start, it->first);
            start = it->second;
        }
        if (start < end) missing(start, end);
    }

private:
    static constexpr size_t kMost = 1024;
    std::map<uint64_t, uint64_t> ranges_;
};

// What is known of one buffer name. The bytes of `current` are at the same offsets in the buffer's bounce region.
struct BufferContents {
    ByteRanges current;
    bool gpu_writes = false;  // was bound where the GPU can write it
    bool placed = false;      // maps lie at their own offset in the region, so that those of other ranges stay
};

// What a command may do to the contents of buffers, by its name (SymbolEntry::buffer_effect).
enum class BufferEffect : uint8_t {
    None,
    Bind,          // (target, buffer)
    Attach,        // (_, _, buffer): an indexed binding, or a texture over the buffer
    SubData,       // (target, offset, size)
    Copy,          // (read target, write target, read offset, write offset, size)
    Data,          // (target): all of it
    Unknown,       // writes buffers, or lets the GPU, in a way not followed here: no buffer of the group is followed from then on
    Context,       // makes or ends a context outside EGL: the buffers of all of them go by the same names here
};
inline BufferEffect buffer_effect(std::string_view name) {
    const auto has = [name](std::string_view part) { return name.find(part) != name.npos; };
    const auto starts = [name](std::string_view part) { return name.substr(0, part.size()) == part; };
    if (starts("SDL_GL_CreateContext") || starts("SDL_GL_DeleteContext") || starts("SDL_GL_DestroyContext") || starts("glXCreateContext") ||
        starts("glXCreateNewContext") || starts("glXDestroyContext") || starts("glfwCreateWindow") || starts("glfwDestroyWindow") ||
        starts("glfwTerminate") || name == "SDL_CreateRenderer" || name == "SDL_CreateWindowAndRenderer")
        return BufferEffect::Context;
    if (!starts("gl") || has("Framebuffer")) return BufferEffect::None;
    if (name == "glBindBuffer") return BufferEffect::Bind;
    if (name == "glBufferSubData") return BufferEffect::SubData;
    if (name == "glBufferData" || name == "glBufferStorage" || name == "glBufferStorageEXT") return BufferEffect::Data;
    if (name == "glCopyBufferSubData" || name == "glCopyBufferSubDataNV") return BufferEffect::Copy;
    if (starts("glBindBufferBase") || starts("glBindBufferRange") || starts("glBindBufferOffset") || starts("glTexBuffer") ||
        starts("glTextureBuffer") || starts("glTransformFeedbackBuffer"))
        return BufferEffect::Attach;
    if (has("NamedBuffer") || has("BufferSubData") || has("BufferData") || starts("glBufferStorage") || starts("glBindBuffers") ||
        has("TexBuffer") || has("QueryBufferObject") || has("BufferResident") || has("BufferAttachMemory") || has("BufferPageCommitment") ||
        has("StreamBuffer"))
        return name.substr(0, 5) == "glGet" && !has("QueryBufferObject") ? BufferEffect::None : BufferEffect::Unknown;
    return BufferEffect::None;
}
// Targets through which the GPU only reads, and the two that exist for the copy and upload commands above.
constexpr bool gpu_only_reads(uint32_t target) {
    switch (target) {
    case 0x8892: case 0x8893: case 0x8A11:               // ARRAY, ELEMENT_ARRAY, UNIFORM
    case 0x88EC: case 0x8F3F: case 0x90EE:               // PIXEL_UNPACK, DRAW_INDIRECT, DISPATCH_INDIRECT
    case 0x8F36: case 0x8F37: case 0x8C2A: return true;  // COPY_READ, COPY_WRITE, TEXTURE (a texture over it is Attach)
    default: return false;
    }
}
}  // namespace arm64emu
