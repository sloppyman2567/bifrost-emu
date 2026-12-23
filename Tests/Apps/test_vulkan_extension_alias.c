// test_vulkan_extension_alias.c — a core command newer than the instance,
// reached through an enabled extension, must run.
//
// Animal Revolt Battle Simulator (issue #8) creates a Vulkan 1.1 instance,
// enables VK_KHR_create_renderpass2 and calls vkCreateRenderPass2KHR. Android's
// loader resolves that alias to the host's core symbol, so the emulator sees
// vkCreateRenderPass2. Its version gate refused every one of those calls, the
// game drew with a null render pass, and the screen stayed black. A core
// command beyond the instance version must not be called by its core name
// (vkGetDeviceProcAddr may answer NULL for it), so the emulator calls the
// extension's own entry for the device instead.
//
// This program asks for the core names the way the Android loader hands them
// over, and checks:
//   * without the extension, vkGetDeviceProcAddr answers NULL for vkCreateRenderPass2, and the library's own symbol,
//     which always exists, refuses the call (VK_ERROR_FEATURE_NOT_PRESENT): the gate stays;
//   * with it, vkCreateRenderPass2 (device command), vkCmdBeginRenderPass2 /
//     vkCmdEndRenderPass2 (command-buffer commands) and, when the device has
//     VK_KHR_synchronization2, vkQueueSubmit2 (queue command) run, and the
//     pass's clear colour reads back from the image;
//   * a probe instance that asks for Vulkan 1.3 and is destroyed (Umamusume JP) does not change what a device of the
//     1.1 instance may call: its vkCreateRenderPass2 still goes through the extension, while the probe lives and after;
//     nor does a 1.3 instance created before the device is, which is the latest create at that point;
//   * a device on a physical device the emulator knows only from vkEnumeratePhysicalDeviceGroups, bound by the latest
//     create (1.3) though it was made under a 1.1 instance, still reaches vkCreateRenderPass2 through the extension: the
//     driver gave it no core entry, and the emulator asks the driver.
//
// Headless: no WSI, no display. Exit 77 = no Vulkan, or the device lacks
// VK_KHR_create_renderpass2.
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

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkInstance instance;
#define IPROC(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define DPROC(dev, name) PFN_##name name = (PFN_##name)gdpa(dev, #name)

static int has_extension(VkPhysicalDevice phys, const char* name) {
    IPROC(vkEnumerateDeviceExtensionProperties);
    uint32_t n = 0;
    if (!vkEnumerateDeviceExtensionProperties ||
        vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL) != VK_SUCCESS || !n)
        return 0;
    VkExtensionProperties* list = calloc(n, sizeof(*list));
    int found = 0;
    if (list && vkEnumerateDeviceExtensionProperties(phys, NULL, &n, list) >= 0)
        for (uint32_t i = 0; i < n && !found; i++)
            found = !strcmp(list[i].extensionName, name);
    free(list);
    return found;
}

static VkDevice make_device(VkPhysicalDevice phys, const char* const* exts, uint32_t n_exts,
                            const void* chain) {
    IPROC(vkCreateDevice);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = chain;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = n_exts;
    dci.ppEnabledExtensionNames = exts;
    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(phys, &dci, NULL, &device) != VK_SUCCESS) return VK_NULL_HANDLE;
    return device;
}

static uint32_t memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    IPROC(vkGetPhysicalDeviceMemoryProperties);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

// A one-subpass colour pass through `vkCreateRenderPass2`, by default the device's entry for the core name.
static VkResult create_pass2_with(PFN_vkCreateRenderPass2 vkCreateRenderPass2, VkDevice device, VkRenderPass* pass) {
    if (!vkCreateRenderPass2) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkAttachmentDescription2 att = {0};
    att.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference2 ref = {0};
    ref.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ref.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    VkSubpassDescription2 sub = {0};
    sub.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency2 dep = {0};
    dep.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo2 rpci = {0};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;
    *pass = VK_NULL_HANDLE;
    return vkCreateRenderPass2(device, &rpci, NULL, pass);
}
static VkResult create_pass2(VkDevice device, VkRenderPass* pass) {
    DPROC(device, vkCreateRenderPass2);
    return create_pass2_with(vkCreateRenderPass2, device, pass);
}

int main(void) {
    void* vk = dlopen_bf("libvulkan.so.1", 1 /* RTLD_LAZY */);
    if (!vk) { printf("SKIP: host libvulkan unavailable\n"); return 77; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym_bf(vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf(" FAIL  dlsym vkGetInstanceProcAddr\n"); return 1; }

    PFN_vkCreateInstance vkCreateInstance =
        (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "bifrost-emu test_vulkan_extension_alias";
    app.apiVersion = VK_API_VERSION_1_1;  // older than vkCreateRenderPass2 (1.2)
    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkResult r = vkCreateInstance ? vkCreateInstance(&ici, NULL, &instance)
                                  : VK_ERROR_INCOMPATIBLE_DRIVER;
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER) { printf("SKIP: host has no Vulkan driver\n"); return 77; }
    CHECK(r == VK_SUCCESS, "vkCreateInstance (Vulkan 1.1)");
    if (r != VK_SUCCESS) return 1;
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");

    IPROC(vkEnumeratePhysicalDevices);
    uint32_t pcount = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(instance, &pcount, &phys);
    if (r < 0 || !phys) { printf("SKIP: no physical device\n"); return 77; }
    if (!has_extension(phys, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME)) {
        printf("SKIP: device lacks VK_KHR_create_renderpass2\n");
        return 77;
    }

    // Without the extension the 1.2 command stays refused.
    VkDevice plain = make_device(phys, NULL, 0, NULL);
    CHECK(plain != VK_NULL_HANDLE, "vkCreateDevice without extensions");
    if (!plain) return 1;
    VkRenderPass refused = VK_NULL_HANDLE;
    CHECK(!gdpa(plain, "vkCreateRenderPass2"), "vkGetDeviceProcAddr has no vkCreateRenderPass2 without the extension");
    r = create_pass2_with((PFN_vkCreateRenderPass2)dlsym_bf(vk, "vkCreateRenderPass2"), plain, &refused);
    CHECK(r == VK_ERROR_FEATURE_NOT_PRESENT && refused == VK_NULL_HANDLE,
          "vkCreateRenderPass2 refused without VK_KHR_create_renderpass2");
    {
        DPROC(plain, vkDestroyDevice);
        vkDestroyDevice(plain, NULL);
    }

    // A Vulkan 1.3 instance is the latest create while this 1.1 instance's device is made: the device is bound by its own
    // instance, found through the physical device it was created on.
    VkInstance late = VK_NULL_HANDLE;
    {
        VkApplicationInfo late_app = app;
        late_app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo late_info = ici;
        late_info.pApplicationInfo = &late_app;
        if (vkCreateInstance(&late_info, NULL, &late) != VK_SUCCESS) {
            late = VK_NULL_HANDLE;
            printf("  SKIP later 1.3 instance: the host refuses a Vulkan 1.3 instance\n");
        } else {
            PFN_vkEnumeratePhysicalDevices late_enumerate =
                (PFN_vkEnumeratePhysicalDevices)gipa(late, "vkEnumeratePhysicalDevices");
            uint32_t seen = 1;
            VkPhysicalDevice late_phys = VK_NULL_HANDLE;
            if (late_enumerate) late_enumerate(late, &seen, &late_phys);
        }
    }

    // With it, through the extension's entry.
    const int sync2 = has_extension(phys, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    const char* exts[2] = {VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
                           VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME};
    VkPhysicalDeviceSynchronization2Features sync2_features = {0};
    sync2_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    sync2_features.synchronization2 = VK_TRUE;
    VkDevice device = make_device(phys, exts, sync2 ? 2 : 1, sync2 ? &sync2_features : NULL);
    CHECK(device != VK_NULL_HANDLE, "vkCreateDevice with VK_KHR_create_renderpass2");
    if (!device) return 1;

    VkRenderPass pass = VK_NULL_HANDLE;
    r = create_pass2(device, &pass);
    CHECK(r == VK_SUCCESS && pass != VK_NULL_HANDLE,
          "vkCreateRenderPass2 through VK_KHR_create_renderpass2");
    if (r != VK_SUCCESS || !pass) return 1;
    if (late) ((PFN_vkDestroyInstance)gipa(late, "vkDestroyInstance"))(late, NULL);

    // An engine's probe instance asks for Vulkan 1.3 and is destroyed while this device, made under the 1.1 instance, lives
    // on (Umamusume JP). The bound is the device's own instance's: calling vkCreateRenderPass2 by its core name now went to
    // a null slot of the loader's table for this device, and the host died at pc=0.
    {
        VkApplicationInfo probe_app = app;
        probe_app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo probe_info = ici;
        probe_info.pApplicationInfo = &probe_app;
        VkInstance probe = VK_NULL_HANDLE;
        if (vkCreateInstance(&probe_info, NULL, &probe) != VK_SUCCESS || !probe) {
            printf("  SKIP probe instance: the host refuses a Vulkan 1.3 instance\n");
        } else {
            PFN_vkEnumeratePhysicalDevices probe_enumerate =
                (PFN_vkEnumeratePhysicalDevices)gipa(probe, "vkEnumeratePhysicalDevices");
            PFN_vkDestroyInstance probe_destroy = (PFN_vkDestroyInstance)gipa(probe, "vkDestroyInstance");
            DPROC(device, vkDestroyRenderPass);
            uint32_t probed = 1;
            VkPhysicalDevice probe_phys = VK_NULL_HANDLE;
            if (probe_enumerate) probe_enumerate(probe, &probed, &probe_phys);
            VkRenderPass during = VK_NULL_HANDLE, after = VK_NULL_HANDLE;
            r = create_pass2(device, &during);
            CHECK(r == VK_SUCCESS && during != VK_NULL_HANDLE,
                  "vkCreateRenderPass2 on the 1.1 device while a 1.3 probe instance exists");
            if (probe_destroy) probe_destroy(probe, NULL);
            r = create_pass2(device, &after);
            CHECK(r == VK_SUCCESS && after != VK_NULL_HANDLE,
                  "vkCreateRenderPass2 on the 1.1 device after the 1.3 probe instance is destroyed");
            if (vkDestroyRenderPass) {
                if (during) vkDestroyRenderPass(device, during, NULL);
                if (after) vkDestroyRenderPass(device, after, NULL);
            }
        }
    }

    // A physical device the emulator meets only through vkEnumeratePhysicalDeviceGroups has no instance it can trace, so its
    // device is bound by the latest create: Vulkan 1.3 here, while the driver gave a device of the 1.1 instance no core
    // vkCreateRenderPass2. The version bound is wrong for it; the driver's own answer decides, and the call goes through the
    // extension.
    {
        VkInstance grouped = VK_NULL_HANDLE, newest = VK_NULL_HANDLE;
        VkApplicationInfo newest_app = app;
        newest_app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo newest_info = ici;
        newest_info.pApplicationInfo = &newest_app;
        if (vkCreateInstance(&ici, NULL, &grouped) != VK_SUCCESS || !grouped) {
            printf("  SKIP device groups: no second Vulkan 1.1 instance\n");
        } else {
            PFN_vkEnumeratePhysicalDeviceGroups groups =
                (PFN_vkEnumeratePhysicalDeviceGroups)gipa(grouped, "vkEnumeratePhysicalDeviceGroups");
            PFN_vkDestroyInstance destroy_instance = (PFN_vkDestroyInstance)gipa(grouped, "vkDestroyInstance");
            VkPhysicalDeviceGroupProperties group = {0};
            group.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
            uint32_t group_count = 1;
            if (!groups || groups(grouped, &group_count, &group) < 0 || !group.physicalDeviceCount ||
                vkCreateInstance(&newest_info, NULL, &newest) != VK_SUCCESS || !newest) {
                printf("  SKIP device groups: no device group, or the host refuses a Vulkan 1.3 instance\n");
            } else {
                const char* group_exts[1] = {VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME};
                VkDevice grouped_device = make_device(group.physicalDevices[0], group_exts, 1, NULL);
                CHECK(grouped_device != VK_NULL_HANDLE, "vkCreateDevice on a physical device from a device group");
                if (grouped_device) {
                    VkRenderPass grouped_pass = VK_NULL_HANDLE;
                    r = create_pass2(grouped_device, &grouped_pass);
                    CHECK(r == VK_SUCCESS && grouped_pass != VK_NULL_HANDLE,
                          "vkCreateRenderPass2 on a device whose instance the emulator did not see");
                    DPROC(grouped_device, vkDestroyDevice);
                    vkDestroyDevice(grouped_device, NULL);
                }
                ((PFN_vkDestroyInstance)gipa(newest, "vkDestroyInstance"))(newest, NULL);
            }
            if (destroy_instance) destroy_instance(grouped, NULL);
        }
    }

    DPROC(device, vkGetDeviceQueue);
    DPROC(device, vkCreateImage);
    DPROC(device, vkGetImageMemoryRequirements);
    DPROC(device, vkAllocateMemory);
    DPROC(device, vkBindImageMemory);
    DPROC(device, vkCreateImageView);
    DPROC(device, vkCreateFramebuffer);
    DPROC(device, vkCreateBuffer);
    DPROC(device, vkGetBufferMemoryRequirements);
    DPROC(device, vkBindBufferMemory);
    DPROC(device, vkMapMemory);
    DPROC(device, vkCreateCommandPool);
    DPROC(device, vkAllocateCommandBuffers);
    DPROC(device, vkBeginCommandBuffer);
    DPROC(device, vkEndCommandBuffer);
    DPROC(device, vkCmdBeginRenderPass2);
    DPROC(device, vkCmdEndRenderPass2);
    DPROC(device, vkCmdCopyImageToBuffer);
    DPROC(device, vkCmdPipelineBarrier);
    DPROC(device, vkQueueSubmit);
    DPROC(device, vkQueueSubmit2);
    DPROC(device, vkQueueWaitIdle);
    DPROC(device, vkDestroyDevice);
    DPROC(device, vkDeviceWaitIdle);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, 0, 0, &queue);

    // 4x4 colour target, and a host-visible buffer to read it back.
    VkImageCreateInfo imci = {0};
    imci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imci.imageType = VK_IMAGE_TYPE_2D;
    imci.format = VK_FORMAT_R8G8B8A8_UNORM;
    imci.extent.width = 4;
    imci.extent.height = 4;
    imci.extent.depth = 1;
    imci.mipLevels = 1;
    imci.arrayLayers = 1;
    imci.samples = VK_SAMPLE_COUNT_1_BIT;
    imci.tiling = VK_IMAGE_TILING_OPTIMAL;
    imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    r = vkCreateImage(device, &imci, NULL, &image);
    CHECK(r == VK_SUCCESS, "vkCreateImage");
    if (r != VK_SUCCESS) return 1;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memory_type(phys, req.memoryTypeBits, 0);
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(device, &mai, NULL, &image_memory);
    if (r == VK_SUCCESS) r = vkBindImageMemory(device, image, image_memory, 0);
    CHECK(r == VK_SUCCESS, "image memory");
    if (r != VK_SUCCESS) return 1;

    VkImageViewCreateInfo vci = {0};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    VkImageView view = VK_NULL_HANDLE;
    r = vkCreateImageView(device, &vci, NULL, &view);
    VkFramebufferCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = pass;
    fci.attachmentCount = 1;
    fci.pAttachments = &view;
    fci.width = 4;
    fci.height = 4;
    fci.layers = 1;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) r = vkCreateFramebuffer(device, &fci, NULL, &framebuffer);
    CHECK(r == VK_SUCCESS, "image view and framebuffer");
    if (r != VK_SUCCESS) return 1;

    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = 4 * 4 * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    r = vkCreateBuffer(device, &bci, NULL, &buffer);
    vkGetBufferMemoryRequirements(device, buffer, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memory_type(phys, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) r = vkAllocateMemory(device, &mai, NULL, &buffer_memory);
    if (r == VK_SUCCESS) r = vkBindBufferMemory(device, buffer, buffer_memory, 0);
    uint8_t* pixels = NULL;
    if (r == VK_SUCCESS) r = vkMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, (void**)&pixels);
    CHECK(r == VK_SUCCESS && pixels, "readback buffer");
    if (r != VK_SUCCESS || !pixels) return 1;
    memset(pixels, 0, 64);

    VkCommandPoolCreateInfo pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    r = vkCreateCommandPool(device, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {0};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) r = vkAllocateCommandBuffers(device, &cai, &cmd);
    VkCommandBufferBeginInfo cbi = {0};
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    if (r == VK_SUCCESS) r = vkBeginCommandBuffer(cmd, &cbi);
    CHECK(r == VK_SUCCESS, "command buffer");
    if (r != VK_SUCCESS) return 1;

    VkClearValue clear = {0};
    clear.color.float32[1] = 1.0f;  // green
    clear.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rpbi = {0};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = pass;
    rpbi.framebuffer = framebuffer;
    rpbi.renderArea.extent.width = 4;
    rpbi.renderArea.extent.height = 4;
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    VkSubpassBeginInfo sbi = {0};
    sbi.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO;
    sbi.contents = VK_SUBPASS_CONTENTS_INLINE;
    VkSubpassEndInfo sei = {0};
    sei.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO;
    vkCmdBeginRenderPass2(cmd, &rpbi, &sbi);
    vkCmdEndRenderPass2(cmd, &sei);
    VkBufferImageCopy region = {0};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = 4;
    region.imageExtent.height = 4;
    region.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    VkMemoryBarrier to_host = {0};
    to_host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &to_host, 0, NULL, 0, NULL);
    r = vkEndCommandBuffer(cmd);
    CHECK(r == VK_SUCCESS, "vkCmdBeginRenderPass2/vkCmdEndRenderPass2 recorded");

    if (sync2) {
        VkCommandBufferSubmitInfo cbsi = {0};
        cbsi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cbsi.commandBuffer = cmd;
        VkSubmitInfo2 si2 = {0};
        si2.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si2.commandBufferInfoCount = 1;
        si2.pCommandBufferInfos = &cbsi;
        r = vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE);
        CHECK(r == VK_SUCCESS, "vkQueueSubmit2 through VK_KHR_synchronization2");
    } else {
        printf("  --  device lacks VK_KHR_synchronization2: vkQueueSubmit2 not tried\n");
        VkSubmitInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        CHECK(r == VK_SUCCESS, "vkQueueSubmit");
    }
    if (r == VK_SUCCESS) r = vkQueueWaitIdle(queue);
    CHECK(r == VK_SUCCESS, "vkQueueWaitIdle");
    CHECK(pixels[0] == 0 && pixels[1] == 255 && pixels[2] == 0 && pixels[3] == 255 &&
          pixels[60] == 0 && pixels[61] == 255 && pixels[62] == 0 && pixels[63] == 255,
          "render pass cleared the image to green");

    vkDeviceWaitIdle(device);
    vkDestroyDevice(device, NULL);

    if (g_fail) {
        printf("EXTENSION ALIAS TEST FAILED (%d)\n", g_fail);
        return 1;
    }
    printf("EXTENSION ALIAS TEST PASSED\n");
    return 0;
}
