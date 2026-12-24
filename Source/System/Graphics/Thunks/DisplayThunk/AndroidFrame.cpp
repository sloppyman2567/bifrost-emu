// AndroidFrame.cpp — an Android Vulkan app's finished image, drawn on its window (Android/Window/VulkanWindow.hpp).
//
// Android's Vulkan loader keeps the swapchain; the driver module hands over each presented image instead of copying it into
// its gralloc buffer. This file turns the module's record into the host device, queue family and semaphores.
#include "Bifrost/AndroidVulkanFrame.h"
#include "System/Android/Window/VulkanWindow.hpp"
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
#include <cerrno>
namespace arm64emu {
int DisplayThunk::present_android_frame(const bf_vulkan_frame& frame) {
    if (sys_dbg().vk_copy_frames) return -ENOTSUP;
    constexpr uint32_t kMaxWaits = 64;
    DisplayThunkImpl& d = *impl_;
    const VulkanDevice* owner = d.vk_device_of(thunk::VkObject::Queue, frame.queue);
    if (!owner || !owner->instance || !d.vk_lib_ || !frame.image || !frame.width || !frame.height || frame.wait_count > kMaxWaits)
        return -EINVAL;
    frost::VulkanFrameDevice device;
    device.instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(d.vk_lib_, "vkGetInstanceProcAddr"));
    device.device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(d.vk_lib_, "vkGetDeviceProcAddr"));
    if (!device.instance_proc || !device.device_proc || !d.textures()->queue_family(frame.queue, device.queue_family)) return -ENOTSUP;
    device.instance = reinterpret_cast<VkInstance>(owner->instance);
    device.physical = reinterpret_cast<VkPhysicalDevice>(owner->physical);
    device.device = reinterpret_cast<VkDevice>(owner->handle);
    device.queue = reinterpret_cast<VkQueue>(frame.queue);
    VkSemaphore waits[kMaxWaits];
    if (frame.wait_count) d.mem->read(frame.waits, waits, frame.wait_count * sizeof(VkSemaphore));
    frost::VulkanFrame image;
    image.image = reinterpret_cast<VkImage>(frame.image);
    image.format = static_cast<VkFormat>(frame.format);
    image.size = {frame.width, frame.height};
    image.waits = waits;
    image.wait_count = frame.wait_count;
    d.vk_android_frames_.store(true, std::memory_order_release);
    return frost::AndroidSurfaceManager::instance().present_vulkan(frame.surface, device, image);
}
}  // namespace arm64emu
