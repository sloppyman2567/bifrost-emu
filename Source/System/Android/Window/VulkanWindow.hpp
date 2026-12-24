#pragma once
// A swapchain of the host's Vulkan driver on one layer of an Android window. Android's Vulkan loader keeps the app's own
// swapchain, whose images only the app's device can read; each finished one is copied here by the graphics card and shown,
// so no pixel passes through the CPU.
//
// The images are shown as soon as they are handed over (MAILBOX, else IMMEDIATE): the caller holds a frame until its
// display-clock boundary (AndroidSurfaceManager::present_slot), as it does for OpenGL ES.
#include "System/Android/Window/WindowBackend.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include <vulkan/vulkan_core.h>

namespace frost {
// The app's device, as host handles, and the queue it presents with.
struct VulkanFrameDevice {
  PFN_vkGetInstanceProcAddr instance_proc = nullptr;
  PFN_vkGetDeviceProcAddr device_proc = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
};
// A finished image in PRESENT_SRC layout, left so. The waits are the semaphores its rendering signals.
struct VulkanFrame {
  VkImage image = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D size{};
  bool opaque = true;  // its alpha means nothing
  const VkSemaphore *waits = nullptr;
  uint32_t wait_count = 0;
};

class VulkanWindow {
public:
  VulkanWindow();
  ~VulkanWindow();
  VulkanWindow(const VulkanWindow &) = delete;
  VulkanWindow &operator=(const VulkanWindow &) = delete;

  // Shows a frame. The caller holds the queue. 0 when the waits were taken (a frame the window had no room for is
  // dropped); on a negative errno nothing was submitted and the frame can be shown another way. -ENOTSUP says why on
  // stderr, once per process.
  int present(const VulkanFrameDevice &device, const AndroidVulkanTarget &target, const VulkanFrame &frame);
  // Returns when no copy reads an app's image any more.
  void drain();
  // Before the layer or the device goes. Every later present is refused.
  void close();
  // For a process that is exiting, whose driver may be gone: closes without a call to it.
  void abandon();
  VkDevice device() const;

private:
  // One frame in flight.
  struct Slot {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;  // the copy and its presentation
    VkSemaphore acquired = VK_NULL_HANDLE;
    bool busy = false;  // submitted, and its fence not yet waited for
  };
  struct Functions;
  static constexpr size_t kSlots = 3;  // how many frames the app can be ahead, as with the three buffers of its queue

  int use_device(const VulkanFrameDevice &device);
  int make_surface(const AndroidVulkanTarget &target);
  int make_swapchain(const VulkanFrame &frame);
  void record(VkCommandBuffer commands, const VulkanFrame &frame, VkImage window_image) const;
  bool wait_slots(uint64_t timeout_ns);
  void destroy_swapchain();
  void release(uint64_t timeout_ns);
  void forget();

  mutable std::mutex mu_;
  bool closed_ = false;
  std::unique_ptr<Functions> fn_;
  VulkanFrameDevice device_;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  std::vector<Slot> slots_;
  size_t next_slot_ = 0;

  AndroidVulkanTarget target_;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  bool stale_ = false;  // the swapchain no longer fits the window
  VkFormat format_ = VK_FORMAT_UNDEFINED;
  VkExtent2D extent_{};
  std::vector<VkImage> images_;
  std::vector<VkSemaphore> drawn_;  // per image: the copy into it is done
  // The frames the swapchain was made for.
  VkFormat frame_format_ = VK_FORMAT_UNDEFINED;
  VkExtent2D frame_size_{};
  bool opaque_ = true;
};
}  // namespace frost
