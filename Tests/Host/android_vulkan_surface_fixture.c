// ManagedVulkanSurface's native half: renders into an Android Surface the way a Vulkan app does, through Android's own
// loader. Frame i is one colour, (16 * (i + 1), 32, 200), in RGBA.
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <jni.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>

enum { MAX_IMAGES = 8 };
static PFN_vkGetInstanceProcAddr instance_proc;
#define VK(name) ((PFN_##name)instance_proc(instance, #name))
#define MUST(condition, what) do { if (!(condition)) { snprintf(text, size, "failed: %s", what); goto done; } } while (0)

static long now_ms(void) {
    struct timespec at;
    clock_gettime(CLOCK_MONOTONIC, &at);
    return at.tv_sec * 1000 + at.tv_nsec / 1000000;
}

static void render(ANativeWindow *window, int frames, int mailbox, char *text, size_t size) {
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore ready = VK_NULL_HANDLE, drawn = VK_NULL_HANDLE;
    const char *const instance_extensions[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .enabledExtensionCount = 2,
                                                .ppEnabledExtensionNames = instance_extensions};
    MUST(VK(vkCreateInstance)(&instance_info, NULL, &instance) == VK_SUCCESS, "instance");
    const VkAndroidSurfaceCreateInfoKHR surface_info = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = window};
    MUST(VK(vkCreateAndroidSurfaceKHR)(instance, &surface_info, NULL, &surface) == VK_SUCCESS, "surface");
    uint32_t count = 1;
    VkPhysicalDevice gpu;
    MUST(VK(vkEnumeratePhysicalDevices)(instance, &count, &gpu) >= 0 && count, "graphics card");
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    const char *const device_extension = "VK_KHR_swapchain";
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
                                            .enabledExtensionCount = 1, .ppEnabledExtensionNames = &device_extension};
    MUST(VK(vkCreateDevice)(gpu, &device_info, NULL, &device) == VK_SUCCESS, "device");
    VkQueue queue;
    VK(vkGetDeviceQueue)(device, 0, 0, &queue);
    VkSurfaceCapabilitiesKHR caps;
    MUST(VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(gpu, surface, &caps) == VK_SUCCESS, "capabilities");
    const VkSwapchainCreateInfoKHR swapchain_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = 3, .imageFormat = VK_FORMAT_R8G8B8A8_UNORM,
        .imageExtent = caps.currentExtent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        .presentMode = mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    MUST(VK(vkCreateSwapchainKHR)(device, &swapchain_info, NULL, &swapchain) == VK_SUCCESS, "swapchain");
    VkImage images[MAX_IMAGES];
    count = MAX_IMAGES;
    MUST(VK(vkGetSwapchainImagesKHR)(device, swapchain, &count, images) == VK_SUCCESS, "images");
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool)(device, &pool_info, NULL, &pool);
    const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    VkCommandBuffer commands;
    MUST(VK(vkAllocateCommandBuffers)(device, &allocate, &commands) == VK_SUCCESS, "commands");
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK(vkCreateFence)(device, &fence_info, NULL, &fence);
    VK(vkCreateSemaphore)(device, &semaphore_info, NULL, &ready);
    VK(vkCreateSemaphore)(device, &semaphore_info, NULL, &drawn);
    const long start = now_ms();
    for (int frame = 0; frame < frames; ++frame) {
        uint32_t index;
        MUST(VK(vkAcquireNextImageKHR)(device, swapchain, 5000000000ull, ready, VK_NULL_HANDLE, &index) >= 0, "acquire");
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK(vkBeginCommandBuffer)(commands, &begin);
        const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[index], .subresourceRange = all};
        VK(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        const VkClearColorValue colour = {.float32 = {(float)(16 * (frame % 15 + 1)) / 255, 32.f / 255, 200.f / 255, 1}};
        VK(vkCmdClearColorImage)(commands, images[index], barrier.newLayout, &colour, 1, &all);
        barrier.oldLayout = barrier.newLayout; barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.srcAccessMask = barrier.dstAccessMask; barrier.dstAccessMask = 0;
        VK(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        VK(vkEndCommandBuffer)(commands);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &ready, .pWaitDstStageMask = &stage,
                                     .commandBufferCount = 1, .pCommandBuffers = &commands, .signalSemaphoreCount = 1, .pSignalSemaphores = &drawn};
        MUST(VK(vkQueueSubmit)(queue, 1, &submit, fence) == VK_SUCCESS, "submit");
        const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &drawn,
                                          .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
        MUST(VK(vkQueuePresentKHR)(queue, &present) >= 0, "present");
        MUST(VK(vkWaitForFences)(device, 1, &fence, VK_TRUE, 5000000000ull) == VK_SUCCESS, "frame");
        VK(vkResetFences)(device, 1, &fence);
    }
    snprintf(text, size, "rendered %ux%u frames=%d images=%u ms=%ld", caps.currentExtent.width, caps.currentExtent.height, frames, count, now_ms() - start);
done:
    if (device) {
        VK(vkDeviceWaitIdle)(device);
        if (ready) VK(vkDestroySemaphore)(device, ready, NULL);
        if (drawn) VK(vkDestroySemaphore)(device, drawn, NULL);
        if (fence) VK(vkDestroyFence)(device, fence, NULL);
        if (pool) VK(vkDestroyCommandPool)(device, pool, NULL);
        if (swapchain) VK(vkDestroySwapchainKHR)(device, swapchain, NULL);
        VK(vkDestroyDevice)(device, NULL);
    }
    if (surface) VK(vkDestroySurfaceKHR)(instance, surface, NULL);
    if (instance) VK(vkDestroyInstance)(instance, NULL);
}

JNIEXPORT jstring JNICALL Java_org_bifrost_fixture_ManagedVulkanSurface_render(JNIEnv *env, jclass type, jobject surface, jint frames,
                                                                              jboolean mailbox) {
    (void)type;
    char text[160] = "failed: no Vulkan library";
    if (!instance_proc) {
        void *library = dlopen("libvulkan.so", RTLD_NOW);
        if (library) instance_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    }
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (instance_proc && window) render(window, frames, mailbox, text, sizeof text);
    if (window) ANativeWindow_release(window);
    return (*env)->NewStringUTF(env, text);
}
