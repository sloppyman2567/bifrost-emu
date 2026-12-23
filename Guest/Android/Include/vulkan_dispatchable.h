// Guest-side dispatchable objects for the Vulkan HAL module.
//
// Android's libvulkan loader owns the first word of every dispatchable object a
// driver returns: it validates ICD_LOADER_MAGIC there and then stores its own
// dispatch table in it (loader_set_dispatch). A host Vulkan handle cannot serve
// as that object, because the guest cannot read or write host memory — handing
// one over made the loader fault on an unmapped host page.
//
// So every handle this module returns is a two-word guest object:
//
//   [0] loader dispatch slot (starts as BF_VK_ICD_LOADER_MAGIC)
//   [1] the host handle the DisplayThunk calls take
//
// Physical devices and queues are fetched, not created: the same host handle gives the same object every time, until the
// instance or device they came from is destroyed.
//
// Commands with a dispatchable argument are handled by generated shims
// (Tools/Android/build-android-adapters.py) that swap the object for word 1
// before the thunk marshals the call. The functions here cover the commands
// that create, destroy or carry handles, where a shim cannot decide alone.
#pragma once

#include <stdint.h>
#include <vulkan/vulkan_core.h>

// vk_icd.h: ICD_LOADER_MAGIC. The loader replaces it with its dispatch table.
#define BF_VK_ICD_LOADER_MAGIC 0x01CDC0DEull

void *bf_vk_wrap(uint64_t host_handle);
uint64_t bf_vk_unwrap(const void *object);
void bf_vk_drop(void *object);

// The object of a physical device or queue; `owner` is the host handle of its instance or device. NULL for a null handle
// or when memory is out.
void *bf_vk_shared(uint64_t host_handle, uint64_t owner);
void bf_vk_drop_shared(uint64_t owner);

// Vulkan leaves it to the app to use a queue from one thread at a time. The swapchain bridge submits to the app's queue
// from vkAcquireImageANDROID, which the app may call from any thread, so every use of a queue here takes its lock.
void bf_vk_lock_queue(VkQueue queue);
void bf_vk_unlock_queue(VkQueue queue);

// A dispatchable object's host handle, typed for the host call.
#define HOST_HANDLE(type, object) ((type)(uintptr_t)bf_vk_unwrap(object))

// Command name -> generated unwrapping shim, or NULL when the registry has no
// such command. `host_name` receives the symbol to resolve in the host loader:
// a KHR alias resolves through its core target, which is the name the Linux
// loader actually exports.
void *bf_vk_shim(const char *name, const char **host_name);

// Never returns. A shim was entered for a name the host loader does not export.
__attribute__((noreturn)) void bf_vk_missing(const char *name);

// Command name -> the handle-creating/destroying entry points of
// vulkan_handles.c, or NULL.
PFN_vkVoidFunction vulkan_handles_symbol(const char *name);
