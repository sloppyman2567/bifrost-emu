// Guest Vulkan HAL module: the driver that Android's libvulkan loader opens
// from /vendor/lib64/hw/vulkan.<ro.hardware.vulkan>.so.
//
// The module owns no Vulkan state. Every entry point forwards to the host
// loader (libvulkan.so.1 on the host) through the emulator's existing
// DisplayThunk table: 0x100D resolves a host symbol to its guest trampoline,
// and the thunk marshals the call. That means the Vulkan object handles the
// loader holds are host handles wrapped in guest opaque values, exactly like
// the app-facing path in the vk tests.
//
// The two conversions the module does perform are the ones the host loader
// cannot know about:
//   * instance-extension filtering, because the loader advertises
//     VK_KHR_android_surface (implemented by the loader) and the host Linux
//     loader would reject it as unknown;
//   * the Android swapchain gralloc-usage queries, which are driver policy.
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>
#include "vulkan_dispatchable.h"
#include "vulkan_native_buffer.h"

#define EXPORT __attribute__((visibility("default")))

// ── libhardware ABI (hw_module_t / hw_device_t / hwvulkan_device_t) ──────
// Only the layout matters: the loader reads these fields by offset, so they
// must match hardware/libhardware/include/hardware/hardware.h exactly.
enum {
    HARDWARE_MODULE_TAG = ('H' << 24) | ('W' << 16) | ('M' << 8) | 'T',
    HARDWARE_DEVICE_TAG = ('H' << 24) | ('W' << 16) | ('D' << 8) | 'T',
};

struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
};

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
};

// Declared here because module_symbol() refers to them before definition.
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(
        VkInstance instance, const char *name);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(
        VkInstance instance, const char *name);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
        VkInstance instance, const char *name);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
        VkDevice device, const char *name);

typedef struct hwvulkan_device_t {
    struct hw_device_t common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
} hwvulkan_device_t;

#define HWVULKAN_HARDWARE_MODULE_ID "vulkan"
#define HAL_MODULE_INFO_SYM HMI

// ── Host symbol resolution ───────────────────────────────────────────────
// DisplayThunk registers the host loader's exports under both libvulkan
// names; an unthunked name resolves to NULL and the loader treats the
// function as unsupported (never a made-up address).
__attribute__((visibility("hidden"))) void *bifrost_host_vk(const char *name) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)"libvulkan.so";
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)name;
    register uint64_t x8 __asm__("x8") = 0x100d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (void *)(uintptr_t)x0;
}

static void write_line(const char *text, const char *name) {
    char line[320];
    int length = snprintf(line, sizeof line, "[vulkan-hal] %s %s\n", text, name);
    if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;
    if (length > 0) (void)!write(2, line, (size_t)length);
}

// ── Instance-extension filtering ─────────────────────────────────────────
// The Android loader implements VK_KHR_android_surface itself and adds it to
// the app's requested list; the host Linux loader only knows its own
// extensions and would fail the whole vkCreateInstance. Drop everything the
// host does not advertise, keeping the app's order.
static VkExtensionProperties *host_extensions;
static uint32_t host_extension_count;

static void load_host_extensions(void) {
    PFN_vkEnumerateInstanceExtensionProperties enumerate = HOST(vkEnumerateInstanceExtensionProperties);
    uint32_t count = 0;
    if (!enumerate || enumerate(NULL, &count, NULL) != VK_SUCCESS || !count) return;
    host_extensions = (VkExtensionProperties *)calloc(count, sizeof *host_extensions);
    if (host_extensions && enumerate(NULL, &count, host_extensions) >= 0) host_extension_count = count;
}

static int host_has_extension(const char *name) {
    static pthread_once_t loaded = PTHREAD_ONCE_INIT;
    pthread_once(&loaded, load_host_extensions);
    for (uint32_t i = 0; i < host_extension_count; ++i)
        if (!strcmp(host_extensions[i].extensionName, name)) return 1;
    return 0;
}

// What the host needs to put a swapchain on the app's windows (vulkan_native_buffer.c). Android's loader keeps its own
// surface extensions to itself, so an app's list never names these.
static const char *const surface_extensions[] = {"VK_KHR_wayland_surface", "VK_KHR_xlib_surface"};
enum { SURFACE_EXTENSIONS = sizeof surface_extensions / sizeof *surface_extensions };

int bf_vk_host_surfaces(void) {
    return host_has_extension("VK_KHR_surface") &&
           (host_has_extension(surface_extensions[0]) || host_has_extension(surface_extensions[1]));
}

// Adds `name` to a list of `count` names unless it is there or the host lacks it.
static uint32_t add_extension(const char **names, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(names[i], name)) return count;
    if (host_has_extension(name)) names[count++] = name;
    return count;
}

// ── Instance creation ────────────────────────────────────────────────────
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(
        const VkInstanceCreateInfo *create_info,
        const VkAllocationCallbacks *allocator, VkInstance *instance) {
    PFN_vkCreateInstance create = HOST(vkCreateInstance);
    if (!create || !instance) return VK_ERROR_INITIALIZATION_FAILED;
    // A copy: the caller's struct and its strings belong to the guest and
    // stay valid for the duration of the call.
    VkInstanceCreateInfo filtered;
    const VkInstanceCreateInfo *info = create_info;
    if (create_info) {
        const char **names = (const char **)__builtin_alloca(
            sizeof(char *) * (create_info->enabledExtensionCount + 1 + SURFACE_EXTENSIONS));
        filtered = *create_info;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
            const char *name = create_info->ppEnabledExtensionNames[i];
            if (!name) continue;
            if (host_has_extension(name)) names[kept++] = name;
            else write_line("host lacks instance extension", name);  // the app may expect what is dropped here
        }
        if (bf_vk_host_surfaces()) {
            kept = add_extension(names, kept, "VK_KHR_surface");
            for (uint32_t i = 0; i < SURFACE_EXTENSIONS; ++i) kept = add_extension(names, kept, surface_extensions[i]);
        }
        filtered.enabledExtensionCount = kept;
        filtered.ppEnabledExtensionNames = kept ? names : NULL;
        info = &filtered;
    }
    // The loader owns the dispatchable object: it stores its dispatch table in
    // its first word, which only works for guest memory.
    VkInstance host = VK_NULL_HANDLE;
    VkResult result = create(info, allocator, &host);
    if (result != VK_SUCCESS) return result;
    void *object = bf_vk_wrap((uint64_t)(uintptr_t)host);
    if (!object) {
        PFN_vkDestroyInstance destroy =
            HOST(vkDestroyInstance);
        if (destroy) destroy(host, allocator);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    *instance = (VkInstance)object;
    return VK_SUCCESS;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
        const char *layer_name, uint32_t *count, VkExtensionProperties *properties) {
    PFN_vkEnumerateInstanceExtensionProperties enumerate =
        HOST(vkEnumerateInstanceExtensionProperties);
    if (!enumerate) return VK_ERROR_INITIALIZATION_FAILED;
    return enumerate(layer_name, count, properties);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *version) {
    PFN_vkEnumerateInstanceVersion enumerate =
        HOST(vkEnumerateInstanceVersion);
    if (!enumerate) {
        if (version) *version = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }
    return enumerate(version);
}

// Layers are the loader's business; the host has none of Android's and a
// bogus list would make the app enable a layer that does not exist.
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
        uint32_t *count, VkLayerProperties *properties) {
    (void)properties;
    if (count) *count = 0;
    return VK_SUCCESS;
}

// ── Android swapchain gralloc usage ──────────────────────────────────────
// GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER: the loader's swapchain
// hands the buffer to the compositor as a texture and renders into it.
enum { GRALLOC_USAGE_HW_TEXTURE = 0x00000100u, GRALLOC_USAGE_HW_RENDER = 0x00000200u };

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainGrallocUsageANDROID(
        VkDevice device, VkFormat format, VkImageUsageFlags image_usage,
        int *gralloc_usage) {
    (void)device; (void)format;
    if (!gralloc_usage) return VK_ERROR_INITIALIZATION_FAILED;
    uint64_t usage = GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER;
    if (image_usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
        usage |= 0x2u;  // GRALLOC_USAGE_SW_READ_OFTEN, for the CPU readback path
    *gralloc_usage = (int)usage;
    return VK_SUCCESS;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainGrallocUsage2ANDROID(
        VkDevice device, VkFormat format, VkImageUsageFlags image_usage,
        VkFlags swapchain_usage, uint64_t *consumer_usage, uint64_t *producer_usage) {
    (void)swapchain_usage;
    int usage = 0;
    VkResult result = vkGetSwapchainGrallocUsageANDROID(device, format, image_usage,
                                                       &usage);
    if (result != VK_SUCCESS) return result;
    if (consumer_usage) *consumer_usage = (uint64_t)usage;
    if (producer_usage) *producer_usage = (uint64_t)usage;
    return VK_SUCCESS;
}

// The gralloc3/gralloc4 variants (Android 11+) are private to AOSP's loader:
// not in vk.xml, so no host symbol exists and no shim can answer them. The
// loader calls them with a VkGrallocUsageInfoANDROID (format/imageUsage) and a
// uint64_t* for the native usage; this bridge copies whole frames through a
// sealed memfd, so the answer is the same policy as the gralloc0/gralloc1 arms
// and the info struct is not interpreted.
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainGrallocUsage3ANDROID(
        VkDevice device, const void *gralloc_usage_info, uint64_t *native_usage) {
    (void)gralloc_usage_info;
    if (!native_usage) return VK_ERROR_INITIALIZATION_FAILED;
    uint64_t usage = GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER | 0x2u;
    (void)device;
    *native_usage = usage;
    return VK_SUCCESS;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainGrallocUsage4ANDROID(
        VkDevice device, const void *gralloc_usage_info, uint64_t *native_usage) {
    return vkGetSwapchainGrallocUsage3ANDROID(device, gralloc_usage_info,
                                              native_usage);
}

// ── ICD / HAL entry points ───────────────────────────────────────────────
// A name this driver does not provide becomes a NULL entry point for the
// loader, and an app that does not check the pointer calls NULL. Name each
// distinct refusal once: that is the only place the missing command is known.
// The names are the callers' memory, so their hashes are kept.
static void note_missing(const char *name) {
    enum { MAX_MISSING_NAMES = 64 };
    static uint64_t missing[MAX_MISSING_NAMES];
    static uint32_t missing_count;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    if (!name) return;
    uint64_t hash = 14695981039346656037ull;  // FNV-1a
    for (const char *c = name; *c; ++c) hash = (hash ^ (unsigned char)*c) * 1099511628211ull;
    pthread_mutex_lock(&mutex);
    int known = missing_count >= MAX_MISSING_NAMES;
    for (uint32_t i = 0; i < missing_count && !known; ++i) known = missing[i] == hash;
    if (!known) missing[missing_count++] = hash;
    pthread_mutex_unlock(&mutex);
    if (!known) write_line("no entry point for", name);
}

static PFN_vkVoidFunction module_symbol(const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)vkCreateInstance;
    if (!strcmp(name, "vkEnumerateInstanceExtensionProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    if (!strcmp(name, "vkEnumerateInstanceVersion"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceVersion;
    if (!strcmp(name, "vkEnumerateInstanceLayerProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (!strcmp(name, "vkGetSwapchainGrallocUsageANDROID"))
        return (PFN_vkVoidFunction)vkGetSwapchainGrallocUsageANDROID;
    if (!strcmp(name, "vkGetSwapchainGrallocUsage2ANDROID"))
        return (PFN_vkVoidFunction)vkGetSwapchainGrallocUsage2ANDROID;
    if (!strcmp(name, "vkGetSwapchainGrallocUsage3ANDROID"))
        return (PFN_vkVoidFunction)vkGetSwapchainGrallocUsage3ANDROID;
    if (!strcmp(name, "vkGetSwapchainGrallocUsage4ANDROID"))
        return (PFN_vkVoidFunction)vkGetSwapchainGrallocUsage4ANDROID;
    if (!strcmp(name, "vk_icdGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr"))
        return (PFN_vkVoidFunction)vk_icdGetPhysicalDeviceProcAddr;
    // The loader asks the driver for these and installs the answer as the
    // app-facing function. They must resolve inside the guest: a shim would
    // forward to the host loader, which knows neither this module's handle
    // wrappers nor the Android-private commands (vkQueueSignalReleaseImageANDROID
    // came back NULL that way, and Unity tore the device down).
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    // VK_ANDROID_native_buffer plus the create/destroy wrappers the bridge
    // needs are not in vk.xml, so they are module symbols, not thunk rows.
    PFN_vkVoidFunction native = vulkan_native_buffer_symbol(name);
    if (native) return native;
    // Commands that create, destroy or carry dispatchable handles need more
    // than the generated shim's argument swap.
    return vulkan_handles_symbol(name);
}

// What serves `name`: this module's own entry point, else the generated shim, which replaces the dispatchable objects this
// module handed the loader with the host handles they wrap before the DisplayThunk marshals the call. NULL when neither
// exists; `*host_name` is set for a shim. An alias (vkQueueSubmit2KHR) is its core command here as well: a shim for it
// would hand the host this module's objects.
static PFN_vkVoidFunction entry_point(const char *name, const char **host_name) {
    *host_name = NULL;
    PFN_vkVoidFunction local = module_symbol(name);
    if (local) return local;
    const char *target = name;
    void *shim = bf_vk_shim(name, &target);
    if (shim && strcmp(target, name) && (local = module_symbol(target))) return local;
    if (!shim || !bifrost_host_vk(target)) {
        note_missing(name);
        return NULL;
    }
    *host_name = target;
    return (PFN_vkVoidFunction)shim;
}

// App-facing instance lookup: same answers as the ICD entry point, resolved in
// guest space (see the note in module_symbol).
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
        VkInstance instance, const char *name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}

// App-facing device lookup. A command the host device does not have is NULL, as on any driver: apps choose their path by
// that. The commands of this module are private to it or in every device.
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
        VkDevice device, const char *name) {
    const char *host_name;
    PFN_vkVoidFunction function = entry_point(name, &host_name);
    PFN_vkGetDeviceProcAddr host_lookup = HOST(vkGetDeviceProcAddr);
    if (function && host_name && device && host_lookup &&
        !host_lookup(HOST_HANDLE(VkDevice, device), host_name))
        return NULL;
    return function;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(
        VkInstance instance, const char *name) {
    (void)instance;
    const char *host_name;
    return entry_point(name, &host_name);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(
        VkInstance instance, const char *name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(
        uint32_t *supported_version) {
    if (!supported_version) return VK_ERROR_INCOMPATIBLE_DRIVER;
    const uint32_t loader = *supported_version;
    // v4 adds vk_icdGetPhysicalDeviceProcAddr, which this module provides. v5
    // would add vk_icdEnumerateAdapterPhysicalDevices, which it does not, so
    // advertise 4 and let the loader use the generic physical-device path.
    if (loader >= 4) *supported_version = 4;
    else if (loader >= 3) *supported_version = 3;
    else return VK_ERROR_INCOMPATIBLE_DRIVER;
    return VK_SUCCESS;
}

static hwvulkan_device_t module_device;

static int module_open(const struct hw_module_t *module, const char *id,
                       struct hw_device_t **device) {
    (void)id;
    if (!device) return -22 /* -EINVAL */;
    module_device.common.tag = HARDWARE_DEVICE_TAG;
    module_device.common.version = 0x00000100;  // HARDWARE_DEVICE_API_VERSION_2(0,1,0)
    module_device.common.module = (struct hw_module_t *)module;
    module_device.common.close = NULL;
    module_device.EnumerateInstanceExtensionProperties =
        vkEnumerateInstanceExtensionProperties;
    module_device.CreateInstance = vkCreateInstance;
    module_device.GetInstanceProcAddr = vk_icdGetInstanceProcAddr;
    module_device.EnumerateInstanceVersion = vkEnumerateInstanceVersion;
    *device = &module_device.common;
    return 0;
}

static struct hw_module_methods_t module_methods = { module_open };

EXPORT struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = HWVULKAN_HARDWARE_MODULE_ID,
    .name = "bifrost Vulkan HAL",
    .author = "bifrost-emu",
    .methods = &module_methods,
    .dso = NULL,
};
