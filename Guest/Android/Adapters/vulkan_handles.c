// The command entry points that cannot be a generated shim: they create or
// destroy dispatchable objects, carry them inside an array or a struct, or use a queue the swapchain bridge also uses.
//
// Everything else (see the generated shims in build-android-adapters.py) is a
// straight forward to the host loader with its dispatchable arguments replaced by the host handles.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "vulkan_dispatchable.h"
#include "vulkan_native_buffer.h"

#define EXPORT __attribute__((visibility("default")))

EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(
        VkInstance instance, const VkAllocationCallbacks *allocator) {
    PFN_vkDestroyInstance destroy = HOST(vkDestroyInstance);
    const uint64_t host = bf_vk_unwrap(instance);
    if (!host) return;
    if (destroy) destroy((VkInstance)(uintptr_t)host, allocator);
    bf_vk_drop_shared(host);
    bf_vk_drop((void *)instance);
}

// False when the guest is out of memory: that fails the whole call rather than handing the loader a handle it cannot
// dispatch.
static int wrap_physical_devices(VkPhysicalDevice *devices, uint32_t count, VkInstance instance) {
    for (uint32_t i = 0; i < count; ++i) {
        devices[i] = (VkPhysicalDevice)bf_vk_shared((uint64_t)(uintptr_t)devices[i], bf_vk_unwrap(instance));
        if (!devices[i]) return 0;
    }
    return 1;
}

// Both enumerations fill what fits and answer VK_INCOMPLETE when there is more: those handles need wrapping as well.
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(
        VkInstance instance, uint32_t *count, VkPhysicalDevice *devices) {
    PFN_vkEnumeratePhysicalDevices enumerate = HOST(vkEnumeratePhysicalDevices);
    if (!enumerate) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = enumerate(HOST_HANDLE(VkInstance, instance), count, devices);
    if (result >= 0 && devices && count && !wrap_physical_devices(devices, *count, instance))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    return result;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDeviceGroups(
        VkInstance instance, uint32_t *count,
        VkPhysicalDeviceGroupProperties *groups) {
    PFN_vkEnumeratePhysicalDeviceGroups enumerate =
        HOST(vkEnumeratePhysicalDeviceGroups);
    if (!enumerate) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkResult result = enumerate(HOST_HANDLE(VkInstance, instance), count, groups);
    if (result < 0 || !groups || !count) return result;
    for (uint32_t i = 0; i < *count; ++i)
        if (!wrap_physical_devices(groups[i].physicalDevices, groups[i].physicalDeviceCount, instance))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
    return result;
}

EXPORT VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(
        VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    PFN_vkGetDeviceQueue get_queue = HOST(vkGetDeviceQueue);
    if (!get_queue || !queue) return;
    VkQueue host = VK_NULL_HANDLE;
    get_queue(HOST_HANDLE(VkDevice, device), family, index, &host);
    *queue = (VkQueue)bf_vk_shared((uint64_t)(uintptr_t)host, bf_vk_unwrap(device));
}

EXPORT VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue2(
        VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue) {
    PFN_vkGetDeviceQueue2 get_queue = HOST(vkGetDeviceQueue2);
    if (!get_queue || !info || !queue) return;
    VkQueue host = VK_NULL_HANDLE;
    get_queue(HOST_HANDLE(VkDevice, device), info, &host);
    *queue = (VkQueue)bf_vk_shared((uint64_t)(uintptr_t)host, bf_vk_unwrap(device));
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(
        VkDevice device, const VkCommandBufferAllocateInfo *info,
        VkCommandBuffer *buffers) {
    PFN_vkAllocateCommandBuffers allocate = HOST(vkAllocateCommandBuffers);
    if (!allocate) return VK_ERROR_INITIALIZATION_FAILED;
    const VkDevice host_device = HOST_HANDLE(VkDevice, device);
    VkResult result = allocate(host_device, info, buffers);
    if (result != VK_SUCCESS || !info || !buffers) return result;
    for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
        void *object = bf_vk_wrap((uint64_t)(uintptr_t)buffers[i]);
        if (!object) {
            PFN_vkFreeCommandBuffers free_buffers = HOST(vkFreeCommandBuffers);
            for (uint32_t j = 0; j < i; ++j) {  // back to host handles, which the free takes
                object = (void *)buffers[j];
                buffers[j] = HOST_HANDLE(VkCommandBuffer, object);
                bf_vk_drop(object);
            }
            if (free_buffers)
                free_buffers(host_device, info->commandPool, info->commandBufferCount,
                             buffers);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        buffers[i] = (VkCommandBuffer)object;
    }
    return VK_SUCCESS;
}

EXPORT VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(
        VkDevice device, VkCommandPool pool, uint32_t count,
        const VkCommandBuffer *buffers) {
    PFN_vkFreeCommandBuffers free_buffers = HOST(vkFreeCommandBuffers);
    if (!free_buffers || !buffers || !count) return;
    VkCommandBuffer *host = (VkCommandBuffer *)__builtin_alloca(
        sizeof(VkCommandBuffer) * count);
    for (uint32_t i = 0; i < count; ++i)
        host[i] = HOST_HANDLE(VkCommandBuffer, buffers[i]);
    free_buffers(HOST_HANDLE(VkDevice, device), pool, count, host);
    for (uint32_t i = 0; i < count; ++i) bf_vk_drop((void *)buffers[i]);
}

// Command buffers travel inside submit structs, so the shim's first-argument
// swap is not enough: the arrays have to be translated as well. Everything
// else in the struct is passed through untouched.
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(
        VkQueue queue, uint32_t submit_count, const VkSubmitInfo *submits,
        VkFence fence) {
    PFN_vkQueueSubmit submit = HOST(vkQueueSubmit);
    if (!submit) return VK_ERROR_INITIALIZATION_FAILED;
    const VkSubmitInfo *translated = submits;
    if (submits && submit_count) {
        VkSubmitInfo *copy = (VkSubmitInfo *)__builtin_alloca(
            sizeof(VkSubmitInfo) * submit_count);
        for (uint32_t i = 0; i < submit_count; ++i) {
            copy[i] = submits[i];
            const uint32_t count = submits[i].commandBufferCount;
            if (!count || !submits[i].pCommandBuffers) continue;
            VkCommandBuffer *commands = (VkCommandBuffer *)__builtin_alloca(
                sizeof(VkCommandBuffer) * count);
            for (uint32_t j = 0; j < count; ++j)
                commands[j] = HOST_HANDLE(VkCommandBuffer,
                                          submits[i].pCommandBuffers[j]);
            copy[i].pCommandBuffers = commands;
        }
        translated = copy;
    }
    bf_vk_lock_queue(queue);
    const VkResult result = submit(HOST_HANDLE(VkQueue, queue), submit_count, translated, fence);
    bf_vk_unlock_queue(queue);
    return result;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit2(
        VkQueue queue, uint32_t submit_count, const VkSubmitInfo2 *submits,
        VkFence fence) {
    PFN_vkQueueSubmit2 submit = HOST(vkQueueSubmit2);
    if (!submit) return VK_ERROR_INITIALIZATION_FAILED;
    const VkSubmitInfo2 *translated = submits;
    if (submits && submit_count) {
        VkSubmitInfo2 *copy = (VkSubmitInfo2 *)__builtin_alloca(
            sizeof(VkSubmitInfo2) * submit_count);
        for (uint32_t i = 0; i < submit_count; ++i) {
            copy[i] = submits[i];
            const uint32_t count = submits[i].commandBufferInfoCount;
            if (!count || !submits[i].pCommandBufferInfos) continue;
            VkCommandBufferSubmitInfo *infos = (VkCommandBufferSubmitInfo *)
                __builtin_alloca(sizeof(VkCommandBufferSubmitInfo) * count);
            for (uint32_t j = 0; j < count; ++j) {
                infos[j] = submits[i].pCommandBufferInfos[j];
                infos[j].commandBuffer = HOST_HANDLE(
                    VkCommandBuffer, submits[i].pCommandBufferInfos[j].commandBuffer);
            }
            copy[i].pCommandBufferInfos = infos;
        }
        translated = copy;
    }
    bf_vk_lock_queue(queue);
    const VkResult result = submit(HOST_HANDLE(VkQueue, queue), submit_count, translated, fence);
    bf_vk_unlock_queue(queue);
    return result;
}

EXPORT VKAPI_ATTR void VKAPI_CALL vkCmdExecuteCommands(
        VkCommandBuffer command_buffer, uint32_t count,
        const VkCommandBuffer *buffers) {
    PFN_vkCmdExecuteCommands execute = HOST(vkCmdExecuteCommands);
    if (!execute) return;
    const VkCommandBuffer *translated = buffers;
    if (buffers && count) {
        VkCommandBuffer *copy = (VkCommandBuffer *)__builtin_alloca(
            sizeof(VkCommandBuffer) * count);
        for (uint32_t i = 0; i < count; ++i)
            copy[i] = HOST_HANDLE(VkCommandBuffer, buffers[i]);
        translated = copy;
    }
    execute(HOST_HANDLE(VkCommandBuffer, command_buffer), count, translated);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkQueueBindSparse(
        VkQueue queue, uint32_t count, const VkBindSparseInfo *infos, VkFence fence) {
    PFN_vkQueueBindSparse bind_sparse = HOST(vkQueueBindSparse);
    if (!bind_sparse) return VK_ERROR_INITIALIZATION_FAILED;
    bf_vk_lock_queue(queue);
    const VkResult result = bind_sparse(HOST_HANDLE(VkQueue, queue), count, infos, fence);
    bf_vk_unlock_queue(queue);
    return result;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue) {
    PFN_vkQueueWaitIdle wait = HOST(vkQueueWaitIdle);
    if (!wait) return VK_ERROR_INITIALIZATION_FAILED;
    bf_vk_lock_queue(queue);
    const VkResult result = wait(HOST_HANDLE(VkQueue, queue));
    bf_vk_unlock_queue(queue);
    return result;
}

// ── Objects named by type and 64-bit handle ──────────────────────────────
// Names, tags and private data can belong to a dispatchable object. The driver stores them in the object itself: given
// this module's object it would write into guest memory. VkObjectType and the older VkDebugReportObjectTypeEXT number
// these five the same.
static uint64_t host_object(uint32_t type, uint64_t handle) {
    switch (type) {
    case VK_OBJECT_TYPE_INSTANCE:
    case VK_OBJECT_TYPE_PHYSICAL_DEVICE:
    case VK_OBJECT_TYPE_DEVICE:
    case VK_OBJECT_TYPE_QUEUE:
    case VK_OBJECT_TYPE_COMMAND_BUFFER:
        return bf_vk_unwrap((const void *)(uintptr_t)handle);
    default:
        return handle;
    }
}

#define FORWARD_OBJECT_INFO(name, info_type, object_type, object) \
    EXPORT VKAPI_ATTR VkResult VKAPI_CALL name(VkDevice device, const info_type *info) { \
        PFN_##name forward = HOST(name); \
        if (!forward || !info) return VK_ERROR_INITIALIZATION_FAILED; \
        info_type host = *info; \
        host.object = host_object(host.object_type, host.object); \
        return forward(HOST_HANDLE(VkDevice, device), &host); \
    }
FORWARD_OBJECT_INFO(vkSetDebugUtilsObjectNameEXT, VkDebugUtilsObjectNameInfoEXT, objectType, objectHandle)
FORWARD_OBJECT_INFO(vkSetDebugUtilsObjectTagEXT, VkDebugUtilsObjectTagInfoEXT, objectType, objectHandle)
FORWARD_OBJECT_INFO(vkDebugMarkerSetObjectNameEXT, VkDebugMarkerObjectNameInfoEXT, objectType, object)
FORWARD_OBJECT_INFO(vkDebugMarkerSetObjectTagEXT, VkDebugMarkerObjectTagInfoEXT, objectType, object)

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkSetPrivateData(
        VkDevice device, VkObjectType type, uint64_t object, VkPrivateDataSlot slot, uint64_t data) {
    PFN_vkSetPrivateData set = HOST(vkSetPrivateData);
    if (!set) return VK_ERROR_FEATURE_NOT_PRESENT;
    return set(HOST_HANDLE(VkDevice, device), type, host_object(type, object), slot, data);
}

EXPORT VKAPI_ATTR void VKAPI_CALL vkGetPrivateData(
        VkDevice device, VkObjectType type, uint64_t object, VkPrivateDataSlot slot, uint64_t *data) {
    PFN_vkGetPrivateData get = HOST(vkGetPrivateData);
    if (get) get(HOST_HANDLE(VkDevice, device), type, host_object(type, object), slot, data);
}

PFN_vkVoidFunction vulkan_handles_symbol(const char *name) {
#define ENTRY(command) {#command, (PFN_vkVoidFunction)command}
    static const struct { const char *name; PFN_vkVoidFunction function; } entries[] = {
        ENTRY(vkDestroyInstance), ENTRY(vkEnumeratePhysicalDevices), ENTRY(vkEnumeratePhysicalDeviceGroups),
        ENTRY(vkGetDeviceQueue), ENTRY(vkGetDeviceQueue2), ENTRY(vkAllocateCommandBuffers), ENTRY(vkFreeCommandBuffers),
        ENTRY(vkQueueSubmit), ENTRY(vkQueueSubmit2), ENTRY(vkQueueBindSparse), ENTRY(vkQueueWaitIdle),
        ENTRY(vkCmdExecuteCommands), ENTRY(vkSetDebugUtilsObjectNameEXT), ENTRY(vkSetDebugUtilsObjectTagEXT),
        ENTRY(vkDebugMarkerSetObjectNameEXT), ENTRY(vkDebugMarkerSetObjectTagEXT), ENTRY(vkSetPrivateData),
        ENTRY(vkGetPrivateData),
    };
#undef ENTRY
    for (size_t i = 0; name && i < sizeof entries / sizeof entries[0]; ++i)
        if (!strcmp(entries[i].name, name)) return entries[i].function;
    return NULL;
}
