// GLState.hpp — what the thunk has to remember of one OpenGL context.
//
// The driver holds the context's state and answers every query about it. Kept here is only what decides how a call crosses: whether an
// argument is a pointer or an offset into a bound buffer, which buffer a map belongs to, how many bytes a picture has, and whether a bind
// changes anything. (Until 2027-01 the tracker mirrored some thirty more settings to answer glGet itself, and answered with other
// defaults, other rounding and values the driver had refused.)
#pragma once
#include "System/Graphics/Thunks/SymbolIds.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace arm64emu {
namespace GL {
constexpr uint32_t TEXTURE_2D = 0x0DE1;
constexpr uint32_t TEXTURE0 = 0x84C0;
constexpr uint32_t ARRAY_BUFFER = 0x8892;
constexpr uint32_t ELEMENT_ARRAY_BUFFER = 0x8893;
constexpr uint32_t DRAW_INDIRECT_BUFFER = 0x8F3F;
constexpr uint32_t UNPACK_ROW_LENGTH = 0x0CF2;
constexpr uint32_t UNPACK_SKIP_ROWS = 0x0CF3;
constexpr uint32_t UNPACK_SKIP_PIXELS = 0x0CF4;
constexpr uint32_t UNPACK_ALIGNMENT = 0x0CF5;
constexpr uint32_t PACK_ROW_LENGTH = 0x0D02;
constexpr uint32_t PACK_SKIP_ROWS = 0x0D03;
constexpr uint32_t PACK_SKIP_PIXELS = 0x0D04;
constexpr uint32_t PACK_ALIGNMENT = 0x0D05;
constexpr uint32_t PACK_SKIP_IMAGES = 0x806B;
constexpr uint32_t PACK_IMAGE_HEIGHT = 0x806C;
constexpr uint32_t UNPACK_SKIP_IMAGES = 0x806D;
constexpr uint32_t UNPACK_IMAGE_HEIGHT = 0x806E;
constexpr uint32_t RENDERER = 0x1F01;
constexpr uint32_t VERSION = 0x1F02;
constexpr uint32_t EXTENSIONS = 0x1F03;
constexpr uint32_t NUM_EXTENSIONS = 0x821D;
}  // namespace GL

// One tracker mirrors one context: GraphicThunk picks it by the calling thread's current EGL context. A context is current on one thread at
// a time, but deletes reach it from the other contexts of its share group.
class GLStateTracker {
public:
    static constexpr uint32_t kDeletedName = 0xFFFFFFFF;  // bound, but to an object whose name was deleted

    // Called after the host call; `args` are the call's integer arguments.
    void track_state_change(Sym sym, const uint64_t* args);
    static constexpr bool tracks_state(Sym sym) { return sym >= Sym::glActiveTexture && sym <= Sym::glPixelStorei; }

    // For leaving out a bind that changes nothing, which is right only because every GL call comes through the thunk.
    uint32_t current_program() const { return current_program_.load(std::memory_order_relaxed); }
    uint32_t active_texture() const { return active_texture_.load(std::memory_order_relaxed); }
    uint32_t texture_binding(uint32_t target) const;
    uint32_t vao_binding() const { return vao_binding_.load(std::memory_order_relaxed); }
    uint32_t vao_element_binding(bool& known) const;  // the bound vertex array's element buffer; known=false if it was never seen

    // Whether a pointer argument is an offset into a buffer (bound) or a guest pointer (none bound).
    uint32_t array_buffer_binding() const { return array_buffer_binding_.load(std::memory_order_relaxed); }
    uint32_t element_array_buffer_binding() const;
    uint32_t buffer_binding(uint32_t target) const;  // any target

    // Names that were deleted. `here`: in the tracker's own context, where that unbinds them. In another context of the share group
    // the old object stays bound without its name, which may be given out again: the binding becomes kDeletedName.
    void unbind_textures(const uint32_t* names, size_t n, bool here);
    void unbind_buffers(const uint32_t* names, size_t n, bool here);
    void unbind_vaos(const uint32_t* names, size_t n);

    // How many bytes from the pointer on a picture of w x h pixels covers in client memory, with the alignment, row length and skips set
    // for uploads (or for reading back). `images`: how many lie behind each other in a 3D picture, 0 for a flat one.
    uint64_t picture_bytes(bool upload, uint64_t width, uint64_t height, uint64_t images, uint64_t pixel_bytes) const;

private:
    void set_vao_binding(uint32_t vao);
    void set_buffer_binding(uint32_t target, uint32_t buffer);
    void set_texture_binding(uint32_t target, uint32_t texture);

    mutable std::mutex mu_;
    // Read on every bind: lock-free, since a mutex there cost about 15 ns of a 75 ns round trip. The maps keep mu_.
    std::atomic<uint32_t> active_texture_{GL::TEXTURE0};
    std::atomic<uint32_t> current_program_{0};
    std::atomic<uint32_t> vao_binding_{0};
    std::atomic<uint32_t> array_buffer_binding_{0};
    uint32_t element_array_buffer_binding_ = 0;
    std::unordered_map<uint32_t, uint32_t> buffer_bindings_;  // target -> buffer; for an indexed target the last one bound
    // The element buffer belongs to the vertex array: binding another one brings its own back with no glBindBuffer.
    std::unordered_map<uint32_t, uint32_t> vao_element_;
    // (unit << 32) | target -> texture, with the last lookup kept outside the lock: binds repeat the same unit and target.
    std::unordered_map<uint64_t, uint32_t> texture_bindings_;
    mutable std::atomic<uint64_t> tex_last_key_{~0ULL};
    mutable std::atomic<uint32_t> tex_last_val_{0};
    struct PixelStore {
        uint32_t alignment = 4, row_length = 0, image_height = 0, skip_pixels = 0, skip_rows = 0, skip_images = 0;
    } unpack_, pack_;
};
}  // namespace arm64emu
