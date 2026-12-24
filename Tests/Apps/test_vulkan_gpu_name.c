/* test_vulkan_gpu_name.c — the graphics card name a user chose (BIFROST_GPU_NAME, the app setting gpu_name).
 *
 * Zenless Zone Zero picks its picture size by deviceName and draws small on a card whose name it does not know. Every
 * query must give the chosen name, and the rest of the properties must stay the driver's.
 *
 * Run with BIFROST_GPU_NAME="Adreno (TM) 750". Headless. Exit 0 = pass, 1 = fail, 77 = no Vulkan 1.1 driver.
 */
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

static void* load_lib(const char* path) { return (void*)syscall(0x1002, path, 1L); }
static void* load_sym(void* lib, const char* name) { return (void*)syscall(0x1003, lib, name); }

static int failures;
static void check(int passed, const char* what) {
    printf(passed ? "  OK  %s\n" : " FAIL  %s\n", what);
    failures += !passed;
}

int main(void) {
    static const char kName[] = "Adreno (TM) 750";
    void* vk = load_lib("libvulkan.so.1");
    PFN_vkCreateInstance vkCreateInstance = vk ? (PFN_vkCreateInstance)load_sym(vk, "vkCreateInstance") : NULL;
    PFN_vkGetInstanceProcAddr gipa = vk ? (PFN_vkGetInstanceProcAddr)load_sym(vk, "vkGetInstanceProcAddr") : NULL;
    const char* extension = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension};
    VkInstance instance;
    if (!gipa || !vkCreateInstance || vkCreateInstance(&info, NULL, &instance) != VK_SUCCESS) { printf("SKIP: no Vulkan driver\n"); return 77; }
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    uint32_t count = 1;
    VkPhysicalDevice gpu;
    vkEnumeratePhysicalDevices(instance, &count, &gpu);
    if (!count) { printf("SKIP: no Vulkan device\n"); return 77; }

    VkPhysicalDeviceProperties plain;
    memset(&plain, 0xA5, sizeof(plain));
    ((PFN_vkGetPhysicalDeviceProperties)gipa(instance, "vkGetPhysicalDeviceProperties"))(gpu, &plain);
    if (plain.apiVersion < VK_API_VERSION_1_1) { printf("SKIP: the device has no Vulkan 1.1\n"); return 77; }
    check(!strcmp(plain.deviceName, kName), "vkGetPhysicalDeviceProperties gives the chosen name");
    check(plain.vendorID && plain.limits.maxImageDimension2D >= 4096, "the vendor and the limits are the driver's");

    static const char* const kQueries[] = {"vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR"};
    for (int i = 0; i < 2; i++) {
        VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 all = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)gipa(instance, kQueries[i]);
        if (!query) { check(0, kQueries[i]); continue; }
        query(gpu, &all);
        printf("%s: %s\n", kQueries[i], all.properties.deviceName);
        check(!strcmp(all.properties.deviceName, kName), "the same name");
        check(!memcmp(all.properties.pipelineCacheUUID, plain.pipelineCacheUUID, VK_UUID_SIZE) &&
              all.properties.limits.maxImageDimension2D == plain.limits.maxImageDimension2D &&
              all.properties.limits.nonCoherentAtomSize == plain.limits.nonCoherentAtomSize, "the fields behind the name are unchanged");
        static const uint8_t kNoUuid[VK_UUID_SIZE];
        check(all.pNext == &id && memcmp(id.deviceUUID, kNoUuid, VK_UUID_SIZE), "the chained struct is filled in");
    }
    printf(failures ? "VULKAN GPU NAME TEST FAILED\n" : "VULKAN GPU NAME TEST PASSED\n");
    return failures != 0;
}
