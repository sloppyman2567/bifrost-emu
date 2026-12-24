/* test_vulkan_astc_map_race.c — ASTC uploads while another thread maps and unmaps their staging memory.
 *
 * A submit does not own the memory it reads, so an engine may map it at the same time. The thunk's CPU transcoder maps
 * staging memory the guest has unmapped, and a driver keeps one mapping per memory object: without a lock the
 * transcoder's unmap took the guest's own mapping away and left a hole that other memory landed in. One thread uploads,
 * one maps, writes, checks and unmaps the same memory, and two own ordinary memory nobody else may write.
 *
 * Run it with BIFROST_VK_ASTC_GPU=0: compute shaders never map the staging memory.
 * Exit 0 = pass, 1 = fail (or a crash), 77 = skip (no Vulkan driver, or one with neither ASTC nor BC7).
 */
#define VK_ASTC_HELPERS_ONLY
#include "test_vulkan_astc.c"
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

enum { kBytes = 4 << 20, kUpload = 512 << 10, kSeconds = 4 };
static VkBuffer staging;
static VkDeviceMemory staging_memory;
static VkImage image;
static volatile int stop;
static long submits, maps, regions, lost_maps, foreign_writes;

static void pause_briefly(int turns) { while (turns--) sched_yield(); }

static void* upload(void* unused) {
    DFN(vkCmdPipelineBarrier); DFN(vkCmdCopyBufferToImage);
    VkBufferImageCopy copies[8];
    for (int i = 0; i < 8; i++)
        copies[i] = (VkBufferImageCopy){.bufferOffset = (VkDeviceSize)i * (kUpload / 8), .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {0, i * 32, 0}, .imageExtent = {256, 32, 1}};
    while (!stop) {
        VkCommandBuffer cb = begin_cmd();
        VkImageMemoryBarrier to_dst = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
        vkCmdCopyBufferToImage(cb, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 8, copies);
        submit_wait(cb);
        submits++;
    }
    return unused;
}

/* Uses the part of the memory that the uploads do not read. */
static void* map_and_write(void* unused) {
    DFN(vkMapMemory); DFN(vkUnmapMemory);
    for (uint32_t tag = 1; !stop; tag += 7, maps++) {
        uint32_t* words = NULL;
        if (vkMapMemory(dev, staging_memory, 0, VK_WHOLE_SIZE, 0, (void**)&words) != VK_SUCCESS) { lost_maps++; continue; }
        words += kBytes / 2 / 4;
        for (uint32_t i = 0; i < 4096; i += 64) words[i] = tag + i;
        pause_briefly(40);
        for (uint32_t i = 0; i < 4096; i += 64) if (words[i] != tag + i) { lost_maps++; break; }
        vkUnmapMemory(dev, staging_memory);
        pause_briefly(20);
    }
    return unused;
}

static void* own_memory(void* id) {
    const uint32_t tag = (uint32_t)(uintptr_t)id * 0x01010101u;
    while (!stop) {
        uint32_t* words = mmap(NULL, kBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (words == MAP_FAILED) continue;
        for (size_t i = 0; i < kBytes / 4; i += 1024) words[i] = tag;
        pause_briefly(30);
        for (size_t i = 0; i < kBytes / 4; i += 1024) if (words[i] != tag) { __atomic_add_fetch(&foreign_writes, 1, __ATOMIC_RELAXED); break; }
        munmap(words, kBytes);
        __atomic_add_fetch(&regions, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int make_resources(void) {
    DFN(vkCreateBuffer); DFN(vkGetBufferMemoryRequirements); DFN(vkAllocateMemory); DFN(vkBindBufferMemory); DFN(vkMapMemory);
    DFN(vkUnmapMemory); DFN(vkCreateImage); DFN(vkGetImageMemoryRequirements); DFN(vkBindImageMemory);
    VkMemoryRequirements req;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = kBytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    if (vkCreateBuffer(dev, &bi, NULL, &staging) != VK_SUCCESS) return 0;
    vkGetBufferMemoryRequirements(dev, staging, &req);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    if (vkAllocateMemory(dev, &ai, NULL, &staging_memory) != VK_SUCCESS || vkBindBufferMemory(dev, staging, staging_memory, 0) != VK_SUCCESS) return 0;
    uint8_t* blocks;
    if (vkMapMemory(dev, staging_memory, 0, VK_WHOLE_SIZE, 0, (void**)&blocks) != VK_SUCCESS) return 0;
    static const uint8_t kGrey[16] = {0xFC, 0xFD, 255, 255, 255, 255, 255, 255, 0, 64, 0, 64, 0, 64, 255, 255};  /* a void-extent block */
    for (int i = 0; i < kUpload; i += 16) memcpy(blocks + i, kGrey, 16);
    vkUnmapMemory(dev, staging_memory);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
        .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (vkCreateImage(dev, &ii, NULL, &image) != VK_SUCCESS) return 0;
    vkGetImageMemoryRequirements(dev, image, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory memory;
    return vkAllocateMemory(dev, &ai, NULL, &memory) == VK_SUCCESS && vkBindImageMemory(dev, image, memory, 0) == VK_SUCCESS;
}

int main(void) {
    void* vk = load_lib("libvulkan.so.1");
    PFN_vkCreateInstance vkCreateInstance = vk ? (PFN_vkCreateInstance)load_sym(vk, "vkCreateInstance") : NULL;
    if (vk) gipa = (PFN_vkGetInstanceProcAddr)load_sym(vk, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (!gipa || !vkCreateInstance || vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("SKIP: no Vulkan driver\n"); return 77; }
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceMemoryProperties); IFN(vkGetPhysicalDeviceFeatures); IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(instance, &n, &phys);
    VkPhysicalDeviceFeatures features = {0};
    if (n) vkGetPhysicalDeviceFeatures(phys, &features);
    if (!features.textureCompressionASTC_LDR) { printf("SKIP: no device with ASTC or BC7\n"); return 77; }
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    VkQueueFamilyProperties families[16];
    uint32_t count = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, families);
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) family++;
    if (family == count) { printf("SKIP: no compute queue\n"); return 77; }
    CHECK(make_device(1, (VkPhysicalDeviceFeatures){.textureCompressionASTC_LDR = VK_TRUE}), "vkCreateDevice");
    if (g_fail) return 1;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = (PFN_vkGetDeviceQueue)gdpa(dev, "vkGetDeviceQueue");
    vkGetDeviceQueue(dev, family, 0, &queue);
    CHECK(make_pipeline() && make_resources(), "buffer, image and command pool");
    if (g_fail) return 1;

    pthread_t threads[4];
    pthread_create(&threads[0], NULL, upload, NULL);
    pthread_create(&threads[1], NULL, map_and_write, NULL);
    pthread_create(&threads[2], NULL, own_memory, (void*)1);
    pthread_create(&threads[3], NULL, own_memory, (void*)2);
    sleep(kSeconds);
    stop = 1;
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    printf("  %ld submits, %ld maps, %ld regions\n", submits, maps, regions);
    CHECK(submits && maps && regions, "every thread did work");
    CHECK(!lost_maps, "mapped memory keeps what was written to it");
    CHECK(!foreign_writes, "nothing writes to memory of another owner");
    printf(g_fail ? "VULKAN ASTC MAP RACE FAILED\n" : "VULKAN ASTC MAP RACE PASSED\n");
    return g_fail != 0;
}
