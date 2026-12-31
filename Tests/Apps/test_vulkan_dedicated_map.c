// test_vulkan_dedicated_map.c — mapped memory of a dedicated allocation whose size is no multiple of a page.
//
// Bifrost lets the driver map memory straight into the guest where whole pages allow it, and otherwise keeps a copy that it
// reads back at every fence wait and status query. Honkai: Star Rail ran at 4 FPS because a dedicated buffer of odd size was
// copied. The GPU fills a buffer here, and the program watches for the value without another Vulkan call: only shared memory
// shows it. An ordinary allocation goes first and tells whether this driver can share at all.
//
// Headless. Exit 0 = pass, 77 = skip (no Vulkan 1.1), 1 = failure.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

static void *open_library(const char *path) { return (void *)syscall(0x1002, path, 1L); }
static void *symbol(void *library, const char *name) { return (void *)syscall(0x1003, library, name); }

#define COMMANDS(X) \
    X(CreateInstance) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) \
    X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdFillBuffer) X(CmdPipelineBarrier) X(QueueSubmit) X(CreateFence) \
    X(DestroyFence) X(WaitForFences) X(GetFenceStatus)
#define DECLARE(name) static PFN_vk##name name;
COMMANDS(DECLARE)

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)

static VkDevice device;
static VkQueue queue;
static VkCommandPool pool;

static int appears(volatile const uint32_t *word, uint32_t value) {
    for (int i = 0; i < 2000 && *word != value; i++) {
        struct timespec ms = {0, 1000000};
        nanosleep(&ms, NULL);
    }
    return *word == value;
}

// Fills a buffer on the GPU. Returns whether the bytes show up before any call that could copy them; -1 on an error.
static int fill(uint32_t type, VkDeviceSize size, int dedicated, uint32_t value) {
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buffer;
    if (CreateBuffer(device, &bi, NULL, &buffer)) return -1;
    VkMemoryRequirements needs;
    GetBufferMemoryRequirements(device, buffer, &needs);
    if (!(needs.memoryTypeBits & 1u << type)) { DestroyBuffer(device, buffer, NULL); return -2; }
    VkMemoryDedicatedAllocateInfo only = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buffer};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = dedicated ? &only : NULL,
                               .allocationSize = needs.size, .memoryTypeIndex = type};
    VkDeviceMemory memory;
    uint32_t *words = NULL;
    if (AllocateMemory(device, &ai, NULL, &memory)) { DestroyBuffer(device, buffer, NULL); return -2; }
    CHECK(ai.allocationSize == needs.size && (!dedicated || ai.pNext == &only) && only.buffer == buffer, "the application's structs are untouched");
    CHECK(!BindBufferMemory(device, buffer, memory, 0) && !MapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&words) && words, "bind and map");
    const size_t last = size / 4 - 1;
    words[0] = words[last] = 0;

    VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBuffer commands;
    VkFence fence;
    CHECK(!AllocateCommandBuffers(device, &ci, &commands) && !BeginCommandBuffer(commands, &begin), "command buffer");
    CmdFillBuffer(commands, buffer, 0, VK_WHOLE_SIZE, value);
    CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
    CHECK(!EndCommandBuffer(commands) && !CreateFence(device, &fi, NULL, &fence) && !QueueSubmit(queue, 1, &submit, fence), "submit");
    const int shared = appears(words + last, value);
    CHECK(!WaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull) && !GetFenceStatus(device, fence), "the fence is signalled");
    size_t wrong = 0;
    for (size_t i = 0; i <= last; i++) wrong += words[i] != value;
    CHECK(!wrong, "after the wait every word is there");
    DestroyFence(device, fence, NULL);
    DestroyBuffer(device, buffer, NULL);
    FreeMemory(device, memory, NULL);
    return shared;
}

int main(void) {
    void *library = open_library("libvulkan.so.1");
    if (!library) { printf("SKIP: no Vulkan\n"); return 77; }
#define LOAD(name) name = (PFN_vk##name)symbol(library, "vk" #name); if (!name) { printf("FAIL no vk" #name "\n"); return 1; }
    COMMANDS(LOAD)
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    VkPhysicalDevice physical;
    uint32_t count = 1;
    if (CreateInstance(&ii, NULL, &instance) || EnumeratePhysicalDevices(instance, &count, &physical) < 0 || !count) {
        printf("SKIP: no Vulkan 1.1 device\n");
        return 77;
    }
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    if (CreateDevice(physical, &di, NULL, &device)) { printf("SKIP: no device\n"); return 77; }
    GetDeviceQueue(device, 0, 0, &queue);
    CHECK(!CreateCommandPool(device, &pi, NULL, &pool), "command pool");

    VkPhysicalDeviceMemoryProperties memory;
    GetPhysicalDeviceMemoryProperties(physical, &memory);
    const VkMemoryPropertyFlags mappable = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkDeviceSize odd = (1u << 20) + 1040;
    int types = 0;
    for (uint32_t t = 0; t < memory.memoryTypeCount; t++) {
        const VkMemoryPropertyFlags flags = memory.memoryTypes[t].propertyFlags;
        if ((flags & mappable) != mappable || flags & ~(mappable | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        const int ordinary = fill(t, odd, 0, 0x11111111u + t), dedicated = fill(t, odd, 1, 0x22222222u + t);
        if (ordinary == -2 || dedicated == -2) continue;
        printf("memory type %u (flags 0x%x): ordinary %s, dedicated %s\n", t, flags, ordinary == 1 ? "shared" : "copied", dedicated == 1 ? "shared" : "copied");
        CHECK(ordinary >= 0 && dedicated >= 0, "both allocations work");
        CHECK(dedicated == ordinary, "a dedicated allocation is shared as an ordinary one is");
        types++;
    }
    CHECK(types > 0, "there is memory to map");
    DestroyCommandPool(device, pool, NULL);
    DestroyDevice(device, NULL);
    DestroyInstance(instance, NULL);
    printf(failures ? "VULKAN DEDICATED MAP TEST FAILED\n" : "VULKAN DEDICATED MAP TEST PASSED\n");
    return failures != 0;
}
