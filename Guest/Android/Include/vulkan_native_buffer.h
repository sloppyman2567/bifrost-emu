// Internal interface between the guest Vulkan HAL module (vulkan_hal.c) and
// its VK_ANDROID_native_buffer implementation (vulkan_native_buffer.c).
#pragma once

#include <stdatomic.h>
#include <vulkan/vulkan_core.h>

// Resolve a host-loader symbol to its guest DisplayThunk trampoline; NULL when
// the host does not export it (the loader treats that as unsupported).
__attribute__((visibility("hidden"))) void *bifrost_host_vk(const char *name);

// The host's vk##name, looked up once per call site.
#define HOST(name) ({ \
    static void *_Atomic resolved; \
    void *function = atomic_load_explicit(&resolved, memory_order_acquire); \
    if (!function) { \
        function = bifrost_host_vk(#name); \
        atomic_store_explicit(&resolved, function, memory_order_release); \
    } \
    (PFN_##name)function; \
})

// Whether the host can put a swapchain on this process's windows: its loader has the surface extensions, which every
// instance then gets.
__attribute__((visibility("hidden"))) int bf_vk_host_surfaces(void);

// The native-buffer entry points are driver-private: they are not in vk.xml,
// so the thunk table cannot provide them. NULL for any other name.
__attribute__((visibility("hidden")))
PFN_vkVoidFunction vulkan_native_buffer_symbol(const char *name);
