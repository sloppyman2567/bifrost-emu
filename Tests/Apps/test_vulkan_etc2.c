/* test_vulkan_etc2.c — ETC2 textures through the Vulkan thunk, headless.
 *
 * Android's Vulkan profiles require ETC2 and desktop AMD and NVIDIA cards lack it, so Bifrost offers it: RADV decodes it
 * when asked (Mesa's vk_require_etc2), for other drivers the thunk does (VulkanTextures.cpp). Without it Unity decodes on
 * the CPU and, in Zenless Zone Zero, writes past its upload buffer. This checks the feature and the formats, then uploads
 * images whose blocks hold one colour each, and random blocks of every format, and reads the texels back through a
 * compute shader. The random ones are compared with sums from RADV's decoder (Mesa 26.2.6), so every path must give its texels.
 *
 * Run it with BIFROST_ANDROID_AMD_ETC2=1, which does for any program what Android apps get by default. With
 * vk_require_etc2=false the thunk decodes on RADV too, and with BIFROST_VK_ASTC_GPU=0 as well it does on the CPU.
 * Exit 0 = pass, 1 = fail, 77 = skip (no Vulkan driver).
 */
#define VK_ASTC_HELPERS_ONLY
#include "test_vulkan_astc.c"

/* The 4-bit red, green and blue of a block, and its 8-bit alpha. */
static void block_values(int bx, int by, int mip, int* v) {
    v[0] = (bx + by + mip) % 15; v[1] = (bx * 3 + by * 5 + mip) % 15; v[2] = 14 - (bx + mip) % 15;
    v[3] = 255 - (bx * 11 + by * 7 + mip * 3) % 200;
}

/* An RGBA8 ETC2 block: EAC alpha with multiplier 0 (the base value everywhere), then an individual-mode colour block with
 * equal halves, table 0 and all indices 0: each component is c * 17 + 2. */
static void etc2_block(uint8_t* out, const int* v) {
    memset(out, 0, 16);
    out[0] = (uint8_t)v[3];
    for (int c = 0; c < 3; c++) out[8 + c] = (uint8_t)(v[c] * 17);
}

static void check_image(const char* name, uint32_t w, uint32_t h, uint32_t mips) {
    size_t offsets[16], total = 0;
    uint32_t row_lengths[16] = {0};
    for (uint32_t m = 0; m < mips; m++) {
        offsets[m] = total;
        total += (size_t)(((w >> m ? w >> m : 1) + 3) / 4) * (((h >> m ? h >> m : 1) + 3) / 4) * 16;
    }
    uint8_t* data = malloc(total);
    for (uint32_t m = 0; m < mips; m++) {
        const int nx = (int)((w >> m ? w >> m : 1) + 3) / 4, ny = (int)((h >> m ? h >> m : 1) + 3) / 4;
        for (int i = 0; i < nx * ny; i++) {
            int v[4];
            block_values(i % nx, i / nx, (int)m, v);
            etc2_block(data + offsets[m] + (size_t)i * 16, v);
        }
    }
    float* out[16] = {0};
    char label[160];
    const int ok = upload_and_fetch(VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, w, h, mips, data, total, offsets, row_lengths, 0, out);
    snprintf(label, sizeof label, "%s uploads and samples", name);
    CHECK(ok, label);
    double worst = 0;
    for (uint32_t m = 0; ok && m < mips; m++) {
        const uint32_t mw = w >> m ? w >> m : 1, mh = h >> m ? h >> m : 1;
        for (uint32_t i = 0; i < mw * mh; i++) {
            int v[4];
            block_values((int)(i % mw / 4), (int)(i / mw / 4), (int)m, v);
            for (int c = 0; c < 4; c++) {
                const double err = fabs(out[m][i * 4 + c] * 255.0 - (c == 3 ? v[3] : v[c] * 17 + 2));
                if (err > worst) worst = err;
            }
        }
    }
    snprintf(label, sizeof label, "%s texels match (worst error %.2f levels)", name, worst);
    if (ok) CHECK(worst <= 0.5, label);
    for (int m = 0; m < 16; m++) free(out[m]);
    free(data);
}

/* Random blocks, with rows padded by three blocks the image must not show. `scale` turns a sampled channel into the
 * whole number it was decoded to; the sum over all of them is `expected`. */
static void check_random(const char* name, VkFormat format, int block_bytes, float scale, int srgb, uint64_t expected) {
    enum { kW = 126, kH = 90, kBlocksX = (kW + 3) / 4 + 3, kBlocksY = (kH + 3) / 4 };
    static uint8_t data[kBlocksX * kBlocksY * 16];
    uint32_t seed = 2654435769u;
    for (size_t i = 0; i < sizeof data; i++) { seed = seed * 1664525u + 1013904223u; data[i] = (uint8_t)(seed >> 24); }
    /* A signed base of -128 "must be treated as -127" (Khronos Data Format Specification); RADV takes it as it is. */
    for (size_t i = 0; scale == 1023.f && i < sizeof data; i += 8) if (data[i] == 0x80) data[i] = 0x81;
    const size_t offset = 0;
    const uint32_t row = kBlocksX * 4;
    float* out[1] = {0};
    uint64_t sum = 14695981039346656037ull;
    const int ok = upload_and_fetch(format, kW, kH, 1, data, (size_t)kBlocksX * kBlocksY * block_bytes, &offset, &row, 0, out);
    for (int i = 0; ok && i < kW * kH * 4; i++) {
        const float v = srgb && i % 4 != 3 ? linear_to_srgb(out[0][i]) : out[0][i];
        sum = (sum ^ (uint32_t)(int32_t)lrintf(v * scale)) * 1099511628211ull;
    }
    free(out[0]);
    char label[160];
    snprintf(label, sizeof label, "%s: random blocks upload and sample", name);
    if (!ok) { CHECK(ok, label); return; }
    snprintf(label, sizeof label, "%s: random blocks decode as RADV's do (%016llx)", name, (unsigned long long)sum);
    CHECK(sum == expected, label);
}

/* An image the thunk keeps uncompressed holds more bytes than the guest counts: a copy to a buffer must not write them. */
static void check_copy_out(void) {
    DFN(vkCreateImage); DFN(vkGetImageMemoryRequirements); DFN(vkAllocateMemory); DFN(vkBindImageMemory);
    DFN(vkCmdPipelineBarrier); DFN(vkCmdCopyImageToBuffer);
    enum { kSize = 64, kBytes = kSize * kSize };  /* a byte a texel */
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
        .extent = {kSize, kSize, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VkImage image;
    VkMemoryRequirements req;
    VkDeviceMemory memory;
    HostBuffer out;
    int ok = vkCreateImage(dev, &ii, NULL, &image) == VK_SUCCESS;
    if (ok) vkGetImageMemoryRequirements(dev, image, &req);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = ok ? req.size : 0,
                               .memoryTypeIndex = ok ? memtype(req.memoryTypeBits, 0) : 0};
    ok = ok && vkAllocateMemory(dev, &ai, NULL, &memory) == VK_SUCCESS && vkBindImageMemory(dev, image, memory, 0) == VK_SUCCESS &&
         make_host_buffer(&out, kBytes * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (ok) {
        memset(out.ptr, 0xA5, kBytes * 4);
        VkCommandBuffer cb = begin_cmd();
        VkImageMemoryBarrier to_src = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);
        VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {kSize, kSize, 1}};
        vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buf, 1, &region);
        ok = submit_wait(cb);
        for (int i = kBytes; ok && i < kBytes * 4; i++) ok = ((uint8_t*)out.ptr)[i] == 0xA5;
    }
    CHECK(ok, "a copy to a buffer writes no more than the ETC2 data's size");
}

int main(void) {
    void* vk = load_lib("libvulkan.so.1");
    if (!vk) { printf("SKIP: no host libvulkan\n"); return 77; }
    gipa = (PFN_vkGetInstanceProcAddr)load_sym(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)load_sym(vk, "vkCreateInstance");
    if (!gipa || !vkCreateInstance) { printf("SKIP: no vkCreateInstance\n"); return 77; }
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bifrost etc2", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("SKIP: no Vulkan 1.2 instance\n"); return 77; }
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceFeatures);
    IFN(vkGetPhysicalDeviceFormatProperties); IFN(vkGetPhysicalDeviceQueueFamilyProperties); IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkGetPhysicalDeviceImageFormatProperties);
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &phys);
    if (n == 0 || (r != VK_SUCCESS && r != VK_INCOMPLETE)) { printf("SKIP: no physical device\n"); return 77; }
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);

    VkPhysicalDeviceFeatures f = {0};
    vkGetPhysicalDeviceFeatures(phys, &f);
    CHECK(f.textureCompressionETC2, "vkGetPhysicalDeviceFeatures reports textureCompressionETC2");
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    int formats = 1, compressed = 1;
    for (int i = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK; i <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK; i++) {
        VkFormatProperties p = {0};
        vkGetPhysicalDeviceFormatProperties(phys, (VkFormat)i, &p);
        formats &= (p.optimalTilingFeatures & need) == need;
        VkImageFormatProperties ip;
        compressed &= !(p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !p.bufferFeatures &&
            vkGetPhysicalDeviceImageFormatProperties(phys, (VkFormat)i, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, 0, &ip) == VK_SUCCESS &&
            vkGetPhysicalDeviceImageFormatProperties(phys, (VkFormat)i, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, &ip) == VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    CHECK(formats, "every ETC2 and EAC format can be sampled, filtered and copied to");
    CHECK(compressed, "none can be drawn to or used in a buffer, as for any compressed format");
    if (g_fail) return 1;

    VkQueueFamilyProperties qf[16];
    uint32_t nfam = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nfam, qf);
    family = UINT32_MAX;
    for (uint32_t i = 0; i < nfam; i++) if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { family = i; break; }
    if (family == UINT32_MAX) { printf("SKIP: no compute queue\n"); return 77; }
    CHECK(make_device(1, (VkPhysicalDeviceFeatures){.textureCompressionETC2 = VK_TRUE}), "vkCreateDevice with textureCompressionETC2");
    if (g_fail) return 1;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = (PFN_vkGetDeviceQueue)gdpa(dev, "vkGetDeviceQueue");
    vkGetDeviceQueue(dev, family, 0, &queue);
    CHECK(make_pipeline(), "compute pipeline for fetching texels");

    check_image("512x512, 10 mips", 512, 512, 10);
    check_image("30x18, 2 mips (edge blocks)", 30, 18, 2);
    check_random("ETC2 RGB8", VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, 8, 255.f, 0, 0x0d3516589e6d5fe4ull);
    check_random("ETC2 RGB8 sRGB", VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, 8, 255.f, 1, 0x0d3516589e6d5fe4ull);
    check_random("ETC2 RGB8A1", VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, 8, 255.f, 0, 0x8ae606731ca8a4daull);
    check_random("ETC2 RGB8A1 sRGB", VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, 8, 255.f, 1, 0x8ae606731ca8a4daull);
    check_random("ETC2 RGBA8", VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, 16, 255.f, 0, 0xc4b72319c50de81full);
    check_random("ETC2 RGBA8 sRGB", VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, 16, 255.f, 1, 0xc4b72319c50de81full);
    check_random("EAC R11", VK_FORMAT_EAC_R11_UNORM_BLOCK, 8, 2047.f, 0, 0x7e2386ed47c4b4e0ull);
    check_random("EAC R11 signed", VK_FORMAT_EAC_R11_SNORM_BLOCK, 8, 1023.f, 0, 0x16f6cdaca09d80e2ull);
    check_random("EAC RG11", VK_FORMAT_EAC_R11G11_UNORM_BLOCK, 16, 2047.f, 0, 0xb6dcf67c549a50a8ull);
    check_random("EAC RG11 signed", VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 16, 1023.f, 0, 0x415f509a5a3285d7ull);
    check_copy_out();

    printf(g_fail ? "VULKAN ETC2 TEST FAILED\n" : "VULKAN ETC2 TEST PASSED\n");
    return g_fail != 0;
}
