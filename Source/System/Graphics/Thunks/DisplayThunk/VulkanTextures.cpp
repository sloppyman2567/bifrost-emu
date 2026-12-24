// VulkanTextures.cpp — see VulkanTextures.hpp.
#define VK_NO_PROTOTYPES
#include "../../../../../ThirdParty/VulkanHeaders/include/vulkan/vulkan_core.h"
#include "System/Graphics/Thunks/DisplayThunk/VulkanTextures.hpp"
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
#include "System/Graphics/TextureCodec/AstcDecode.hpp"
#include "System/Graphics/TextureCodec/AstcToBc7.hpp"
#include "System/Graphics/TextureCodec/EtcDecode.hpp"
#include "System/Android/Surface/Surface.hpp"
#include "Generated/TextureCodecSpirv.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <immintrin.h>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>

namespace arm64emu {
namespace {

constexpr uint32_t kFirstAstc = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
constexpr uint32_t kLastAstc = VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
struct Footprint { uint8_t w, h; };
// Formats come in UNORM/sRGB pairs in the order of the specification's footprint table.
constexpr Footprint kFootprints[14] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                       {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
bool is_astc(uint32_t f) { return f >= kFirstAstc && f <= kLastAstc; }
bool is_srgb(uint32_t f) { return ((f - kFirstAstc) & 1) != 0; }
Footprint footprint_of(uint32_t f) { return kFootprints[(f - kFirstAstc) / 2]; }
uint32_t bc7_for(uint32_t f) { return is_srgb(f) ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK; }

constexpr uint32_t kFirstEtc = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
constexpr uint32_t kLastEtc = VK_FORMAT_EAC_R11G11_SNORM_BLOCK;
bool is_etc(uint32_t f) { return f >= kFirstEtc && f <= kLastEtc; }
// In the order of the formats from kFirstEtc on, four bytes a texel each.
struct EtcStorage { texcodec::EtcFormat etc; VkFormat stored; };
constexpr EtcStorage kEtcStorage[10] = {
    {texcodec::EtcFormat::Rgb, VK_FORMAT_R8G8B8A8_UNORM}, {texcodec::EtcFormat::Rgb, VK_FORMAT_R8G8B8A8_SRGB},
    {texcodec::EtcFormat::RgbA1, VK_FORMAT_R8G8B8A8_UNORM}, {texcodec::EtcFormat::RgbA1, VK_FORMAT_R8G8B8A8_SRGB},
    {texcodec::EtcFormat::RgbaEac, VK_FORMAT_R8G8B8A8_UNORM}, {texcodec::EtcFormat::RgbaEac, VK_FORMAT_R8G8B8A8_SRGB},
    {texcodec::EtcFormat::R11, VK_FORMAT_R16G16_UNORM}, {texcodec::EtcFormat::R11Signed, VK_FORMAT_R16G16_SNORM},
    {texcodec::EtcFormat::Rg11, VK_FORMAT_R16G16_UNORM}, {texcodec::EtcFormat::Rg11Signed, VK_FORMAT_R16G16_SNORM}};
const EtcStorage& etc_storage(uint32_t f) { return kEtcStorage[f - kFirstEtc]; }
constexpr size_t kEtcTexelBytes = 4;
// What the Vulkan specification lets a compressed format do; the uncompressed one behind it can do more.
constexpr VkFormatFeatureFlags kEtcFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
    VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kEtcUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

// The format the host keeps an image of format `f` in; `f` itself when that is not this layer's work.
VkFormat stored_format(uint32_t f, VulkanTextures::Emulated emulated) {
    if (emulated.astc && is_astc(f)) return static_cast<VkFormat>(bc7_for(f));
    if (emulated.etc2 && is_etc(f)) return etc_storage(f).stored;
    return static_cast<VkFormat>(f);
}
// Puts the stored formats into a create info; false when it needs none.
bool replace_image_format(VkImageCreateInfo& info, VulkanTextures::Emulated emulated) {
    const VkFormat stored = stored_format(info.format, emulated);
    if (stored == info.format || info.imageType != VK_IMAGE_TYPE_2D) return false;  // ASTC LDR and ETC2 are 2D only
    // Views of single blocks need a compressed image. ETC2's is not one: such a view is refused, as is storage use.
    if (is_etc(info.format)) info.flags &= ~VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
    info.format = stored;
    for (auto* n = reinterpret_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext)); n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            auto* list = reinterpret_cast<VkImageFormatListCreateInfo*>(n);
            auto* formats = const_cast<VkFormat*>(list->pViewFormats);
            for (uint32_t i = 0; formats && i < list->viewFormatCount; i++) formats[i] = stored_format(formats[i], emulated);
        }
    return true;
}

template <typename T> T handle_cast(uint64_t v) { return reinterpret_cast<T>(static_cast<uintptr_t>(v)); }
uint64_t to_u64(const void* h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }

void note_once(const char* what) {
    static std::mutex mu;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> g(mu);
    if (seen.insert(what).second) std::fprintf(stderr, "[vk-textures] %s\n", what);
}

constexpr size_t kBlockBytes = 32u << 20;   // scratch blocks are this big unless one upload needs more
constexpr size_t kAlign = 256;
// GPU transcoding: command buffers in flight per queue, uploads one of them takes, and the bytes of decoded ASTC layers that
// one group of dispatches may fill (a single larger layer is a group of its own).
constexpr size_t kGpuMaxSlots = 64;
constexpr uint32_t kGpuMaxUploads = 256;
constexpr size_t kGpuGroupBytes = 32u << 20;
struct DecodePush { int32_t width, height, bw, bh, srgb, astc_base, astc_row_uints, rgba_base; };  // Shaders/astc_decode.comp
struct EncodePush { int32_t width, height, blocks_x, blocks_y, rounds, out_base, rgba_base; };     // Shaders/bc7_mode6.comp
struct EtcPush { int32_t width, height, format, unused, first_block, row_words, first_texel, unused2; };  // Shaders/etc_decode.comp

// Staging memory is usually a host-visible type without HOST_CACHED (write-combined system memory, or VRAM through the
// BAR), where every ordinary load is uncached: hashing a texture in place read 86 MB/s (7 MB/s from the BAR) on an
// RX 7600, and the decoder then read it all again. Streaming loads (MOVNTDQA) fetch whole lines from such memory:
// one copy into cached memory ran at 5.1 GB/s (371 MB/s from the BAR). On cached memory they are ordinary loads.
__attribute__((target("sse4.1"))) void stream_copy_sse41(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t head = (16 - (reinterpret_cast<uintptr_t>(src) & 15)) & 15;
    head = std::min(head, n);
    std::memcpy(dst, src, head);
    size_t i = head;
    for (; i + 64 <= n; i += 64) {
        const __m128i x0 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i)));
        const __m128i x1 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 16)));
        const __m128i x2 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 32)));
        const __m128i x3 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 48)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), x0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 16), x1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 32), x2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 48), x3);
    }
    std::memcpy(dst + i, src + i, n - i);
}

void copy_from_mapping(uint8_t* dst, const uint8_t* src, size_t n) {
    static const bool sse41 = __builtin_cpu_supports("sse4.1");
    if (sse41) stream_copy_sse41(dst, src, n);
    else std::memcpy(dst, src, n);
}

// The copy of one upload's blocks, kept per submitting thread so uploads do not allocate.
struct SourceCopy {
    std::unique_ptr<uint8_t[]> data;
    size_t capacity = 0;
    uint8_t* reserve(size_t n) {
        if (n > capacity) { data.reset(new uint8_t[n]); capacity = n; }
        return data.get();
    }
    void trim() { if (capacity > (64u << 20)) { data.reset(); capacity = 0; } }  // one huge upload is not kept
};

}  // namespace

struct VulkanTextures::State {
    DisplayThunkImpl& impl;
    explicit State(DisplayThunkImpl& i) : impl(i) {}

    std::mutex mu;
    bool shutdown = false;  // the thunk is going away: the host device may be too, so touch nothing of Vulkan's

    // Host entry points, from the loader (trampolines that dispatch on their handle).
    struct Host {
        PFN_vkGetPhysicalDeviceFeatures features = nullptr;
        PFN_vkGetPhysicalDeviceFormatProperties format_properties = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties memory_properties = nullptr;
        PFN_vkCreateBuffer create_buffer = nullptr;
        PFN_vkDestroyBuffer destroy_buffer = nullptr;
        PFN_vkGetBufferMemoryRequirements buffer_requirements = nullptr;
        PFN_vkAllocateMemory allocate = nullptr;
        PFN_vkFreeMemory free_memory = nullptr;
        PFN_vkBindBufferMemory bind = nullptr;
        PFN_vkMapMemory map = nullptr;
        PFN_vkUnmapMemory unmap = nullptr;
        bool ok = false;
        // The GPU path (run_gpu).
        PFN_vkGetPhysicalDeviceQueueFamilyProperties queue_families = nullptr;
        PFN_vkGetPhysicalDeviceProperties properties = nullptr;
        PFN_vkCreateShaderModule create_shader = nullptr;
        PFN_vkDestroyShaderModule destroy_shader = nullptr;
        PFN_vkCreateDescriptorSetLayout create_set_layout = nullptr;
        PFN_vkDestroyDescriptorSetLayout destroy_set_layout = nullptr;
        PFN_vkCreatePipelineLayout create_pipeline_layout = nullptr;
        PFN_vkDestroyPipelineLayout destroy_pipeline_layout = nullptr;
        PFN_vkCreateComputePipelines create_pipelines = nullptr;
        PFN_vkDestroyPipeline destroy_pipeline = nullptr;
        PFN_vkCreateDescriptorPool create_descriptor_pool = nullptr;
        PFN_vkDestroyDescriptorPool destroy_descriptor_pool = nullptr;
        PFN_vkResetDescriptorPool reset_descriptor_pool = nullptr;
        PFN_vkAllocateDescriptorSets allocate_sets = nullptr;
        PFN_vkUpdateDescriptorSets update_sets = nullptr;
        PFN_vkCreateCommandPool create_command_pool = nullptr;
        PFN_vkDestroyCommandPool destroy_command_pool = nullptr;
        PFN_vkAllocateCommandBuffers allocate_commands = nullptr;
        PFN_vkResetCommandBuffer reset_commands = nullptr;
        PFN_vkBeginCommandBuffer begin = nullptr;
        PFN_vkEndCommandBuffer end = nullptr;
        PFN_vkCmdCopyBuffer cmd_copy_buffer = nullptr;
        PFN_vkCmdPipelineBarrier cmd_barrier = nullptr;
        PFN_vkCmdBindPipeline cmd_bind_pipeline = nullptr;
        PFN_vkCmdBindDescriptorSets cmd_bind_sets = nullptr;
        PFN_vkCmdPushConstants cmd_push = nullptr;
        PFN_vkCmdDispatch cmd_dispatch = nullptr;
        PFN_vkCreateFence create_fence = nullptr;
        PFN_vkDestroyFence destroy_fence = nullptr;
        PFN_vkWaitForFences wait_fences = nullptr;
        PFN_vkResetFences reset_fences = nullptr;
        PFN_vkQueueSubmit queue_submit = nullptr;
        bool gpu_ok = false;
    } host;
    bool host_resolved = false;

    struct DeviceInfo { uint64_t physical = 0; Emulated emulated; };
    std::unordered_map<uint64_t, Emulated> physicals;
    std::unordered_map<uint64_t, DeviceInfo> devices;
    std::unordered_map<uint64_t, ImageInfo> images;
    struct Binding { uint64_t memory = 0, offset = 0; };
    std::unordered_map<uint64_t, Binding> buffers;

    // Scratch: converted data the guest's copy commands read. Blocks are host-visible, coherent and mapped for good.
    struct Block {
        uint64_t id = 0;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* ptr = nullptr;
        size_t size = 0, used = 0;
        int live = 0;
    };
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<Block>>> pools;  // by device
    uint64_t next_block_id = 1;

    struct Scratch {
        State* state;
        uint64_t device, block_id;
        uint8_t* base;       // the block's mapping
        uint64_t buffer;     // the block's VkBuffer
        size_t offset, size; // this allocation
        ~Scratch() { state->release_block(device, block_id); }
    };
    struct Pending {
        std::shared_ptr<Scratch> scratch;
        uint64_t src_buffer = 0, src_offset = 0;
        uint8_t block_w = 0, block_h = 0, block_bytes = 16;
        bool srgb = false;
        int8_t etc = -1;  // as in ImageInfo
        uint32_t width = 0, height = 0, layers = 1;
        size_t src_row_pitch = 0, src_layer_pitch = 0, dst_offset = 0, dst_layer_bytes = 0;
        size_t rows() const { return (height + block_h - 1) / block_h; }
        // What the upload reads. The last row ends at its last block: a bufferRowLength wider than the region must not read
        // past the buffer.
        size_t source_bytes() const {
            return (layers - 1) * src_layer_pitch + (rows() - 1) * src_row_pitch + static_cast<size_t>((width + block_w - 1) / block_w) * block_bytes;
        }
    };
    std::unordered_map<uint64_t, std::vector<Pending>> pending;   // by command buffer
    std::unordered_map<uint64_t, uint64_t> cmd_pool;              // command buffer -> pool

    // GPU transcoding, per device and queue family: the pipelines, and for each queue its command buffers in flight and the
    // buffers they work in.
    struct QueueInfo { uint64_t device = 0; uint32_t family = 0; };
    std::unordered_map<uint64_t, QueueInfo> queues;  // from vkGetDeviceQueue(2)
    struct GpuBuffer { VkBuffer buffer = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; size_t size = 0; };
    struct GpuSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkDescriptorPool sets = VK_NULL_HANDLE;
        std::vector<GpuBuffer> retired;  // replaced by larger ones: this batch and earlier ones may still use them
        bool busy = false;               // submitted, and its fence not yet waited for
    };
    // Batches of one queue run in order, so they share their buffers: the uploads' blocks, and a group of decoded ASTC layers.
    struct GpuQueue {
        std::deque<GpuSlot> slots;  // oldest batch first
        GpuBuffer input, rgba;
    };
    struct Gpu {
        std::mutex mu;  // records and submits one batch at a time
        uint64_t device = 0, physical = 0;
        uint64_t max_range = 0;  // maxStorageBufferRange: the largest range one binding may have
        VkCommandPool pool = VK_NULL_HANDLE;
        VkDescriptorSetLayout decode_sets = VK_NULL_HANDLE, encode_sets = VK_NULL_HANDLE;  // encode_sets: the ETC2 decoder's too
        VkPipelineLayout decode_layout = VK_NULL_HANDLE, encode_layout = VK_NULL_HANDLE, etc_layout = VK_NULL_HANDLE;
        VkPipeline decode = VK_NULL_HANDLE, encode = VK_NULL_HANDLE, etc = VK_NULL_HANDLE;
        GpuBuffer tables;  // astc_unquantization_tables()
        std::unordered_map<uint64_t, GpuQueue> work;  // by queue
    };
    std::map<std::pair<uint64_t, uint32_t>, std::unique_ptr<Gpu>> gpus;  // null entry: this device and family cannot
    std::atomic<uint64_t> gpu_uploads{0};

    bool resolve_host() {
        if (host_resolved) return host.ok;
        host_resolved = true;
        void* lib = impl.vk_lib_;
        if (!lib) return false;
        auto sym = [&](const char* n) { return dlsym(lib, n); };
        host.features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(sym("vkGetPhysicalDeviceFeatures"));
        host.format_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(sym("vkGetPhysicalDeviceFormatProperties"));
        host.memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(sym("vkGetPhysicalDeviceMemoryProperties"));
        host.create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(sym("vkCreateBuffer"));
        host.destroy_buffer = reinterpret_cast<PFN_vkDestroyBuffer>(sym("vkDestroyBuffer"));
        host.buffer_requirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(sym("vkGetBufferMemoryRequirements"));
        host.allocate = reinterpret_cast<PFN_vkAllocateMemory>(sym("vkAllocateMemory"));
        host.free_memory = reinterpret_cast<PFN_vkFreeMemory>(sym("vkFreeMemory"));
        host.bind = reinterpret_cast<PFN_vkBindBufferMemory>(sym("vkBindBufferMemory"));
        host.map = reinterpret_cast<PFN_vkMapMemory>(sym("vkMapMemory"));
        host.unmap = reinterpret_cast<PFN_vkUnmapMemory>(sym("vkUnmapMemory"));
        host.ok = host.features && host.format_properties && host.memory_properties && host.create_buffer &&
                  host.destroy_buffer && host.buffer_requirements && host.allocate && host.free_memory && host.bind && host.map &&
                  host.unmap;
#define BIFROST_VK_SYM(field, name) host.field = reinterpret_cast<PFN_##name>(sym(#name)); host.gpu_ok = host.gpu_ok && host.field;
        host.gpu_ok = host.ok;
        BIFROST_VK_SYM(queue_families, vkGetPhysicalDeviceQueueFamilyProperties) BIFROST_VK_SYM(properties, vkGetPhysicalDeviceProperties)
        BIFROST_VK_SYM(create_shader, vkCreateShaderModule) BIFROST_VK_SYM(destroy_shader, vkDestroyShaderModule)
        BIFROST_VK_SYM(create_set_layout, vkCreateDescriptorSetLayout) BIFROST_VK_SYM(destroy_set_layout, vkDestroyDescriptorSetLayout)
        BIFROST_VK_SYM(create_pipeline_layout, vkCreatePipelineLayout) BIFROST_VK_SYM(destroy_pipeline_layout, vkDestroyPipelineLayout)
        BIFROST_VK_SYM(create_pipelines, vkCreateComputePipelines) BIFROST_VK_SYM(destroy_pipeline, vkDestroyPipeline)
        BIFROST_VK_SYM(create_descriptor_pool, vkCreateDescriptorPool) BIFROST_VK_SYM(destroy_descriptor_pool, vkDestroyDescriptorPool)
        BIFROST_VK_SYM(reset_descriptor_pool, vkResetDescriptorPool) BIFROST_VK_SYM(allocate_sets, vkAllocateDescriptorSets)
        BIFROST_VK_SYM(update_sets, vkUpdateDescriptorSets)
        BIFROST_VK_SYM(create_command_pool, vkCreateCommandPool) BIFROST_VK_SYM(destroy_command_pool, vkDestroyCommandPool)
        BIFROST_VK_SYM(allocate_commands, vkAllocateCommandBuffers) BIFROST_VK_SYM(reset_commands, vkResetCommandBuffer)
        BIFROST_VK_SYM(begin, vkBeginCommandBuffer) BIFROST_VK_SYM(end, vkEndCommandBuffer)
        BIFROST_VK_SYM(cmd_copy_buffer, vkCmdCopyBuffer) BIFROST_VK_SYM(cmd_barrier, vkCmdPipelineBarrier)
        BIFROST_VK_SYM(cmd_bind_pipeline, vkCmdBindPipeline) BIFROST_VK_SYM(cmd_bind_sets, vkCmdBindDescriptorSets)
        BIFROST_VK_SYM(cmd_push, vkCmdPushConstants) BIFROST_VK_SYM(cmd_dispatch, vkCmdDispatch)
        BIFROST_VK_SYM(create_fence, vkCreateFence) BIFROST_VK_SYM(destroy_fence, vkDestroyFence)
        BIFROST_VK_SYM(wait_fences, vkWaitForFences) BIFROST_VK_SYM(reset_fences, vkResetFences)
        BIFROST_VK_SYM(queue_submit, vkQueueSubmit)
#undef BIFROST_VK_SYM
        return host.ok;
    }

    Emulated emulated(uint64_t physical) {
        if (!physical) return {};
        {
            std::lock_guard<std::mutex> g(mu);
            auto it = physicals.find(physical);
            if (it != physicals.end()) return it->second;
            if (!resolve_host()) return {};
        }
        VkPhysicalDevice pd = handle_cast<VkPhysicalDevice>(physical);
        VkPhysicalDeviceFeatures f{};
        host.features(pd, &f);
        auto usable = [&](std::initializer_list<VkFormat> formats, VkFormatFeatureFlags need) {
            for (VkFormat format : formats) {
                VkFormatProperties p{};
                host.format_properties(pd, format, &p);
                if ((p.optimalTilingFeatures & need) != need) return false;
            }
            return true;
        };
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        Emulated e;
        e.astc = !sys_dbg().vk_no_astc && !f.textureCompressionASTC_LDR && f.textureCompressionBC &&
                 usable({VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK}, kNeed);
        // What the specification requires of the formats once textureCompressionETC2 is reported.
        e.etc2 = !f.textureCompressionETC2 && sys_dbg().offers_etc2(frost::AndroidSurfaceManager::instance().android_runtime()) &&
                 usable({VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM},
                        kNeed | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT);
        if (e.astc) note_once("host has BC7 but no ASTC: ASTC LDR textures are transcoded to BC7");
        if (e.etc2) note_once("host has no ETC2: ETC2 textures are decoded and kept uncompressed");
        std::lock_guard<std::mutex> g(mu);
        physicals[physical] = e;
        return e;
    }

    Emulated device_emulated(uint64_t device) {
        std::lock_guard<std::mutex> g(mu);
        auto it = devices.find(device);
        return it != devices.end() ? it->second.emulated : Emulated{};
    }
    bool is_etc_image(uint64_t image) {
        std::lock_guard<std::mutex> g(mu);
        auto it = images.find(image);
        return it != images.end() && it->second.etc >= 0;
    }

    // ── scratch blocks ───────────────────────────────────────────────────────────────────────────────────────────
    void destroy_block_locked(uint64_t device, Block& b) {
        if (shutdown) return;
        if (b.buffer) host.destroy_buffer(handle_cast<VkDevice>(device), b.buffer, nullptr);
        if (b.memory) host.free_memory(handle_cast<VkDevice>(device), b.memory, nullptr);
    }
    Block* new_block_locked(uint64_t device, size_t size) {
        auto di = devices.find(device);
        if (di == devices.end() || !host.ok) return nullptr;
        VkDevice dev = handle_cast<VkDevice>(device);
        auto b = std::make_unique<Block>();
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;  // read by the copy, written by the shaders
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (host.create_buffer(dev, &bi, nullptr, &b->buffer) != VK_SUCCESS) return nullptr;
        VkMemoryRequirements req{};
        host.buffer_requirements(dev, b->buffer, &req);
        VkPhysicalDeviceMemoryProperties props{};
        host.memory_properties(handle_cast<VkPhysicalDevice>(di->second.physical), &props);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        int type = -1;
        for (int pass = 0; pass < 2 && type < 0; pass++)   // plain system memory first, device-local as a fallback
            for (uint32_t i = 0; i < props.memoryTypeCount && type < 0; i++) {
                const VkMemoryPropertyFlags fl = props.memoryTypes[i].propertyFlags;
                if (!(req.memoryTypeBits & (1u << i)) || (fl & want) != want) continue;
                if (pass == 0 && (fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
                type = static_cast<int>(i);
            }
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = static_cast<uint32_t>(std::max(type, 0));
        void* mapped = nullptr;
        if (type < 0 || host.allocate(dev, &ai, nullptr, &b->memory) != VK_SUCCESS ||
            host.bind(dev, b->buffer, b->memory, 0) != VK_SUCCESS ||
            host.map(dev, b->memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            destroy_block_locked(device, *b);
            return nullptr;
        }
        b->ptr = static_cast<uint8_t*>(mapped);
        b->size = size;
        b->id = next_block_id++;
        auto& pool = pools[device];
        pool.push_back(std::move(b));
        return pool.back().get();
    }
    std::shared_ptr<Scratch> alloc_scratch(uint64_t device, size_t bytes) {
        bytes = (bytes + kAlign - 1) & ~(kAlign - 1);
        std::lock_guard<std::mutex> g(mu);
        Block* block = nullptr;
        auto& pool = pools[device];
        for (auto& b : pool)
            if (b->size - b->used >= bytes) { block = b.get(); break; }
        if (!block) block = new_block_locked(device, std::max(bytes, kBlockBytes));
        if (!block) return nullptr;
        auto s = std::shared_ptr<Scratch>(new Scratch{this, device, block->id, block->ptr, to_u64(block->buffer), block->used, bytes});
        block->used += bytes;
        block->live++;
        std::memset(s->base + s->offset, 0, bytes);  // an upload that never gets its data decodes as transparent black
        return s;
    }
    void release_block(uint64_t device, uint64_t id) {
        std::lock_guard<std::mutex> g(mu);
        auto pi = pools.find(device);
        if (pi == pools.end()) return;
        auto& pool = pi->second;
        for (size_t i = 0; i < pool.size(); i++) {
            if (pool[i]->id != id) continue;
            if (--pool[i]->live > 0) return;
            pool[i]->used = 0;
            if (pool.size() > 1 || pool[i]->size > kBlockBytes) {   // keep one ordinary block to avoid churn
                destroy_block_locked(device, *pool[i]);
                pool.erase(pool.begin() + i);
            }
            return;
        }
    }

    // ── source data ──────────────────────────────────────────────────────────────────────────────────────────────
    // Calls fn with the host address of `size` bytes at `offset` of the guest's buffer. They are read from whichever
    // mapping holds the memory; engines that map, copy and unmap their staging memory before submitting leave none,
    // so the memory is mapped here for the length of the call. Another guest thread may map, unmap or free that memory at
    // the same time (a submit does not own it), so it waits until fn is done. False when the bytes cannot be reached.
    template <typename Fn>
    bool with_source(uint64_t buffer, uint64_t offset, uint64_t size, Fn fn) {
        Binding b;
        {
            std::lock_guard<std::mutex> g(mu);
            auto it = buffers.find(buffer);
            if (it == buffers.end()) return false;
            b = it->second;
        }
        std::lock_guard<std::mutex> calls(impl.vk_map_calls_mu);
        const uint64_t at = b.offset + offset;
        const uint8_t* ptr = nullptr;
        bool guest_has_it_mapped = false;
        uint64_t device = 0;
        {
            std::lock_guard<std::mutex> g(impl.vk_maps_mu);
            auto it = impl.vk_maps_.find(b.memory);
            if (it != impl.vk_maps_.end()) {
                guest_has_it_mapped = true;
                const DisplayThunkImpl::VkMapped& m = it->second;
                if (m.placed) {
                    uint8_t* base = impl.mem ? impl.mem->guest_to_host_ptr(m.bounce) : nullptr;
                    if (base && at + size <= m.alloc_size) ptr = base + at;
                } else if (m.host_ptr && at >= m.map_offset && at + size <= m.map_offset + m.map_size) {
                    ptr = reinterpret_cast<const uint8_t*>(m.host_ptr) + (at - m.map_offset);
                }
            }
            auto ai = impl.vk_allocs_.find(b.memory);
            if (ai != impl.vk_allocs_.end()) device = ai->second.device;
        }
        if (ptr) { fn(ptr); return true; }
        if (guest_has_it_mapped || !device || !host.ok) return false;  // a second map of mapped memory is invalid
        void* mapped = nullptr;
        if (host.map(handle_cast<VkDevice>(device), handle_cast<VkDeviceMemory>(b.memory), at, size, 0, &mapped) != VK_SUCCESS)
            return false;
        fn(static_cast<const uint8_t*>(mapped));
        host.unmap(handle_cast<VkDevice>(device), handle_cast<VkDeviceMemory>(b.memory));
        return true;
    }

    // Finished transcodes (BIFROST_ASTC_CACHE_MB, default 256), made on first use.
    std::unique_ptr<texcodec::Bc7Cache> cache = sys_dbg().astc_cache_mb ? std::make_unique<texcodec::Bc7Cache>(static_cast<size_t>(sys_dbg().astc_cache_mb) << 20) : nullptr;
    std::atomic<uint64_t> transcodes{0}, source_bytes{0}, output_bytes{0}, busy_us{0};

    unsigned threads() const {
        if (sys_dbg().astc_threads) return sys_dbg().astc_threads;
        return std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    }

    void transcode(const Pending& p) {
        const size_t rows = p.rows(), need = p.source_bytes();
        // Copied out first (see copy_from_mapping): the codec reads every block at least twice.
        const auto t0 = std::chrono::steady_clock::now();
        thread_local SourceCopy copy;
        uint8_t* const src = copy.reserve(need);
        const bool ok = with_source(p.src_buffer, p.src_offset, need, [&](const uint8_t* mapped) {
            copy_from_mapping(src, mapped, need);
        });
        if (ok && p.etc >= 0) {
            for (uint32_t l = 0; l < p.layers; l++)
                for (size_t row = 0; row < rows; row++)  // the codec takes packed blocks: a row of them is
                    texcodec::etc_decode_image(src + l * p.src_layer_pitch + row * p.src_row_pitch, static_cast<int>(p.width),
                                               std::min(4, static_cast<int>(p.height - row * 4)), static_cast<texcodec::EtcFormat>(p.etc),
                                               reinterpret_cast<uint32_t*>(p.scratch->base + p.dst_offset + l * p.dst_layer_bytes) + row * 4 * p.width);
        } else if (ok) {
            texcodec::Bc7Options options;
            for (uint32_t l = 0; l < p.layers; l++) {
                const texcodec::AstcRegion region{src + l * p.src_layer_pitch, p.src_row_pitch, p.block_w, p.block_h, p.srgb,
                                                  static_cast<int>(p.width), static_cast<int>(p.height)};
                texcodec::transcode_astc_to_bc7_cached(region, options, threads(), cache.get(), p.scratch->base + p.dst_offset + l * p.dst_layer_bytes);
                if (l + 1 == p.layers)  // the copy and every layer
                    busy_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                source_bytes += rows * p.src_row_pitch;
                output_bytes += p.dst_layer_bytes;
                if (sys_dbg().astc_stats && transcodes++ % 64 == 63) {
                    const texcodec::Bc7Cache::Stats st = cache ? cache->stats() : texcodec::Bc7Cache::Stats{};
                    std::fprintf(stderr, "[vk-textures] %llu uploads, %.1f MiB ASTC -> %.1f MiB BC7 in %.1f s; cache %llu hits / %llu misses, %.0f MiB held\n",
                                 static_cast<unsigned long long>(transcodes.load()), source_bytes.load() / 1048576.0,
                                 output_bytes.load() / 1048576.0, busy_us.load() / 1e6, static_cast<unsigned long long>(st.hits),
                                 static_cast<unsigned long long>(st.misses), st.bytes / 1048576.0);
                }
            }
        }
        copy.trim();
        if (!ok) note_once("an ASTC upload's staging memory cannot be read on the host: the texture stays blank");
    }

    // ── GPU transcoding ──────────────────────────────────────────────────────────────────────────────────────────
    // A device-local buffer (host-visible ones as a fallback, or `host_visible` to require them).
    bool make_buffer(VkDevice dev, uint64_t physical, size_t size, VkBufferUsageFlags usage, bool host_visible, GpuBuffer& out) {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = size;
        bi.usage = usage;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (host.create_buffer(dev, &bi, nullptr, &out.buffer) != VK_SUCCESS) { out = {}; return false; }
        VkMemoryRequirements req{};
        host.buffer_requirements(dev, out.buffer, &req);
        VkPhysicalDeviceMemoryProperties props{};
        host.memory_properties(handle_cast<VkPhysicalDevice>(physical), &props);
        const VkMemoryPropertyFlags need = host_visible ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
        int type = -1;
        for (int pass = 0; pass < 2 && type < 0; pass++)
            for (uint32_t i = 0; i < props.memoryTypeCount && type < 0; i++) {
                const VkMemoryPropertyFlags fl = props.memoryTypes[i].propertyFlags;
                if (!(req.memoryTypeBits & (1u << i)) || (fl & need) != need) continue;
                if (pass == 0 && !host_visible && !(fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
                type = static_cast<int>(i);
            }
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = static_cast<uint32_t>(std::max(type, 0));
        if (type < 0 || host.allocate(dev, &ai, nullptr, &out.memory) != VK_SUCCESS || host.bind(dev, out.buffer, out.memory, 0) != VK_SUCCESS) {
            free_buffer(dev, out);
            return false;
        }
        out.size = size;
        return true;
    }
    void free_buffer(VkDevice dev, GpuBuffer& b) {
        if (b.buffer) host.destroy_buffer(dev, b.buffer, nullptr);
        if (b.memory) host.free_memory(dev, b.memory, nullptr);
        b = {};
    }
    // Waits for a slot's last batch (at most `ms`); false when it is still running. Its fence covers the queue's earlier batches too.
    bool settle(VkDevice dev, GpuSlot& slot, uint64_t ms) {
        if (!slot.busy) return true;
        if (host.wait_fences(dev, 1, &slot.fence, VK_TRUE, ms * 1000000ull) != VK_SUCCESS) return false;
        host.reset_fences(dev, 1, &slot.fence);
        slot.busy = false;
        for (GpuBuffer& b : slot.retired) free_buffer(dev, b);
        slot.retired.clear();
        return true;
    }
    void destroy_slot(VkDevice dev, GpuSlot& slot) {
        settle(dev, slot, 2000);
        for (GpuBuffer& b : slot.retired) free_buffer(dev, b);
        if (slot.fence) host.destroy_fence(dev, slot.fence, nullptr);
        if (slot.sets) host.destroy_descriptor_pool(dev, slot.sets, nullptr);
    }
    bool make_slot(Gpu& g, GpuSlot& slot) {
        VkDevice dev = handle_cast<VkDevice>(g.device);
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = g.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 + 2 * kGpuMaxUploads};
        VkDescriptorPoolCreateInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        di.maxSets = 1 + kGpuMaxUploads;
        di.poolSizeCount = 1;
        di.pPoolSizes = &size;
        return host.allocate_commands(dev, &ai, &slot.cmd) == VK_SUCCESS && host.create_fence(dev, &fi, nullptr, &slot.fence) == VK_SUCCESS &&
               host.create_descriptor_pool(dev, &di, nullptr, &slot.sets) == VK_SUCCESS;
    }
    // A slot for the next batch, at the end of `slots`. Waiting for the GPU here would stop the guest thread that submits: the
    // oldest batch is waited for only when kGpuMaxSlots are in flight. Null when none can be had.
    GpuSlot* next_slot(Gpu& g, std::deque<GpuSlot>& slots) {
        VkDevice dev = handle_cast<VkDevice>(g.device);
        if (!slots.empty() && !slots.back().busy) return &slots.back();  // the last batch was not submitted
        if (!slots.empty() && settle(dev, slots.front(), slots.size() < kGpuMaxSlots ? 0 : 5000)) {
            slots.push_back(std::move(slots.front()));
            slots.pop_front();
            return &slots.back();
        }
        if (slots.size() >= kGpuMaxSlots) return nullptr;
        GpuSlot made;
        if (!make_slot(g, made)) { destroy_slot(dev, made); return nullptr; }
        slots.push_back(std::move(made));
        return &slots.back();
    }
    void destroy_gpu(Gpu& g) {
        VkDevice dev = handle_cast<VkDevice>(g.device);
        for (auto& [queue, work] : g.work) {
            for (GpuSlot& slot : work.slots) destroy_slot(dev, slot);
            free_buffer(dev, work.input);
            free_buffer(dev, work.rgba);
        }
        free_buffer(dev, g.tables);
        if (g.decode) host.destroy_pipeline(dev, g.decode, nullptr);
        if (g.encode) host.destroy_pipeline(dev, g.encode, nullptr);
        if (g.etc) host.destroy_pipeline(dev, g.etc, nullptr);
        if (g.decode_layout) host.destroy_pipeline_layout(dev, g.decode_layout, nullptr);
        if (g.encode_layout) host.destroy_pipeline_layout(dev, g.encode_layout, nullptr);
        if (g.etc_layout) host.destroy_pipeline_layout(dev, g.etc_layout, nullptr);
        if (g.decode_sets) host.destroy_set_layout(dev, g.decode_sets, nullptr);
        if (g.encode_sets) host.destroy_set_layout(dev, g.encode_sets, nullptr);
        if (g.pool) host.destroy_command_pool(dev, g.pool, nullptr);  // frees the slots' command buffers
    }
    bool build_gpu(Gpu& g, uint32_t family) {
        VkDevice dev = handle_cast<VkDevice>(g.device);
        uint32_t families = 0;
        host.queue_families(handle_cast<VkPhysicalDevice>(g.physical), &families, nullptr);
        std::vector<VkQueueFamilyProperties> fp(families);
        host.queue_families(handle_cast<VkPhysicalDevice>(g.physical), &families, fp.data());
        if (family >= families || !(fp[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) return false;
        VkPhysicalDeviceProperties props{};
        host.properties(handle_cast<VkPhysicalDevice>(g.physical), &props);
        g.max_range = props.limits.maxStorageBufferRange;
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        if (host.create_command_pool(dev, &pi, nullptr, &g.pool) != VK_SUCCESS) return false;
        auto set_layout = [&](uint32_t bindings, VkDescriptorSetLayout& sets) {
            VkDescriptorSetLayoutBinding b[3]{};
            for (uint32_t i = 0; i < bindings; i++) {
                b[i].binding = i;
                b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                b[i].descriptorCount = 1;
                b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo li{};
            li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            li.bindingCount = bindings;
            li.pBindings = b;
            return host.create_set_layout(dev, &li, nullptr, &sets) == VK_SUCCESS;
        };
        auto layout = [&](VkDescriptorSetLayout sets, uint32_t push, VkPipelineLayout& pl) {
            VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
            VkPipelineLayoutCreateInfo pli{};
            pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pli.setLayoutCount = 1;
            pli.pSetLayouts = &sets;
            pli.pushConstantRangeCount = 1;
            pli.pPushConstantRanges = &range;
            return host.create_pipeline_layout(dev, &pli, nullptr, &pl) == VK_SUCCESS;
        };
        auto pipeline = [&](const uint32_t* code, size_t bytes, VkPipelineLayout pl, VkPipeline& out) {
            VkShaderModuleCreateInfo mi{};
            mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            mi.codeSize = bytes;
            mi.pCode = code;
            VkShaderModule module = VK_NULL_HANDLE;
            if (host.create_shader(dev, &mi, nullptr, &module) != VK_SUCCESS) return false;
            VkComputePipelineCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = module;
            ci.stage.pName = "main";
            ci.layout = pl;
            const bool ok = host.create_pipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &out) == VK_SUCCESS;
            host.destroy_shader(dev, module, nullptr);
            return ok;
        };
        if (!set_layout(3, g.decode_sets) || !set_layout(2, g.encode_sets) || !layout(g.decode_sets, sizeof(DecodePush), g.decode_layout) ||
            !layout(g.encode_sets, sizeof(EncodePush), g.encode_layout) || !layout(g.encode_sets, sizeof(EtcPush), g.etc_layout) ||
            !pipeline(texcodec::spirv::kAstcDecode, sizeof(texcodec::spirv::kAstcDecode), g.decode_layout, g.decode) ||
            !pipeline(texcodec::spirv::kBc7Mode6, sizeof(texcodec::spirv::kBc7Mode6), g.encode_layout, g.encode) ||
            !pipeline(texcodec::spirv::kEtcDecode, sizeof(texcodec::spirv::kEtcDecode), g.etc_layout, g.etc))
            return false;
        const size_t table_words = texcodec::ASTC_RANGE_COUNT * (256 + 32);
        if (!make_buffer(dev, g.physical, table_words * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, g.tables)) return false;
        void* mapped = nullptr;
        if (host.map(dev, g.tables.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return false;
        auto* words = static_cast<uint32_t*>(mapped);
        texcodec::astc_unquantization_tables(words, words + texcodec::ASTC_RANGE_COUNT * 256);
        host.unmap(dev, g.tables.memory);
        return true;
    }
    // The GPU state for `queue`'s device and family, made on first use; null when the GPU path cannot run there.
    Gpu* gpu_for(uint64_t queue) {
        std::lock_guard<std::mutex> g(mu);
        if (shutdown || !host.gpu_ok) return nullptr;
        auto qi = queues.find(queue);
        if (qi == queues.end()) return nullptr;
        auto di = devices.find(qi->second.device);
        if (di == devices.end() || !di->second.emulated) return nullptr;
        const auto key = std::make_pair(qi->second.device, qi->second.family);
        auto it = gpus.find(key);
        if (it != gpus.end()) return it->second.get();
        auto made = std::make_unique<Gpu>();
        made->device = qi->second.device;
        made->physical = di->second.physical;
        if (!build_gpu(*made, qi->second.family)) {
            destroy_gpu(*made);
            gpus[key] = nullptr;
            return nullptr;
        }
        note_once("texture uploads are converted by compute shaders (ASTC to BC7 mode 6, ETC2 to RGBA8 or RG16)");
        return (gpus[key] = std::move(made)).get();
    }

    // Records the uploads' conversions into a command buffer of our own and submits it to `queue`, where the guest's
    // submit follows. Its last barrier makes the shaders' writes visible to transfers submitted after it on the queue, which
    // the guest's redirected copies are. Takes 1 to kGpuMaxUploads uploads. Returns null, or why nothing was submitted
    // and the caller has to convert them on the CPU.
    const char* run_gpu(uint64_t queue, std::span<const Pending> work) {
        static constexpr const char* kCallFailed = "a Vulkan call failed";
        Gpu* gp = gpu_for(queue);
        if (!gp) return "this queue cannot run the shaders";
        Gpu& g = *gp;
        std::lock_guard<std::mutex> lock(g.mu);
        VkDevice dev = handle_cast<VkDevice>(g.device);
        GpuQueue& own = g.work[queue];
        GpuSlot* free_slot = next_slot(g, own.slots);
        if (!free_slot) return "no command buffer was free within 5 s";
        GpuSlot& slot = *free_slot;
        // Each upload's rows of blocks go to the input buffer (16-byte aligned). ETC2 is decoded into the scratch; ASTC goes
        // through RGBA8. A barrier costs more than a small mip level, so the layers are converted in groups, each with a place
        // of its own in the RGBA8 buffer: all decodes, one barrier, all encodes.
        struct Layer { size_t upload; uint32_t layer; size_t texel; };
        std::vector<Layer> layers;
        std::vector<size_t> groups;  // where each group ends in `layers`
        std::vector<size_t> at(work.size());
        size_t input = 0, filled = 0, rgba = 16;  // a binding has at least some bytes
        for (size_t i = 0; i < work.size(); i++) {
            const Pending& p = work[i];
            at[i] = input;
            input += (p.source_bytes() + 15) & ~size_t(15);
            if (p.etc >= 0) continue;
            const size_t bytes = (static_cast<size_t>(p.width) * p.height * 4 + kAlign - 1) & ~(kAlign - 1);
            for (uint32_t l = 0; l < p.layers; l++) {
                if (filled && filled + bytes > kGpuGroupBytes) { groups.push_back(layers.size()); filled = 0; }
                layers.push_back({i, l, filled / 4});
                filled += bytes;
                rgba = std::max(rgba, filled);
            }
        }
        if (!layers.empty()) groups.push_back(layers.size());
        auto grow = [&](GpuBuffer& b, size_t size, VkBufferUsageFlags usage) {
            if (b.size >= size) return true;
            if (b.buffer) slot.retired.push_back(std::exchange(b, {}));
            return make_buffer(dev, g.physical, std::max(size, size_t(4) << 20), usage, false, b);
        };
        // Every binding is its exact range, and none may pass the device's limit (128 MiB on some drivers).
        bool fits = input <= g.max_range && rgba <= g.max_range;
        for (const Pending& p : work) fits = fits && p.scratch->offset + p.scratch->size <= g.max_range;
        if (!fits) return "the batch is larger than a GPU storage binding may be";
        if (!grow(own.input, input, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
            !grow(own.rgba, rgba, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
            return "there is no GPU memory for it";
        host.reset_descriptor_pool(dev, slot.sets, 0);
        std::vector<VkDescriptorSetLayout> layouts(1 + work.size(), g.encode_sets);
        layouts[0] = g.decode_sets;
        std::vector<VkDescriptorSet> sets(layouts.size());
        VkDescriptorSetAllocateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        si.descriptorPool = slot.sets;
        si.descriptorSetCount = static_cast<uint32_t>(layouts.size());
        si.pSetLayouts = layouts.data();
        if (host.allocate_sets(dev, &si, sets.data()) != VK_SUCCESS) return kCallFailed;
        std::vector<VkDescriptorBufferInfo> infos;
        infos.reserve(3 + 2 * work.size());
        std::vector<VkWriteDescriptorSet> writes;
        auto bind = [&](VkDescriptorSet set, uint32_t binding, VkBuffer buffer, VkDeviceSize range) {
            infos.push_back({buffer, 0, range});
            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w.pBufferInfo = &infos.back();
            writes.push_back(w);
        };
        bind(sets[0], 0, own.input.buffer, input);
        bind(sets[0], 1, g.tables.buffer, g.tables.size);
        bind(sets[0], 2, own.rgba.buffer, rgba);
        for (size_t i = 0; i < work.size(); i++) {
            if (work[i].etc >= 0) bind(sets[1 + i], 0, own.input.buffer, input);
            else bind(sets[1 + i], 0, own.rgba.buffer, rgba);
            bind(sets[1 + i], 1, handle_cast<VkBuffer>(work[i].scratch->buffer), work[i].scratch->offset + work[i].scratch->size);
        }
        host.update_sets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

        VkCommandBuffer cmd = slot.cmd;
        host.reset_commands(cmd, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (host.begin(cmd, &bi) != VK_SUCCESS) return kCallFailed;
        auto barrier = [&](VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags read) {
            VkMemoryBarrier mb{};
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb.srcAccessMask = written;
            mb.dstAccessMask = read;
            host.cmd_barrier(cmd, from, to, 0, 1, &mb, 0, nullptr, 0, nullptr);
        };
        // The batch before on this queue used the same buffers.
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        for (size_t i = 0; i < work.size(); i++) {
            const Pending& p = work[i];
            VkBufferCopy copy{p.src_offset, at[i], p.source_bytes()};
            host.cmd_copy_buffer(cmd, handle_cast<VkBuffer>(p.src_buffer), own.input.buffer, 1, &copy);
        }
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        for (size_t i = 0; i < work.size(); i++) {
            const Pending& p = work[i];
            source_bytes += (p.layers - 1) * p.src_layer_pitch + p.rows() * p.src_row_pitch;
            output_bytes += p.dst_layer_bytes * p.layers;
            if (p.etc < 0) continue;
            host.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.etc);
            host.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.etc_layout, 0, 1, &sets[1 + i], 0, nullptr);
            for (uint32_t l = 0; l < p.layers; l++) {
                const EtcPush push{static_cast<int32_t>(p.width), static_cast<int32_t>(p.height), p.etc, 0,
                                   static_cast<int32_t>((at[i] + l * p.src_layer_pitch) / 4), static_cast<int32_t>(p.src_row_pitch / 4),
                                   static_cast<int32_t>((p.dst_offset + l * p.dst_layer_bytes) / 4), 0};
                host.cmd_push(cmd, g.etc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                host.cmd_dispatch(cmd, (p.width + 7) / 8, (p.height + 7) / 8, 1);
            }
        }
        for (size_t start = 0; const size_t end : groups) {
            // The group before must be done reading its texels.
            if (start) barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            const std::span<const Layer> group(layers.data() + start, end - start);
            start = end;
            host.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.decode);
            host.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.decode_layout, 0, 1, &sets[0], 0, nullptr);
            for (const Layer& d : group) {
                const Pending& p = work[d.upload];
                const DecodePush push{static_cast<int32_t>(p.width), static_cast<int32_t>(p.height), p.block_w, p.block_h, p.srgb ? 1 : 0,
                                      static_cast<int32_t>((at[d.upload] + d.layer * p.src_layer_pitch) / 4), static_cast<int32_t>(p.src_row_pitch / 4),
                                      static_cast<int32_t>(d.texel)};
                host.cmd_push(cmd, g.decode_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                host.cmd_dispatch(cmd, (p.width + 7) / 8, (p.height + 7) / 8, 1);
            }
            barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            host.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.encode);
            for (const Layer& d : group) {
                const Pending& p = work[d.upload];
                const int bx = static_cast<int>((p.width + 3) / 4), by = static_cast<int>((p.height + 3) / 4);
                const uint32_t count = static_cast<uint32_t>((bx * by + 63) / 64), gx = std::min<uint32_t>(count, 1024), gy = (count + gx - 1) / gx;
                const EncodePush push{static_cast<int32_t>(p.width), static_cast<int32_t>(p.height), bx, by, 2,
                                      static_cast<int32_t>((p.dst_offset + d.layer * p.dst_layer_bytes) / 16), static_cast<int32_t>(d.texel)};
                host.cmd_bind_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.encode_layout, 0, 1, &sets[1 + d.upload], 0, nullptr);
                host.cmd_push(cmd, g.encode_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                host.cmd_dispatch(cmd, gx, gy, 1);
            }
        }
        // Everything submitted after this on the queue (the guest's copies) sees the converted data.
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (host.end(cmd) != VK_SUCCESS) return kCallFailed;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        if (host.queue_submit(handle_cast<VkQueue>(queue), 1, &submit, slot.fence) != VK_SUCCESS) return kCallFailed;
        slot.busy = true;
        const uint64_t before = gpu_uploads.fetch_add(work.size());
        if (sys_dbg().astc_stats && before / 64 != (before + work.size()) / 64)
            std::fprintf(stderr, "[vk-textures] %llu uploads on the GPU, %.1f MiB -> %.1f MiB\n",
                         static_cast<unsigned long long>(before + work.size()), source_bytes.load() / 1048576.0, output_bytes.load() / 1048576.0);
        return nullptr;
    }

    void run_pending(uint64_t queue, const uint64_t* cmds, size_t n) {
        std::vector<Pending> work;
        {
            std::lock_guard<std::mutex> g(mu);
            if (pending.empty()) return;
            for (size_t i = 0; i < n; i++) {
                auto it = pending.find(cmds[i]);
                if (it != pending.end()) work.insert(work.end(), it->second.begin(), it->second.end());
            }
        }
        // An engine that streams textures may send hundreds of mip levels in one submit: one batch per kGpuMaxUploads.
        for (std::span<const Pending> rest(work); !rest.empty();) {
            const auto batch = rest.first(std::min<size_t>(rest.size(), kGpuMaxUploads));
            rest = rest.subspan(batch.size());
            if (sys_dbg().vk_astc_gpu) {
                const char* why = run_gpu(queue, batch);
                if (!why) continue;
                note_once((std::string("the CPU converts a batch of texture uploads: ") + why).c_str());
            }
            for (const Pending& p : batch) transcode(p);
        }
    }

    // Drops the pending uploads of command buffers; scratch is returned when its last holder lets go.
    void drop_cmds(const std::vector<uint64_t>& cmds, bool forget_pool) {
        std::vector<std::vector<Pending>> doomed;
        {
            std::lock_guard<std::mutex> g(mu);
            for (uint64_t c : cmds) {
                auto it = pending.find(c);
                if (it != pending.end()) { doomed.push_back(std::move(it->second)); pending.erase(it); }
                if (forget_pool) cmd_pool.erase(c);
            }
        }
    }
    std::vector<uint64_t> cmds_of_pool(uint64_t pool) {
        std::vector<uint64_t> out;
        std::lock_guard<std::mutex> g(mu);
        for (const auto& kv : cmd_pool) if (kv.second == pool) out.push_back(kv.first);
        return out;
    }

    // ── buffer to image copies ───────────────────────────────────────────────────────────────────────────────────
    // Redirects the regions to a scratch buffer and records what to convert into it at submit. Returns false
    // when no region can be honoured (the copy is then dropped).
    template <typename Region>
    bool redirect_copy(uint64_t cmd, uint64_t& src_buffer, uint64_t image, Region* regions, uint32_t& count) {
        ImageInfo img;
        {
            std::lock_guard<std::mutex> g(mu);
            auto it = images.find(image);
            if (it == images.end()) return true;  // not an emulated image: leave the copy alone
            img = it->second;
        }
        struct Plan { uint32_t index; size_t bytes; };
        std::vector<Plan> plan;
        size_t total = 0;
        uint32_t kept = 0;
        const auto stored_bytes = [&](uint32_t w, uint32_t h) {
            return img.etc >= 0 ? static_cast<size_t>(w) * h * kEtcTexelBytes : texcodec::bc7_image_bytes(w, h);
        };
        for (uint32_t i = 0; i < count; i++) {
            Region& r = regions[i];
            const uint32_t mip = r.imageSubresource.mipLevel;
            const uint32_t mw = std::max(1u, img.width >> mip), mh = std::max(1u, img.height >> mip);
            const bool aligned = r.imageOffset.x % 4 == 0 && r.imageOffset.y % 4 == 0 && r.imageOffset.x >= 0 &&
                                 r.imageOffset.y >= 0 && r.imageExtent.depth == 1 && r.imageExtent.width > 0 &&
                                 r.imageExtent.height > 0 &&
                                 (r.imageExtent.width % 4 == 0 || r.imageOffset.x + r.imageExtent.width == mw) &&
                                 (r.imageExtent.height % 4 == 0 || r.imageOffset.y + r.imageExtent.height == mh);
            if (!aligned) { note_once("a compressed copy region is not 4-texel aligned: it is dropped"); continue; }
            const size_t layer_bytes = stored_bytes(r.imageExtent.width, r.imageExtent.height);
            const size_t bytes = layer_bytes * r.imageSubresource.layerCount;
            plan.push_back({i, (bytes + 15) & ~size_t(15)});
            total += plan.back().bytes;
            if (kept != i) regions[kept] = regions[i];
            kept++;
        }
        count = kept;
        if (!kept) return false;
        std::shared_ptr<Scratch> scratch = alloc_scratch(img.device, total);
        if (!scratch) { note_once("no scratch memory for a texture upload: the copy is dropped"); count = 0; return false; }
        std::vector<Pending> made;
        size_t running = scratch->offset;
        for (uint32_t k = 0; k < kept; k++) {
            Region& r = regions[k];
            Pending p;
            p.scratch = scratch;
            p.src_buffer = src_buffer;
            p.src_offset = r.bufferOffset;
            p.block_w = img.block_w; p.block_h = img.block_h; p.srgb = img.srgb; p.etc = img.etc;
            if (p.etc >= 0) p.block_bytes = static_cast<uint8_t>(texcodec::etc_block_bytes(static_cast<texcodec::EtcFormat>(p.etc)));
            p.width = r.imageExtent.width; p.height = r.imageExtent.height;
            p.layers = r.imageSubresource.layerCount;
            const uint32_t row_len = r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width;
            const uint32_t img_h = r.bufferImageHeight ? r.bufferImageHeight : r.imageExtent.height;
            p.src_row_pitch = static_cast<size_t>((row_len + img.block_w - 1) / img.block_w) * p.block_bytes;
            p.src_layer_pitch = static_cast<size_t>((img_h + img.block_h - 1) / img.block_h) * p.src_row_pitch;
            p.dst_layer_bytes = stored_bytes(p.width, p.height);
            p.dst_offset = running;
            made.push_back(std::move(p));
            r.bufferOffset = running;
            r.bufferRowLength = 0;
            r.bufferImageHeight = 0;
            running += (made.back().dst_layer_bytes * p.layers + 15) & ~size_t(15);
        }
        src_buffer = scratch->buffer;
        std::lock_guard<std::mutex> g(mu);
        auto& list = pending[cmd];
        for (auto& p : made) list.push_back(std::move(p));
        return true;
    }
};

// ── the public face ──────────────────────────────────────────────────────────────────────────────────────────────

uint8_t VulkanTextures::hook_for(const std::string& full) {
    std::string name = full;
    if (name.size() > 3 && name.compare(name.size() - 3, 3, "KHR") == 0) name.resize(name.size() - 3);
    static const std::pair<const char*, Hook> kTable[] = {
        {"vkCreateDevice", kCreateDevice}, {"vkDestroyDevice", kDestroyDevice},
        {"vkGetPhysicalDeviceFeatures", kFeatures},
        {"vkGetPhysicalDeviceFormatProperties", kFormatProperties},
        {"vkGetPhysicalDeviceFormatProperties2", kFormatProperties2},
        {"vkGetPhysicalDeviceImageFormatProperties", kImageFormatProperties},
        {"vkGetPhysicalDeviceImageFormatProperties2", kImageFormatProperties2},
        {"vkCreateImage", kCreateImage}, {"vkDestroyImage", kDestroyImage}, {"vkCreateImageView", kCreateImageView},
        {"vkBindBufferMemory", kBindBufferMemory}, {"vkBindBufferMemory2", kBindBufferMemory2},
        {"vkDestroyBuffer", kDestroyBuffer},
        {"vkCmdCopyBufferToImage", kCopyBufferToImage}, {"vkCmdCopyBufferToImage2", kCopyBufferToImage2},
        {"vkQueueSubmit", kQueueSubmit}, {"vkQueueSubmit2", kQueueSubmit2},
        {"vkAllocateCommandBuffers", kAllocateCommandBuffers}, {"vkFreeCommandBuffers", kFreeCommandBuffers},
        {"vkResetCommandBuffer", kResetCommandBuffer}, {"vkResetCommandPool", kResetCommandPool},
        {"vkDestroyCommandPool", kDestroyCommandPool}, {"vkCmdExecuteCommands", kExecuteCommands},
        {"vkGetDeviceQueue", kGetDeviceQueue}, {"vkGetDeviceQueue2", kGetDeviceQueue2},
        {"vkGetDeviceImageMemoryRequirements", kDeviceImageRequirements},
        {"vkCmdCopyImage", kCopyImage}, {"vkCmdCopyImage2", kCopyImage2},
        {"vkCmdCopyImageToBuffer", kCopyImageToBuffer}, {"vkCmdCopyImageToBuffer2", kCopyImageToBuffer2},
    };
    for (const auto& e : kTable)
        if (name == e.first) return e.second;
    return kNone;
}

VulkanTextures::VulkanTextures(DisplayThunkImpl& impl) : s_(std::make_unique<State>(impl)) {}
VulkanTextures::~VulkanTextures() {
    if (!s_) return;
    std::lock_guard<std::mutex> g(s_->mu);
    s_->shutdown = true;
}

bool VulkanTextures::queue_family(uint64_t queue, uint32_t& family) const {
    std::lock_guard<std::mutex> g(s_->mu);
    const auto it = s_->queues.find(queue);
    if (it == s_->queues.end()) return false;
    family = it->second.family;
    return true;
}

void VulkanTextures::begin_command_buffer(uint64_t cmd) { s_->drop_cmds({cmd}, false); }

void VulkanTextures::patch_features2(uint64_t physical, uint8_t* node) {
    int32_t type = 0;
    std::memcpy(&type, node, 4);
    if (type != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) return;
    const Emulated e = s_->emulated(physical);
    VkPhysicalDeviceFeatures& features = reinterpret_cast<VkPhysicalDeviceFeatures2*>(node)->features;
    if (e.astc) features.textureCompressionASTC_LDR = VK_TRUE;
    if (e.etc2) features.textureCompressionETC2 = VK_TRUE;
}

namespace {
// Whether an ETC2 image of this kind exists: 2D, optimally tiled, sampled and copied, with no views of single blocks.
bool etc_image_possible(uint64_t type, uint64_t tiling, uint64_t usage, uint64_t flags) {
    return static_cast<uint32_t>(type) == VK_IMAGE_TYPE_2D && static_cast<uint32_t>(tiling) == VK_IMAGE_TILING_OPTIMAL &&
           !(static_cast<uint32_t>(usage) & ~kEtcUsage) && !(flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
}
// The host's answer for the stored format, cut to what a compressed one offers.
template <typename Properties> void only_etc_features(Properties& p) {
    p.linearTilingFeatures = p.bufferFeatures = 0;
    p.optimalTilingFeatures &= kEtcFeatures;
}
}  // namespace

bool VulkanTextures::before(uint8_t hook, uint64_t* args, Call& call) {
    State& s = *s_;
    switch (hook) {
    case kCreateDevice: {  // (physical, pCreateInfo, pAllocator, pDevice)
        auto* info = reinterpret_cast<VkDeviceCreateInfo*>(args[1]);
        const Emulated e = info ? s.emulated(args[0]) : Emulated{};
        if (!e) break;
        // The guest asks for what the host lacks: withhold it, and enable the BC formats that ASTC images use.
        const auto patch = [&](VkPhysicalDeviceFeatures& f) {
            if (e.astc) { f.textureCompressionASTC_LDR = VK_FALSE; f.textureCompressionBC = VK_TRUE; }
            if (e.etc2) f.textureCompressionETC2 = VK_FALSE;
        };
        bool patched = false;
        for (auto* n = reinterpret_cast<VkBaseOutStructure*>(const_cast<void*>(info->pNext)); n; n = n->pNext)
            if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
                patch(reinterpret_cast<VkPhysicalDeviceFeatures2*>(n)->features);
                patched = true;
            }
        if (info->pEnabledFeatures) {
            patch(*const_cast<VkPhysicalDeviceFeatures*>(info->pEnabledFeatures));
            patched = true;
        }
        if (!patched) {  // the guest named no features: give the call a set of its own, valid until it returns
            static thread_local VkPhysicalDeviceFeatures own;
            own = VkPhysicalDeviceFeatures{};
            patch(own);
            info->pEnabledFeatures = &own;
        }
        break;
    }
    case kDestroyDevice: {  // (device, pAllocator): free scratch and the GPU transcoder while the device still exists
        {
            std::lock_guard<std::mutex> g(s.mu);
            for (auto it = s.gpus.begin(); it != s.gpus.end();) {
                if (it->first.first != args[0]) { ++it; continue; }
                if (it->second && !s.shutdown) s.destroy_gpu(*it->second);
                it = s.gpus.erase(it);
            }
            for (auto it = s.queues.begin(); it != s.queues.end();) it = it->second.device == args[0] ? s.queues.erase(it) : std::next(it);
            auto pi = s.pools.find(args[0]);
            if (pi != s.pools.end()) {
                for (auto& b : pi->second) s.destroy_block_locked(args[0], *b);
                s.pools.erase(pi);
            }
            s.devices.erase(args[0]);
        }
        break;
    }
    case kFormatProperties: case kFormatProperties2: case kImageFormatProperties: {
        const uint32_t format = static_cast<uint32_t>(args[1]);  // (physical, format, ...)
        if (!is_astc(format) && !is_etc(format)) break;
        const Emulated e = s.emulated(args[0]);
        args[1] = stored_format(format, e);
        call.etc2_query = e.etc2 && is_etc(format);
        // (physical, format, type, tiling, usage, flags, pImageFormatProperties)
        if (hook == kImageFormatProperties && call.etc2_query && !etc_image_possible(args[2], args[3], args[4], args[5])) {
            call.result = static_cast<uint32_t>(VK_ERROR_FORMAT_NOT_SUPPORTED);
            return false;
        }
        break;
    }
    case kImageFormatProperties2: {  // (physical, pImageFormatInfo, pProperties)
        auto* info = reinterpret_cast<VkPhysicalDeviceImageFormatInfo2*>(args[1]);
        if (!info || (!is_astc(info->format) && !is_etc(info->format))) break;
        const Emulated e = s.emulated(args[0]);
        call.etc2_query = e.etc2 && is_etc(info->format);
        if (call.etc2_query && !etc_image_possible(info->type, info->tiling, info->usage, info->flags)) {
            call.result = static_cast<uint32_t>(VK_ERROR_FORMAT_NOT_SUPPORTED);
            return false;
        }
        info->format = stored_format(info->format, e);
        break;
    }
    case kCreateImage: {  // (device, pCreateInfo, pAllocator, pImage)
        auto* info = reinterpret_cast<VkImageCreateInfo*>(args[1]);
        const VkFormat format = info ? info->format : VK_FORMAT_UNDEFINED;
        if ((!is_astc(format) && !is_etc(format)) || !replace_image_format(*info, s.device_emulated(args[0]))) break;
        call.image.valid = true;
        call.image.device = args[0];
        call.image.srgb = is_astc(format) && is_srgb(format);  // ASTC's decoder needs it; ETC2 decodes alike
        if (is_etc(format)) call.image.etc = static_cast<int8_t>(etc_storage(format).etc);
        const Footprint fp = is_astc(format) ? footprint_of(format) : Footprint{4, 4};
        call.image.block_w = fp.w; call.image.block_h = fp.h;
        call.image.width = info->extent.width; call.image.height = info->extent.height;
        call.image.mips = info->mipLevels; call.image.layers = info->arrayLayers;
        break;
    }
    case kDeviceImageRequirements: {  // (device, pInfo, pMemoryRequirements)
        auto* info = reinterpret_cast<VkDeviceImageMemoryRequirements*>(args[1]);
        if (info && info->pCreateInfo) replace_image_format(*const_cast<VkImageCreateInfo*>(info->pCreateInfo), s.device_emulated(args[0]));
        break;
    }
    case kCreateImageView: {  // (device, pCreateInfo, pAllocator, pView)
        auto* info = reinterpret_cast<VkImageViewCreateInfo*>(args[1]);
        if (info && (is_astc(info->format) || is_etc(info->format))) info->format = stored_format(info->format, s.device_emulated(args[0]));
        break;
    }
    // An ETC2 image has more bytes here than the guest counts: a copy out of it would run past the guest's buffer.
    case kCopyImage: case kCopyImage2: {  // (cmd, srcImage, srcLayout, dstImage, ...) or (cmd, pCopyImageInfo)
        auto* info = reinterpret_cast<const VkCopyImageInfo2*>(args[1]);
        const uint64_t from = hook == kCopyImage ? args[1] : to_u64(info->srcImage), to = hook == kCopyImage ? args[3] : to_u64(info->dstImage);
        if (s.is_etc_image(from) == s.is_etc_image(to)) break;
        note_once("a copy between an ETC2 image and one of another format is dropped");
        return false;
    }
    case kCopyImageToBuffer: case kCopyImageToBuffer2:  // (cmd, srcImage, ...) or (cmd, pCopyImageToBufferInfo)
        if (!s.is_etc_image(hook == kCopyImageToBuffer ? args[1] : to_u64(reinterpret_cast<const VkCopyImageToBufferInfo2*>(args[1])->srcImage))) break;
        note_once("a copy of an ETC2 image to a buffer is dropped");
        return false;
    case kDestroyImage: {
        std::lock_guard<std::mutex> g(s.mu);
        s.images.erase(args[1]);
        break;
    }
    case kDestroyBuffer: {
        std::lock_guard<std::mutex> g(s.mu);
        s.buffers.erase(args[1]);
        break;
    }
    case kCopyBufferToImage: {  // (cmd, srcBuffer, dstImage, dstLayout, regionCount, pRegions)
        auto* regions = reinterpret_cast<VkBufferImageCopy*>(args[5]);
        uint32_t count = static_cast<uint32_t>(args[4]);
        if (!regions || !count) break;
        if (!s.redirect_copy(args[0], args[1], args[2], regions, count)) { call.result = 0; return false; }
        args[4] = count;
        break;
    }
    case kCopyBufferToImage2: {  // (cmd, pCopyBufferToImageInfo)
        auto* info = reinterpret_cast<VkCopyBufferToImageInfo2*>(args[1]);
        if (!info || !info->pRegions || !info->regionCount) break;
        uint64_t buffer = to_u64(info->srcBuffer);
        uint32_t count = info->regionCount;
        if (!s.redirect_copy(args[0], buffer, to_u64(info->dstImage),
                             const_cast<VkBufferImageCopy2*>(info->pRegions), count)) { call.result = 0; return false; }
        info->srcBuffer = handle_cast<VkBuffer>(buffer);
        info->regionCount = count;
        break;
    }
    case kQueueSubmit: {  // (queue, submitCount, pSubmits, fence)
        s.impl.vk_sync_push_all();  // the host mappings must hold the guest's final bytes
        auto* infos = reinterpret_cast<const VkSubmitInfo*>(args[2]);
        std::vector<uint64_t> cmds;
        for (uint32_t i = 0; infos && i < static_cast<uint32_t>(args[1]); i++)
            for (uint32_t k = 0; k < infos[i].commandBufferCount; k++) cmds.push_back(to_u64(infos[i].pCommandBuffers[k]));
        s.run_pending(args[0], cmds.data(), cmds.size());
        break;
    }
    case kQueueSubmit2: {  // (queue, submitCount, pSubmits, fence)
        s.impl.vk_sync_push_all();
        auto* infos = reinterpret_cast<const VkSubmitInfo2*>(args[2]);
        std::vector<uint64_t> cmds;
        for (uint32_t i = 0; infos && i < static_cast<uint32_t>(args[1]); i++)
            for (uint32_t k = 0; k < infos[i].commandBufferInfoCount; k++)
                cmds.push_back(to_u64(infos[i].pCommandBufferInfos[k].commandBuffer));
        s.run_pending(args[0], cmds.data(), cmds.size());
        break;
    }
    case kFreeCommandBuffers: {  // (device, pool, count, pCommandBuffers)
        const uint64_t* list = reinterpret_cast<const uint64_t*>(args[3]);
        std::vector<uint64_t> cmds(list, list ? list + static_cast<uint32_t>(args[2]) : list);
        s.drop_cmds(cmds, true);
        break;
    }
    case kResetCommandBuffer: s.drop_cmds({args[0]}, false); break;
    case kResetCommandPool: s.drop_cmds(s.cmds_of_pool(args[1]), false); break;
    case kDestroyCommandPool: s.drop_cmds(s.cmds_of_pool(args[1]), true); break;
    case kExecuteCommands: {  // (primary, count, pSecondaries): their copies run when the primary is submitted
        const uint64_t* list = reinterpret_cast<const uint64_t*>(args[2]);
        std::lock_guard<std::mutex> g(s.mu);
        if (s.pending.empty()) break;
        std::vector<State::Pending> adopted;
        for (uint32_t i = 0; list && i < static_cast<uint32_t>(args[1]); i++) {
            auto it = s.pending.find(list[i]);
            if (it != s.pending.end()) adopted.insert(adopted.end(), it->second.begin(), it->second.end());
        }
        auto& dst = s.pending[args[0]];
        dst.insert(dst.end(), adopted.begin(), adopted.end());
        break;
    }
    default: break;
    }
    return true;
}

void VulkanTextures::after(uint8_t hook, const uint64_t* args, uint64_t ret, Call& call) {
    State& s = *s_;
    const bool ok = static_cast<int32_t>(ret) == 0;
    switch (hook) {
    case kFeatures: {  // (physical, pFeatures): void; the staged copy now holds the host's answer
        auto* f = reinterpret_cast<VkPhysicalDeviceFeatures*>(args[1]);
        const Emulated e = f ? s.emulated(args[0]) : Emulated{};
        if (e.astc) f->textureCompressionASTC_LDR = VK_TRUE;
        if (e.etc2) f->textureCompressionETC2 = VK_TRUE;
        break;
    }
    case kFormatProperties:  // (physical, format, pFormatProperties)
        if (call.etc2_query && args[2]) only_etc_features(*reinterpret_cast<VkFormatProperties*>(args[2]));
        break;
    case kFormatProperties2:
        for (auto* n = call.etc2_query ? reinterpret_cast<VkBaseOutStructure*>(args[2]) : nullptr; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2) only_etc_features(reinterpret_cast<VkFormatProperties2*>(n)->formatProperties);
            else if (n->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) only_etc_features(*reinterpret_cast<VkFormatProperties3*>(n));
        }
        break;
    case kImageFormatProperties:  // a compressed image has one sample
        if (ok && call.etc2_query && args[6]) reinterpret_cast<VkImageFormatProperties*>(args[6])->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
        break;
    case kImageFormatProperties2:
        if (ok && call.etc2_query && args[2])
            reinterpret_cast<VkImageFormatProperties2*>(args[2])->imageFormatProperties.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
        break;
    case kCreateDevice:
        if (ok && args[3]) {
            std::lock_guard<std::mutex> g(s.mu);
            const auto known = s.physicals.find(args[0]);
            s.devices[*reinterpret_cast<const uint64_t*>(args[3])] = {args[0], known != s.physicals.end() ? known->second : Emulated{}};
        }
        break;
    case kCreateImage:
        if (ok && call.image.valid && args[3]) {
            std::lock_guard<std::mutex> g(s.mu);
            s.images[*reinterpret_cast<const uint64_t*>(args[3])] = call.image;
        }
        break;
    case kBindBufferMemory:  // (device, buffer, memory, offset)
        if (ok) { std::lock_guard<std::mutex> g(s.mu); s.buffers[args[1]] = {args[2], args[3]}; }
        break;
    case kBindBufferMemory2: {  // (device, count, pBindInfos)
        auto* infos = reinterpret_cast<const VkBindBufferMemoryInfo*>(args[2]);
        if (!ok || !infos) break;
        std::lock_guard<std::mutex> g(s.mu);
        for (uint32_t i = 0; i < static_cast<uint32_t>(args[1]); i++)
            s.buffers[to_u64(infos[i].buffer)] = {to_u64(infos[i].memory), infos[i].memoryOffset};
        break;
    }
    case kGetDeviceQueue:  // (device, queueFamilyIndex, queueIndex, pQueue): void; the GPU transcoder records its queue
        if (args[3] && *reinterpret_cast<const uint64_t*>(args[3])) {
            std::lock_guard<std::mutex> g(s.mu);
            s.queues[*reinterpret_cast<const uint64_t*>(args[3])] = {args[0], static_cast<uint32_t>(args[1])};
        }
        break;
    case kGetDeviceQueue2: {  // (device, pQueueInfo, pQueue): void
        auto* info = reinterpret_cast<const VkDeviceQueueInfo2*>(args[1]);
        if (info && args[2] && *reinterpret_cast<const uint64_t*>(args[2])) {
            std::lock_guard<std::mutex> g(s.mu);
            s.queues[*reinterpret_cast<const uint64_t*>(args[2])] = {args[0], info->queueFamilyIndex};
        }
        break;
    }
    case kAllocateCommandBuffers: {  // (device, pAllocateInfo, pCommandBuffers)
        auto* info = reinterpret_cast<const VkCommandBufferAllocateInfo*>(args[1]);
        auto* out = reinterpret_cast<const uint64_t*>(args[2]);
        if (!ok || !info || !out) break;
        std::lock_guard<std::mutex> g(s.mu);
        for (uint32_t i = 0; i < info->commandBufferCount; i++) s.cmd_pool[out[i]] = to_u64(info->commandPool);
        break;
    }
    default: break;
    }
}

}  // namespace arm64emu
