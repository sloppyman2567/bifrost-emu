#pragma once

#include <cstdint>
#include <memory>
#include <mutex>

namespace arm64emu {

class Memory;
class CPU;
enum class Sym : uint8_t;

// The SDL2 conversion descriptor is a guest token, never a host pointer.
class SDLIconvBridge {
public:
    SDLIconvBridge();
    ~SDLIconvBridge();

    void bind(void* sdl2);
    uint64_t dispatch(Memory* mem, const CPU& cpu, Sym sym);
    std::mutex* mutex_for_fork();
    void clear();
    void abandon_unquiesced_child();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace arm64emu
