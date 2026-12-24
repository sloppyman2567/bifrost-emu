/* test_vulkan_etc2.c — ETC2 textures through the Vulkan thunk, headless.
 *
 * Android's Vulkan profiles require ETC2 and desktop AMD cards lack it, so Bifrost asks RADV to decode it (Mesa's
 * vk_require_etc2). Without that Unity decodes on the CPU and, in Zenless Zone Zero, writes past its upload buffer.
 * This checks the feature and the formats, then uploads images whose blocks hold one colour each and reads every texel
 * back through a compute shader.
 *
 * Run it with BIFROST_ANDROID_AMD_ETC2=1, which does for any program what Android apps get by default.
 * Exit 0 = pass, 1 = fail, 77 = skip (no Vulkan driver, or one other than RADV without ETC2).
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

int main(void) {
    void* vk = load_lib("libvulkan.so.1");
    if (!vk) { printf("SKIP: no host libvulkan\n"); return 77; }
    gipa = (PFN_vkGetInstanceProcAddr)load_sym(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)load_sym(vk, "vkCreateInstance");
    if (!gipa || !vkCreateInstance) { printf("SKIP: no vkCreateInstance\n"); return 77; }
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bifrost etc2", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("SKIP: no Vulkan 1.2 instance\n"); return 77; }
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceFeatures); IFN(vkGetPhysicalDeviceProperties2);
    IFN(vkGetPhysicalDeviceFormatProperties); IFN(vkGetPhysicalDeviceQueueFamilyProperties); IFN(vkGetPhysicalDeviceMemoryProperties);
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &phys);
    if (n == 0 || (r != VK_SUCCESS && r != VK_INCOMPLETE)) { printf("SKIP: no physical device\n"); return 77; }
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);

    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    vkGetPhysicalDeviceProperties2(phys, &props);
    VkPhysicalDeviceFeatures f = {0};
    vkGetPhysicalDeviceFeatures(phys, &f);
    if (!f.textureCompressionETC2 && driver.driverID != VK_DRIVER_ID_MESA_RADV) { printf("SKIP: this driver has no ETC2\n"); return 77; }
    CHECK(f.textureCompressionETC2, "vkGetPhysicalDeviceFeatures reports textureCompressionETC2");
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    int formats = 1;
    for (int i = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK; i <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK; i++) {
        VkFormatProperties p = {0};
        vkGetPhysicalDeviceFormatProperties(phys, (VkFormat)i, &p);
        formats &= (p.optimalTilingFeatures & need) == need;
    }
    CHECK(formats, "every ETC2 and EAC format can be sampled, filtered and copied to");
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

    printf(g_fail ? "VULKAN ETC2 TEST FAILED\n" : "VULKAN ETC2 TEST PASSED\n");
    return g_fail != 0;
}
