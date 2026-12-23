// The Vulkan driver module Android's loader opens (Guest/Android/Adapters/vulkan_*.c), driven the way the loader does: it
// checks the magic in every dispatchable object and puts its own pointer there. What is checked is what only the module can
// get wrong: which handles reach the host driver, inside arrays, structs and by 64-bit object number, under a command's
// core name and its KHR name, and the copies between a window's buffer and the image behind it.
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include "Bifrost/AndroidGralloc.h"
extern int printf(const char*, ...);
extern void* calloc(unsigned long, unsigned long);
extern int strcmp(const char*, const char*);
extern void* mmap(void*, unsigned long, int, int, int, long);
extern int memfd_create(const char*, unsigned);
extern int ftruncate(int, long);
extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char*);

typedef struct { VkStructureType sType; const void* pNext; const uint32_t* handle; int stride, format, usage;
                 uint64_t consumer, producer; } NativeBuffer;  // VkNativeBufferANDROID
typedef VkResult (*AcquireImage)(VkDevice, VkImage, int, VkSemaphore, VkFence);
typedef VkResult (*ReleaseImage)(VkQueue, uint32_t, const VkSemaphore*, VkImage, int*);

static int failures;
static int check(int passed, const char* what) {
    if (!passed) printf("FAIL %s\n", what);
    failures += !passed;
    return passed;
}
#define MUST(cond, what) do { if (!check(!!(cond), what)) return 1; } while (0)
#define ST(name) VK_STRUCTURE_TYPE_##name

// What the loader does with every object a driver returns; an object it has already seen carries its pointer.
static const char dispatch_table;
static int adopt(void* object) {
    uint64_t* word = object;
    if (!word || (*word != 0x01CDC0DE && *word != (uint64_t)&dispatch_table)) return 0;
    *word = (uint64_t)&dispatch_table;
    return 1;
}

static VkInstance instance;
static VkDevice device;
#define IPROC(name) PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(instance, #name)
#define DPROC(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name)

int main(void) {
    IPROC(vkCreateInstance);
    VkApplicationInfo app = {.sType = ST(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_1};
    const char* const debug = "VK_EXT_debug_utils";
    VkInstanceCreateInfo info = {.sType = ST(INSTANCE_CREATE_INFO), .pApplicationInfo = &app, .enabledExtensionCount = 1,
                                 .ppEnabledExtensionNames = &debug};
    if (!vkCreateInstance || vkCreateInstance(&info, 0, &instance)) { printf("android_vulkan_hal: SKIP, no Vulkan driver\n"); return 77; }
    MUST(adopt(instance), "instance object");
    IPROC(vkEnumeratePhysicalDevices); IPROC(vkEnumerateDeviceExtensionProperties); IPROC(vkCreateDevice); IPROC(vkGetDeviceProcAddr);
    IPROC(vkGetPhysicalDeviceProperties);
    // Room for one device of however many there are.
    uint32_t count = 1;
    VkPhysicalDevice gpu = 0, again = 0;
    MUST(vkEnumeratePhysicalDevices(instance, &count, &gpu) >= 0 && count == 1 && adopt(gpu), "physical device object");
    MUST(vkEnumeratePhysicalDevices(instance, &count, &again) >= 0 && gpu == again, "the same physical device object again");
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(gpu, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_3) { printf("android_vulkan_hal: SKIP, no Vulkan 1.3\n"); return 77; }

    uint32_t listed = 0;
    vkEnumerateDeviceExtensionProperties(gpu, 0, &listed, 0);
    VkExtensionProperties* list = calloc(listed, sizeof(*list));
    vkEnumerateDeviceExtensionProperties(gpu, 0, &listed, list);
    int native = 0;
    for (uint32_t i = 0; i < listed; i++) native += !strcmp(list[i].extensionName, "VK_ANDROID_native_buffer");
    check(native == 1, "VK_ANDROID_native_buffer listed once");

    const char* names[] = {"VK_ANDROID_native_buffer", "VK_KHR_synchronization2", "VK_EXT_private_data"};
    VkPhysicalDevicePrivateDataFeatures private_data = {.sType = ST(PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES), .privateData = VK_TRUE};
    VkPhysicalDeviceSynchronization2Features sync2 = {.sType = ST(PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES), .pNext = &private_data,
                                                      .synchronization2 = VK_TRUE};
    const float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = ST(DEVICE_QUEUE_CREATE_INFO), .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = ST(DEVICE_CREATE_INFO), .pNext = &sync2, .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info, .enabledExtensionCount = 3, .ppEnabledExtensionNames = names};
    MUST(vkCreateDevice(gpu, &device_info, 0, &device) == VK_SUCCESS && adopt(device), "device object");
    check(!vkGetDeviceProcAddr(device, "vkCmdBeginRenderingKHR"), "a command of an extension that is not enabled is NULL");

    DPROC(vkGetDeviceQueue); DPROC(vkCreateCommandPool); DPROC(vkAllocateCommandBuffers); DPROC(vkBeginCommandBuffer);
    DPROC(vkEndCommandBuffer); DPROC(vkQueueSubmit2KHR); DPROC(vkQueueSubmit); DPROC(vkQueueWaitIdle); DPROC(vkDeviceWaitIdle);
    VkQueue queue = 0, queue_again = 0;
    vkGetDeviceQueue(device, 0, 0, &queue);
    MUST(adopt(queue), "queue object");
    vkGetDeviceQueue(device, 0, 0, &queue_again);
    check(queue == queue_again, "the same queue object again");
    VkCommandPoolCreateInfo pool_info = {.sType = ST(COMMAND_POOL_CREATE_INFO)};
    VkCommandPool pool;
    vkCreateCommandPool(device, &pool_info, 0, &pool);
    VkCommandBufferAllocateInfo allocate = {.sType = ST(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pool, .commandBufferCount = 2};
    VkCommandBuffer commands[2] = {0};
    MUST(vkAllocateCommandBuffers(device, &allocate, commands) == VK_SUCCESS && adopt(commands[0]) && adopt(commands[1]),
         "command buffer objects");
    VkCommandBufferBeginInfo begin = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO)};
    vkBeginCommandBuffer(commands[0], &begin);
    vkEndCommandBuffer(commands[0]);
    VkCommandBufferSubmitInfo submitted = {.sType = ST(COMMAND_BUFFER_SUBMIT_INFO), .commandBuffer = commands[0]};
    VkSubmitInfo2 submit2 = {.sType = ST(SUBMIT_INFO_2), .commandBufferInfoCount = 1, .pCommandBufferInfos = &submitted};
    check(vkQueueSubmit2KHR && vkQueueSubmit2KHR(queue, 1, &submit2, 0) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS,
          "vkQueueSubmit2KHR");

    // Objects named by number.
    DPROC(vkSetDebugUtilsObjectNameEXT); DPROC(vkCreatePrivateDataSlotEXT); DPROC(vkSetPrivateDataEXT); DPROC(vkGetPrivateDataEXT);
    const struct { VkObjectType type; void* object; } objects[] = {
        {VK_OBJECT_TYPE_DEVICE, device}, {VK_OBJECT_TYPE_QUEUE, queue}, {VK_OBJECT_TYPE_COMMAND_BUFFER, commands[1]}};
    VkPrivateDataSlotCreateInfo slot_info = {.sType = ST(PRIVATE_DATA_SLOT_CREATE_INFO)};
    VkPrivateDataSlot slot;
    MUST(vkCreatePrivateDataSlotEXT && vkCreatePrivateDataSlotEXT(device, &slot_info, 0, &slot) == VK_SUCCESS, "private data slot");
    for (int i = 0; i < 3; i++) {
        const uint64_t number = (uint64_t)objects[i].object, before[2] = {((uint64_t*)number)[0], ((uint64_t*)number)[1]};
        VkDebugUtilsObjectNameInfoEXT name = {.sType = ST(DEBUG_UTILS_OBJECT_NAME_INFO_EXT), .objectType = objects[i].type,
                                              .objectHandle = number, .pObjectName = "named"};
        if (vkSetDebugUtilsObjectNameEXT) check(vkSetDebugUtilsObjectNameEXT(device, &name) == VK_SUCCESS, "object name");
        uint64_t value = 0;
        vkSetPrivateDataEXT(device, objects[i].type, number, slot, 100 + i);
        vkGetPrivateDataEXT(device, objects[i].type, number, slot, &value);
        check(value == 100u + i, "private data comes back");
        check(((uint64_t*)number)[0] == before[0] && ((uint64_t*)number)[1] == before[1], "the module's object is untouched");
    }

    // A window's buffer: its pixels go up on the first acquire, and what the GPU did comes back on release.
    enum { WIDTH = 64, HEIGHT = 16 };
    struct { int version, fds, ints, fd, info[BF_GRALLOC_INTS]; } handle = {12, 1, BF_GRALLOC_INTS, -1, {0}};
    MUST(bf_gralloc_layout(WIDTH, HEIGHT, 1, 1 /* RGBA_8888 */, 0x300 /* GPU texture and target */, 0, handle.info), "buffer layout");
    const long size = (long)bf_gralloc_file_size(handle.info);
    handle.fd = memfd_create("window", 0);
    ftruncate(handle.fd, size);
    char* mapped = mmap(0, size, 3, 1, handle.fd, 0);
    volatile uint32_t* pixels = (volatile uint32_t*)(mapped + BF_GRALLOC_OFFSET);
    for (int i = 0; i < WIDTH * HEIGHT; i++) pixels[i] = 0xff000000u + i;
    NativeBuffer buffer = {.sType = (VkStructureType)1000010000, .handle = (const uint32_t*)&handle, .stride = WIDTH, .format = 1};
    VkImageCreateInfo image_info = {.sType = ST(IMAGE_CREATE_INFO), .pNext = &buffer, .imageType = VK_IMAGE_TYPE_2D,
                                    .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    DPROC(vkCreateImage); DPROC(vkCreateSemaphore); DPROC(vkCmdClearColorImage); DPROC(vkDestroyImage); DPROC(vkDestroyDevice);
    AcquireImage acquire = (AcquireImage)vkGetDeviceProcAddr(device, "vkAcquireImageANDROID");
    ReleaseImage release = (ReleaseImage)vkGetDeviceProcAddr(device, "vkQueueSignalReleaseImageANDROID");
    VkImage image = 0;
    MUST(vkCreateImage(device, &image_info, 0, &image) == VK_SUCCESS && image && acquire && release, "image of a window's buffer");
    VkSemaphoreCreateInfo semaphore_info = {.sType = ST(SEMAPHORE_CREATE_INFO)};
    VkSemaphore ready[2], drawn[2];
    for (int i = 0; i < 2; i++) {
        vkCreateSemaphore(device, &semaphore_info, 0, &ready[i]);
        vkCreateSemaphore(device, &semaphore_info, 0, &drawn[i]);
    }
    int fence = 5;
    check(acquire(device, image, -1, ready[0], 0) == VK_SUCCESS && release(queue, 1, &ready[0], image, &fence) == VK_SUCCESS &&
              fence == -1 && pixels[0] == 0xff000000u && pixels[WIDTH * HEIGHT - 1] == 0xff000000u + WIDTH * HEIGHT - 1,
          "pixels survive an acquire and a release");
    const VkClearColorValue red = {.float32 = {1, 0, 0, 1}};
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = ST(SUBMIT_INFO), .waitSemaphoreCount = 1, .pWaitSemaphores = &ready[1], .pWaitDstStageMask = &stage,
                           .commandBufferCount = 1, .pCommandBuffers = &commands[1], .signalSemaphoreCount = 2, .pSignalSemaphores = drawn};
    vkBeginCommandBuffer(commands[1], &begin);
    vkCmdClearColorImage(commands[1], image, VK_IMAGE_LAYOUT_GENERAL, &red, 1, &all);
    vkEndCommandBuffer(commands[1]);
    check(acquire(device, image, -1, ready[1], 0) == VK_SUCCESS && vkQueueSubmit(queue, 1, &submit, 0) == VK_SUCCESS &&
              release(queue, 2, drawn, image, &fence) == VK_SUCCESS && pixels[0] == 0xff0000ffu &&
              pixels[WIDTH * HEIGHT - 1] == 0xff0000ffu, "a cleared image reaches the window's buffer");
    vkDestroyImage(device, image, 0);
    check(vkDeviceWaitIdle(device) == VK_SUCCESS, "vkDeviceWaitIdle");
    vkDestroyDevice(device, 0);
    IPROC(vkDestroyInstance);
    vkDestroyInstance(instance, 0);
    printf(failures ? "android_vulkan_hal: %d FAILED\n" : "android_vulkan_hal: ALL PASS\n", failures);
    return failures != 0;
}
