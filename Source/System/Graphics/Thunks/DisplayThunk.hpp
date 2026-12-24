// DisplayThunk.hpp — DisplayThunk: forward guest display/Vulkan/
// Wayland/X11/GBM calls to host.
//
// DisplayThunk handles the modern display stack:
//   - Vulkan (libvulkan.so): vkCreateInstance, vkCreateDevice,
//     vkCreateSwapchainKHR, vkQueuePresentKHR, vkAcquireNextImageKHR,
//     vkAllocateCommandBuffers, vkQueueSubmit, etc.
//   - Wayland (libwayland-client.so): wl_display_connect,
//     wl_display_disconnect, wl_display_dispatch, wl_proxy_marshal.
//   - X11 (libX11.so.6): XOpenDisplay, XCloseDisplay, XCreateWindow,
//     XMapWindow, XFlush, XPending, XNextEvent.
//   - XShm (libXext.so): XShmCreateImage, XShmAttach, XShmPutImage, etc.
//   - GLX (libGLX.so.2): glXChooseVisual, glXCreateContext, glXMakeCurrent.
//   - XRandR (libXrandr.so.2): XRRGetScreenResources, XRRGetCrtcInfo.
//   - Xkb (libXkblib.so): XkbGetMap, XkbGetState.
//   - GBM (libgbm.so.1): gbm_create_device, gbm_bo_create, gbm_bo_destroy.
//   - DMA-BUF (no library — ioctls on /dev/dri/card0).
//
// The thunk shares the __NR_bifrost_thunk syscall number with
// GraphicThunk and AudioThunk — the dispatcher routes by symbol_id,
// which is per-thunk.
//
// Limitations:
//   - Vulkan thunking is the hardest case because Vulkan passes around
//     opaque VkInstance/VkDevice/VkQueue handles (uint64_t on AArch64).
//     Translating these between guest and host requires a handle table
//     (guest handle → host handle). The thunk maintains this table
//     for vkCreateInstance/vkCreateDevice but NOT for every entry point.
//   - Wayland's wl_proxy_marshal is variadic — we thunk the fixed-arg
//     subset ( wl_display_connect, wl_display_disconnect, etc.) and
//     stub the rest.
//   - X11 pointer args (Display*, Window, GC) are translated via the
//     emulator's Memory. Works for heap-allocated structs; stack
//     structs with pointers to other stack structs may break.
//   - GBM/DMA-BUF require DRM fd translation — currently stubbed.
//
// On by default; BIFROST_NO_THUNK_DISPLAY=1 disables it.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
struct bf_vulkan_frame;  // Bifrost/AndroidVulkanFrame.h
namespace arm64emu {
namespace thunk { struct Spec; }
class Memory;
class CPU;
class DisplayProxy;
struct DisplayThunkImpl;
struct SymbolEntry;  // defined in frost_graphics/thunk_common.hpp
class DisplayThunk {
public:
    DisplayThunk();
    ~DisplayThunk();
    DisplayThunk(const DisplayThunk&) = delete;
    DisplayThunk& operator=(const DisplayThunk&) = delete;
    bool enabled() const;
    bool init(Memory& mem);
    uint64_t resolve(const std::string& lib, const std::string& sym);
    size_t enumerate_symbols(const std::string& lib,
        const std::function<void(const std::string&, uint64_t)>& cb) const;
    int64_t dispatch(CPU& cpu, uint32_t symbol_id);
    // Guest Wayland listener delivery: fn(data, proxy, ...) via the
    // emulator's borrow-CPU helper (same shape as the GLFW runner).
    using WlCbRunner = std::function<uint64_t(
        CPU& cpu, uint64_t fn, const int64_t* iargs, size_t n_iargs)>;
    void set_wl_cb_runner(WlCbRunner runner);
    // Guest-fd -> host-fd translation for wl fd-passing (forwards to
    // the proxy; mirrors AndroidSurfaceManager's resolver).
    void set_wl_fd_resolver(std::function<int(int)> r);
    // Host-fd -> guest-fd publisher for inbound keymap/data fds.
    // forwards to the proxy; wired by the emulator (dup + HostNode).
    using WlFdPublisher = std::function<int(int host_fd)>;
    void set_wl_fd_publisher(WlFdPublisher p);
    size_t symbol_count() const;
    uint64_t trampoline_base() const;
    // Android --android driver: ensure the backend-owned window exists eagerly
    // (so ANativeWindow_fromSurface returns a valid shim without a prior
    // guest ANativeWindow call). Returns whether a native EGL binding is available.
    bool ensure_android_window();
    // Draws a Vulkan app's finished image on its window (AndroidFrame.cpp; AndroidSurfaceManager::present_vulkan's result).
    // Throws EmuError when the record's semaphores are not readable.
    int present_android_frame(const bf_vulkan_frame& frame);
    static constexpr uint64_t SYSCALL_NUMBER = 0x1000;
    static constexpr uint64_t TRAMPOLINE_SIZE = 16;
    static constexpr uint64_t MAX_SYMBOLS = 2048;  // 32 KiB page
    static constexpr uint32_t ID_BASE = 0x2000;
    static constexpr uint32_t ID_MASK = 0x3000;
    // Dispatch flags (bitmask in the `flags` field of SymbolEntry).
    // These mirror GraphicThunk's flags so the same dispatch logic works.
    static constexpr uint8_t THUNK_RET_STRING    = 1u << 0;
    static constexpr uint8_t THUNK_SHADER_SOURCE = 1u << 1;
    static constexpr uint8_t THUNK_GET_PROC      = 1u << 3;
    static constexpr uint8_t THUNK_PROXY         = 1u << 4;
    static constexpr uint8_t THUNK_VULKAN        = 1u << 5;
    static constexpr uint8_t THUNK_ANDROID_WINDOW = 1u << 7;
 private:
    std::unique_ptr<DisplayThunkImpl> impl_;
    void register_function_(const char* const* sonames, uint32_t n_sonames, const thunk::Spec& spec, void* host_fn,
                            uint16_t pointer_args, uint8_t n_stack, uint8_t flags);
    void write_trampoline_(Memory& mem, uint64_t addr, uint32_t sym_id);
    void register_known_symbols_();
    uint64_t proxy_dispatch_(CPU& cpu, const std::string& sym_name);
    void deliver_wl_events_(CPU& cpu);
    int64_t display_call_(CPU& cpu, const SymbolEntry& entry, bool trace);
    void vk_call_(CPU& cpu, const SymbolEntry& entry, bool trace);  // VulkanCall.cpp
    void vk_arm_(CPU& cpu, const SymbolEntry& entry, bool trace);   // Vulkan.cpp, with these three
    void vk_free_memory_(CPU& cpu, void* host_fn);
    void vk_map_memory_(CPU& cpu, void* host_fn, bool map2, bool trace);
    void vk_unmap_memory_(CPU& cpu, void* host_fn, bool unmap2);
    DisplayProxy* proxy();
};
} // namespace arm64emu
