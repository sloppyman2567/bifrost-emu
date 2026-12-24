// VulkanWindow on the host's real driver: an app's images reach the pixels of an X11 window whatever their format, size and
// the window's, a swapchain follows its frames, and closing refuses the next one. Skips without a Vulkan driver; without
// an X server only the parts that need no pixels run, on a headless surface.
#include "System/Android/Window/VulkanWindow.hpp"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include <vector>

using frost::AndroidVulkanTarget;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "android_vulkan_window: failed at line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

template <typename T> static T structure(VkStructureType type) {
  T out{};
  out.sType = type;
  return out;
}

struct Gpu {
  frost::VulkanFrameDevice device;
  VkPhysicalDeviceMemoryProperties memory{};
  VkCommandPool pool = VK_NULL_HANDLE;
  template <typename Fn> Fn of(const char *name) const {
    auto fn = reinterpret_cast<Fn>(device.device ? device.device_proc(device.device, name) : nullptr);
    if (!fn) fn = reinterpret_cast<Fn>(device.instance_proc(device.instance, name));
    CHECK(fn);
    return fn;
  }
};
#define VK(gpu, name) (gpu).of<PFN_vk##name>("vk" #name)

static bool make_gpu(Gpu &gpu) {
  void *library = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!library) return false;
  gpu.device.instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
  gpu.device.device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(library, "vkGetDeviceProcAddr"));
  auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
  app.apiVersion = VK_API_VERSION_1_1;
  const char *extensions[] = {"VK_KHR_surface", "VK_KHR_xlib_surface", "VK_EXT_headless_surface"};
  auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
  info.pApplicationInfo = &app;
  info.enabledExtensionCount = 3;
  info.ppEnabledExtensionNames = extensions;
  if (VK(gpu, CreateInstance)(&info, nullptr, &gpu.device.instance) != VK_SUCCESS) return false;
  uint32_t count = 1;
  if (VK(gpu, EnumeratePhysicalDevices)(gpu.device.instance, &count, &gpu.device.physical) < 0 || !count) return false;
  std::vector<VkQueueFamilyProperties> families(16);
  count = 16;
  VK(gpu, GetPhysicalDeviceQueueFamilyProperties)(gpu.device.physical, &count, families.data());
  while (gpu.device.queue_family < count && !(families[gpu.device.queue_family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++gpu.device.queue_family;
  if (gpu.device.queue_family == count) return false;
  VK(gpu, GetPhysicalDeviceMemoryProperties)(gpu.device.physical, &gpu.memory);
  const float priority = 1;
  auto queue = structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
  queue.queueFamilyIndex = gpu.device.queue_family;
  queue.queueCount = 1;
  queue.pQueuePriorities = &priority;
  const char *swapchain = "VK_KHR_swapchain";
  auto device = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
  device.queueCreateInfoCount = device.enabledExtensionCount = 1;
  device.pQueueCreateInfos = &queue;
  device.ppEnabledExtensionNames = &swapchain;
  VkDevice made = VK_NULL_HANDLE;
  if (VK(gpu, CreateDevice)(gpu.device.physical, &device, nullptr, &made) != VK_SUCCESS) return false;
  gpu.device.device = made;
  VK(gpu, GetDeviceQueue)(made, gpu.device.queue_family, 0, &gpu.device.queue);
  auto pool = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
  pool.queueFamilyIndex = gpu.device.queue_family;
  return VK(gpu, CreateCommandPool)(made, &pool, nullptr, &gpu.pool) == VK_SUCCESS;
}

// An app's swapchain image, drawn in one colour. Each draw() signals a semaphore, as a frame's rendering does.
struct AppImage {
  Gpu &gpu;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkSemaphore drawn = VK_NULL_HANDLE;
  VkFormat format;
  VkExtent2D size;
  AppImage(Gpu &owner, VkFormat kind, uint32_t w, uint32_t h) : gpu(owner), format(kind), size{w, h} {
    auto info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    info.imageType = VK_IMAGE_TYPE_2D; info.format = kind; info.extent = {w, h, 1};
    info.mipLevels = info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    CHECK(VK(gpu, CreateImage)(gpu.device.device, &info, nullptr, &image) == VK_SUCCESS);
    VkMemoryRequirements need;
    VK(gpu, GetImageMemoryRequirements)(gpu.device.device, image, &need);
    auto allocate = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.allocationSize = need.size;
    while (!(need.memoryTypeBits >> allocate.memoryTypeIndex & 1)) ++allocate.memoryTypeIndex;
    CHECK(VK(gpu, AllocateMemory)(gpu.device.device, &allocate, nullptr, &memory) == VK_SUCCESS);
    CHECK(VK(gpu, BindImageMemory)(gpu.device.device, image, memory, 0) == VK_SUCCESS);
    auto semaphore = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    CHECK(VK(gpu, CreateSemaphore)(gpu.device.device, &semaphore, nullptr, &drawn) == VK_SUCCESS);
  }
  ~AppImage() {
    VK(gpu, QueueWaitIdle)(gpu.device.queue);
    VK(gpu, DestroySemaphore)(gpu.device.device, drawn, nullptr);
    VK(gpu, DestroyImage)(gpu.device.device, image, nullptr);
    VK(gpu, FreeMemory)(gpu.device.device, memory, nullptr);
  }
  frost::VulkanFrame draw(float r, float g, float b) {
    auto allocate = structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = gpu.pool; allocate.commandBufferCount = 1;
    VkCommandBuffer commands;
    CHECK(VK(gpu, AllocateCommandBuffers)(gpu.device.device, &allocate, &commands) == VK_SUCCESS);
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    VK(gpu, BeginCommandBuffer)(commands, &begin);
    auto barrier = structure<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    VK(gpu, CmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    const VkClearColorValue colour{{r, g, b, 0}};  // alpha is zero, as GPU producers often leave it
    VK(gpu, CmdClearColorImage)(commands, image, barrier.newLayout, &colour, 1, &barrier.subresourceRange);
    barrier.oldLayout = barrier.newLayout; barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = barrier.dstAccessMask; barrier.dstAccessMask = 0;
    VK(gpu, CmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VK(gpu, EndCommandBuffer)(commands);
    auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pCommandBuffers = &commands;
    submit.pSignalSemaphores = &drawn;
    CHECK(VK(gpu, QueueSubmit)(gpu.device.queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    frost::VulkanFrame frame;
    frame.image = image; frame.format = format; frame.size = size; frame.waits = &drawn; frame.wait_count = 1;
    return frame;
  }
};

// The window's colour at its middle once it is `want`, or what it stayed at.
static unsigned long pixel(Display *display, Window window, int x, int y, unsigned long want) {
  unsigned long seen = 0;
  for (int i = 0; i < 200; ++i, usleep(10000)) {
    XSync(display, False);
    if (XImage *image = XGetImage(display, window, x, y, 1, 1, AllPlanes, ZPixmap)) {
      seen = XGetPixel(image, 0, 0) & 0xffffff;
      XDestroyImage(image);
      if (seen == want) break;
    }
  }
  return seen;
}

static void window_pixels(Gpu &gpu, Display *display) {
  XSetWindowAttributes attributes{};
  attributes.override_redirect = True;  // no window manager, no focus
  const Window window = XCreateWindow(display, DefaultRootWindow(display), 0, 0, 128, 96, 0, CopyFromParent, InputOutput,
                                      CopyFromParent, CWOverrideRedirect, &attributes);
  XMapWindow(display, window);
  XSync(display, False);
  const AndroidVulkanTarget target{AndroidVulkanTarget::System::Xlib, display, window};
  {
    frost::VulkanWindow shown;
    AppImage plain(gpu, VK_FORMAT_R8G8B8A8_UNORM, 128, 96);
    CHECK(shown.present(gpu.device, target, plain.draw(0x12 / 255.f, 0x56 / 255.f, 0x9a / 255.f)) == 0);
    CHECK(pixel(display, window, 64, 48, 0x12569a) == 0x12569a);
    // An sRGB image: its bytes are the encoded colour (linear 0.5 is 188), and reach the screen unchanged.
    AppImage encoded(gpu, VK_FORMAT_R8G8B8A8_SRGB, 128, 96);
    CHECK(shown.present(gpu.device, target, encoded.draw(0.5f, 0, 1)) == 0);
    CHECK(pixel(display, window, 64, 48, 0xbc00ff) == 0xbc00ff);
    // Another size than the window's fills it, to its last pixel.
    AppImage small(gpu, VK_FORMAT_R8G8B8A8_UNORM, 32, 24);
    CHECK(shown.present(gpu.device, target, small.draw(0, 1, 0)) == 0);
    CHECK(pixel(display, window, 127, 95, 0x00ff00) == 0x00ff00);
    // The window grows, and the swapchain follows within a frame or two.
    XResizeWindow(display, window, 256, 160);
    XSync(display, False);
    for (int i = 0; i < 3; ++i) CHECK(shown.present(gpu.device, target, small.draw(1, 0, 0)) == 0);
    CHECK(pixel(display, window, 255, 159, 0xff0000) == 0xff0000);
    shown.drain();
  }
  XDestroyWindow(display, window);
  XSync(display, False);
}

int main() {
  XInitThreads();
  Gpu gpu;
  if (!make_gpu(gpu)) { std::puts("android_vulkan_window: SKIP, no Vulkan driver with window surfaces"); return 0; }
  const AndroidVulkanTarget headless{AndroidVulkanTarget::System::Headless};
  frost::VulkanWindow window;
  AppImage first(gpu, VK_FORMAT_R8G8B8A8_UNORM, 64, 48), second(gpu, VK_FORMAT_R8G8B8A8_UNORM, 96, 48);
  // More frames than copies can be in flight, of images in turn, and two sizes.
  for (int i = 0; i < 12; ++i) CHECK(window.present(gpu.device, headless, (i % 4 < 2 ? first : second).draw(1, 0, 0)) == 0);
  CHECK(window.device() == gpu.device.device);
  // A frame that is refused leaves its semaphore alone: it can still be waited for, here by the next present.
  frost::VulkanFrame odd = first.draw(0, 0, 1);
  odd.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  CHECK(window.present(gpu.device, headless, odd) == -ENOTSUP);
  odd.format = first.format;
  CHECK(window.present(gpu.device, headless, odd) == 0);
  window.drain();
  Display *display = XOpenDisplay(nullptr);
  if (display) window_pixels(gpu, display);
  window.close();
  CHECK(window.device() == VK_NULL_HANDLE);
  frost::VulkanFrame late = second.draw(0, 0, 1);
  CHECK(window.present(gpu.device, headless, late) == -ENODEV);
  std::printf("android_vulkan_window: checks passed%s\n", display ? "" : " (no X server: no pixels were read)");
  return 0;
}
