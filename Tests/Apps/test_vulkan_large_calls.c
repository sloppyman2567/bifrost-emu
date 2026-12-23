// test_vulkan_large_calls.c — calls bigger or odder than the Vulkan thunk used to allow (audit of 2026-12-23).
//
// Each check passes on the driver itself and failed or crashed through the thunk before its arguments were derived from
// vk.xml: lists were cut at fixed lengths (8 chained structs, 64 ranges, 1024 regions or handles, 1024 bytes of cache data),
// pointers inside chained structs were passed on untranslated, and results other than VK_SUCCESS lost their outputs.
//
// Headless. Exit 77 = no Vulkan 1.3 driver.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

#define __NR_bifrost_dlopen 0x1002
#define __NR_bifrost_dlsym  0x1003

// layout(constant_id = 0) const uint value = 0;
// layout(set = 0, binding = 0) buffer Out { uint x; };
// void main() { x = value; }
static const uint32_t fill_comp[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x0000000f, 0x00000000, 0x00020011, 0x00000001, 0x0006000b, 0x00000001, 0x4c534c47,
    0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0005000f, 0x00000005, 0x00000004, 0x6e69616d,
    0x00000000, 0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001, 0x00000001, 0x00030047, 0x00000007, 0x00000003,
    0x00050048, 0x00000007, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000009, 0x00000021, 0x00000000, 0x00040047,
    0x00000009, 0x00000022, 0x00000000, 0x00040047, 0x0000000c, 0x00000001, 0x00000000, 0x00020013, 0x00000002, 0x00030021,
    0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x0003001e, 0x00000007, 0x00000006, 0x00040020,
    0x00000008, 0x00000002, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000002, 0x00040015, 0x0000000a, 0x00000020,
    0x00000001, 0x0004002b, 0x0000000a, 0x0000000b, 0x00000000, 0x00040032, 0x00000006, 0x0000000c, 0x00000000, 0x00040020,
    0x0000000d, 0x00000002, 0x00000006, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005,
    0x00050041, 0x0000000d, 0x0000000e, 0x00000009, 0x0000000b, 0x0003003e, 0x0000000e, 0x0000000c, 0x000100fd, 0x00010038,};

static int failures;
static int check(int passed, const char* what) {
    printf(passed ? "  OK  %s\n" : " FAIL  %s\n", what);
    failures += !passed;
    return passed;
}
#define MUST(cond, what) do { if (!check(!!(cond), what)) return 1; } while (0)

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkPhysicalDeviceMemoryProperties memory_types;
#define IPROC(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define DPROC(name) PFN_##name name = (PFN_##name)gdpa(device, #name)
#define ST(name) VK_STRUCTURE_TYPE_##name

typedef struct { VkBuffer buffer; VkDeviceMemory memory; uint32_t* map; } Buffer;
static Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    DPROC(vkCreateBuffer); DPROC(vkGetBufferMemoryRequirements); DPROC(vkAllocateMemory); DPROC(vkBindBufferMemory); DPROC(vkMapMemory);
    Buffer b = {0};
    VkBufferCreateInfo info = {.sType = ST(BUFFER_CREATE_INFO), .size = size, .usage = usage};
    if (vkCreateBuffer(device, &info, NULL, &b.buffer)) return b;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, b.buffer, &need);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < memory_types.memoryTypeCount && (!(need.memoryTypeBits >> type & 1) ||
                                                   (memory_types.memoryTypes[type].propertyFlags & want) != want)) type++;
    VkMemoryAllocateInfo allocate = {.sType = ST(MEMORY_ALLOCATE_INFO), .allocationSize = need.size, .memoryTypeIndex = type};
    if (vkAllocateMemory(device, &allocate, NULL, &b.memory) || vkBindBufferMemory(device, b.buffer, b.memory, 0) ||
        vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, (void**)&b.map)) b.map = NULL;
    return b;
}

// Sixteen feature structs of one VkBool32 or more behind a struct no version of Vulkan has: a driver skips that one and fills
// the rest. Every chosen feature is core in 1.3, so a filled struct says VK_TRUE.
static int long_chain(void) {
    static const VkStructureType types[] = {
        ST(PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES), ST(PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES),
        ST(PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES), ST(PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES),
        ST(PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES), ST(PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES),
        ST(PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES), ST(PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES),
        ST(PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES), ST(PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES),
        ST(PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES), ST(PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES),
        ST(PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES), ST(PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES),
        ST(PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES), ST(PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES)};
    enum { COUNT = sizeof(types) / sizeof(types[0]) };
    struct { VkBaseOutStructure base; VkBool32 features[12]; } nodes[COUNT];
    VkBaseOutStructure unknown = {.sType = (VkStructureType)1999999000, .pNext = &nodes[0].base};
    memset(nodes, 0, sizeof(nodes));
    for (int i = 0; i < COUNT; i++) {
        nodes[i].base.sType = types[i];
        nodes[i].base.pNext = i + 1 < COUNT ? &nodes[i + 1].base : NULL;
    }
    VkPhysicalDeviceFeatures2 all = {.sType = ST(PHYSICAL_DEVICE_FEATURES_2), .pNext = &unknown};
    IPROC(vkGetPhysicalDeviceFeatures2);
    vkGetPhysicalDeviceFeatures2(gpu, &all);
    int filled = 0, linked = all.pNext == &unknown && unknown.pNext == &nodes[0].base;
    for (int i = 0; i < COUNT; i++) {
        filled += nodes[i].features[0] == VK_TRUE;
        linked &= nodes[i].base.pNext == (i + 1 < COUNT ? &nodes[i + 1].base : NULL);
    }
    return filled == COUNT && linked;
}

int main(void) {
    void* vk = (void*)(long)syscall(__NR_bifrost_dlopen, "libvulkan.so.1", 1L);
    if (vk) gipa = (PFN_vkGetInstanceProcAddr)(long)syscall(__NR_bifrost_dlsym, vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf("SKIP: host libvulkan unavailable\n"); return 77; }
    IPROC(vkCreateInstance);
    VkApplicationInfo app = {.sType = ST(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo instance_info = {.sType = ST(INSTANCE_CREATE_INFO), .pApplicationInfo = &app};
    if (!vkCreateInstance || vkCreateInstance(&instance_info, NULL, &instance)) { printf("SKIP: no Vulkan driver\n"); return 77; }
    IPROC(vkEnumeratePhysicalDevices); IPROC(vkGetPhysicalDeviceProperties); IPROC(vkGetPhysicalDeviceProperties2);
    IPROC(vkGetPhysicalDeviceMemoryProperties); IPROC(vkCreateDevice); IPROC(vkEnumerateDeviceExtensionProperties);
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    uint32_t count = 1;
    if (vkEnumeratePhysicalDevices(instance, &count, &gpu) < 0 || !gpu) { printf("SKIP: no device\n"); return 77; }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(gpu, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_3) { printf("SKIP: the device has no Vulkan 1.3\n"); return 77; }
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory_types);

    check(long_chain(), "16 chained structs filled, past one with an unknown sType");

    if (properties.apiVersion >= VK_API_VERSION_1_4) {
        VkImageLayout layouts[64];
        memset(layouts, 0xff, sizeof(layouts));
        VkPhysicalDeviceVulkan14Properties new_ones = {.sType = ST(PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES),
                                                       .copySrcLayoutCount = 64, .pCopySrcLayouts = layouts};
        VkPhysicalDeviceProperties2 all = {.sType = ST(PHYSICAL_DEVICE_PROPERTIES_2), .pNext = &new_ones};
        vkGetPhysicalDeviceProperties2(gpu, &all);
        const uint32_t n = new_ones.copySrcLayoutCount;
        check(n <= 64 && (!n || (int32_t)layouts[n - 1] != -1) && new_ones.pCopySrcLayouts == layouts,
              "array behind a pointer in a chained output struct");
    }

    uint32_t listed = 0, filled;
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &listed, NULL);
    VkExtensionProperties* list = calloc(listed + 1, sizeof(*list));
    filled = listed + 1;
    check(vkEnumerateDeviceExtensionProperties(gpu, NULL, &filled, list) == VK_SUCCESS && filled == listed,
          "extension count and list agree");
    filled = listed - 1;
    check(vkEnumerateDeviceExtensionProperties(gpu, NULL, &filled, list) == VK_INCOMPLETE && filled == listed - 1,
          "short extension list says VK_INCOMPLETE");

    const float priority = 1;
    VkPhysicalDeviceVulkan13Features features = {.sType = ST(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES), .dynamicRendering = VK_TRUE,
                                                 .pipelineCreationCacheControl = VK_TRUE};
    VkDeviceQueueCreateInfo queue_info = {.sType = ST(DEVICE_QUEUE_CREATE_INFO), .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = ST(DEVICE_CREATE_INFO), .pNext = &features, .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info};
    MUST(vkCreateDevice(gpu, &device_info, NULL, &device) == VK_SUCCESS, "device");
    DPROC(vkGetDeviceQueue); DPROC(vkCreateCommandPool); DPROC(vkAllocateCommandBuffers); DPROC(vkFreeCommandBuffers);
    DPROC(vkBeginCommandBuffer); DPROC(vkEndCommandBuffer); DPROC(vkQueueSubmit); DPROC(vkQueueWaitIdle);
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);

    // ── command buffers ──
    enum { MANY = 1025 };
    VkCommandPoolCreateInfo pool_info = {.sType = ST(COMMAND_POOL_CREATE_INFO)};
    VkCommandPool pool;
    vkCreateCommandPool(device, &pool_info, NULL, &pool);
    static VkCommandBuffer commands[MANY];
    VkCommandBufferAllocateInfo allocate = {.sType = ST(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pool, .commandBufferCount = MANY};
    VkCommandBufferBeginInfo begin = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO)};
    MUST(vkAllocateCommandBuffers(device, &allocate, commands) == VK_SUCCESS && commands[MANY - 1] &&
             vkBeginCommandBuffer(commands[MANY - 1], &begin) == VK_SUCCESS &&
             vkEndCommandBuffer(commands[MANY - 1]) == VK_SUCCESS, "1025 command buffers, the last one works");

    VkCommandBuffer secondary;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    allocate.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &allocate, &secondary);
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkCommandBufferInheritanceRenderingInfo rendering = {.sType = ST(COMMAND_BUFFER_INHERITANCE_RENDERING_INFO), .colorAttachmentCount = 1,
                                                         .pColorAttachmentFormats = &format, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkCommandBufferInheritanceInfo inherited = {.sType = ST(COMMAND_BUFFER_INHERITANCE_INFO), .pNext = &rendering};
    VkCommandBufferBeginInfo inside = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO), .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                       .pInheritanceInfo = &inherited};
    check(vkBeginCommandBuffer(secondary, &inside) == VK_SUCCESS && vkEndCommandBuffer(secondary) == VK_SUCCESS,
          "secondary command buffer with inherited attachment formats");

    // ── copy regions, flushed ranges ──
    DPROC(vkCmdCopyBuffer); DPROC(vkFlushMappedMemoryRanges);
    Buffer from = make_buffer(MANY * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT), to = make_buffer(MANY * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    MUST(from.map && to.map, "mapped buffers");
    static VkBufferCopy regions[MANY];
    for (uint32_t i = 0; i < MANY; i++) {
        from.map[i * 2] = i + 1;
        to.map[i * 2] = 0;
        regions[i] = (VkBufferCopy){i * 8, i * 8, 4};
    }
    enum { RANGES = 65 };
    VkMappedMemoryRange ranges[RANGES];
    for (uint32_t i = 0; i < RANGES; i++)
        ranges[i] = (VkMappedMemoryRange){.sType = ST(MAPPED_MEMORY_RANGE), .memory = from.memory, .size = VK_WHOLE_SIZE};
    check(vkFlushMappedMemoryRanges(device, RANGES, ranges) == VK_SUCCESS, "65 ranges flushed");
    VkSubmitInfo submit = {.sType = ST(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &commands[0]};
    vkBeginCommandBuffer(commands[0], &begin);
    vkCmdCopyBuffer(commands[0], from.buffer, to.buffer, MANY, regions);
    vkEndCommandBuffer(commands[0]);
    vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    uint32_t copied = 0;
    for (uint32_t i = 0; i < MANY; i++) copied += to.map[i * 2] == i + 1;
    check(copied == MANY, "1025 regions copied by one command");

    // ── pipelines and their cache ──
    DPROC(vkCreateShaderModule); DPROC(vkCreateDescriptorSetLayout); DPROC(vkCreatePipelineLayout); DPROC(vkCreatePipelineCache);
    DPROC(vkCreateComputePipelines); DPROC(vkGetPipelineCacheData); DPROC(vkCreateDescriptorPool); DPROC(vkAllocateDescriptorSets);
    DPROC(vkUpdateDescriptorSets); DPROC(vkCmdBindPipeline); DPROC(vkCmdBindDescriptorSets); DPROC(vkCmdDispatch);
    const size_t big = 5u << 20;
    VkPipelineCacheCreateInfo cache_info = {.sType = ST(PIPELINE_CACHE_CREATE_INFO), .initialDataSize = big, .pInitialData = calloc(1, big)};
    VkPipelineCache cache = VK_NULL_HANDLE;
    check(vkCreatePipelineCache(device, &cache_info, NULL, &cache) == VK_SUCCESS && cache, "5 MB of initial cache data accepted");
    cache_info = (VkPipelineCacheCreateInfo){.sType = ST(PIPELINE_CACHE_CREATE_INFO)};
    vkCreatePipelineCache(device, &cache_info, NULL, &cache);
    VkShaderModuleCreateInfo module_info = {.sType = ST(SHADER_MODULE_CREATE_INFO), .codeSize = sizeof(fill_comp), .pCode = fill_comp};
    VkShaderModule module;
    vkCreateShaderModule(device, &module_info, NULL, &module);
    VkDescriptorSetLayoutBinding binding = {.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
                                            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo set_info = {.sType = ST(DESCRIPTOR_SET_LAYOUT_CREATE_INFO), .bindingCount = 1, .pBindings = &binding};
    VkDescriptorSetLayout set_layout;
    vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout);
    VkPipelineLayoutCreateInfo layout_info = {.sType = ST(PIPELINE_LAYOUT_CREATE_INFO), .setLayoutCount = 1, .pSetLayouts = &set_layout};
    VkPipelineLayout layout;
    vkCreatePipelineLayout(device, &layout_info, NULL, &layout);
    enum { PIPELINES = 8 };
    uint32_t values[PIPELINES + 1];
    const VkSpecializationMapEntry entry = {.constantID = 0, .size = 4};
    VkSpecializationInfo constants[PIPELINES + 1];
    VkComputePipelineCreateInfo infos[PIPELINES + 1];
    // A value this program never used before, so the driver's own disk cache cannot have the last pipeline.
    const uint32_t fresh = (uint32_t)(getpid() * 2654435761u) ^ (uint32_t)(uintptr_t)&count;
    for (uint32_t i = 0; i <= PIPELINES; i++) {
        values[i] = i < PIPELINES ? 0x1000 + i : fresh | 1u << 31;
        constants[i] = (VkSpecializationInfo){.mapEntryCount = 1, .pMapEntries = &entry, .dataSize = 4, .pData = &values[i]};
        infos[i] = (VkComputePipelineCreateInfo){
            .sType = ST(COMPUTE_PIPELINE_CREATE_INFO),
            .stage = {.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
                      .pSpecializationInfo = &constants[i]},
            .layout = layout};
    }
    VkPipeline pipelines[PIPELINES] = {0};
    MUST(vkCreateComputePipelines(device, cache, PIPELINES, infos, NULL, pipelines) == VK_SUCCESS && pipelines[PIPELINES - 1],
         "pipelines with specialization data");
    size_t size = 0, got = ~(size_t)0;
    vkGetPipelineCacheData(device, cache, &size, NULL);
    uint8_t* data = calloc(1, size + 8);
    got = size;
    uint32_t header = 0;
    const VkResult read = vkGetPipelineCacheData(device, cache, &got, data);
    memcpy(&header, data, 4);
    // RADV has more than 1024 bytes here; other drivers may keep only the header.
    check(read == VK_SUCCESS && got == size && header >= 32, "all of the pipeline cache data read back");
    VkPipeline refused = (VkPipeline)(uintptr_t)0x5a5a;
    infos[PIPELINES].flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    const VkResult required = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &infos[PIPELINES], NULL, &refused);
    check(required == VK_PIPELINE_COMPILE_REQUIRED ? !refused : required == VK_SUCCESS,
          "VK_PIPELINE_COMPILE_REQUIRED still writes the null handle");

    // ── descriptors ──
    VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo descriptor_pool_info = {.sType = ST(DESCRIPTOR_POOL_CREATE_INFO), .maxSets = 1, .poolSizeCount = 1,
                                                       .pPoolSizes = &pool_size};
    VkDescriptorPool descriptor_pool;
    vkCreateDescriptorPool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    VkDescriptorSetAllocateInfo set_allocate = {.sType = ST(DESCRIPTOR_SET_ALLOCATE_INFO), .descriptorPool = descriptor_pool,
                                                .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(device, &set_allocate, &set);
    Buffer answer = make_buffer(4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    VkDescriptorBufferInfo right = {answer.buffer, 0, VK_WHOLE_SIZE}, wrong = {to.buffer, 0, VK_WHOLE_SIZE};
    static VkWriteDescriptorSet writes[MANY];
    for (uint32_t i = 0; i < MANY; i++)  // only the last one counts, and its image pointer is ignored: it may be anything
        writes[i] = (VkWriteDescriptorSet){.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = set, .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                           .pImageInfo = (const VkDescriptorImageInfo*)(uintptr_t)0xdeadbeef,
                                           .pBufferInfo = i == MANY - 1 ? &right : &wrong};
    vkUpdateDescriptorSets(device, MANY, writes, 0, NULL);
    answer.map[0] = 0;
    vkBeginCommandBuffer(commands[1], &begin);
    vkCmdBindPipeline(commands[1], VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[3]);
    vkCmdBindDescriptorSets(commands[1], VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(commands[1], 1, 1, 1);
    vkEndCommandBuffer(commands[1]);
    submit.pCommandBuffers = &commands[1];
    vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    check(*(volatile uint32_t*)answer.map == 0x1003, "1025 descriptor writes, with an ignored junk pointer in each");

    vkFreeCommandBuffers(device, pool, MANY, commands);
    printf(failures ? "LARGE CALLS TEST FAILED (%d)\n" : "LARGE CALLS TEST PASSED\n", failures);
    return failures ? 1 : 0;
}
