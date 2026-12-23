// test_vulkan_raytracing.c — ray tracing through the Vulkan thunk.
//
// The calls here have the least ordinary arguments of the API, so the picture they give says more than their result codes:
// arrays of pointers (ppBuildRangeInfos), unions of a device address and a pointer (geometry data), a deferred operation,
// nine-argument calls, descriptors written into mapped memory (VK_EXT_descriptor_buffer), and a chained struct that carries
// the handles a descriptor write needs.
//
// One triangle, one instance with custom index 42. Ray 0 hits it, ray 1 misses (7). The answer is read back after
//   1. a compute shader with ray queries, through descriptor sets;
//   2. the same shader, through a descriptor buffer (when the device has it);
//   3. a ray tracing pipeline with a miss and a hit shader (when the device has it).
//
// Headless. Exit 77 = no Vulkan, or no VK_KHR_ray_query.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>
#include "test_vulkan_raytracing_shaders.h"

#define __NR_bifrost_dlopen 0x1002
#define __NR_bifrost_dlsym  0x1003

static int failures;
static int check(int passed, const char* what) {
    printf(passed ? "  OK  %s\n" : " FAIL  %s\n", what);
    failures += !passed;
    return passed;
}
#define CHECK(cond, what) check(!!(cond), what)
#define MUST(cond, what) do { if (!check(!!(cond), what)) return 1; } while (0)

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkQueue queue;
static VkCommandBuffer cmd;
#define IPROC(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define DPROC(name) PFN_##name name = (PFN_##name)gdpa(device, #name)
#define ST(name) VK_STRUCTURE_TYPE_##name

typedef struct { VkBuffer buffer; VkDeviceMemory memory; void* map; VkDeviceAddress address; } Buffer;

static Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    DPROC(vkCreateBuffer); DPROC(vkGetBufferMemoryRequirements); DPROC(vkAllocateMemory); DPROC(vkBindBufferMemory);
    DPROC(vkMapMemory); DPROC(vkGetBufferDeviceAddress);
    IPROC(vkGetPhysicalDeviceMemoryProperties);
    Buffer b = {0};
    VkBufferCreateInfo info = {.sType = ST(BUFFER_CREATE_INFO), .size = size,
                               .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    if (vkCreateBuffer(device, &info, NULL, &b.buffer)) return b;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, b.buffer, &need);
    VkPhysicalDeviceMemoryProperties types;
    vkGetPhysicalDeviceMemoryProperties(gpu, &types);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < types.memoryTypeCount &&
           (!(need.memoryTypeBits >> type & 1) || (types.memoryTypes[type].propertyFlags & want) != want)) type++;
    VkMemoryAllocateFlagsInfo flags = {.sType = ST(MEMORY_ALLOCATE_FLAGS_INFO), .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo allocate = {.sType = ST(MEMORY_ALLOCATE_INFO), .pNext = &flags, .allocationSize = need.size,
                                     .memoryTypeIndex = type};
    if (vkAllocateMemory(device, &allocate, NULL, &b.memory) || vkBindBufferMemory(device, b.buffer, b.memory, 0) ||
        vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.map)) return b;
    VkBufferDeviceAddressInfo where = {.sType = ST(BUFFER_DEVICE_ADDRESS_INFO), .buffer = b.buffer};
    b.address = vkGetBufferDeviceAddress(device, &where);
    return b;
}

static VkResult begin(void) {
    DPROC(vkBeginCommandBuffer);
    VkCommandBufferBeginInfo info = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO)};
    return vkBeginCommandBuffer(cmd, &info);
}
static VkResult run(void) {
    DPROC(vkEndCommandBuffer); DPROC(vkQueueSubmit); DPROC(vkQueueWaitIdle);
    VkResult r = vkEndCommandBuffer(cmd);
    VkSubmitInfo submit = {.sType = ST(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &cmd};
    if (!r) r = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    return r ? r : vkQueueWaitIdle(queue);
}

// Builds one acceleration structure over `geometry`.
static VkAccelerationStructureKHR build(VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR* geometry,
                                        VkDeviceAddress* address) {
    DPROC(vkGetAccelerationStructureBuildSizesKHR); DPROC(vkCreateAccelerationStructureKHR);
    DPROC(vkCmdBuildAccelerationStructuresKHR); DPROC(vkGetAccelerationStructureDeviceAddressKHR);
    // The geometry as an array of pointers for the size query and as an array for the build: both forms are legal.
    VkAccelerationStructureBuildGeometryInfoKHR info = {
        .sType = ST(ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR), .type = type,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .ppGeometries = &geometry};
    const uint32_t primitives = 1;
    VkAccelerationStructureBuildSizesInfoKHR sizes = {.sType = ST(ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR)};
    vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &primitives, &sizes);
    if (!sizes.accelerationStructureSize) return VK_NULL_HANDLE;
    Buffer storage = make_buffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
    Buffer scratch = make_buffer(sizes.buildScratchSize + 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    VkAccelerationStructureCreateInfoKHR create = {.sType = ST(ACCELERATION_STRUCTURE_CREATE_INFO_KHR), .buffer = storage.buffer,
                                                   .size = sizes.accelerationStructureSize, .type = type};
    VkAccelerationStructureKHR result = VK_NULL_HANDLE;
    if (!storage.map || !scratch.map || vkCreateAccelerationStructureKHR(device, &create, NULL, &result)) return VK_NULL_HANDLE;
    info.ppGeometries = NULL;
    info.pGeometries = geometry;
    info.dstAccelerationStructure = result;
    info.scratchData.deviceAddress = (scratch.address + 255) & ~255ull;
    const VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = 1};
    const VkAccelerationStructureBuildRangeInfoKHR* ranges[] = {&range};
    if (begin()) return VK_NULL_HANDLE;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, ranges);
    if (run()) return VK_NULL_HANDLE;
    VkAccelerationStructureDeviceAddressInfoKHR where = {.sType = ST(ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR),
                                                         .accelerationStructure = result};
    *address = vkGetAccelerationStructureDeviceAddressKHR(device, &where);
    return result;
}

static VkShaderModule shader(const uint32_t* code, size_t size) {
    DPROC(vkCreateShaderModule);
    VkShaderModuleCreateInfo info = {.sType = ST(SHADER_MODULE_CREATE_INFO), .codeSize = size, .pCode = code};
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(device, &info, NULL, &module);
    return module;
}

static int has(const VkExtensionProperties* list, uint32_t count, const char* name) {
    for (uint32_t i = 0; i < count; i++) if (!strcmp(list[i].extensionName, name)) return 1;
    return 0;
}

int main(void) {
    void* vk = (void*)(long)syscall(__NR_bifrost_dlopen, "libvulkan.so.1", 1L);
    if (vk) gipa = (PFN_vkGetInstanceProcAddr)(long)syscall(__NR_bifrost_dlsym, vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf("SKIP: host libvulkan unavailable\n"); return 77; }
    IPROC(vkCreateInstance);
    VkApplicationInfo app = {.sType = ST(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo instance_info = {.sType = ST(INSTANCE_CREATE_INFO), .pApplicationInfo = &app};
    if (!vkCreateInstance || vkCreateInstance(&instance_info, NULL, &instance)) { printf("SKIP: no Vulkan driver\n"); return 77; }
    IPROC(vkEnumeratePhysicalDevices); IPROC(vkEnumerateDeviceExtensionProperties); IPROC(vkGetPhysicalDeviceProperties2);
    IPROC(vkGetPhysicalDeviceProperties); IPROC(vkCreateDevice);
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    uint32_t count = 1;
    if (vkEnumeratePhysicalDevices(instance, &count, &gpu) < 0 || !gpu) { printf("SKIP: no device\n"); return 77; }
    VkPhysicalDeviceProperties basic;
    vkGetPhysicalDeviceProperties(gpu, &basic);
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, NULL);
    VkExtensionProperties* list = calloc(count, sizeof(*list));
    vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, list);
    if (basic.apiVersion < VK_API_VERSION_1_3 || !has(list, count, "VK_KHR_ray_query") ||
        !has(list, count, "VK_KHR_acceleration_structure")) {
        printf("SKIP: the device has no VK_KHR_ray_query\n");
        return 77;
    }
    const int pipelines = has(list, count, "VK_KHR_ray_tracing_pipeline");
    const int descriptor_buffer = has(list, count, "VK_EXT_descriptor_buffer");

    const char* extensions[5] = {"VK_KHR_ray_query", "VK_KHR_acceleration_structure", "VK_KHR_deferred_host_operations"};
    uint32_t n_extensions = 3;
    VkPhysicalDeviceVulkan12Features features = {.sType = ST(PHYSICAL_DEVICE_VULKAN_1_2_FEATURES), .bufferDeviceAddress = VK_TRUE};
    VkPhysicalDeviceRayQueryFeaturesKHR query_features = {.sType = ST(PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR),
                                                          .pNext = &features, .rayQuery = VK_TRUE};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR structure_features = {
        .sType = ST(PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR), .pNext = &query_features, .accelerationStructure = VK_TRUE};
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR pipeline_features = {
        .sType = ST(PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR), .pNext = &structure_features, .rayTracingPipeline = VK_TRUE};
    void* chain = &structure_features;
    if (pipelines) { extensions[n_extensions++] = "VK_KHR_ray_tracing_pipeline"; chain = &pipeline_features; }
    VkPhysicalDeviceDescriptorBufferFeaturesEXT buffer_features = {
        .sType = ST(PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT), .pNext = chain, .descriptorBuffer = VK_TRUE};
    if (descriptor_buffer) { extensions[n_extensions++] = "VK_EXT_descriptor_buffer"; chain = &buffer_features; }
    const float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = ST(DEVICE_QUEUE_CREATE_INFO), .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = ST(DEVICE_CREATE_INFO), .pNext = chain, .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info, .enabledExtensionCount = n_extensions,
                                      .ppEnabledExtensionNames = extensions};
    MUST(vkCreateDevice(gpu, &device_info, NULL, &device) == VK_SUCCESS, "device with ray tracing");
    DPROC(vkGetDeviceQueue); DPROC(vkCreateCommandPool); DPROC(vkAllocateCommandBuffers);
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkCommandPoolCreateInfo pool_info = {.sType = ST(COMMAND_POOL_CREATE_INFO),
                                         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    vkCreateCommandPool(device, &pool_info, NULL, &pool);
    VkCommandBufferAllocateInfo buffers = {.sType = ST(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pool, .commandBufferCount = 1};
    MUST(vkAllocateCommandBuffers(device, &buffers, &cmd) == VK_SUCCESS, "command buffer");

    // ── the scene ──
    const VkBufferUsageFlags input = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    static const float corners[9] = {-1, -1, 0, 1, -1, 0, 0, 1, 0};
    Buffer vertices = make_buffer(sizeof(corners), input);
    MUST(vertices.map && vertices.address, "mapped buffer with a device address");
    memcpy(vertices.map, corners, sizeof(corners));
    VkAccelerationStructureGeometryKHR triangle = {
        .sType = ST(ACCELERATION_STRUCTURE_GEOMETRY_KHR), .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .geometry.triangles = {.sType = ST(ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR),
                               .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = vertices.address,
                               .vertexStride = 12, .maxVertex = 2, .indexType = VK_INDEX_TYPE_NONE_KHR},
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR};
    VkDeviceAddress bottom_address = 0, top_address = 0;
    MUST(build(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &triangle, &bottom_address), "bottom level structure built");
    Buffer instances = make_buffer(sizeof(VkAccelerationStructureInstanceKHR), input);
    VkAccelerationStructureInstanceKHR placed = {.transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}},
                                                 .instanceCustomIndex = 42, .mask = 0xff,
                                                 .accelerationStructureReference = bottom_address};
    MUST(instances.map, "instance buffer");
    memcpy(instances.map, &placed, sizeof(placed));
    VkAccelerationStructureGeometryKHR scene_geometry = {
        .sType = ST(ACCELERATION_STRUCTURE_GEOMETRY_KHR), .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry.instances = {.sType = ST(ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR),
                               .data.deviceAddress = instances.address}};
    VkAccelerationStructureKHR scene = build(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &scene_geometry, &top_address);
    MUST(scene, "top level structure built");
    Buffer answer = make_buffer(8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    MUST(answer.map, "answer buffer");
    volatile uint32_t* hits = answer.map;

    // ── 1. ray queries, descriptor sets ──
    DPROC(vkCreateDescriptorSetLayout); DPROC(vkCreatePipelineLayout); DPROC(vkCreateDescriptorPool);
    DPROC(vkAllocateDescriptorSets); DPROC(vkUpdateDescriptorSets); DPROC(vkCreateComputePipelines); DPROC(vkCmdBindPipeline);
    DPROC(vkCmdBindDescriptorSets); DPROC(vkCmdDispatch);
    const VkShaderStageFlags stages = VK_SHADER_STAGE_COMPUTE_BIT | (pipelines ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0);
    VkDescriptorSetLayoutBinding bindings[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .descriptorCount = 1, .stageFlags = stages},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = stages}};
    VkDescriptorSetLayoutCreateInfo set_info = {.sType = ST(DESCRIPTOR_SET_LAYOUT_CREATE_INFO), .bindingCount = 2, .pBindings = bindings};
    VkDescriptorSetLayout set_layout;
    vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout);
    VkPipelineLayoutCreateInfo layout_info = {.sType = ST(PIPELINE_LAYOUT_CREATE_INFO), .setLayoutCount = 1, .pSetLayouts = &set_layout};
    VkPipelineLayout layout;
    vkCreatePipelineLayout(device, &layout_info, NULL, &layout);
    VkDescriptorPoolSize pool_sizes[2] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo descriptor_pool_info = {.sType = ST(DESCRIPTOR_POOL_CREATE_INFO), .maxSets = 1, .poolSizeCount = 2,
                                                       .pPoolSizes = pool_sizes};
    VkDescriptorPool descriptor_pool;
    vkCreateDescriptorPool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    VkDescriptorSetAllocateInfo set_allocate = {.sType = ST(DESCRIPTOR_SET_ALLOCATE_INFO), .descriptorPool = descriptor_pool,
                                                .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    VkDescriptorSet set;
    MUST(vkAllocateDescriptorSets(device, &set_allocate, &set) == VK_SUCCESS, "descriptor set");
    VkWriteDescriptorSetAccelerationStructureKHR structure_write = {
        .sType = ST(WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR), .accelerationStructureCount = 1, .pAccelerationStructures = &scene};
    VkDescriptorBufferInfo answer_info = {answer.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2] = {
        {.sType = ST(WRITE_DESCRIPTOR_SET), .pNext = &structure_write, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
        {.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &answer_info}};
    vkUpdateDescriptorSets(device, 2, writes, 0, NULL);
    VkComputePipelineCreateInfo compute = {
        .sType = ST(COMPUTE_PIPELINE_CREATE_INFO),
        .stage = {.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = shader(query_comp, sizeof(query_comp)), .pName = "main"},
        .layout = layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    MUST(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compute, NULL, &pipeline) == VK_SUCCESS, "ray query pipeline");
    hits[0] = hits[1] = 0;
    begin();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cmd, 1, 1, 1);
    CHECK(run() == VK_SUCCESS && hits[0] == 42 && hits[1] == 7, "ray query: one ray hits, one misses");

    // ── 2. ray queries, descriptor buffer ──
    if (descriptor_buffer) {
        DPROC(vkGetDescriptorSetLayoutSizeEXT); DPROC(vkGetDescriptorSetLayoutBindingOffsetEXT); DPROC(vkGetDescriptorEXT);
        DPROC(vkCmdBindDescriptorBuffersEXT); DPROC(vkCmdSetDescriptorBufferOffsetsEXT);
        VkPhysicalDeviceDescriptorBufferPropertiesEXT sizes = {.sType = ST(PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT)};
        VkPhysicalDeviceProperties2 properties = {.sType = ST(PHYSICAL_DEVICE_PROPERTIES_2), .pNext = &sizes};
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout);
        vkCreatePipelineLayout(device, &layout_info, NULL, &layout);
        compute.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        compute.layout = layout;
        MUST(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compute, NULL, &pipeline) == VK_SUCCESS, "descriptor buffer pipeline");
        VkDeviceSize size = 0, offsets[2] = {0};
        vkGetDescriptorSetLayoutSizeEXT(device, set_layout, &size);
        for (uint32_t i = 0; i < 2; i++) vkGetDescriptorSetLayoutBindingOffsetEXT(device, set_layout, i, &offsets[i]);
        Buffer table = make_buffer(size, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT);
        MUST(size && table.map, "descriptor buffer");
        VkDescriptorGetInfoEXT get = {.sType = ST(DESCRIPTOR_GET_INFO_EXT), .type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                                      .data.accelerationStructure = top_address};
        vkGetDescriptorEXT(device, &get, sizes.accelerationStructureDescriptorSize, (char*)table.map + offsets[0]);
        VkDescriptorAddressInfoEXT where = {.sType = ST(DESCRIPTOR_ADDRESS_INFO_EXT), .address = answer.address, .range = 8};
        get.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        get.data.pStorageBuffer = &where;
        vkGetDescriptorEXT(device, &get, sizes.storageBufferDescriptorSize, (char*)table.map + offsets[1]);
        VkDescriptorBufferBindingInfoEXT bind = {.sType = ST(DESCRIPTOR_BUFFER_BINDING_INFO_EXT), .address = table.address,
                                                 .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT};
        const uint32_t index = 0;
        const VkDeviceSize start = 0;
        hits[0] = hits[1] = 0;
        begin();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorBuffersEXT(cmd, 1, &bind);
        vkCmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &index, &start);
        vkCmdDispatch(cmd, 1, 1, 1);
        CHECK(run() == VK_SUCCESS && hits[0] == 42 && hits[1] == 7, "ray query through a descriptor buffer");
        set_info.flags = 0;
        vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout);
        vkCreatePipelineLayout(device, &layout_info, NULL, &layout);
    } else printf("  ..  no VK_EXT_descriptor_buffer\n");

    // ── 3. a ray tracing pipeline ──
    if (pipelines) {
        DPROC(vkCreateRayTracingPipelinesKHR); DPROC(vkGetRayTracingShaderGroupHandlesKHR); DPROC(vkCmdTraceRaysKHR);
        DPROC(vkCreateDeferredOperationKHR); DPROC(vkDeferredOperationJoinKHR); DPROC(vkGetDeferredOperationResultKHR);
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR limits = {.sType = ST(PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR)};
        VkPhysicalDeviceProperties2 properties = {.sType = ST(PHYSICAL_DEVICE_PROPERTIES_2), .pNext = &limits};
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        const VkPipelineShaderStageCreateInfo parts[3] = {
            {.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
             .module = shader(rays_rgen, sizeof(rays_rgen)), .pName = "main"},
            {.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_MISS_BIT_KHR,
             .module = shader(rays_rmiss, sizeof(rays_rmiss)), .pName = "main"},
            {.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
             .module = shader(rays_rchit, sizeof(rays_rchit)), .pName = "main"}};
        VkRayTracingShaderGroupCreateInfoKHR groups[3];
        for (uint32_t i = 0; i < 3; i++)
            groups[i] = (VkRayTracingShaderGroupCreateInfoKHR){
                .sType = ST(RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR),
                .type = i == 2 ? VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR : VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
                .generalShader = i == 2 ? VK_SHADER_UNUSED_KHR : i, .closestHitShader = i == 2 ? 2 : VK_SHADER_UNUSED_KHR,
                .anyHitShader = VK_SHADER_UNUSED_KHR, .intersectionShader = VK_SHADER_UNUSED_KHR};
        VkRayTracingPipelineCreateInfoKHR create = {.sType = ST(RAY_TRACING_PIPELINE_CREATE_INFO_KHR), .stageCount = 3, .pStages = parts,
                                                    .groupCount = 3, .pGroups = groups, .maxPipelineRayRecursionDepth = 1,
                                                    .layout = layout};
        VkDeferredOperationKHR later = VK_NULL_HANDLE;
        vkCreateDeferredOperationKHR(device, NULL, &later);
        pipeline = VK_NULL_HANDLE;
        VkResult r = vkCreateRayTracingPipelinesKHR(device, later, VK_NULL_HANDLE, 1, &create, NULL, &pipeline);
        // Deferred or done at once: both are allowed.
        while (r == VK_OPERATION_DEFERRED_KHR) {
            const VkResult joined = vkDeferredOperationJoinKHR(device, later);
            r = joined == VK_SUCCESS || joined == VK_THREAD_DONE_KHR ? vkGetDeferredOperationResultKHR(device, later) : joined;
        }
        MUST((r == VK_SUCCESS || r == VK_OPERATION_NOT_DEFERRED_KHR) && pipeline, "ray tracing pipeline with a deferred operation");
        uint8_t handles[3 * 64];
        const uint32_t size = limits.shaderGroupHandleSize;
        MUST(size && size <= 64 && vkGetRayTracingShaderGroupHandlesKHR(device, pipeline, 0, 3, 3 * size, handles) == VK_SUCCESS,
             "shader group handles");
        const VkDeviceSize step = limits.shaderGroupBaseAlignment;
        Buffer table = make_buffer(4 * step, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR);
        const VkDeviceAddress base = (table.address + step - 1) / step * step;
        VkStridedDeviceAddressRegionKHR regions[4] = {{0}};
        for (uint32_t i = 0; i < 3; i++) {
            memcpy((char*)table.map + (base - table.address) + i * step, handles + i * size, size);
            regions[i] = (VkStridedDeviceAddressRegionKHR){base + i * step, step, step};
        }
        hits[0] = hits[1] = 0;
        begin();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, layout, 0, 1, &set, 0, NULL);
        vkCmdTraceRaysKHR(cmd, &regions[0], &regions[1], &regions[2], &regions[3], 2, 1, 1);
        CHECK(run() == VK_SUCCESS && hits[0] == 42 && hits[1] == 7, "ray tracing pipeline: hit and miss shaders ran");
    } else printf("  ..  no VK_KHR_ray_tracing_pipeline\n");

    printf(failures ? "RAY TRACING TEST FAILED (%d)\n" : "RAY TRACING TEST PASSED\n", failures);
    return failures ? 1 : 0;
}
