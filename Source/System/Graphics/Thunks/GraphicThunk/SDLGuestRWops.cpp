#include "System/Graphics/Thunks/GraphicThunk/GraphicThunkInternal.hpp"

namespace arm64emu {

std::optional<uint64_t> GraphicThunk::call_guest_rwops_(CPU& cpu, const SymbolEntry& entry) {
    // SDL2's public SDL_RWops begins with five callbacks, in this order on
    // Linux LP64. The rest belongs to the stream and its callbacks, not SDL.
    constexpr size_t size = 0, seek = 8, read = 16, write = 24, close = 32;
#if defined(BIFROST_THUNK_HAVE_SDL2)
    static_assert(offsetof(SDL_RWops, size) == size && offsetof(SDL_RWops, seek) == seek &&
                  offsetof(SDL_RWops, read) == read && offsetof(SDL_RWops, write) == write &&
                  offsetof(SDL_RWops, close) == close);
#endif
    auto* mem = impl_->mem;
    const uint64_t context = cpu.regs[0];
    const bool endian_read = entry.sym == Sym::SDL_ReadLE16 ||
                             entry.sym == Sym::SDL_ReadLE32 || entry.sym == Sym::SDL_ReadBE32;
    const bool transfer = entry.sym == Sym::SDL_RWread || entry.sym == Sym::SDL_RWwrite;
    const uint64_t failed = (transfer || endian_read) ? 0 : UINT64_MAX;
    if (!context) return failed;
    // SDL-created files/memory still use native SDL. Only a context in
    // mapped *guest* storage follows this path; its callbacks are never
    // passed to host SDL or called as native pointers.
    if (!mem || !mem->is_mapped(mem->data_address(context), 1)) return std::nullopt;
    if (!impl_->glfw_cb_runner_) return failed;

    size_t slot, argc;
    int64_t args[] = {static_cast<int64_t>(context), static_cast<int64_t>(cpu.regs[1]),
                      static_cast<int64_t>(cpu.regs[2]), static_cast<int64_t>(cpu.regs[3])};
    switch (entry.sym) {
    case Sym::SDL_RWsize:  slot = size; argc = 1; break;
    case Sym::SDL_RWseek:  slot = seek; argc = 3; break;
    case Sym::SDL_RWtell:  slot = seek; argc = 3; args[1] = 0; args[2] = SEEK_CUR; break;
    case Sym::SDL_ReadLE16:
    case Sym::SDL_ReadLE32:
    case Sym::SDL_ReadBE32:
    case Sym::SDL_RWread:  slot = read; argc = 4; break;
    case Sym::SDL_RWwrite: slot = write; argc = 4; break;
    case Sym::SDL_RWclose: slot = close; argc = 1; break;
    default: return failed;
    }
    uint64_t callback;
    try {
        callback = mem->load<uint64_t>(context + slot);
        if (!callback || callback % 4) return failed;
        mem->check_access(callback, sizeof(uint32_t), Memory::GUEST_PROT_EXEC);
    } catch (const UnmappedMemory&) {
        return failed;
    }
    if (endian_read) {
        // Native SDL's helpers read one little- or big-endian object into
        // a zero-initialized temporary. Ours must be guest-addressable.
        const size_t width = entry.sym == Sym::SDL_ReadLE16 ? 2 : 4;
        const uint64_t buffer = mem->mmap_alloc(width, 0, false,
            Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE);
        if (!buffer) return 0;
        struct GuestBuffer {
            Memory& mem;
            uint64_t address;
            size_t length;
            ~GuestBuffer() { mem.untrack_allocation(address, length); }
        } cleanup{*mem, buffer, width};
        args[1] = static_cast<int64_t>(buffer);
        args[2] = static_cast<int64_t>(width);
        args[3] = 1;
        impl_->glfw_cb_runner_(cpu, callback, args, argc, nullptr, 0);
        uint8_t bytes[4] = {};
        try { mem->read(buffer, bytes, width); }
        catch (const UnmappedMemory&) { return 0; }
        uint64_t value = 0;
        for (size_t i = 0; i < width; ++i) {
            const size_t offset = entry.sym == Sym::SDL_ReadBE32 ? width - i - 1 : i;
            value |= uint64_t(bytes[i]) << (8 * offset);
        }
        return value;
    }
    // This guest runner also serves SDL's event callbacks. Pass buffers
    // through unchanged so the guest callback sees the original addresses
    // and item counts; it owns the actual I/O and may free itself on close.
    return impl_->glfw_cb_runner_(cpu, callback, args, argc, nullptr, 0);
}

} // namespace arm64emu
