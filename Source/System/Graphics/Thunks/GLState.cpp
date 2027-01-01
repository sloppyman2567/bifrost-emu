// GLState.cpp — GLStateTracker implementation.
#include "System/Graphics/Thunks/GLState.hpp"

namespace arm64emu {
void GLStateTracker::track_state_change(Sym sym, const uint64_t* args) {
    const auto first = static_cast<uint32_t>(args[0]), second = static_cast<uint32_t>(args[1]);
    switch (sym) {
    case Sym::glActiveTexture:
        // The driver refuses a unit it does not have and keeps the old one. 1024 is more than any has.
        if (first - GL::TEXTURE0 < 1024) active_texture_.store(first, std::memory_order_relaxed);
        break;
    case Sym::glUseProgram: current_program_.store(first, std::memory_order_relaxed); break;
    case Sym::glBindBuffer: set_buffer_binding(first, second); break;
    case Sym::glBindBufferBase:
    case Sym::glBindBufferRange: set_buffer_binding(first, static_cast<uint32_t>(args[2])); break;
    case Sym::glBindTexture: set_texture_binding(first, second); break;
    case Sym::glBindVertexArray: set_vao_binding(first); break;
    case Sym::glPixelStorei: {
        // The driver refuses these, and the old value stays.
        const bool aligns = first == GL::UNPACK_ALIGNMENT || first == GL::PACK_ALIGNMENT;
        if (static_cast<int32_t>(second) < 0 || (aligns && second != 1 && second != 2 && second != 4 && second != 8)) break;
        std::lock_guard<std::mutex> g(mu_);
        switch (first) {
        case GL::UNPACK_ALIGNMENT: unpack_.alignment = second; break;
        case GL::UNPACK_ROW_LENGTH: unpack_.row_length = second; break;
        case GL::UNPACK_IMAGE_HEIGHT: unpack_.image_height = second; break;
        case GL::UNPACK_SKIP_PIXELS: unpack_.skip_pixels = second; break;
        case GL::UNPACK_SKIP_ROWS: unpack_.skip_rows = second; break;
        case GL::UNPACK_SKIP_IMAGES: unpack_.skip_images = second; break;
        case GL::PACK_ALIGNMENT: pack_.alignment = second; break;
        case GL::PACK_ROW_LENGTH: pack_.row_length = second; break;
        case GL::PACK_IMAGE_HEIGHT: pack_.image_height = second; break;
        case GL::PACK_SKIP_PIXELS: pack_.skip_pixels = second; break;
        case GL::PACK_SKIP_ROWS: pack_.skip_rows = second; break;
        case GL::PACK_SKIP_IMAGES: pack_.skip_images = second; break;
        default: break;
        }
        break;
    }
    default: break;
    }
}

uint32_t GLStateTracker::texture_binding(uint32_t target) const {
    const uint64_t key = (uint64_t{active_texture()} << 32) | target;
    if (tex_last_key_.load(std::memory_order_relaxed) == key) return tex_last_val_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(mu_);
    const auto it = texture_bindings_.find(key);
    const uint32_t texture = it != texture_bindings_.end() ? it->second : 0;
    tex_last_val_.store(texture, std::memory_order_relaxed);
    tex_last_key_.store(key, std::memory_order_relaxed);
    return texture;
}

void GLStateTracker::set_texture_binding(uint32_t target, uint32_t texture) {
    std::lock_guard<std::mutex> g(mu_);
    const uint64_t key = (uint64_t{active_texture()} << 32) | target;
    texture_bindings_[key] = texture;
    tex_last_val_.store(texture, std::memory_order_relaxed);
    tex_last_key_.store(key, std::memory_order_relaxed);
}

void GLStateTracker::unbind_textures(const uint32_t* names, size_t n, bool here) {
    std::lock_guard<std::mutex> g(mu_);
    for (size_t i = 0; i < n; i++) {
        if (!names[i]) continue;
        for (auto& [key, texture] : texture_bindings_)  // units x targets: a handful
            if (texture == names[i]) texture = here ? 0 : kDeletedName;
    }
    tex_last_key_.store(~0ULL, std::memory_order_relaxed);
}

void GLStateTracker::set_vao_binding(uint32_t vao) {
    std::lock_guard<std::mutex> g(mu_);
    vao_binding_.store(vao, std::memory_order_relaxed);
    const auto it = vao_element_.find(vao);
    element_array_buffer_binding_ = it != vao_element_.end() ? it->second : 0;
}

uint32_t GLStateTracker::vao_element_binding(bool& known) const {
    std::lock_guard<std::mutex> g(mu_);
    const auto it = vao_element_.find(vao_binding_.load(std::memory_order_relaxed));
    known = it != vao_element_.end();
    return known ? it->second : 0;
}

void GLStateTracker::unbind_vaos(const uint32_t* names, size_t n) {
    std::lock_guard<std::mutex> g(mu_);
    for (size_t i = 0; i < n; i++) {
        if (!names[i]) continue;
        vao_element_.erase(names[i]);
        if (vao_binding_.load(std::memory_order_relaxed) != names[i]) continue;
        vao_binding_.store(0, std::memory_order_relaxed);  // and the default one's element buffer is back
        const auto it = vao_element_.find(0);
        element_array_buffer_binding_ = it != vao_element_.end() ? it->second : 0;
    }
}

uint32_t GLStateTracker::element_array_buffer_binding() const {
    std::lock_guard<std::mutex> g(mu_);
    return element_array_buffer_binding_;
}

uint32_t GLStateTracker::buffer_binding(uint32_t target) const {
    std::lock_guard<std::mutex> g(mu_);
    if (target == GL::ELEMENT_ARRAY_BUFFER) return element_array_buffer_binding_;
    const auto it = buffer_bindings_.find(target);
    return it != buffer_bindings_.end() ? it->second : 0;
}

void GLStateTracker::set_buffer_binding(uint32_t target, uint32_t buffer) {
    if (target == GL::ARRAY_BUFFER) array_buffer_binding_.store(buffer, std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(mu_);
    buffer_bindings_[target] = buffer;
    if (target == GL::ELEMENT_ARRAY_BUFFER) {
        element_array_buffer_binding_ = buffer;
        vao_element_[vao_binding_.load(std::memory_order_relaxed)] = buffer;
    }
}

// Deleting a bound buffer unbinds it from every target and from the bound vertex array, in the current context only. Vertex arrays
// that are not bound, and other contexts, keep the object (OpenGL ES 3.2, 5.1.2 and 5.1.3).
void GLStateTracker::unbind_buffers(const uint32_t* names, size_t n, bool here) {
    const uint32_t left = here ? 0 : kDeletedName;
    std::lock_guard<std::mutex> g(mu_);
    const uint32_t vao = vao_binding_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        if (!names[i]) continue;
        if (array_buffer_binding() == names[i]) array_buffer_binding_.store(left, std::memory_order_relaxed);
        if (element_array_buffer_binding_ == names[i]) element_array_buffer_binding_ = left;
        for (auto& [array, buffer] : vao_element_)
            if (buffer == names[i]) buffer = array == vao ? left : kDeletedName;
        for (auto& [target, buffer] : buffer_bindings_)
            if (buffer == names[i]) buffer = left;
    }
}

uint64_t GLStateTracker::picture_bytes(bool upload, uint64_t width, uint64_t height, uint64_t images, uint64_t pixel_bytes) const {
    if (!width || !height) return 0;
    PixelStore store;
    {
        std::lock_guard<std::mutex> g(mu_);
        store = upload ? unpack_ : pack_;
    }
    const uint64_t align = store.alignment;
    const uint64_t row = ((store.row_length ? store.row_length : width) * pixel_bytes + align - 1) & ~(align - 1);
    const uint64_t image = row * (store.image_height ? store.image_height : height);
    return (images ? image * (store.skip_images + images - 1) : 0) + row * (store.skip_rows + height - 1) + (store.skip_pixels + width) * pixel_bytes;
}
}  // namespace arm64emu
