// test_vulkan_null_renderpass.c — a begin-render-pass with null handles must
// not reach the driver.
//
// RADV dereferences VkRenderPassBeginInfo::renderPass and ::framebuffer before
// it validates either one (Mesa 26 faults at renderPass+0x48 with
// `mov 0x48(%r12),%r9d`), so a guest that passes VK_NULL_HANDLE kills the host
// process instead of getting a validation error: issue #8, Animal Revolt
// Battle Simulator, died there after resuming from a paused window.
//
// The thunk refuses the call with a warning and stops recording on that
// command buffer until the next vkBeginCommandBuffer, because the commands
// that follow (vkCmdEndRenderPass, the draws) need the pass that was never
// begun — the driver faults on those too (RADV: end-render-pass on the cached
// pass, +0x60). The buffer still submits, so this program exits 0 when the
// emulator survives both calls.
//
// Headless: no WSI, no display. Exit 77 = the host has no Vulkan loader/driver.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <vulkan/vulkan_core.h>

#define __NR_bifrost_dlopen 0x1002
#define __NR_bifrost_dlsym  0x1003

static void* dlopen_bf(const char* path, int mode) {
    return (void*)(long)syscall(__NR_bifrost_dlopen, path, (long)mode);
}
static void* dlsym_bf(void* handle, const char* name) {
    return (void*)(long)syscall(__NR_bifrost_dlsym, handle, name);
}

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  OK  %s\n", msg); } \
    else { printf(" FAIL  %s\n", msg); g_fail++; } \
} while (0)

int main(void) {
    void* vk = dlopen_bf("libvulkan.so.1", 1 /* RTLD_LAZY */);
    if (!vk) {
        printf("SKIP: host libvulkan unavailable\n");
        return 77;
    }

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym_bf(vk, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) {
        printf(" FAIL  dlsym vkGetInstanceProcAddr\n");
        return 1;
    }
    PFN_vkCreateInstance vkCreateInstance =
        (PFN_vkCreateInstance)vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices =
        (PFN_vkEnumeratePhysicalDevices)vkGetInstanceProcAddr(NULL, "vkEnumeratePhysicalDevices");
    PFN_vkCreateDevice vkCreateDevice =
        (PFN_vkCreateDevice)vkGetInstanceProcAddr(NULL, "vkCreateDevice");
    CHECK(vkCreateInstance && vkEnumeratePhysicalDevices && vkCreateDevice,
          "got instance entry points");
    if (g_fail) return 1;

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "bifrost-emu test_vulkan_null_renderpass";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, NULL, &instance);
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER) {
        printf("SKIP: host has no Vulkan driver\n");
        return 77;
    }
    CHECK(r == VK_SUCCESS && instance != VK_NULL_HANDLE, "vkCreateInstance");
    if (r != VK_SUCCESS) return 1;

    uint32_t pcount = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(instance, &pcount, &phys);
    if (r != VK_SUCCESS || !phys) {
        printf("SKIP: no physical device\n");
        return 77;
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkDevice device = VK_NULL_HANDLE;
    r = vkCreateDevice(phys, &dci, NULL, &device);
    if (r != VK_SUCCESS) {
        printf("SKIP: vkCreateDevice -> %d\n", (int)r);
        return 77;
    }

    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr =
        (PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(instance, "vkGetDeviceProcAddr");
    PFN_vkCreateCommandPool vkCreateCommandPool =
        (PFN_vkCreateCommandPool)vkGetDeviceProcAddr(device, "vkCreateCommandPool");
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers =
        (PFN_vkAllocateCommandBuffers)vkGetDeviceProcAddr(device, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer =
        (PFN_vkBeginCommandBuffer)vkGetDeviceProcAddr(device, "vkBeginCommandBuffer");
    PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass =
        (PFN_vkCmdBeginRenderPass)vkGetDeviceProcAddr(device, "vkCmdBeginRenderPass");
    PFN_vkCmdEndRenderPass vkCmdEndRenderPass =
        (PFN_vkCmdEndRenderPass)vkGetDeviceProcAddr(device, "vkCmdEndRenderPass");
    PFN_vkEndCommandBuffer vkEndCommandBuffer =
        (PFN_vkEndCommandBuffer)vkGetDeviceProcAddr(device, "vkEndCommandBuffer");
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle =
        (PFN_vkDeviceWaitIdle)vkGetDeviceProcAddr(device, "vkDeviceWaitIdle");
    CHECK(vkCreateCommandPool && vkAllocateCommandBuffers && vkBeginCommandBuffer &&
          vkCmdBeginRenderPass && vkCmdEndRenderPass && vkEndCommandBuffer,
          "got device entry points");
    if (g_fail) return 1;

    VkCommandPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    r = vkCreateCommandPool(device, &pci, NULL, &pool);
    CHECK(r == VK_SUCCESS && pool != VK_NULL_HANDLE, "vkCreateCommandPool");
    if (r != VK_SUCCESS) return 1;

    VkCommandBufferAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    r = vkAllocateCommandBuffers(device, &ai, &cmd);
    CHECK(r == VK_SUCCESS && cmd != VK_NULL_HANDLE, "vkAllocateCommandBuffers");
    if (r != VK_SUCCESS) return 1;

    // A render pass created and then destroyed: the handle the guest keeps
    // is dead, and the emulator's registry has to say so ("render pass
    // 0x... is stale") instead of handing a freed object to the driver.
    PFN_vkCreateRenderPass vkCreateRenderPass =
        (PFN_vkCreateRenderPass)vkGetDeviceProcAddr(device, "vkCreateRenderPass");
    PFN_vkDestroyRenderPass vkDestroyRenderPass =
        (PFN_vkDestroyRenderPass)vkGetDeviceProcAddr(device, "vkDestroyRenderPass");
    VkRenderPass dead_pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass && vkDestroyRenderPass) {
        VkAttachmentDescription att = {0};
        att.format = VK_FORMAT_B8G8R8A8_UNORM;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref = {0};
        ref.attachment = 0;
        ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkSubpassDescription sub = {0};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo rpci = {0};
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 1;
        rpci.pAttachments = &att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        r = vkCreateRenderPass(device, &rpci, NULL, &dead_pass);
        CHECK(r == VK_SUCCESS && dead_pass != VK_NULL_HANDLE,
              "vkCreateRenderPass");
        if (r == VK_SUCCESS && dead_pass) {
            vkDestroyRenderPass(device, dead_pass, NULL);
            CHECK(1, "vkDestroyRenderPass");
        }
    }

    // Two rounds: the buffer must recover once vkBeginCommandBuffer resets
    // it, so a second frame like the first still records and submits.
    for (int round = 0; round < 3; round++) {
        VkCommandBufferBeginInfo bi = {0};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        r = vkBeginCommandBuffer(cmd, &bi);
        CHECK(r == VK_SUCCESS, "vkBeginCommandBuffer");
        if (r != VK_SUCCESS) return 1;

        VkRenderPassBeginInfo rpbi = {0};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        // Rounds 0 and 1 use the null handle from the bug report; round 2
        // uses the destroyed one.
        rpbi.renderPass = (round < 2) ? VK_NULL_HANDLE : dead_pass;
        rpbi.framebuffer = VK_NULL_HANDLE;
        rpbi.renderArea.extent.width = 64;
        rpbi.renderArea.extent.height = 64;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cmd);
        CHECK(1, round < 2 ? "survived a null begin/end render pass"
                           : "survived a destroyed begin/end render pass");
        r = vkEndCommandBuffer(cmd);
        CHECK(r == VK_SUCCESS, "vkEndCommandBuffer");
        if (r != VK_SUCCESS) return 1;
    }

    if (vkDeviceWaitIdle) vkDeviceWaitIdle(device);

    if (g_fail) {
        printf("NULL RENDER PASS TEST FAILED (%d)\n", g_fail);
        return 1;
    }
    printf("NULL RENDER PASS TEST PASSED\n");
    return 0;
}
