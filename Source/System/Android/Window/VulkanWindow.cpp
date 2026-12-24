#include "System/Android/Window/VulkanWindow.hpp"
#include "System/Core/TracyProfile.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
// The platform headers use nothing of these systems but the names of their handles.
struct wl_display;
struct wl_surface;
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
#include <vulkan/vulkan_wayland.h>
#include <vulkan/vulkan_xlib.h>

namespace frost {
namespace {
constexpr uint64_t kForever = UINT64_MAX;
// A window that gives no image back for this long shows nothing (a hidden one with a FIFO-only driver): the frame is
// dropped, and the app goes on.
constexpr uint64_t kAcquireTimeoutNs = 100'000'000;
constexpr uint64_t kCloseTimeoutNs = 2'000'000'000;

// Why frames of this process are not drawn on their window. Said once: every frame would answer the same.
int refuse(const char *why, int value = 0) {
  static std::atomic<bool> said{false};
  if (!said.exchange(true)) std::fprintf(stderr, "[vulkan] frames are copied by the CPU, not drawn on the window: %s (%d)\n", why, value);
  return -ENOTSUP;
}

bool srgb(VkFormat format) {
  return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// The window's format for frames of `wanted`: the same one, else another order of the same components. A blit converts
// between those without changing a value; between UNORM and SRGB it would re-encode the colours.
VkFormat pick_format(const std::vector<VkSurfaceFormatKHR> &offered, VkFormat wanted) {
  const bool encoded = srgb(wanted);
  const VkFormat order[] = {wanted, encoded ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM,
                            encoded ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                            encoded ? VK_FORMAT_A8B8G8R8_SRGB_PACK32 : VK_FORMAT_A8B8G8R8_UNORM_PACK32};
  for (VkFormat format : order)
    for (const VkSurfaceFormatKHR &have : offered)
      if (have.format == format && have.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return format;
  return VK_FORMAT_UNDEFINED;
}

bool frame_format(VkFormat format) {
  return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM || srgb(format);
}

template <typename T> T structure(VkStructureType type) {
  T out{};
  out.sType = type;
  return out;
}

bool same_size(VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; }
}  // namespace

#define INSTANCE_FUNCTIONS(X) \
  X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
  X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) X(GetPhysicalDeviceQueueFamilyProperties)
#define DEVICE_FUNCTIONS(X) \
  X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR) \
  X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
  X(CmdPipelineBarrier) X(CmdCopyImage) X(CmdBlitImage) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
  X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit)
struct VulkanWindow::Functions {
#define MEMBER(name) PFN_vk##name name = nullptr;
  INSTANCE_FUNCTIONS(MEMBER) DEVICE_FUNCTIONS(MEMBER)
#undef MEMBER
};

VulkanWindow::VulkanWindow() = default;
VulkanWindow::~VulkanWindow() { close(); }

VkDevice VulkanWindow::device() const {
  std::lock_guard lock(mu_);
  return device_.device;
}

// Everything that belongs to the app's device and does not depend on the window.
int VulkanWindow::use_device(const VulkanFrameDevice &device) {
  if (device_.device == device.device && device_.queue_family == device.queue_family && fn_) {
    device_.queue = device.queue;
    return 0;
  }
  release(kForever);
  auto fn = std::make_unique<Functions>();
#define RESOLVE_INSTANCE(name) \
  fn->name = reinterpret_cast<PFN_vk##name>(device.instance_proc(device.instance, "vk" #name)); \
  if (!fn->name) return refuse("the instance has no vk" #name);
#define RESOLVE_DEVICE(name) \
  fn->name = reinterpret_cast<PFN_vk##name>(device.device_proc(device.device, "vk" #name)); \
  if (!fn->name) return refuse("the device has no vk" #name);
  INSTANCE_FUNCTIONS(RESOLVE_INSTANCE) DEVICE_FUNCTIONS(RESOLVE_DEVICE)
#undef RESOLVE_INSTANCE
#undef RESOLVE_DEVICE
  uint32_t count = 0;
  fn->GetPhysicalDeviceQueueFamilyProperties(device.physical, &count, nullptr);
  std::vector<VkQueueFamilyProperties> families(count);
  fn->GetPhysicalDeviceQueueFamilyProperties(device.physical, &count, families.data());
  if (device.queue_family >= count || !(families[device.queue_family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
    return refuse("the app presents from a queue without graphics", int(device.queue_family));
  fn_ = std::move(fn);
  device_ = device;

  auto pool_info = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
  pool_info.queueFamilyIndex = device.queue_family;
  VkResult result = fn_->CreateCommandPool(device.device, &pool_info, nullptr, &pool_);
  slots_.resize(kSlots);
  for (Slot &slot : slots_) {
    auto allocate = structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool_;
    allocate.commandBufferCount = 1;
    auto fence = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    auto semaphore = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    if (result == VK_SUCCESS) result = fn_->AllocateCommandBuffers(device.device, &allocate, &slot.commands);
    if (result == VK_SUCCESS) result = fn_->CreateFence(device.device, &fence, nullptr, &slot.done);
    if (result == VK_SUCCESS) result = fn_->CreateSemaphore(device.device, &semaphore, nullptr, &slot.acquired);
  }
  if (result == VK_SUCCESS) return 0;
  release(kForever);
  return refuse("no command buffers", result);
}

int VulkanWindow::make_surface(const AndroidVulkanTarget &target) {
  VkResult result = VK_ERROR_EXTENSION_NOT_PRESENT;
  const auto create = [&](const char *name, const auto &info, auto type) {
    if (auto make = reinterpret_cast<decltype(type)>(device_.instance_proc(device_.instance, name)))
      result = make(device_.instance, &info, nullptr, &surface_);
  };
  switch (target.system) {
  case AndroidVulkanTarget::System::Wayland: {
    auto info = structure<VkWaylandSurfaceCreateInfoKHR>(VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR);
    info.display = static_cast<wl_display *>(target.display);
    info.surface = reinterpret_cast<wl_surface *>(target.window);
    create("vkCreateWaylandSurfaceKHR", info, PFN_vkCreateWaylandSurfaceKHR{});
    break;
  }
  case AndroidVulkanTarget::System::Xlib: {
    auto info = structure<VkXlibSurfaceCreateInfoKHR>(VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR);
    info.dpy = static_cast<Display *>(target.display);
    info.window = static_cast<Window>(target.window);
    create("vkCreateXlibSurfaceKHR", info, PFN_vkCreateXlibSurfaceKHR{});
    break;
  }
  case AndroidVulkanTarget::System::Headless: {
    auto info = structure<VkHeadlessSurfaceCreateInfoEXT>(VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT);
    create("vkCreateHeadlessSurfaceEXT", info, PFN_vkCreateHeadlessSurfaceEXT{});
    break;
  }
  case AndroidVulkanTarget::System::None: return refuse("the window has no layer for it");
  }
  if (result != VK_SUCCESS) { surface_ = VK_NULL_HANDLE; return refuse("no surface", result); }
  target_ = target;
  VkBool32 supported = VK_FALSE;
  fn_->GetPhysicalDeviceSurfaceSupportKHR(device_.physical, device_.queue_family, surface_, &supported);
  return supported ? 0 : refuse("the queue cannot present to the window", int(device_.queue_family));
}

int VulkanWindow::make_swapchain(const VulkanFrame &frame) {
  VkSurfaceCapabilitiesKHR caps{};
  VkResult result = fn_->GetPhysicalDeviceSurfaceCapabilitiesKHR(device_.physical, surface_, &caps);
  if (result != VK_SUCCESS) return refuse("no surface capabilities", result);
  uint32_t count = 0;
  fn_->GetPhysicalDeviceSurfaceFormatsKHR(device_.physical, surface_, &count, nullptr);
  std::vector<VkSurfaceFormatKHR> formats(count);
  fn_->GetPhysicalDeviceSurfaceFormatsKHR(device_.physical, surface_, &count, formats.data());
  formats.resize(count);
  const VkFormat format = pick_format(formats, frame.format);
  if (format == VK_FORMAT_UNDEFINED) return refuse("the window has no format for the app's", frame.format);

  // A layer whose alpha counts must not become opaque; one whose alpha means nothing may sit on a window without any.
  const VkCompositeAlphaFlagBitsKHR alphas[] = {
      frame.opaque ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR};
  const auto alpha = std::find_if(std::begin(alphas), std::end(alphas),
                                  [&](VkCompositeAlphaFlagBitsKHR bit) { return caps.supportedCompositeAlpha & bit; });
  if (alpha == std::end(alphas)) return refuse("the window cannot blend the app's alpha", int(caps.supportedCompositeAlpha));
  if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return refuse("the window's images take no copies");

  fn_->GetPhysicalDeviceSurfacePresentModesKHR(device_.physical, surface_, &count, nullptr);
  std::vector<VkPresentModeKHR> modes(count);
  fn_->GetPhysicalDeviceSurfacePresentModesKHR(device_.physical, surface_, &count, modes.data());
  modes.resize(count);
  VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  // always there
  for (VkPresentModeKHR wanted : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR})
    if (std::find(modes.begin(), modes.end(), wanted) != modes.end()) mode = wanted;

  auto info = structure<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
  info.surface = surface_;
  // One to draw into, one waiting and two the compositor may hold.
  info.minImageCount = std::max(caps.minImageCount + 1, 4u);
  if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
  info.imageFormat = format;
  info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  // An X11 window has a size of its own, and the frame is scaled to it. On Wayland the swapchain gives the layer its size,
  // which the layer's viewport scales to the frame it has in the window.
  info.imageExtent = caps.currentExtent;
  if (caps.currentExtent.width == UINT32_MAX)
    info.imageExtent = {std::clamp(frame.size.width, caps.minImageExtent.width, caps.maxImageExtent.width),
                        std::clamp(frame.size.height, caps.minImageExtent.height, caps.maxImageExtent.height)};
  if (!info.imageExtent.width || !info.imageExtent.height) return -EAGAIN;
  info.imageArrayLayers = 1;
  info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.preTransform = caps.currentTransform;
  info.compositeAlpha = *alpha;
  info.presentMode = mode;
  info.clipped = VK_TRUE;
  info.oldSwapchain = swapchain_;
  VkSwapchainKHR made = VK_NULL_HANDLE;
  result = fn_->CreateSwapchainKHR(device_.device, &info, nullptr, &made);
  wait_slots(kForever);
  destroy_swapchain();
  if (result != VK_SUCCESS) return refuse("no swapchain", result);
  swapchain_ = made;
  fn_->GetSwapchainImagesKHR(device_.device, swapchain_, &count, nullptr);
  images_.resize(count);
  fn_->GetSwapchainImagesKHR(device_.device, swapchain_, &count, images_.data());
  drawn_.assign(count, VK_NULL_HANDLE);
  auto semaphore = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
  for (VkSemaphore &drawn : drawn_)
    if ((result = fn_->CreateSemaphore(device_.device, &semaphore, nullptr, &drawn)) != VK_SUCCESS) {
      destroy_swapchain();
      return refuse("no semaphores", result);
    }
  format_ = format; extent_ = info.imageExtent;
  frame_format_ = frame.format; frame_size_ = frame.size; opaque_ = frame.opaque;
  stale_ = false;
  return 0;
}

void VulkanWindow::record(VkCommandBuffer commands, const VulkanFrame &frame, VkImage window_image) const {
  auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  fn_->BeginCommandBuffer(commands, &begin);
  VkImageMemoryBarrier barriers[2]{};
  for (VkImageMemoryBarrier &barrier : barriers) {
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  }
  VkImageMemoryBarrier &from = barriers[0], &to = barriers[1];
  from.image = frame.image; to.image = window_image;
  from.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; from.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  from.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  to.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; to.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  // The semaphores are waited for at the transfer stage, so the transitions start there too.
  fn_->CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
  const VkImageSubresourceLayers colour{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const bool same = same_size(frame.size, extent_);
  if (same && frame.format == format_) {
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = colour;
    region.extent = {extent_.width, extent_.height, 1};
    fn_->CmdCopyImage(commands, frame.image, from.newLayout, window_image, to.newLayout, 1, &region);
  } else {
    VkImageBlit region{};
    region.srcSubresource = region.dstSubresource = colour;
    region.srcOffsets[1] = {int32_t(frame.size.width), int32_t(frame.size.height), 1};
    region.dstOffsets[1] = {int32_t(extent_.width), int32_t(extent_.height), 1};
    fn_->CmdBlitImage(commands, frame.image, from.newLayout, window_image, to.newLayout, 1, &region,
                      same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
  }
  from.oldLayout = from.newLayout; to.oldLayout = to.newLayout;
  from.newLayout = to.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  from.srcAccessMask = from.dstAccessMask = to.dstAccessMask = 0;
  to.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  // The app's next use of its image waits for a semaphore signalled after this submission, for all commands.
  fn_->CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2,
                          barriers);
  fn_->EndCommandBuffer(commands);
}

int VulkanWindow::present(const VulkanFrameDevice &device, const AndroidVulkanTarget &target, const VulkanFrame &frame) {
  BIFROST_ZONE("present to window");
  std::lock_guard lock(mu_);
  if (closed_) return -ENODEV;
  if (!frame_format(frame.format)) return refuse("the app's format", frame.format);
  if (int error = use_device(device)) return error;
  Slot &slot = slots_[next_slot_];
  if (slot.busy && fn_->WaitForFences(device.device, 1, &slot.done, VK_TRUE, kForever) != VK_SUCCESS) return -EIO;
  slot.busy = false;

  if (surface_ && !(target == target_)) {
    wait_slots(kForever);
    destroy_swapchain();
    fn_->DestroySurfaceKHR(device.instance, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
  }
  if (!surface_)
    if (int error = make_surface(target)) return error;

  // An image of the window. None in time: the frame is dropped, but its semaphores still have to be waited for.
  uint32_t index = 0;
  VkResult acquired = VK_ERROR_OUT_OF_DATE_KHR;
  for (int attempt = 0; attempt < 2 && acquired == VK_ERROR_OUT_OF_DATE_KHR; ++attempt) {
    if (!swapchain_ || stale_ || frame.format != frame_format_ || !same_size(frame.size, frame_size_) || frame.opaque != opaque_)
      if (int error = make_swapchain(frame)) return error;
    BIFROST_ZONE("wait for a window image");
    acquired = fn_->AcquireNextImageKHR(device.device, swapchain_, kAcquireTimeoutNs, slot.acquired, VK_NULL_HANDLE, &index);
    stale_ = acquired == VK_ERROR_OUT_OF_DATE_KHR;
  }
  const bool have_image = acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR;
  if (acquired < 0 && acquired != VK_ERROR_OUT_OF_DATE_KHR) {
    release(kForever);
    return refuse("no window image", acquired);
  }

  std::vector<VkSemaphore> waits(frame.waits, frame.waits + frame.wait_count);
  if (have_image) {
    waits.push_back(slot.acquired);
    record(slot.commands, frame, images_[index]);
  }
  const std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_TRANSFER_BIT);
  auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
  submit.waitSemaphoreCount = uint32_t(waits.size());
  submit.pWaitSemaphores = waits.data();
  submit.pWaitDstStageMask = stages.data();
  if (have_image) {
    submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pCommandBuffers = &slot.commands;
    submit.pSignalSemaphores = &drawn_[index];
  }
  fn_->ResetFences(device.device, 1, &slot.done);
  VkResult result = fn_->QueueSubmit(device.queue, 1, &submit, have_image ? VK_NULL_HANDLE : slot.done);
  if (result != VK_SUCCESS) {
    release(kForever);
    return refuse("submission failed", result);
  }
  slot.busy = !have_image;
  next_slot_ = (next_slot_ + 1) % slots_.size();
  if (!have_image) return 0;

  auto info = structure<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
  info.waitSemaphoreCount = info.swapchainCount = 1;
  info.pWaitSemaphores = &drawn_[index];
  info.pSwapchains = &swapchain_;
  info.pImageIndices = &index;
  {
    std::unique_lock<std::mutex> commits;
    if (target.commits) commits = std::unique_lock(*target.commits);
    result = fn_->QueuePresentKHR(device.queue, &info);
    BIFROST_FRAME();
  }
  // After the present, so that the fence covers its wait for the semaphore too: nothing else says when that is over, and
  // destroying a swapchain does not wait for it.
  slot.busy = fn_->QueueSubmit(device.queue, 0, nullptr, slot.done) == VK_SUCCESS;
  if (result == VK_ERROR_OUT_OF_DATE_KHR) {
    stale_ = true;
  } else if (result == VK_SUBOPTIMAL_KHR || acquired == VK_SUBOPTIMAL_KHR) {
    // Also a driver's hint that it had to copy, which a new swapchain would not change: only another size counts.
    VkSurfaceCapabilitiesKHR caps{};
    stale_ = fn_->GetPhysicalDeviceSurfaceCapabilitiesKHR(device.physical, surface_, &caps) == VK_SUCCESS &&
             caps.currentExtent.width != UINT32_MAX && !same_size(caps.currentExtent, extent_);
  } else if (result != VK_SUCCESS) {
    release(kForever);  // the next frame starts over, and says what is wrong
  }
  return 0;
}

bool VulkanWindow::wait_slots(uint64_t timeout_ns) {
  for (Slot &slot : slots_) {
    if (!slot.busy) continue;
    if (fn_->WaitForFences(device_.device, 1, &slot.done, VK_TRUE, timeout_ns) == VK_TIMEOUT) return false;
    slot.busy = false;
  }
  return true;
}

// The slots are done.
void VulkanWindow::destroy_swapchain() {
  if (swapchain_) fn_->DestroySwapchainKHR(device_.device, swapchain_, nullptr);
  for (VkSemaphore drawn : drawn_)
    if (drawn) fn_->DestroySemaphore(device_.device, drawn, nullptr);
  swapchain_ = VK_NULL_HANDLE;
  images_.clear();
  drawn_.clear();
}

void VulkanWindow::release(uint64_t timeout_ns) {
  // When the graphics card has stopped, what it may still use is left behind rather than freed under it.
  if (fn_ && wait_slots(timeout_ns)) {
    destroy_swapchain();
    if (surface_) fn_->DestroySurfaceKHR(device_.instance, surface_, nullptr);
    for (Slot &slot : slots_) {
      if (slot.done) fn_->DestroyFence(device_.device, slot.done, nullptr);
      if (slot.acquired) fn_->DestroySemaphore(device_.device, slot.acquired, nullptr);
    }
    if (pool_) fn_->DestroyCommandPool(device_.device, pool_, nullptr);
  }
  forget();
}

void VulkanWindow::forget() {
  swapchain_ = VK_NULL_HANDLE; surface_ = VK_NULL_HANDLE; pool_ = VK_NULL_HANDLE;
  images_.clear(); drawn_.clear(); slots_.clear();
  next_slot_ = 0;
  target_ = {}; device_ = {};
  fn_.reset();
}

void VulkanWindow::drain() {
  std::lock_guard lock(mu_);
  wait_slots(kForever);
}

void VulkanWindow::close() {
  std::lock_guard lock(mu_);
  closed_ = true;
  release(kCloseTimeoutNs);
}

void VulkanWindow::abandon() {
  std::lock_guard lock(mu_);
  closed_ = true;
  forget();
}
}  // namespace frost
