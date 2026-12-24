#pragma once

#include <stdint.h>

// A frame the Vulkan driver module (Guest/Android/Adapters/vulkan_native_buffer.c) asks the host to draw on the window it
// belongs to: the record of window operation 40. Vulkan objects are the host's handles.
struct bf_vulkan_frame {
    uint64_t surface;  // the host surface stamped into the buffer (AndroidGralloc.h)
    uint64_t queue;    // the app presents with it, and holds it during the call
    uint64_t image;    // in PRESENT_SRC layout, and left so
    uint64_t waits;    // address of wait_count VkSemaphore handles
    uint32_t wait_count;
    uint32_t format;   // VkFormat
    uint32_t width, height;
};
#ifdef __cplusplus
static_assert(sizeof(struct bf_vulkan_frame) == 48, "bf_vulkan_frame layout");
#else
_Static_assert(sizeof(struct bf_vulkan_frame) == 48, "bf_vulkan_frame layout");
#endif
