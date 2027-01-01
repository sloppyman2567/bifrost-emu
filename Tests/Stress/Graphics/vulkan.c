// vulkan.c — random Vulkan 1.3 commands for Scripts/Testing/graphics_fuzz.py, which runs them on this machine's driver and through Bifrost on
// the same driver: every line has to be the same.
//
//   vulkan SEED STEPS [SKIPPED,STEPS]
//
// Each step has random numbers of its own, so leaving one out changes no other. Everything stays within what the specification allows (the
// Khronos validation layer has nothing to say about it): a driver may do anything with the rest. Handles and addresses are never printed.
// Every struct and array a command gets ends right at a page that can't be read (AT, ARRAY), often in read-only memory.
#define VK_NO_PROTOTYPES 1
#include "fuzz.h"
#include <vulkan/vulkan_core.h>
#include "vulkan_shaders.h"

#define INSTANCE_CALLS(X) \
    X(CreateDevice) X(EnumerateDeviceExtensionProperties) X(EnumeratePhysicalDevices) X(GetDeviceProcAddr) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceFormatProperties2) X(GetPhysicalDeviceImageFormatProperties2) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceMemoryProperties2) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceQueueFamilyProperties2)
#define DEVICE_CALLS(X) \
    X(AllocateCommandBuffers) X(AllocateDescriptorSets) X(AllocateMemory) X(BeginCommandBuffer) X(BindBufferMemory) X(BindBufferMemory2) \
    X(BindImageMemory) X(BindImageMemory2) X(CmdBeginQuery) X(CmdBeginRenderPass) X(CmdBeginRenderPass2) X(CmdBeginRendering) \
    X(CmdBindDescriptorSets) X(CmdBindIndexBuffer) X(CmdBindPipeline) X(CmdBindVertexBuffers) X(CmdBindVertexBuffers2) X(CmdBlitImage) \
    X(CmdBlitImage2) X(CmdClearAttachments) X(CmdClearColorImage) X(CmdCopyBuffer) X(CmdCopyBuffer2) X(CmdCopyBufferToImage) \
    X(CmdCopyBufferToImage2) X(CmdCopyImage) X(CmdCopyImage2) X(CmdCopyImageToBuffer) X(CmdCopyImageToBuffer2) X(CmdCopyQueryPoolResults) \
    X(CmdDispatch) X(CmdDispatchIndirect) X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect) X(CmdEndQuery) X(CmdEndRenderPass) X(CmdEndRenderPass2) \
    X(CmdEndRendering) X(CmdExecuteCommands) X(CmdFillBuffer) X(CmdPipelineBarrier) X(CmdPipelineBarrier2) X(CmdPushConstants) \
    X(CmdResetEvent) X(CmdResetQueryPool) X(CmdSetBlendConstants) X(CmdSetEvent) X(CmdSetEvent2) X(CmdSetScissor) X(CmdSetViewport) \
    X(CmdUpdateBuffer) X(CmdWaitEvents) X(CreateBuffer) X(CreateCommandPool) X(CreateComputePipelines) X(CreateDescriptorPool) \
    X(CreateDescriptorSetLayout) X(CreateDescriptorUpdateTemplate) X(CreateEvent) X(CreateFence) X(CreateFramebuffer) \
    X(CreateGraphicsPipelines) X(CreateImage) X(CreateImageView) X(CreatePipelineCache) X(CreatePipelineLayout) X(CreatePrivateDataSlot) \
    X(CreateQueryPool) X(CreateRenderPass) X(CreateRenderPass2) X(CreateSampler) X(CreateSemaphore) X(CreateShaderModule) X(DestroyBuffer) \
    X(DestroyDescriptorUpdateTemplate) X(DestroyEvent) X(DestroyFence) X(DestroyFramebuffer) X(DestroyImage) X(DestroyImageView) \
    X(DestroyPipeline) X(DestroyPipelineCache) X(DestroyPrivateDataSlot) X(DestroyRenderPass) X(DestroySampler) X(DestroyShaderModule) \
    X(DeviceWaitIdle) X(EndCommandBuffer) X(FlushMappedMemoryRanges) X(FreeCommandBuffers) X(FreeDescriptorSets) X(FreeMemory) \
    X(GetBufferMemoryRequirements) X(GetBufferMemoryRequirements2) X(GetDescriptorSetLayoutSupport) X(GetDeviceBufferMemoryRequirements) \
    X(GetDeviceImageMemoryRequirements) X(GetDeviceMemoryCommitment) X(GetDeviceQueue) X(GetDeviceQueue2) X(GetEventStatus) X(GetFenceStatus) \
    X(GetImageMemoryRequirements) X(GetImageMemoryRequirements2) X(GetImageSubresourceLayout) X(GetPipelineCacheData) X(GetPrivateData) \
    X(GetQueryPoolResults) X(GetRenderAreaGranularity) X(GetSemaphoreCounterValue) X(InvalidateMappedMemoryRanges) X(MapMemory) \
    X(MergePipelineCaches) X(QueueSubmit) X(QueueSubmit2) X(QueueWaitIdle) X(ResetCommandBuffer) X(ResetCommandPool) X(ResetEvent) \
    X(ResetFences) X(ResetQueryPool) X(SetEvent) X(SetPrivateData) X(SignalSemaphore) X(TrimCommandPool) X(UnmapMemory) \
    X(UpdateDescriptorSetWithTemplate) X(UpdateDescriptorSets) X(WaitForFences) X(WaitSemaphores)
#define X(n) static PFN_vk##n vk_##n;
INSTANCE_CALLS(X)
DEVICE_CALLS(X)
#undef X
#define VK(n) vk_##n
#define ST(name) VK_STRUCTURE_TYPE_##name
// A result that is not VK_SUCCESS shows in the transcript.
#define TRY(call) do { const VkResult result_ = (call); if (result_) say("result=%d", result_); } while (0)

// ── Arguments in client memory ──
static struct block held[4096];
static int holding;
static void *hold(struct block b) {
    if (holding == 4096) abort();
    held[holding++] = b;
    return b.data;
}
static void let_go(void) { while (holding) block_free(&held[--holding]); }
static const void *at_edge(const void *data, size_t size) {
    struct block b = block_any(size);
    memcpy(b.data, data, size);
    if (one_in(3)) mprotect(b.map, b.mapped - page, PROT_READ);
    return hold(b);
}
#define AT(value) ((const __typeof__(value) *)at_edge(&(value), sizeof(value)))
#define ARRAY(array, count) ((const __typeof__((array)[0]) *)at_edge((array), sizeof((array)[0]) * (size_t)(count)))
static void *out(size_t size) { return hold(block_out(size)); }

// ── Objects ──
enum { SIDE = 64, BUFFERS = 6, IMAGES = 4, TARGETS = 2, COMPUTES = 3, GRAPHICS = 4, SETS = 3, SAMPLERS = 3, QUERIES = 8, FENCES = 3, AUXILIARY = 1 << 16 };
static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memory_types;
static VkPhysicalDeviceLimits limits;
struct memory { VkDeviceMemory name; VkDeviceSize size, offset; VkMemoryPropertyFlags flags; uint8_t *map; VkDeviceSize map_at, map_size; };
static struct buffer { VkBuffer name; VkDeviceSize size; struct memory memory; } buffers[BUFFERS], staging, commands_data;
static struct image { VkImage name; VkImageView view; struct memory memory; VkFormat format; uint32_t w, h, layers, levels; } images[IMAGES], targets[TARGETS];
static VkCommandPool pools[2];
static VkCommandBuffer primary[2], secondary[2];
static VkFence fences[FENCES];
static VkSemaphore timeline;
static uint64_t timeline_value;
static VkSampler samplers[SAMPLERS];
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout pipeline_layout;
static VkDescriptorPool descriptor_pool;
static VkDescriptorSet sets[SETS];
static VkShaderModule modules[3];
static VkPipelineCache cache;
static VkPipeline computes[COMPUTES];
static struct graphics { VkPipeline name; VkRenderPass pass; int stride, second_binding; } graphics[GRAPHICS];
static VkQueryPool occlusion;
static VkEvent event;
static VkPrivateDataSlot slot;

static const struct format { VkFormat name; uint32_t bytes; } formats[] = {{VK_FORMAT_R8G8B8A8_UNORM, 4}, {VK_FORMAT_R16G16B16A16_SFLOAT, 8}, {VK_FORMAT_B8G8R8A8_UNORM, 4},
    {VK_FORMAT_R8_UNORM, 1}, {VK_FORMAT_R8G8_UNORM, 2}};
static uint32_t format_bytes(VkFormat format) {
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) if (formats[i].name == format) return formats[i].bytes;
    return 4;
}
static uint32_t smaller(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }

// ── Memory ──
// A memory type the resource may have: any kind, or one the host can map.
static uint32_t memory_type(uint32_t allowed, bool mappable) {
    enum { KNOWN = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT };
    uint32_t found[VK_MAX_MEMORY_TYPES], count = 0;
    for (uint32_t i = 0; i < memory_types.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = memory_types.memoryTypes[i].propertyFlags;
        if (allowed >> i & 1 && !(flags & ~(VkMemoryPropertyFlags)KNOWN) && (!mappable || flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) found[count++] = i;
    }
    return count ? found[below((int)count)] : UINT32_MAX;
}
static struct memory memory_new(const VkMemoryRequirements *need, VkBuffer buffer, VkImage image, bool mappable) {
    const uint32_t type = memory_type(need->memoryTypeBits, mappable);
    if (type == UINT32_MAX) { puts("\nSKIP: no memory type for a test object"); exit(77); }
    const bool alone = one_in(3);  // a dedicated allocation holds its resource at 0 and nothing else
    struct memory m = {.flags = memory_types.memoryTypes[type].propertyFlags};
    m.offset = alone || one_in(2) ? 0 : need->alignment * (VkDeviceSize)from(1, 3);
    m.size = m.offset + need->size + (alone ? 0 : (VkDeviceSize)below(3) * 1000);
    VkMemoryAllocateFlagsInfo flags = {.sType = ST(MEMORY_ALLOCATE_FLAGS_INFO)};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = ST(MEMORY_DEDICATED_ALLOCATE_INFO), .buffer = buffer, .image = image};
    const void *chain = one_in(2) ? AT(flags) : NULL;
    dedicated.pNext = chain;
    if (alone) chain = AT(dedicated);
    VkMemoryAllocateInfo info = {.sType = ST(MEMORY_ALLOCATE_INFO), .pNext = chain, .allocationSize = m.size, .memoryTypeIndex = type};
    TRY(VK(AllocateMemory)(device, AT(info), NULL, &m.name));
    say("memory=%x%s", m.flags, alone ? " dedicated" : "");
    return m;
}
// Mapped memory that is not coherent wants whole atoms.
static VkMappedMemoryRange mapped_range(const struct memory *m, VkDeviceSize at, VkDeviceSize size) {
    const VkDeviceSize atom = limits.nonCoherentAtomSize, low = at / atom * atom, high = (at + size + atom - 1) / atom * atom;
    VkMappedMemoryRange range = {.sType = ST(MAPPED_MEMORY_RANGE), .memory = m->name, .offset = low < m->map_at ? m->map_at : low};
    const VkDeviceSize end = m->map_at + m->map_size;
    range.size = high >= end ? VK_WHOLE_SIZE : high - range.offset;
    return range;
}
static void map_written(const struct memory *m, VkDeviceSize at, VkDeviceSize size) {
    if (m->flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT && !one_in(4)) return;  // may be flushed, need not
    const VkMappedMemoryRange range = mapped_range(m, at, size);
    TRY(VK(FlushMappedMemoryRanges)(device, 1, AT(range)));
}
static void map_read(const struct memory *m, VkDeviceSize at, VkDeviceSize size) {
    if (m->flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT && !one_in(4)) return;
    const VkMappedMemoryRange range = mapped_range(m, at, size);
    TRY(VK(InvalidateMappedMemoryRanges)(device, 1, AT(range)));
}
// Maps everything from an atom on, or everything.
static void map(struct memory *m, bool whole) {
    const VkDeviceSize atom = limits.nonCoherentAtomSize;
    m->map_at = whole || one_in(2) ? 0 : (VkDeviceSize)below((int)(m->size / atom < 16 ? m->size / atom : 16)) * atom;
    m->map_size = m->size - m->map_at;
    TRY(VK(MapMemory)(device, m->name, m->map_at, one_in(2) ? VK_WHOLE_SIZE : m->map_size, 0, (void **)&m->map));
    m->map -= m->map_at;  // so that an offset into the memory is an index
}
static void unmap(struct memory *m) {
    if (m->map) VK(UnmapMemory)(device, m->name);
    m->map = NULL;
}
static void memory_free(struct memory *m) {
    if (m->map && one_in(2)) unmap(m);  // freeing unmaps too
    VK(FreeMemory)(device, m->name, NULL);
    *m = (struct memory){0};
}

// ── Recording and submitting ──
static void begin(VkCommandBuffer commands) {
    const VkCommandBufferBeginInfo info = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO), .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    TRY(VK(BeginCommandBuffer)(commands, AT(info)));
}
// Everything before is seen by everything after, the host included, said in one of several ways.
static void barrier(VkCommandBuffer commands) {
    enum { WRITES = VK_ACCESS_MEMORY_WRITE_BIT, BOTH = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    const int b = below(BUFFERS), i = below(IMAGES), ways = below(4);
    const bool all_there = buffers[b].name && images[i].name;  // not while the first ones are made
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (ways < 2) {
        const VkMemoryBarrier memory[] = {{ST(MEMORY_BARRIER), NULL, WRITES, BOTH | VK_ACCESS_HOST_READ_BIT}, {ST(MEMORY_BARRIER), NULL, 0, 0}};
        const VkBufferMemoryBarrier buffer = {ST(BUFFER_MEMORY_BARRIER), NULL, WRITES, BOTH, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffers[b].name, 0, VK_WHOLE_SIZE};
        const VkImageMemoryBarrier image = {ST(IMAGE_MEMORY_BARRIER), NULL, WRITES, BOTH, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, images[i].name, all};
        const uint32_t memories = (uint32_t)from(1, 2), more = ways && all_there;
        VK(CmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, memories, ARRAY(memory, memories),
                               more, more ? AT(buffer) : NULL, more, more ? AT(image) : NULL);
    } else {
        const VkMemoryBarrier2 memory = {ST(MEMORY_BARRIER_2), NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT, BOTH | VK_ACCESS_2_HOST_READ_BIT};
        const VkBufferMemoryBarrier2 buffer = {ST(BUFFER_MEMORY_BARRIER_2), NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, WRITES, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, BOTH,
                                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffers[b].name, 0, VK_WHOLE_SIZE};
        const VkImageMemoryBarrier2 image = {ST(IMAGE_MEMORY_BARRIER_2), NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, WRITES, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, BOTH,
                                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, images[i].name, all};
        VkDependencyInfo info = {.sType = ST(DEPENDENCY_INFO), .memoryBarrierCount = 1, .pMemoryBarriers = AT(memory)};
        if (ways == 3 && all_there) { info.bufferMemoryBarrierCount = 1; info.pBufferMemoryBarriers = AT(buffer); info.imageMemoryBarrierCount = 1; info.pImageMemoryBarriers = AT(image); }
        VK(CmdPipelineBarrier2)(commands, AT(info));
    }
}
// Ends the command buffer, runs it and waits, in one of the ways there are.
static void run(VkCommandBuffer commands) {
    barrier(commands);
    TRY(VK(EndCommandBuffer)(commands));
    const int fence = below(FENCES), wait = below(3);
    const bool signals = one_in(2), new = one_in(2);
    const uint64_t before = timeline_value, after = timeline_value + (uint64_t)from(1, 5);
    const VkFence with = wait == 0 ? fences[fence] : VK_NULL_HANDLE;
    const bool tells = signals || wait == 1;
    if (new) {
        const VkCommandBufferSubmitInfo buffer = {.sType = ST(COMMAND_BUFFER_SUBMIT_INFO), .commandBuffer = commands};
        const VkSemaphoreSubmitInfo waits = {.sType = ST(SEMAPHORE_SUBMIT_INFO), .semaphore = timeline, .value = before, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        const VkSemaphoreSubmitInfo done = {.sType = ST(SEMAPHORE_SUBMIT_INFO), .semaphore = timeline, .value = after, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        VkSubmitInfo2 submits[2] = {{.sType = ST(SUBMIT_INFO_2), .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = AT(waits), .commandBufferInfoCount = 1, .pCommandBufferInfos = AT(buffer)},
                                    {.sType = ST(SUBMIT_INFO_2)}};
        if (tells) { submits[0].signalSemaphoreInfoCount = 1; submits[0].pSignalSemaphoreInfos = AT(done); }
        const uint32_t count = (uint32_t)from(1, 2);
        TRY(VK(QueueSubmit2)(queue, count, ARRAY(submits, count), with));
    } else {
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const VkTimelineSemaphoreSubmitInfo values = {.sType = ST(TIMELINE_SEMAPHORE_SUBMIT_INFO), .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = AT(before),
                                                      .signalSemaphoreValueCount = tells, .pSignalSemaphoreValues = tells ? AT(after) : NULL};
        VkSubmitInfo submits[2] = {{.sType = ST(SUBMIT_INFO)}, {.sType = ST(SUBMIT_INFO), .pNext = AT(values), .waitSemaphoreCount = 1, .pWaitSemaphores = AT(timeline),
                                    .pWaitDstStageMask = AT(stage), .commandBufferCount = 1, .pCommandBuffers = AT(commands), .signalSemaphoreCount = tells,
                                    .pSignalSemaphores = tells ? AT(timeline) : NULL}};
        const uint32_t skip = (uint32_t)below(2);
        TRY(VK(QueueSubmit)(queue, 2 - skip, ARRAY(submits + skip, 2 - skip), with));
    }
    if (tells) timeline_value = after;
    if (wait == 0) {
        TRY(VK(WaitForFences)(device, 1, AT(with), VK_TRUE, UINT64_MAX));
        TRY(VK(ResetFences)(device, 1, AT(with)));
    } else if (wait == 1) {
        const VkSemaphoreWaitInfo info = {.sType = ST(SEMAPHORE_WAIT_INFO), .semaphoreCount = 1, .pSemaphores = AT(timeline), .pValues = AT(after)};
        TRY(VK(WaitSemaphores)(device, AT(info), UINT64_MAX));
    } else {
        TRY(VK(QueueWaitIdle)(queue));
    }
}

// ── Looking at buffers and images ──
static void buffer_read(const struct buffer *b, void *into) {
    if (b->memory.map) {
        const VkDeviceSize start = b->memory.map_at > b->memory.offset ? b->memory.map_at - b->memory.offset : 0;
        if (!start) {
            map_read(&b->memory, b->memory.offset, b->size);
            memcpy(into, b->memory.map + b->memory.offset, b->size);
            return;
        }
    }
    begin(primary[0]);
    barrier(primary[0]);
    const VkBufferCopy region = {0, 0, b->size};
    VK(CmdCopyBuffer)(primary[0], b->name, staging.name, 1, AT(region));
    run(primary[0]);
    map_read(&staging.memory, staging.memory.offset, b->size);
    memcpy(into, staging.memory.map + staging.memory.offset, b->size);
}
static void buffer_hash(int b) {
    static uint8_t bytes[AUXILIARY];
    buffer_read(&buffers[b], bytes);
    say_hash("buffer", bytes, buffers[b].size);
}
static void image_hash(const char *what, const struct image *o) {
    const uint32_t level = (uint32_t)below((int)o->levels), w = smaller(o->w, level), h = smaller(o->h, level), size = w * h * o->layers * format_bytes(o->format);
    begin(primary[0]);
    barrier(primary[0]);
    const VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, o->layers}, .imageExtent = {w, h, 1}};
    VK(CmdCopyImageToBuffer)(primary[0], o->name, VK_IMAGE_LAYOUT_GENERAL, staging.name, 1, AT(region));
    run(primary[0]);
    map_read(&staging.memory, staging.memory.offset, size);
    say("level=%u", level);
    say_hash(what, staging.memory.map + staging.memory.offset, size);
}
static void buffer_fill(struct buffer *b) {
    struct block data = block_filled(b->size);
    if (b->memory.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT && one_in(2)) {
        map(&b->memory, true);
        memcpy(b->memory.map + b->memory.offset, data.data, b->size);
        map_written(&b->memory, b->memory.offset, b->size);
        if (one_in(2)) unmap(&b->memory);
    } else {
        memcpy(staging.memory.map + staging.memory.offset, data.data, b->size);
        map_written(&staging.memory, staging.memory.offset, b->size);
        begin(primary[0]);
        const VkBufferCopy region = {0, 0, b->size};
        VK(CmdCopyBuffer)(primary[0], staging.name, b->name, 1, AT(region));
        run(primary[0]);
    }
    block_free(&data);
}
static struct buffer buffer_make(VkDeviceSize size, bool mappable) {
    struct buffer b = {.size = size};
    const VkExternalMemoryBufferCreateInfo external = {.sType = ST(EXTERNAL_MEMORY_BUFFER_CREATE_INFO)};  // says nothing, but is there
    const VkBufferCreateInfo info = {.sType = ST(BUFFER_CREATE_INFO), .pNext = one_in(3) ? AT(external) : NULL, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
    TRY(VK(CreateBuffer)(device, AT(info), NULL, &b.name));
    VkMemoryRequirements need;
    const int ask = below(3);
    if (ask == 0) {
        VkMemoryRequirements *answer = out(sizeof(*answer));
        VK(GetBufferMemoryRequirements)(device, b.name, answer);
        need = *answer;
    } else {
        VkMemoryDedicatedRequirements *alone = out(sizeof(*alone));
        *alone = (VkMemoryDedicatedRequirements){.sType = ST(MEMORY_DEDICATED_REQUIREMENTS)};
        VkMemoryRequirements2 *answer = out(sizeof(*answer));
        *answer = (VkMemoryRequirements2){.sType = ST(MEMORY_REQUIREMENTS_2), .pNext = alone};
        const VkBufferMemoryRequirementsInfo2 of = {.sType = ST(BUFFER_MEMORY_REQUIREMENTS_INFO_2), .buffer = b.name};
        const VkDeviceBufferMemoryRequirements would = {.sType = ST(DEVICE_BUFFER_MEMORY_REQUIREMENTS), .pCreateInfo = AT(info)};
        if (ask == 1) VK(GetBufferMemoryRequirements2)(device, AT(of), answer);
        else VK(GetDeviceBufferMemoryRequirements)(device, AT(would), answer);
        need = answer->memoryRequirements;
        say("dedicated=%d,%d", alone->prefersDedicatedAllocation, alone->requiresDedicatedAllocation);
    }
    say("%llu needs %llu/%llu types=%x", (unsigned long long)size, (unsigned long long)need.size, (unsigned long long)need.alignment, need.memoryTypeBits);
    b.memory = memory_new(&need, b.name, VK_NULL_HANDLE, mappable);
    if (one_in(2)) {
        TRY(VK(BindBufferMemory)(device, b.name, b.memory.name, b.memory.offset));
    } else {
        const VkBindBufferMemoryInfo bind = {.sType = ST(BIND_BUFFER_MEMORY_INFO), .buffer = b.name, .memory = b.memory.name, .memoryOffset = b.memory.offset};
        TRY(VK(BindBufferMemory2)(device, 1, AT(bind)));
    }
    return b;
}
static void buffer_new(int b) {
    if (buffers[b].name) { VK(DestroyBuffer)(device, buffers[b].name, NULL); memory_free(&buffers[b].memory); }
    buffers[b] = buffer_make((VkDeviceSize)PICK(4096, 4096, 5000, 8192, 20000, 40000), one_in(2));
    buffer_fill(&buffers[b]);
}
static void image_new(struct image *o, bool target, bool storage) {
    if (o->name) { VK(DestroyImageView)(device, o->view, NULL); VK(DestroyImage)(device, o->name, NULL); memory_free(&o->memory); }
    *o = (struct image){.format = target || storage ? VK_FORMAT_R8G8B8A8_UNORM : formats[below(5)].name, .w = target ? SIDE : (uint32_t)PICK(1, 5, 16, 33, 64),
                        .h = target ? SIDE : (uint32_t)PICK(1, 7, 16, 40, 64), .layers = target ? 1 : (uint32_t)from(1, 3), .levels = 1};
    if (!target) while (o->levels < 4 && (o->w >> o->levels || o->h >> o->levels) && !one_in(3)) ++o->levels;
    const VkFormat views[] = {o->format, VK_FORMAT_R8G8B8A8_SRGB};
    const VkImageFormatListCreateInfo list = {.sType = ST(IMAGE_FORMAT_LIST_CREATE_INFO), .viewFormatCount = 1, .pViewFormats = ARRAY(views, 1)};
    const VkImageCreateInfo info = {.sType = ST(IMAGE_CREATE_INFO), .pNext = one_in(3) ? AT(list) : NULL, .imageType = VK_IMAGE_TYPE_2D, .format = o->format,
        .extent = {o->w, o->h, 1}, .mipLevels = o->levels, .arrayLayers = o->layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u) |
                 (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u), .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    TRY(VK(CreateImage)(device, AT(info), NULL, &o->name));
    VkMemoryRequirements2 *answer = out(sizeof(*answer));
    *answer = (VkMemoryRequirements2){.sType = ST(MEMORY_REQUIREMENTS_2)};
    const VkImageMemoryRequirementsInfo2 of = {.sType = ST(IMAGE_MEMORY_REQUIREMENTS_INFO_2), .image = o->name};
    const VkDeviceImageMemoryRequirements would = {.sType = ST(DEVICE_IMAGE_MEMORY_REQUIREMENTS), .pCreateInfo = AT(info), .planeAspect = VK_IMAGE_ASPECT_COLOR_BIT};
    switch (below(3)) {
        case 0: VK(GetImageMemoryRequirements)(device, o->name, &answer->memoryRequirements); break;
        case 1: VK(GetImageMemoryRequirements2)(device, AT(of), answer); break;
        default: VK(GetDeviceImageMemoryRequirements)(device, AT(would), answer); break;
    }
    const VkMemoryRequirements need = answer->memoryRequirements;
    say("format=%d %ux%ux%u levels=%u needs %llu/%llu types=%x", o->format, o->w, o->h, o->layers, o->levels, (unsigned long long)need.size, (unsigned long long)need.alignment, need.memoryTypeBits);
    o->memory = memory_new(&need, VK_NULL_HANDLE, o->name, false);
    if (one_in(2)) {
        TRY(VK(BindImageMemory)(device, o->name, o->memory.name, o->memory.offset));
    } else {
        const VkBindImageMemoryInfo bind = {.sType = ST(BIND_IMAGE_MEMORY_INFO), .image = o->name, .memory = o->memory.name, .memoryOffset = o->memory.offset};
        TRY(VK(BindImageMemory2)(device, 1, AT(bind)));
    }
    const VkImageViewUsageCreateInfo usage = {.sType = ST(IMAGE_VIEW_USAGE_CREATE_INFO), .usage = VK_IMAGE_USAGE_SAMPLED_BIT | (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u) |
                                                                                                 (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u)};
    const VkImageViewCreateInfo view = {.sType = ST(IMAGE_VIEW_CREATE_INFO), .pNext = one_in(3) ? AT(usage) : NULL, .image = o->name, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = o->format, .components = target || storage ? (VkComponentMapping){0} : (VkComponentMapping){(VkComponentSwizzle)from(0, 6), (VkComponentSwizzle)from(0, 6), (VkComponentSwizzle)from(0, 6), 0},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, target || storage ? 1 : VK_REMAINING_MIP_LEVELS, (uint32_t)below((int)o->layers), 1}};
    TRY(VK(CreateImageView)(device, AT(view), NULL, &o->view));
    begin(primary[0]);  // into the layout it stays in, and with something in it
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    const VkImageMemoryBarrier change = {ST(IMAGE_MEMORY_BARRIER), NULL, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, o->name, all};
    VK(CmdPipelineBarrier)(primary[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, AT(change));
    const VkClearColorValue color = {.float32 = {real(0, 1), real(0, 1), real(0, 1), real(0, 1)}};
    VK(CmdClearColorImage)(primary[0], o->name, VK_IMAGE_LAYOUT_GENERAL, AT(color), 1, AT(all));
    run(primary[0]);
}

// ── Steps: memory ──
static void step_buffer_new(void) {
    const int b = below(BUFFERS);
    say("buffer b%d", b);
    buffer_new(b);
    buffer_hash(b);
}
static void step_image_new(void) {
    const int i = below(IMAGES);
    say("image i%d", i);
    image_new(&images[i], false, i < 2);
    image_hash("image", &images[i]);
}
static void step_map(void) {
    const int b = below(BUFFERS);
    struct buffer *o = &buffers[b];
    if (!(o->memory.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { say("b%d is not mappable", b); return; }
    if (!o->memory.map) map(&o->memory, one_in(2));
    const VkDeviceSize start = o->memory.map_at > o->memory.offset ? o->memory.map_at - o->memory.offset : 0;
    say("map b%d from=%llu", b, (unsigned long long)o->memory.map_at);
    if (start < o->size) {
        const VkDeviceSize at = start + (VkDeviceSize)below((int)(o->size - start)), size = (VkDeviceSize)from(1, (int)(o->size - at));
        map_read(&o->memory, o->memory.offset + start, o->size - start);
        say_hash("read", o->memory.map + o->memory.offset + start, o->size - start);
        fill(o->memory.map + o->memory.offset + at, size);
        map_written(&o->memory, o->memory.offset + at, size);
        say("write %llu+%llu", (unsigned long long)at, (unsigned long long)size);
    }
    if (one_in(2)) { unmap(&o->memory); say("unmap"); }
    buffer_hash(b);
}

// ── Steps: transfers ──
struct place { uint32_t level, layer, layers, w, h; int32_t x, y; };
static struct place place_in(const struct image *o) {
    struct place p = {.level = (uint32_t)below((int)o->levels)};
    const uint32_t w = smaller(o->w, p.level), h = smaller(o->h, p.level);
    p.layer = (uint32_t)below((int)o->layers);
    p.layers = (uint32_t)from(1, (int)(o->layers - p.layer));
    p.w = (uint32_t)from(1, (int)w);
    p.h = (uint32_t)from(1, (int)h);
    p.x = below((int)(w - p.w + 1));
    p.y = below((int)(h - p.h + 1));
    return p;
}
static void transfer(VkCommandBuffer commands, int *changed_buffer, int *changed_image) {
    const int kind = below(8), a = below(BUFFERS), b = (a + from(1, BUFFERS - 1)) % BUFFERS, i = below(IMAGES), j = (i + from(1, IMAGES - 1)) % IMAGES;
    const bool second = one_in(2);  // the command with a struct and a chain
    const VkDeviceSize small = buffers[a].size < buffers[b].size ? buffers[a].size : buffers[b].size;
    const VkImageLayout general = VK_IMAGE_LAYOUT_GENERAL;
    say("| %d", kind);
    *changed_buffer = b;
    switch (kind) {
        case 0: {
            const VkDeviceSize at = (VkDeviceSize)below((int)buffers[b].size / 4) * 4;
            VK(CmdFillBuffer)(commands, buffers[b].name, at, one_in(3) ? VK_WHOLE_SIZE : (VkDeviceSize)from(1, (int)(buffers[b].size - at) / 4) * 4, (uint32_t)next());
            break;
        }
        case 1: {
            const VkDeviceSize size = (VkDeviceSize)from(1, 300) * 4, at = (VkDeviceSize)below((int)(buffers[b].size - size) / 4) * 4;
            struct block data = block_filled(size);
            VK(CmdUpdateBuffer)(commands, buffers[b].name, at, size, hold(data));
            break;
        }
        case 2: {
            const uint32_t count = (uint32_t)from(1, 40);  // each in a stretch of its own
            const VkDeviceSize stretch = small / count;
            VkBufferCopy old[40];
            VkBufferCopy2 new[40];
            for (uint32_t n = 0; n < count; ++n) {
                const VkDeviceSize size = (VkDeviceSize)from(1, (int)stretch);
                old[n] = (VkBufferCopy){(VkDeviceSize)below((int)(buffers[a].size - size + 1)), n * stretch + (VkDeviceSize)below((int)(stretch - size + 1)), size};
                new[n] = (VkBufferCopy2){ST(BUFFER_COPY_2), NULL, old[n].srcOffset, old[n].dstOffset, size};
            }
            const VkCopyBufferInfo2 info = {.sType = ST(COPY_BUFFER_INFO_2), .srcBuffer = buffers[a].name, .dstBuffer = buffers[b].name, .regionCount = count, .pRegions = ARRAY(new, count)};
            if (second) VK(CmdCopyBuffer2)(commands, AT(info));
            else VK(CmdCopyBuffer)(commands, buffers[a].name, buffers[b].name, count, ARRAY(old, count));
            break;
        }
        case 3: {
            const struct place p = place_in(&images[i]);
            const VkClearColorValue color = {.float32 = {real(0, 1), real(0, 1), real(0, 1), real(0, 1)}};
            const VkImageSubresourceRange ranges[] = {{VK_IMAGE_ASPECT_COLOR_BIT, p.level, 1, p.layer, p.layers}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const uint32_t count = p.level ? (uint32_t)from(1, 2) : 1;
            VK(CmdClearColorImage)(commands, images[i].name, general, AT(color), count, ARRAY(ranges, count));
            *changed_image = i;
            *changed_buffer = -1;
            break;
        }
        case 4: case 5: {
            const struct place p = place_in(&images[i]);
            const uint32_t bytes = format_bytes(images[i].format), row = one_in(2) ? 0 : p.w + (uint32_t)below(9), rows = one_in(2) ? 0 : p.h + (uint32_t)below(4);
            const VkDeviceSize need = (VkDeviceSize)(row ? row : p.w) * (rows ? rows : p.h) * p.layers * bytes;
            if (need + 8 > buffers[b].size) { say("too big"); *changed_buffer = -1; break; }
            const VkDeviceSize at = (VkDeviceSize)below((int)(buffers[b].size - need) / 8) * 8;
            const VkBufferImageCopy old = {at, row, rows, {VK_IMAGE_ASPECT_COLOR_BIT, p.level, p.layer, p.layers}, {p.x, p.y, 0}, {p.w, p.h, 1}};
            const VkBufferImageCopy2 new = {ST(BUFFER_IMAGE_COPY_2), NULL, at, row, rows, old.imageSubresource, old.imageOffset, old.imageExtent};
            if (kind == 4) {
                const VkCopyBufferToImageInfo2 info = {.sType = ST(COPY_BUFFER_TO_IMAGE_INFO_2), .srcBuffer = buffers[b].name, .dstImage = images[i].name, .dstImageLayout = general, .regionCount = 1, .pRegions = AT(new)};
                if (second) VK(CmdCopyBufferToImage2)(commands, AT(info));
                else VK(CmdCopyBufferToImage)(commands, buffers[b].name, images[i].name, general, 1, AT(old));
                *changed_image = i;
                *changed_buffer = -1;
            } else {
                const VkCopyImageToBufferInfo2 info = {.sType = ST(COPY_IMAGE_TO_BUFFER_INFO_2), .srcImage = images[i].name, .srcImageLayout = general, .dstBuffer = buffers[b].name, .regionCount = 1, .pRegions = AT(new)};
                if (second) VK(CmdCopyImageToBuffer2)(commands, AT(info));
                else VK(CmdCopyImageToBuffer)(commands, images[i].name, general, buffers[b].name, 1, AT(old));
            }
            break;
        }
        default: {
            const struct place from_here = place_in(&images[i]), to = place_in(&images[j]);
            const VkImageSubresourceLayers source = {VK_IMAGE_ASPECT_COLOR_BIT, from_here.level, from_here.layer, 1}, target = {VK_IMAGE_ASPECT_COLOR_BIT, to.level, to.layer, 1};
            *changed_image = j;
            *changed_buffer = -1;
            if (kind == 6 && format_bytes(images[i].format) == format_bytes(images[j].format)) {
                const VkExtent3D size = {from_here.w < to.w ? from_here.w : to.w, from_here.h < to.h ? from_here.h : to.h, 1};
                const VkImageCopy old = {source, {from_here.x, from_here.y, 0}, target, {to.x, to.y, 0}, size};
                const VkImageCopy2 new = {ST(IMAGE_COPY_2), NULL, source, old.srcOffset, target, old.dstOffset, size};
                const VkCopyImageInfo2 info = {.sType = ST(COPY_IMAGE_INFO_2), .srcImage = images[i].name, .srcImageLayout = general, .dstImage = images[j].name, .dstImageLayout = general, .regionCount = 1, .pRegions = AT(new)};
                if (second) VK(CmdCopyImage2)(commands, AT(info));
                else VK(CmdCopyImage)(commands, images[i].name, general, images[j].name, general, 1, AT(old));
                break;
            }
            const VkFilter filter = one_in(2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            VkImageBlit old = {source, {{from_here.x, from_here.y, 0}, {from_here.x + (int32_t)from_here.w, from_here.y + (int32_t)from_here.h, 1}}, target,
                               {{to.x, to.y, 0}, {to.x + (int32_t)to.w, to.y + (int32_t)to.h, 1}}};
            if (one_in(3)) { const int32_t x = old.srcOffsets[0].x; old.srcOffsets[0].x = old.srcOffsets[1].x; old.srcOffsets[1].x = x; }  // mirrored
            VkImageBlit2 new = {.sType = ST(IMAGE_BLIT_2), .srcSubresource = source, .dstSubresource = target};
            memcpy(new.srcOffsets, old.srcOffsets, sizeof(old.srcOffsets));
            memcpy(new.dstOffsets, old.dstOffsets, sizeof(old.dstOffsets));
            const VkBlitImageInfo2 info = {.sType = ST(BLIT_IMAGE_INFO_2), .srcImage = images[i].name, .srcImageLayout = general, .dstImage = images[j].name, .dstImageLayout = general, .regionCount = 1,
                                           .pRegions = AT(new), .filter = filter};
            if (second) VK(CmdBlitImage2)(commands, AT(info));
            else VK(CmdBlitImage)(commands, images[i].name, general, images[j].name, general, 1, AT(old), filter);
        }
    }
}
static void step_transfers(void) {
    const int count = from(1, 5);
    const bool nested = one_in(4);
    int buffer = -1, image = -1;
    say("transfers%s", nested ? " nested" : "");
    begin(primary[1]);
    for (int i = 0; i < count; ++i) {
        barrier(primary[1]);
        if (nested && i < 2) {  // in command buffers of their own
            const VkCommandBufferInheritanceInfo inherits = {.sType = ST(COMMAND_BUFFER_INHERITANCE_INFO)};
            const VkCommandBufferBeginInfo info = {.sType = ST(COMMAND_BUFFER_BEGIN_INFO), .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, .pInheritanceInfo = AT(inherits)};
            TRY(VK(BeginCommandBuffer)(secondary[i], AT(info)));
            barrier(secondary[i]);
            transfer(secondary[i], &buffer, &image);
            TRY(VK(EndCommandBuffer)(secondary[i]));
            VK(CmdExecuteCommands)(primary[1], 1, AT(secondary[i]));
        } else {
            transfer(primary[1], &buffer, &image);
        }
    }
    run(primary[1]);
    if (buffer >= 0) buffer_hash(buffer);
    if (image >= 0) image_hash("image", &images[image]);
}

// ── Steps: pipelines ──
// The bindings of the shaders' one set: what a dispatch writes (0), what both read (1, 2, 4) and the image a dispatch writes (3).
enum { STAGES = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT };
static const VkDescriptorSetLayoutBinding kBindings[] = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, STAGES, NULL},
    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2, STAGES, NULL}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    {4, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16, STAGES, NULL}};
enum { BINDINGS = 5, STORAGE_RANGE = 2048, UNIFORM_RANGE = 64 };
static struct { VkSpecializationMapEntry entries[3]; struct { uint32_t factor; float scale; VkBool32 flip; } values; } constants;
static const VkSpecializationInfo *constants_new(void) {
    if (one_in(4)) return NULL;
    constants.values.factor = (uint32_t)below(9);
    constants.values.scale = real(0, 2);
    constants.values.flip = one_in(2);
    const uint32_t offsets[] = {offsetof(__typeof__(constants.values), factor), offsetof(__typeof__(constants.values), scale), offsetof(__typeof__(constants.values), flip)};
    for (uint32_t i = 0; i < 3; ++i) constants.entries[i] = (VkSpecializationMapEntry){i, offsets[i], 4};
    const VkSpecializationInfo info = {(uint32_t)from(1, 3), ARRAY(constants.entries, 3), sizeof(constants.values), AT(constants.values)};
    return AT(info);
}
static VkPipelineShaderStageCreateInfo stage(VkShaderStageFlagBits kind, VkShaderModule module) {
    static const char name[] = "main";
    return (VkPipelineShaderStageCreateInfo){.sType = ST(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = kind, .module = module, .pName = ARRAY(name, sizeof(name)), .pSpecializationInfo = constants_new()};
}
static void computes_new(uint32_t first, uint32_t count) {
    VkComputePipelineCreateInfo infos[COMPUTES];
    for (uint32_t i = 0; i < count; ++i) {
        if (computes[first + i]) VK(DestroyPipeline)(device, computes[first + i], NULL);
        infos[i] = (VkComputePipelineCreateInfo){.sType = ST(COMPUTE_PIPELINE_CREATE_INFO), .stage = stage(VK_SHADER_STAGE_COMPUTE_BIT, modules[0]), .layout = pipeline_layout, .basePipelineIndex = -1};
    }
    VkPipeline *made = out(count * sizeof(VkPipeline));
    TRY(VK(CreateComputePipelines)(device, one_in(2) ? cache : VK_NULL_HANDLE, count, ARRAY(infos, count), NULL, made));
    memcpy(computes + first, made, count * sizeof(VkPipeline));
}
static void step_computes(void) {
    const uint32_t first = (uint32_t)below(COMPUTES), count = (uint32_t)from(1, (int)(COMPUTES - first));
    computes_new(first, count);
    say("computes %u+%u", first, count);
}
static VkRenderPass pass_new(bool clears) {
    VkRenderPass pass = VK_NULL_HANDLE;
    const VkAttachmentLoadOp load = clears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    if (one_in(2)) {
        const VkAttachmentDescription attachment = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, load, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
        const VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_GENERAL};
        const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = AT(reference)};
        const VkRenderPassCreateInfo info = {.sType = ST(RENDER_PASS_CREATE_INFO), .attachmentCount = 1, .pAttachments = AT(attachment), .subpassCount = 1, .pSubpasses = AT(subpass)};
        TRY(VK(CreateRenderPass)(device, AT(info), NULL, &pass));
    } else {
        const VkAttachmentDescription2 attachment = {ST(ATTACHMENT_DESCRIPTION_2), NULL, 0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, load, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                     VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
        const VkAttachmentReference2 reference = {ST(ATTACHMENT_REFERENCE_2), NULL, 0, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT};
        const VkSubpassDescription2 subpass = {.sType = ST(SUBPASS_DESCRIPTION_2), .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = AT(reference)};
        const VkRenderPassCreateInfo2 info = {.sType = ST(RENDER_PASS_CREATE_INFO_2), .attachmentCount = 1, .pAttachments = AT(attachment), .subpassCount = 1, .pSubpasses = AT(subpass)};
        TRY(VK(CreateRenderPass2)(device, AT(info), NULL, &pass));
    }
    return pass;
}
static void graphics_new(int g) {
    struct graphics *o = &graphics[g];
    if (o->name) { VK(DestroyPipeline)(device, o->name, NULL); VK(DestroyRenderPass)(device, o->pass, NULL); }
    *o = (struct graphics){.stride = PICK(16, 20, 32, 48), .second_binding = below(2)};
    o->pass = pass_new(true);  // one that loads is compatible with it
    const VkFormat kinds[] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    VkPipelineShaderStageCreateInfo stages[2];  // one after the other: a list may be evaluated in any order
    stages[0] = stage(VK_SHADER_STAGE_VERTEX_BIT, modules[1]);
    stages[1] = stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[2]);
    const VkVertexInputBindingDescription bindings[] = {{0, (uint32_t)o->stride, VK_VERTEX_INPUT_RATE_VERTEX}, {1, (uint32_t)o->stride, VK_VERTEX_INPUT_RATE_VERTEX}};
    const VkVertexInputAttributeDescription attributes[] = {{0, 0, kinds[below(5)], 0}, {1, (uint32_t)o->second_binding, kinds[below(5)], o->stride >= 32 ? 16 : 0}};
    const VkPipelineVertexInputStateCreateInfo vertices = {.sType = ST(PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO), .vertexBindingDescriptionCount = 2, .pVertexBindingDescriptions = ARRAY(bindings, 2),
                                                           .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = ARRAY(attributes, 2)};
    const VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = ST(PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO), .topology = (VkPrimitiveTopology)PICK(0, 1, 3, 3, 4, 5)};
    const VkPipelineViewportStateCreateInfo view = {.sType = ST(PIPELINE_VIEWPORT_STATE_CREATE_INFO), .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster = {.sType = ST(PIPELINE_RASTERIZATION_STATE_CREATE_INFO), .cullMode = (VkCullModeFlags)PICK(0, 0, 1, 2), .frontFace = (VkFrontFace)below(2), .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples = {.sType = ST(PIPELINE_MULTISAMPLE_STATE_CREATE_INFO), .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState blend = {one_in(2), (VkBlendFactor)below(15), (VkBlendFactor)below(15), (VkBlendOp)below(5), (VkBlendFactor)below(15), (VkBlendFactor)below(15), (VkBlendOp)below(5),
                                                       one_in(4) ? (VkColorComponentFlags)below(16) : 15u};
    const VkPipelineColorBlendStateCreateInfo blends = {.sType = ST(PIPELINE_COLOR_BLEND_STATE_CREATE_INFO), .attachmentCount = 1, .pAttachments = AT(blend)};
    const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    const VkPipelineDynamicStateCreateInfo dynamic = {.sType = ST(PIPELINE_DYNAMIC_STATE_CREATE_INFO), .dynamicStateCount = 3, .pDynamicStates = ARRAY(dynamics, 3)};
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkPipelineRenderingCreateInfo rendering = {.sType = ST(PIPELINE_RENDERING_CREATE_INFO), .colorAttachmentCount = 1, .pColorAttachmentFormats = AT(format)};
    const bool passless = one_in(2);
    const VkGraphicsPipelineCreateInfo info = {.sType = ST(GRAPHICS_PIPELINE_CREATE_INFO), .pNext = passless ? AT(rendering) : NULL, .stageCount = 2, .pStages = ARRAY(stages, 2), .pVertexInputState = AT(vertices),
        .pInputAssemblyState = AT(assembly), .pViewportState = AT(view), .pRasterizationState = AT(raster), .pMultisampleState = AT(samples), .pColorBlendState = AT(blends), .pDynamicState = AT(dynamic),
        .layout = pipeline_layout, .renderPass = passless ? VK_NULL_HANDLE : o->pass, .basePipelineIndex = -1};
    TRY(VK(CreateGraphicsPipelines)(device, one_in(2) ? cache : VK_NULL_HANDLE, 1, AT(info), NULL, &o->name));
    if (passless) { VK(DestroyRenderPass)(device, o->pass, NULL); o->pass = VK_NULL_HANDLE; }
}
static void step_graphics(void) {
    const int g = below(GRAPHICS);
    graphics_new(g);
    say("graphics g%d stride=%d pass=%d", g, graphics[g].stride, graphics[g].pass != VK_NULL_HANDLE);
}

// ── Steps: descriptors, dispatches and draws ──
// Points a set at two buffers and some images: by writes, by a template, or by writes to another set and a copy.
static VkDescriptorSet set_write(int storage, int uniform) {
    const int chosen = below(SETS), way = below(3), other = (chosen + 1) % SETS;
    const VkDescriptorBufferInfo written = {buffers[storage].name, 0, STORAGE_RANGE}, read = {buffers[uniform].name, 0, UNIFORM_RANGE};
    const VkDescriptorImageInfo pictures[] = {{samplers[below(SAMPLERS)], images[from(2, 3)].view, VK_IMAGE_LAYOUT_GENERAL}, {samplers[below(SAMPLERS)], images[from(2, 3)].view, VK_IMAGE_LAYOUT_GENERAL}};
    const VkDescriptorImageInfo canvas = {VK_NULL_HANDLE, images[below(2)].view, VK_IMAGE_LAYOUT_GENERAL};
    const uint32_t inlined[] = {(uint32_t)next(), (uint32_t)next(), (uint32_t)next(), (uint32_t)next()};
    say("set=%d way=%d", chosen, way);
    if (way == 0) {
        struct { VkDescriptorBufferInfo written, read; VkDescriptorImageInfo pictures[2], canvas; uint32_t inlined[4]; } data = {written, read, {pictures[0], pictures[1]}, canvas, {0}};
        memcpy(data.inlined, inlined, sizeof(inlined));
        const VkDescriptorUpdateTemplateEntry entries[] = {{0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, offsetof(__typeof__(data), written), 0}, {1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, offsetof(__typeof__(data), read), 0},
            {2, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, offsetof(__typeof__(data), pictures), sizeof(VkDescriptorImageInfo)}, {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(__typeof__(data), canvas), 0},
            {4, 0, 16, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, offsetof(__typeof__(data), inlined), 0}};
        const VkDescriptorUpdateTemplateCreateInfo info = {.sType = ST(DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO), .descriptorUpdateEntryCount = BINDINGS, .pDescriptorUpdateEntries = ARRAY(entries, BINDINGS),
                                                           .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, .descriptorSetLayout = set_layout};
        VkDescriptorUpdateTemplate template;
        TRY(VK(CreateDescriptorUpdateTemplate)(device, AT(info), NULL, &template));
        VK(UpdateDescriptorSetWithTemplate)(device, sets[chosen], template, AT(data));
        VK(DestroyDescriptorUpdateTemplate)(device, template, NULL);
        return sets[chosen];
    }
    const VkDescriptorSet first = sets[way == 1 ? chosen : other];
    const VkWriteDescriptorSetInlineUniformBlock block = {.sType = ST(WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK), .dataSize = 16, .pData = ARRAY(inlined, 4)};
    const VkWriteDescriptorSet writes[] = {
        {.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = first, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = AT(written)},
        {.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = first, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = AT(read)},
        {.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = first, .dstBinding = 2, .descriptorCount = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = ARRAY(pictures, 2)},
        {.sType = ST(WRITE_DESCRIPTOR_SET), .dstSet = first, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = AT(canvas)},
        {.sType = ST(WRITE_DESCRIPTOR_SET), .pNext = AT(block), .dstSet = first, .dstBinding = 4, .descriptorCount = 16, .descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK}};
    VkCopyDescriptorSet copies[BINDINGS];
    for (uint32_t i = 0; i < BINDINGS; ++i)
        copies[i] = (VkCopyDescriptorSet){.sType = ST(COPY_DESCRIPTOR_SET), .srcSet = first, .srcBinding = i, .dstSet = sets[chosen], .dstBinding = i, .descriptorCount = kBindings[i].descriptorCount};
    VK(UpdateDescriptorSets)(device, BINDINGS, ARRAY(writes, BINDINGS), way == 2 ? BINDINGS : 0, way == 2 ? ARRAY(copies, BINDINGS) : NULL);
    return sets[chosen];
}
struct push { uint32_t words[4]; float tint[4]; };
static void bind(VkCommandBuffer commands, VkPipelineBindPoint point, VkDescriptorSet set, int storage, int uniform, const struct push *push) {
    const uint32_t step_storage = (uint32_t)limits.minStorageBufferOffsetAlignment, step_uniform = (uint32_t)limits.minUniformBufferOffsetAlignment;
    const uint32_t offsets[] = {(uint32_t)below((int)((buffers[storage].size - STORAGE_RANGE) / step_storage) + 1) * step_storage,
                                (uint32_t)below((int)((buffers[uniform].size - UNIFORM_RANGE) / step_uniform) + 1) * step_uniform};
    VK(CmdBindDescriptorSets)(commands, point, pipeline_layout, 0, 1, AT(set), 2, ARRAY(offsets, 2));
    if (one_in(2)) {
        VK(CmdPushConstants)(commands, pipeline_layout, STAGES, 0, sizeof(*push), AT(*push));
    } else {  // in two parts
        VK(CmdPushConstants)(commands, pipeline_layout, STAGES, 0, 20, ARRAY((const uint8_t *)push, 20));
        VK(CmdPushConstants)(commands, pipeline_layout, STAGES, 20, 12, ARRAY((const uint8_t *)push + 20, 12));
    }
}
static void step_dispatch(void) {
    const int storage = below(BUFFERS), uniform = (storage + from(1, BUFFERS - 1)) % BUFFERS, pipeline = below(COMPUTES);
    const struct push push = {{(uint32_t)below(100), (uint32_t)from(1, 250), (uint32_t)next(), 0}, {0}};
    say("dispatch b%d b%d c%d count=%u", storage, uniform, pipeline, push.words[1]);
    const VkDescriptorSet set = set_write(storage, uniform);
    begin(primary[1]);
    barrier(primary[1]);
    VK(CmdBindPipeline)(primary[1], VK_PIPELINE_BIND_POINT_COMPUTE, computes[pipeline]);
    bind(primary[1], VK_PIPELINE_BIND_POINT_COMPUTE, set, storage, uniform, &push);
    if (one_in(2)) {
        VK(CmdDispatch)(primary[1], 32, 1, 1);
    } else {
        const VkDispatchIndirectCommand command = {32, 1, 1};
        memcpy(commands_data.memory.map + commands_data.memory.offset + 1024, &command, sizeof(command));
        map_written(&commands_data.memory, commands_data.memory.offset + 1024, sizeof(command));
        VK(CmdDispatchIndirect)(primary[1], commands_data.name, 1024);
    }
    run(primary[1]);
    buffer_hash(storage);
    image_hash("canvas", &images[below(2)]);
}
static void step_draw(void) {
    const int g = below(GRAPHICS), t = below(TARGETS), vertex[] = {below(BUFFERS), below(BUFFERS)}, uniform = below(BUFFERS), kind = below(3), query = below(QUERIES);
    const struct graphics *o = &graphics[g];
    const struct push push = {{0, 0, 0, (uint32_t)below(4)}, {real(-0.5f, 0.5f), real(-0.5f, 0.5f), real(0, 1), real(0.5f, 1)}};
    const bool clears = one_in(2), counts = one_in(3);
    const VkDeviceSize offsets[] = {(VkDeviceSize)below(64) * 4, (VkDeviceSize)below(64) * 4};
    const VkDeviceSize least = buffers[vertex[0]].size < buffers[vertex[1]].size ? buffers[vertex[0]].size : buffers[vertex[1]].size;
    const uint32_t most = (uint32_t)((least - 256) / (VkDeviceSize)o->stride), count = (uint32_t)from(3, 60), instances = (uint32_t)from(1, 3);
    say("draw g%d t%d kind=%d count=%u x%u", g, t, kind, count, instances);
    const VkDescriptorSet set = set_write((uniform + 1) % BUFFERS, uniform);
    uint8_t *data = commands_data.memory.map + commands_data.memory.offset;
    if (kind == 1) {
        for (uint32_t i = 0; i < count; ++i) ((uint16_t *)data)[i] = (uint16_t)below((int)most);
        map_written(&commands_data.memory, commands_data.memory.offset, count * 2);
    } else if (kind == 2) {
        const VkDrawIndirectCommand command[] = {{count, instances, 0, 0}, {3, 1, 1, 0}};
        memcpy(data + 2048, command, sizeof(command));
        map_written(&commands_data.memory, commands_data.memory.offset + 2048, sizeof(command));
    }
    VkCommandBuffer commands = primary[1];
    begin(commands);
    barrier(commands);
    if (counts) VK(CmdResetQueryPool)(commands, occlusion, (uint32_t)query, 1);
    const VkClearValue clear = {.color = {.float32 = {real(0, 1), real(0, 1), real(0, 1), real(0, 1)}}};
    const VkRect2D area = {{0, 0}, {SIDE, SIDE}};
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE;
    const bool new_pass = one_in(2);
    const VkSubpassEndInfo ends = {.sType = ST(SUBPASS_END_INFO)};
    if (o->pass) {
        pass = clears ? o->pass : pass_new(false);
        const VkFramebufferCreateInfo frame = {.sType = ST(FRAMEBUFFER_CREATE_INFO), .renderPass = pass, .attachmentCount = 1, .pAttachments = AT(targets[t].view), .width = SIDE, .height = SIDE, .layers = 1};
        TRY(VK(CreateFramebuffer)(device, AT(frame), NULL, &framebuffer));
        const VkRenderPassBeginInfo info = {.sType = ST(RENDER_PASS_BEGIN_INFO), .renderPass = pass, .framebuffer = framebuffer, .renderArea = area, .clearValueCount = clears, .pClearValues = clears ? AT(clear) : NULL};
        const VkSubpassBeginInfo starts = {.sType = ST(SUBPASS_BEGIN_INFO)};
        if (new_pass) VK(CmdBeginRenderPass2)(commands, AT(info), AT(starts));
        else VK(CmdBeginRenderPass)(commands, AT(info), VK_SUBPASS_CONTENTS_INLINE);
    } else {
        const VkRenderingAttachmentInfo color = {.sType = ST(RENDERING_ATTACHMENT_INFO), .imageView = targets[t].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = clears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = clear};
        const VkRenderingInfo info = {.sType = ST(RENDERING_INFO), .renderArea = area, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = AT(color)};
        VK(CmdBeginRendering)(commands, AT(info));
    }
    if (counts) VK(CmdBeginQuery)(commands, occlusion, (uint32_t)query, 0);
    VK(CmdBindPipeline)(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, o->name);
    bind(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, set, (uniform + 1) % BUFFERS, uniform, &push);
    const VkViewport view = {real(-9, 9), real(-9, 9), real(20, 80), one_in(2) ? real(20, 80) : real(-80, -20), 0, 1};
    const VkRect2D scissor = {{below(20), below(20)}, {(uint32_t)from(1, 64), (uint32_t)from(1, 64)}};
    const float blend[] = {real(0, 1), real(0, 1), real(0, 1), real(0, 1)};
    VK(CmdSetViewport)(commands, 0, 1, AT(view));
    VK(CmdSetScissor)(commands, 0, 1, AT(scissor));
    VK(CmdSetBlendConstants)(commands, ARRAY(blend, 4));
    const VkBuffer names[] = {buffers[vertex[0]].name, buffers[vertex[1]].name};
    const VkDeviceSize sizes[] = {buffers[vertex[0]].size - offsets[0], buffers[vertex[1]].size - offsets[1]};
    if (one_in(2)) VK(CmdBindVertexBuffers)(commands, 0, 2, ARRAY(names, 2), ARRAY(offsets, 2));
    else VK(CmdBindVertexBuffers2)(commands, 0, 2, ARRAY(names, 2), ARRAY(offsets, 2), one_in(2) ? ARRAY(sizes, 2) : NULL, NULL);
    if (kind == 1) {
        VK(CmdBindIndexBuffer)(commands, commands_data.name, 0, VK_INDEX_TYPE_UINT16);
        VK(CmdDrawIndexed)(commands, count, instances, 0, 0, 0);
    } else if (kind == 2) {
        VK(CmdDrawIndirect)(commands, commands_data.name, 2048, 1, sizeof(VkDrawIndirectCommand));
    } else {
        VK(CmdDraw)(commands, count, instances, (uint32_t)below((int)(most - count)), 0);
    }
    if (one_in(4)) {
        const VkClearAttachment what = {VK_IMAGE_ASPECT_COLOR_BIT, 0, clear};
        const VkClearRect where[] = {{{{below(30), below(30)}, {(uint32_t)from(1, 30), (uint32_t)from(1, 30)}}, 0, 1}, {{{0, 0}, {2, 2}}, 0, 1}};
        VK(CmdClearAttachments)(commands, 1, AT(what), 2, ARRAY(where, 2));
    }
    if (counts) VK(CmdEndQuery)(commands, occlusion, (uint32_t)query);
    if (!o->pass) VK(CmdEndRendering)(commands);
    else if (new_pass) VK(CmdEndRenderPass2)(commands, AT(ends));
    else VK(CmdEndRenderPass)(commands);
    run(commands);
    if (counts) {
        uint64_t *got = out(16);
        TRY(VK(GetQueryPoolResults)(device, occlusion, (uint32_t)query, 1, 16, got, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WAIT_BIT));
        say("passed=%d ready=%llu", got[0] != 0, (unsigned long long)got[1]);
    }
    if (framebuffer) VK(DestroyFramebuffer)(device, framebuffer, NULL);
    if (pass && pass != o->pass) VK(DestroyRenderPass)(device, pass, NULL);
    image_hash("picture", &targets[t]);
}

// ── Steps: questions ──
// Structs the driver fills, chained in any order. The bytes before `skip` are sType and pNext.
static const struct { VkStructureType type; size_t size; } features[] = {{ST(PHYSICAL_DEVICE_VULKAN_1_1_FEATURES), sizeof(VkPhysicalDeviceVulkan11Features)},
    {ST(PHYSICAL_DEVICE_VULKAN_1_2_FEATURES), sizeof(VkPhysicalDeviceVulkan12Features)}, {ST(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES), sizeof(VkPhysicalDeviceVulkan13Features)},
    {ST(PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT), sizeof(VkPhysicalDeviceRobustness2FeaturesEXT)}},
  properties[] = {{ST(PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES), sizeof(VkPhysicalDeviceVulkan11Properties)}, {ST(PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES), sizeof(VkPhysicalDeviceVulkan12Properties)},
    {ST(PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES), sizeof(VkPhysicalDeviceVulkan13Properties)}, {ST(PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR), sizeof(VkPhysicalDevicePushDescriptorPropertiesKHR)}};
static void step_questions(void) {
    const int kind = below(8);
    say("question %d", kind);
    if (kind < 2) {
        void *chain = NULL, *got[4];
        const int count = from(1, 4), first = below(4);
        for (int i = 0; i < count; ++i) {
            const int n = (first + i) % 4;
            VkBaseOutStructure *o = got[i] = out(kind ? properties[n].size : features[n].size);
            memset(o, 0, kind ? properties[n].size : features[n].size);
            *o = (VkBaseOutStructure){.sType = kind ? properties[n].type : features[n].type, .pNext = chain};
            chain = o;
        }
        if (kind) {
            VkPhysicalDeviceProperties2 *all = out(sizeof(*all));
            *all = (VkPhysicalDeviceProperties2){.sType = ST(PHYSICAL_DEVICE_PROPERTIES_2), .pNext = chain};
            VK(GetPhysicalDeviceProperties2)(gpu, all);
            say("chain=%d %s", all->pNext == chain, all->properties.deviceName);
            say_hash("limits", &all->properties.limits, sizeof(all->properties.limits));
        } else {
            VkPhysicalDeviceFeatures2 *all = out(sizeof(*all));
            *all = (VkPhysicalDeviceFeatures2){.sType = ST(PHYSICAL_DEVICE_FEATURES_2), .pNext = chain};
            VK(GetPhysicalDeviceFeatures2)(gpu, all);
            all->features.textureCompressionASTC_LDR = all->features.textureCompressionETC2 = 0;  // Bifrost may offer them itself
            say("chain=%d", all->pNext == chain);
            say_hash("features", &all->features, sizeof(all->features));
        }
        for (int i = 0; i < count; ++i) {
            const int n = (first + i) % 4;
            VkBaseOutStructure *o = got[i];
            say("%d", o->pNext == (i ? got[i - 1] : NULL));
            say_hash("more", o + 1, (kind ? properties[n].size : features[n].size) - sizeof(*o));
        }
    } else if (kind == 2) {
        const VkFormat format = (VkFormat)from(1, 130);
        VkFormatProperties3 *more = out(sizeof(*more));
        *more = (VkFormatProperties3){.sType = ST(FORMAT_PROPERTIES_3)};
        VkFormatProperties2 *got = out(sizeof(*got));
        *got = (VkFormatProperties2){.sType = ST(FORMAT_PROPERTIES_2), .pNext = more};
        VK(GetPhysicalDeviceFormatProperties2)(gpu, format, got);
        say("format=%d %x/%x/%x %llx", format, got->formatProperties.linearTilingFeatures, got->formatProperties.optimalTilingFeatures, got->formatProperties.bufferFeatures, (unsigned long long)more->optimalTilingFeatures);
        VkFormatProperties *old = out(sizeof(*old));
        VK(GetPhysicalDeviceFormatProperties)(gpu, format, old);
        say("same=%d", !memcmp(old, &got->formatProperties, sizeof(*old)));
    } else if (kind == 3) {
        const VkPhysicalDeviceImageFormatInfo2 asked = {.sType = ST(PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2), .format = (VkFormat)from(1, 130), .type = (VkImageType)below(3), .tiling = (VkImageTiling)below(2),
                                                        .usage = (VkImageUsageFlags)from(1, 15)};
        VkSamplerYcbcrConversionImageFormatProperties *more = out(sizeof(*more));
        *more = (VkSamplerYcbcrConversionImageFormatProperties){.sType = ST(SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES)};
        VkImageFormatProperties2 *got = out(sizeof(*got));
        *got = (VkImageFormatProperties2){.sType = ST(IMAGE_FORMAT_PROPERTIES_2), .pNext = more};
        const VkResult result = VK(GetPhysicalDeviceImageFormatProperties2)(gpu, AT(asked), got);
        say("image format=%d result=%d", asked.format, result);
        if (!result) say("%ux%ux%u levels=%u layers=%u samples=%x size=%llu sets=%u", got->imageFormatProperties.maxExtent.width, got->imageFormatProperties.maxExtent.height, got->imageFormatProperties.maxExtent.depth,
                         got->imageFormatProperties.maxMipLevels, got->imageFormatProperties.maxArrayLayers, got->imageFormatProperties.sampleCounts, (unsigned long long)got->imageFormatProperties.maxResourceSize,
                         more->combinedImageSamplerDescriptorCount);
    } else if (kind == 4) {
        uint32_t *count = out(4);
        VK(GetPhysicalDeviceQueueFamilyProperties)(gpu, count, NULL);
        const uint32_t all = *count, room = (uint32_t)from(1, (int)all);
        *count = room;
        VkQueueFamilyProperties *got = out(room * sizeof(*got));
        VK(GetPhysicalDeviceQueueFamilyProperties)(gpu, count, got);
        say("families=%u got=%u", all, *count);
        say_hash("families", got, room * sizeof(*got));
        VkQueueFamilyProperties2 *new = out(room * sizeof(*new));
        for (uint32_t i = 0; i < room; ++i) new[i] = (VkQueueFamilyProperties2){.sType = ST(QUEUE_FAMILY_PROPERTIES_2)};
        VK(GetPhysicalDeviceQueueFamilyProperties2)(gpu, count, new);
        for (uint32_t i = 0; i < room; ++i) say("%d", !memcmp(&new[i].queueFamilyProperties, &got[i], sizeof(*got)));
    } else if (kind == 5) {
        uint32_t *count = out(4);
        TRY(VK(EnumerateDeviceExtensionProperties)(gpu, NULL, count, NULL));
        const uint32_t all = *count;  // not printed: Bifrost offers fewer
        const bool more = one_in(2);
        const uint32_t room = more ? all + 2 : (uint32_t)from(1, 20);
        *count = room;
        VkExtensionProperties *got = out(room * sizeof(*got));
        const VkResult result = VK(EnumerateDeviceExtensionProperties)(gpu, NULL, count, got);
        say("extensions result=%d %d", result, *count == (more ? all : room));
    } else if (kind == 6) {
        VkPhysicalDeviceMemoryProperties2 *got = out(sizeof(*got));
        *got = (VkPhysicalDeviceMemoryProperties2){.sType = ST(PHYSICAL_DEVICE_MEMORY_PROPERTIES_2)};
        VK(GetPhysicalDeviceMemoryProperties2)(gpu, got);
        say("types=%u heaps=%u", got->memoryProperties.memoryTypeCount, got->memoryProperties.memoryHeapCount);
        say_hash("types", got->memoryProperties.memoryTypes, got->memoryProperties.memoryTypeCount * sizeof(VkMemoryType));
        say_hash("heaps", got->memoryProperties.memoryHeaps, got->memoryProperties.memoryHeapCount * sizeof(VkMemoryHeap));
    } else {
        const VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (uint32_t)PICK(1, 100, 1000000), STAGES, NULL};
        const VkDescriptorSetLayoutCreateInfo info = {.sType = ST(DESCRIPTOR_SET_LAYOUT_CREATE_INFO), .bindingCount = 1, .pBindings = AT(binding)};
        VkDescriptorSetLayoutSupport *got = out(sizeof(*got));
        *got = (VkDescriptorSetLayoutSupport){.sType = ST(DESCRIPTOR_SET_LAYOUT_SUPPORT)};
        VK(GetDescriptorSetLayoutSupport)(device, AT(info), got);
        say("supported=%d", got->supported);
        if (graphics[0].pass) {
            VkExtent2D *grain = out(sizeof(*grain));
            VK(GetRenderAreaGranularity)(device, graphics[0].pass, grain);
            say("grain=%ux%u", grain->width, grain->height);
        }
    }
}

// ── Steps: synchronization, queries, caches, private data ──
static void step_sync(void) {
    const int kind = below(4);
    say("sync %d", kind);
    if (kind == 0) {
        say("%d", VK(GetEventStatus)(device, event));
        TRY(VK(SetEvent)(device, event));
        say("%d", VK(GetEventStatus)(device, event));
        TRY(VK(ResetEvent)(device, event));
        say("%d", VK(GetEventStatus)(device, event));
    } else if (kind == 1) {
        const uint64_t value = timeline_value + (uint64_t)from(1, 9);
        const VkSemaphoreSignalInfo info = {.sType = ST(SEMAPHORE_SIGNAL_INFO), .semaphore = timeline, .value = value};
        TRY(VK(SignalSemaphore)(device, AT(info)));
        uint64_t *got = out(8);
        TRY(VK(GetSemaphoreCounterValue)(device, timeline, got));
        say("counter=%d", *got == value);
        timeline_value = value;
        const uint64_t later = value + 1;
        const VkSemaphoreWaitInfo wait = {.sType = ST(SEMAPHORE_WAIT_INFO), .semaphoreCount = 1, .pSemaphores = AT(timeline), .pValues = AT(later)};
        say("early=%d", VK(WaitSemaphores)(device, AT(wait), 1000));
    } else if (kind == 2) {
        for (int i = 0; i < FENCES; ++i) say("%d", VK(GetFenceStatus)(device, fences[i]));
        say("none=%d", VK(WaitForFences)(device, FENCES, ARRAY(fences, FENCES), VK_FALSE, 1000));
        TRY(VK(QueueSubmit)(queue, 0, NULL, fences[1]));
        say("one=%d", VK(WaitForFences)(device, FENCES, ARRAY(fences, FENCES), VK_FALSE, UINT64_MAX));
        say("which=%d", VK(GetFenceStatus)(device, fences[1]));
        say("all=%d", VK(WaitForFences)(device, FENCES, ARRAY(fences, FENCES), VK_TRUE, 1000));
        TRY(VK(ResetFences)(device, FENCES, ARRAY(fences, FENCES)));
    } else {  // an event between two writes of one buffer
        const int b = below(BUFFERS);
        const uint32_t value = (uint32_t)next();
        begin(primary[1]);
        barrier(primary[1]);
        VK(CmdFillBuffer)(primary[1], buffers[b].name, 0, 256, value);
        const VkMemoryBarrier2 new = {ST(MEMORY_BARRIER_2), NULL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
        const VkMemoryBarrier old = {ST(MEMORY_BARRIER), NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
        (void)new;
        VK(CmdSetEvent)(primary[1], event, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VK(CmdWaitEvents)(primary[1], 1, AT(event), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 1, AT(old), 0, NULL, 0, NULL);
        VK(CmdFillBuffer)(primary[1], buffers[b].name, 128, 256, ~value);
        barrier(primary[1]);
        VK(CmdResetEvent)(primary[1], event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        run(primary[1]);
        buffer_hash(b);
    }
}
static void step_cache(void) {
    size_t *size = out(sizeof(*size));
    TRY(VK(GetPipelineCacheData)(device, cache, size, NULL));
    const size_t all = *size;
    void *data = out(all);
    TRY(VK(GetPipelineCacheData)(device, cache, size, data));
    say("cache whole=%d", *size == all);
    const VkPipelineCacheCreateInfo info = {.sType = ST(PIPELINE_CACHE_CREATE_INFO), .initialDataSize = all, .pInitialData = data};
    VkPipelineCache copy;
    TRY(VK(CreatePipelineCache)(device, AT(info), NULL, &copy));
    TRY(VK(GetPipelineCacheData)(device, copy, size, NULL));
    say("copy=%d", *size == all);
    *size = 40;  // the header and no more
    void *header = out(40);
    const VkResult result = VK(GetPipelineCacheData)(device, copy, size, header);
    say("short=%d size=%d same=%d", result == (all > 40 ? VK_INCOMPLETE : VK_SUCCESS), *size <= 40, !memcmp(header, data, 32));
    TRY(VK(MergePipelineCaches)(device, cache, 1, AT(copy)));
    VK(DestroyPipelineCache)(device, copy, NULL);
}
static void step_private(void) {
    const int b = below(BUFFERS), i = below(IMAGES);
    const uint64_t value = next();
    TRY(VK(SetPrivateData)(device, VK_OBJECT_TYPE_BUFFER, (uint64_t)buffers[b].name, slot, value));
    TRY(VK(SetPrivateData)(device, VK_OBJECT_TYPE_IMAGE, (uint64_t)images[i].name, slot, ~value));
    uint64_t *got = out(8);
    VK(GetPrivateData)(device, VK_OBJECT_TYPE_BUFFER, (uint64_t)buffers[b].name, slot, got);
    say("private %d", *got == value);
    VK(GetPrivateData)(device, VK_OBJECT_TYPE_IMAGE, (uint64_t)images[i].name, slot, got);
    say("%d", *got == ~value);
    VkQueue *same = out(sizeof(*same));
    const VkDeviceQueueInfo2 info = {.sType = ST(DEVICE_QUEUE_INFO_2)};
    VK(GetDeviceQueue2)(device, AT(info), same);
    say("queue=%d", *same == queue);
}
static void step_queries(void) {
    const uint32_t first = (uint32_t)below(QUERIES), count = (uint32_t)from(1, (int)(QUERIES - first));
    VK(ResetQueryPool)(device, occlusion, first, count);
    uint32_t *got = out(count * 8);
    const VkResult result = VK(GetQueryPoolResults)(device, occlusion, first, count, count * 8, got, 8, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    say("queries %u+%u result=%d ready=%u", first, count, result, got[count * 2 - 1]);
}
static void step_pool(void) {
    const int p = below(2);
    TRY(VK(ResetCommandPool)(device, pools[p], one_in(2) ? VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT : 0));
    if (one_in(2)) VK(TrimCommandPool)(device, pools[p], 0);
    VkCommandBuffer *both = p ? secondary : primary;
    if (one_in(2)) {
        VK(FreeCommandBuffers)(device, pools[p], 2, ARRAY(both, 2));
        const VkCommandBufferAllocateInfo info = {.sType = ST(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pools[p], .level = (VkCommandBufferLevel)p, .commandBufferCount = 2};
        VkCommandBuffer *made = out(sizeof(primary));
        TRY(VK(AllocateCommandBuffers)(device, AT(info), made));
        memcpy(both, made, sizeof(primary));
    }
    say("pool %d", p);
}

static const struct { void (*run)(void); int weight; } steps[] = {{step_draw, 20}, {step_dispatch, 16}, {step_transfers, 20}, {step_map, 12}, {step_buffer_new, 6}, {step_image_new, 5}, {step_computes, 4},
    {step_graphics, 7}, {step_questions, 8}, {step_sync, 6}, {step_cache, 1}, {step_private, 3}, {step_queries, 2}, {step_pool, 3}};
enum { KINDS = sizeof(steps) / sizeof(steps[0]) };

static void begin_objects(void) {
    for (uint32_t p = 0; p < 2; ++p) {
        const VkCommandPoolCreateInfo info = {.sType = ST(COMMAND_POOL_CREATE_INFO), .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        TRY(VK(CreateCommandPool)(device, AT(info), NULL, &pools[p]));
        const VkCommandBufferAllocateInfo both = {.sType = ST(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pools[p], .level = (VkCommandBufferLevel)p, .commandBufferCount = 2};
        TRY(VK(AllocateCommandBuffers)(device, AT(both), p ? secondary : primary));
    }
    const VkFenceCreateInfo fence = {.sType = ST(FENCE_CREATE_INFO)};
    for (int i = 0; i < FENCES; ++i) TRY(VK(CreateFence)(device, AT(fence), NULL, &fences[i]));
    const VkSemaphoreTypeCreateInfo counts = {.sType = ST(SEMAPHORE_TYPE_CREATE_INFO), .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = timeline_value = 7};
    const VkSemaphoreCreateInfo semaphore = {.sType = ST(SEMAPHORE_CREATE_INFO), .pNext = AT(counts)};
    TRY(VK(CreateSemaphore)(device, AT(semaphore), NULL, &timeline));
    const VkEventCreateInfo happens = {.sType = ST(EVENT_CREATE_INFO)};
    TRY(VK(CreateEvent)(device, AT(happens), NULL, &event));
    const VkPrivateDataSlotCreateInfo data = {.sType = ST(PRIVATE_DATA_SLOT_CREATE_INFO)};
    TRY(VK(CreatePrivateDataSlot)(device, AT(data), NULL, &slot));
    const VkQueryPoolCreateInfo queries = {.sType = ST(QUERY_POOL_CREATE_INFO), .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = QUERIES};
    TRY(VK(CreateQueryPool)(device, AT(queries), NULL, &occlusion));
    VK(ResetQueryPool)(device, occlusion, 0, QUERIES);
    staging = buffer_make(AUXILIARY * 2, true);
    map(&staging.memory, true);
    memset(staging.memory.map + staging.memory.offset, 0, staging.size);
    commands_data = buffer_make(4096, true);
    map(&commands_data.memory, true);
    memset(commands_data.memory.map + commands_data.memory.offset, 0, commands_data.size);
    for (int b = 0; b < BUFFERS; ++b) buffer_new(b);
    for (int i = 0; i < IMAGES; ++i) image_new(&images[i], false, i < 2);
    for (int t = 0; t < TARGETS; ++t) image_new(&targets[t], true, false);
    for (int s = 0; s < SAMPLERS; ++s) {
        const VkSamplerReductionModeCreateInfo mode = {.sType = ST(SAMPLER_REDUCTION_MODE_CREATE_INFO), .reductionMode = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE};
        const VkSamplerCreateInfo info = {.sType = ST(SAMPLER_CREATE_INFO), .pNext = one_in(2) ? AT(mode) : NULL, .magFilter = (VkFilter)below(2), .minFilter = (VkFilter)below(2), .mipmapMode = (VkSamplerMipmapMode)below(2),
            .addressModeU = (VkSamplerAddressMode)below(4), .addressModeV = (VkSamplerAddressMode)below(4), .borderColor = (VkBorderColor)PICK(0, 2, 4), .maxLod = real(0, 4)};
        TRY(VK(CreateSampler)(device, AT(info), NULL, &samplers[s]));
    }
    const VkDescriptorBindingFlags flags[BINDINGS] = {0};
    const VkDescriptorSetLayoutBindingFlagsCreateInfo more = {.sType = ST(DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO), .bindingCount = BINDINGS, .pBindingFlags = ARRAY(flags, BINDINGS)};
    const VkDescriptorSetLayoutCreateInfo layout = {.sType = ST(DESCRIPTOR_SET_LAYOUT_CREATE_INFO), .pNext = one_in(2) ? AT(more) : NULL, .bindingCount = BINDINGS, .pBindings = ARRAY(kBindings, BINDINGS)};
    TRY(VK(CreateDescriptorSetLayout)(device, AT(layout), NULL, &set_layout));
    const VkPushConstantRange range = {STAGES, 0, sizeof(struct push)};
    const VkPipelineLayoutCreateInfo whole = {.sType = ST(PIPELINE_LAYOUT_CREATE_INFO), .setLayoutCount = 1, .pSetLayouts = AT(set_layout), .pushConstantRangeCount = 1, .pPushConstantRanges = AT(range)};
    TRY(VK(CreatePipelineLayout)(device, AT(whole), NULL, &pipeline_layout));
    VkDescriptorPoolSize sizes[BINDINGS];
    for (int i = 0; i < BINDINGS; ++i) sizes[i] = (VkDescriptorPoolSize){kBindings[i].descriptorType, kBindings[i].descriptorCount * SETS};
    const VkDescriptorPoolInlineUniformBlockCreateInfo inlined = {.sType = ST(DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO), .maxInlineUniformBlockBindings = SETS};
    const VkDescriptorPoolCreateInfo pool = {.sType = ST(DESCRIPTOR_POOL_CREATE_INFO), .pNext = AT(inlined), .maxSets = SETS, .poolSizeCount = BINDINGS, .pPoolSizes = ARRAY(sizes, BINDINGS)};
    TRY(VK(CreateDescriptorPool)(device, AT(pool), NULL, &descriptor_pool));
    const VkDescriptorSetLayout layouts[SETS] = {set_layout, set_layout, set_layout};
    const VkDescriptorSetAllocateInfo allocate = {.sType = ST(DESCRIPTOR_SET_ALLOCATE_INFO), .descriptorPool = descriptor_pool, .descriptorSetCount = SETS, .pSetLayouts = ARRAY(layouts, SETS)};
    TRY(VK(AllocateDescriptorSets)(device, AT(allocate), sets));
    const struct { const uint32_t *words; size_t size; } shaders[] = {{kCompute, sizeof(kCompute)}, {kVertex, sizeof(kVertex)}, {kFragment, sizeof(kFragment)}};
    for (int i = 0; i < 3; ++i) {
        const VkShaderModuleCreateInfo info = {.sType = ST(SHADER_MODULE_CREATE_INFO), .codeSize = shaders[i].size, .pCode = ARRAY(shaders[i].words, shaders[i].size / 4)};
        TRY(VK(CreateShaderModule)(device, AT(info), NULL, &modules[i]));
    }
    const VkPipelineCacheCreateInfo empty = {.sType = ST(PIPELINE_CACHE_CREATE_INFO)};
    TRY(VK(CreatePipelineCache)(device, AT(empty), NULL, &cache));
    computes_new(0, COMPUTES);
    for (int g = 0; g < GRAPHICS; ++g) graphics_new(g);
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const uint64_t seed = strtoull(argv[1], NULL, 0);
    const int count = atoi(argv[2]);
    bool *skipped = skipped_steps(argc > 3 ? argv[3] : NULL, count);
    page = (size_t)sysconf(_SC_PAGESIZE);
    setvbuf(stdout, NULL, _IOLBF, 0);  // what came before a crash is there
    void *vulkan = open_library("libvulkan.so.1");
    PFN_vkGetInstanceProcAddr get = vulkan ? (PFN_vkGetInstanceProcAddr)find(vulkan, "vkGetInstanceProcAddr") : NULL;
    PFN_vkCreateInstance create = get ? (PFN_vkCreateInstance)get(NULL, "vkCreateInstance") : NULL;
    random_begin(seed ^ 0x5eed);
    const VkApplicationInfo application = {.sType = ST(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo instance_info = {.sType = ST(INSTANCE_CREATE_INFO), .pApplicationInfo = AT(application)};
    if (!create || create(AT(instance_info), NULL, &instance)) { puts("SKIP: no Vulkan"); return 77; }
#define X(n) if (!(vk_##n = (PFN_vk##n)get(instance, "vk" #n))) { puts("SKIP: no vk" #n); return 77; }
    INSTANCE_CALLS(X)
#undef X
    uint32_t one = 1;
    if (VK(EnumeratePhysicalDevices)(instance, &one, &gpu) < 0 || !one) { puts("SKIP: no graphics card"); return 77; }
    VkPhysicalDeviceProperties about;
    VK(GetPhysicalDeviceProperties)(gpu, &about);
    limits = about.limits;
    if (about.apiVersion < VK_API_VERSION_1_3) { puts("SKIP: no Vulkan 1.3"); return 77; }
    VK(GetPhysicalDeviceMemoryProperties)(gpu, &memory_types);
    const float priority = 1;
    const VkPhysicalDeviceVulkan13Features newer = {.sType = ST(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES), .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE, .maintenance4 = VK_TRUE, .inlineUniformBlock = VK_TRUE, .privateData = VK_TRUE};
    const VkPhysicalDeviceVulkan12Features new = {.sType = ST(PHYSICAL_DEVICE_VULKAN_1_2_FEATURES), .pNext = (void *)AT(newer), .timelineSemaphore = VK_TRUE, .hostQueryReset = VK_TRUE};
    const VkPhysicalDeviceFeatures2 wanted = {.sType = ST(PHYSICAL_DEVICE_FEATURES_2), .pNext = (void *)AT(new)};
    const VkDeviceQueueCreateInfo queues = {.sType = ST(DEVICE_QUEUE_CREATE_INFO), .queueCount = 1, .pQueuePriorities = AT(priority)};  // the first family: every driver has graphics there
    const VkDeviceCreateInfo device_info = {.sType = ST(DEVICE_CREATE_INFO), .pNext = AT(wanted), .queueCreateInfoCount = 1, .pQueueCreateInfos = AT(queues)};
    if (VK(CreateDevice)(gpu, AT(device_info), NULL, &device)) { puts("SKIP: no device"); return 77; }
#define X(n) if (!(vk_##n = (PFN_vk##n)VK(GetDeviceProcAddr)(device, "vk" #n))) { puts("SKIP: no vk" #n); return 77; }
    DEVICE_CALLS(X)
#undef X
    VK(GetDeviceQueue)(device, 0, 0, &queue);
    printf("begin");
    begin_objects();
    let_go();
    putchar('\n');
    int total = 0;
    for (int i = 0; i < KINDS; ++i) total += steps[i].weight;
    for (int i = 0; i < count; ++i) {
        if (skipped[i]) continue;
        random_begin(seed * 0x9e3779b97f4a7c15ull + (uint64_t)i + 1);
        int chosen = 0, at = below(total);
        while (at >= steps[chosen].weight) at -= steps[chosen++].weight;
        printf("%d", i);
        steps[chosen].run();
        let_go();
        putchar('\n');
    }
    printf("end");
    for (int b = 0; b < BUFFERS; ++b) buffer_hash(b);
    for (int i = 0; i < IMAGES; ++i) image_hash("image", &images[i]);
    for (int t = 0; t < TARGETS; ++t) image_hash("picture", &targets[t]);
    putchar('\n');
    return 0;
}
_Static_assert(PLACE < PLACES, "more places than rows");
