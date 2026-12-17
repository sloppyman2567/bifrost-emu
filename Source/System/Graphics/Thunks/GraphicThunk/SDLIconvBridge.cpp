#include "System/Graphics/Thunks/GraphicThunk/SDLIconvBridge.hpp"
#include "System/Graphics/Thunks/SymbolIds.hpp"
#include "System/Core/CPU.hpp"
#include "System/Memory/Memory.hpp"

#if defined(BIFROST_THUNK_HAVE_SDL2)
#include <SDL2/SDL.h>
#include <array>
#include <atomic>
#include <exception>
#include <dlfcn.h>
#include <unordered_map>
#include <vector>
#endif

namespace arm64emu {

struct SDLIconvBridge::State {
    std::mutex mu;
#if defined(BIFROST_THUNK_HAVE_SDL2)
    decltype(&SDL_iconv_open) open = nullptr;
    decltype(&SDL_iconv) convert = nullptr;
    decltype(&SDL_iconv_close) close = nullptr;
    std::unordered_map<uint64_t, SDL_iconv_t> descriptors;
    std::atomic<uint64_t> next{0x700000000000};
    ~State() { clear(); }
    void clear() {
        for (auto [_, cd] : descriptors) close(cd);
        descriptors.clear();
    }
#endif
};

SDLIconvBridge::SDLIconvBridge() = default;
SDLIconvBridge::~SDLIconvBridge() = default;

void SDLIconvBridge::bind(void* sdl2) {
#if defined(BIFROST_THUNK_HAVE_SDL2)
    if (!sdl2) return;
    auto state = std::make_unique<State>();
    state->open = reinterpret_cast<decltype(state->open)>(dlsym(sdl2, "SDL_iconv_open"));
    state->convert = reinterpret_cast<decltype(state->convert)>(dlsym(sdl2, "SDL_iconv"));
    state->close = reinterpret_cast<decltype(state->close)>(dlsym(sdl2, "SDL_iconv_close"));
    if (state->open && state->convert && state->close) state_ = std::move(state);
#else
    (void)sdl2;
#endif
}

std::mutex* SDLIconvBridge::mutex_for_fork() { return state_ ? &state_->mu : nullptr; }

void SDLIconvBridge::clear() {
#if defined(BIFROST_THUNK_HAVE_SDL2)
    if (!state_) return;
    std::lock_guard lock(state_->mu);
    state_->clear();
#endif
}

void SDLIconvBridge::abandon_unquiesced_child() {
#if defined(BIFROST_THUNK_HAVE_SDL2)
    // The fallback fork may have copied a locked mutex or a changing map.
    // Don't inspect or destroy the inherited map. The backend functions
    // are immutable and the token counter is atomic; the child can open
    // new descriptors without reusing the old tokens.
    const auto* inherited = state_.release();
    if (!inherited) return;
    try {
        auto fresh = std::make_unique<State>();
        fresh->open = inherited->open;
        fresh->convert = inherited->convert;
        fresh->close = inherited->close;
        fresh->next.store(inherited->next.load(std::memory_order_relaxed), std::memory_order_relaxed);
        state_ = std::move(fresh);
    } catch (const std::bad_alloc&) {
        // Descriptors remain unavailable in this child on allocation failure.
    }
#endif
}

#if defined(BIFROST_THUNK_HAVE_SDL2)
namespace {
constexpr size_t kMaxBytes = 16 << 20;
constexpr size_t kMaxDescriptors = 4096;
constexpr size_t kMaxName = 256;

bool read_name(Memory& mem, uint64_t addr, std::array<char, kMaxName>& name) {
    if (!addr || addr > UINT64_MAX - name.size()) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        name[i] = mem.load<char>(addr + i);
        if (name[i] == '\0') return true;
    }
    return false;
}

// The guest and SDL2 both use LP64, but *buffer is a guest address. SDL
// must see local cursor/count variables; reconstruct guest addresses from
// bytes consumed/produced rather than writing back any host pointer.
struct Cursor {
    uint64_t slot, count_slot;
    uint64_t address = 0;
    size_t count = 0;

    bool load(Memory& mem, uint8_t access) {
        if (!slot) return true;
        address = mem.load<uint64_t>(slot);
        if (!address) return true;  // NULL cursor: iconv reset/flush convention
        if (!count_slot) return false;
        count = mem.load<uint64_t>(count_slot);
        if (count > kMaxBytes || count > UINT64_MAX - address) return false;
        mem.check_access(slot, sizeof(uint64_t), Memory::GUEST_PROT_WRITE);
        mem.check_access(count_slot, sizeof(uint64_t), Memory::GUEST_PROT_WRITE);
        if (count) mem.check_access(address, count, access);
        return true;
    }

    void publish(Memory& mem, size_t remaining) const {
        if (!address || remaining == count) return;
        mem.store<uint64_t>(slot, address + (count - remaining));
        mem.store<uint64_t>(count_slot, remaining);
    }
};
} // namespace
#endif

uint64_t SDLIconvBridge::dispatch(Memory* mem, const CPU& cpu, Sym sym) {
#if defined(BIFROST_THUNK_HAVE_SDL2)
    if (!state_ || !mem) return SDL_ICONV_ERROR;
    auto& state = *state_;
    const uint64_t token = cpu.regs[0];
    try {
        if (sym == Sym::SDL_iconv_open) {
            std::array<char, kMaxName> to, from;
            if (!read_name(*mem, token, to) || !read_name(*mem, cpu.regs[1], from))
                return SDL_ICONV_ERROR;
            std::lock_guard lock(state.mu);
            const uint64_t id = state.next.load(std::memory_order_relaxed);
            if (state.descriptors.size() >= kMaxDescriptors || id == UINT64_MAX)
                return SDL_ICONV_ERROR;
            SDL_iconv_t cd = state.open(to.data(), from.data());
            if (!cd || cd == reinterpret_cast<SDL_iconv_t>(-1)) return SDL_ICONV_ERROR;
            state.next.store(id + 1, std::memory_order_relaxed);
            try {
                state.descriptors.emplace(id, cd);
            } catch (...) {
                state.close(cd);
                throw;
            }
            return id;
        }
        if (sym == Sym::SDL_iconv_close) {
            std::lock_guard lock(state.mu);
            auto it = state.descriptors.find(token);
            if (it == state.descriptors.end()) return SDL_ICONV_ERROR;
            int ret = state.close(it->second);
            state.descriptors.erase(it);
            return static_cast<uint64_t>(ret);
        }
        if (sym != Sym::SDL_iconv) return SDL_ICONV_ERROR;

        Cursor in{cpu.regs[1], cpu.regs[2]}, out{cpu.regs[3], cpu.regs[4]};
        if (!in.load(*mem, Memory::GUEST_PROT_READ) || !out.load(*mem, Memory::GUEST_PROT_WRITE) ||
            (in.address && !out.address)) return SDL_ICONV_ERROR;
        std::vector<char> src(in.count), dst(out.count);
        if (in.count) mem->read(in.address, src.data(), src.size());
        // A non-NULL zero-length buffer isn't the same as a NULL/reset
        // argument. Provide an address without allowing an actual byte read.
        char zero_in = 0, zero_out = 0;
        const char* read = in.count ? src.data() : &zero_in;
        char* write = out.count ? dst.data() : &zero_out;
        size_t unread = in.count, unwritten = out.count;
        size_t rc;
        {
            // Serializes convert with close/fork without taking a Memory
            // lock or invoking guest callbacks while the descriptor is live.
            std::lock_guard lock(state.mu);
            auto it = state.descriptors.find(token);
            if (it == state.descriptors.end()) return SDL_ICONV_ERROR;
            rc = state.convert(it->second, in.address ? &read : nullptr, in.address ? &unread : nullptr,
                               out.address ? &write : nullptr, out.address ? &unwritten : nullptr);
        }
        if (unread > in.count || unwritten > out.count) return SDL_ICONV_ERROR;
        const size_t written = out.count - unwritten;
        if (written) mem->write(out.address, dst.data(), written);
        // GLIBC/SDL advance the cursors even on E2BIG, EILSEQ and EINVAL
        // when they converted a valid prefix first.
        in.publish(*mem, unread);
        out.publish(*mem, unwritten);
        return rc;
    } catch (const std::exception&) {
        return SDL_ICONV_ERROR;
    }
#else
    (void)mem;
    (void)cpu;
    (void)sym;
    return UINT64_MAX;
#endif
}

} // namespace arm64emu
