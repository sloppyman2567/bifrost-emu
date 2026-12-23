// Dispatchable-object storage and the generated-shim registry.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "vulkan_dispatchable.h"

enum { BF_VK_OBJECT_WORDS = 2 };

void *bf_vk_wrap(uint64_t host_handle) {
    uint64_t *object = (uint64_t *)calloc(BF_VK_OBJECT_WORDS, sizeof(uint64_t));
    if (!object) return NULL;
    object[0] = BF_VK_ICD_LOADER_MAGIC;  // the loader overwrites this
    object[1] = host_handle;
    return object;
}

uint64_t bf_vk_unwrap(const void *object) {
    return object ? ((const uint64_t *)object)[1] : 0;
}

void bf_vk_drop(void *object) { free(object); }

// A physical device or queue: the two words every object has, then what this module keeps with it.
struct shared_object {
    uint64_t words[BF_VK_OBJECT_WORDS];
    uint64_t owner;
    pthread_mutex_t queue_lock;
    struct shared_object *next;
};
static struct shared_object *shared_objects;
static pthread_mutex_t shared_mutex = PTHREAD_MUTEX_INITIALIZER;

void *bf_vk_shared(uint64_t host_handle, uint64_t owner) {
    if (!host_handle) return NULL;
    pthread_mutex_lock(&shared_mutex);
    struct shared_object *object = shared_objects;
    while (object && (object->words[1] != host_handle || object->owner != owner)) object = object->next;
    if (!object && (object = (struct shared_object *)calloc(1, sizeof(*object)))) {
        object->words[0] = BF_VK_ICD_LOADER_MAGIC;
        object->words[1] = host_handle;
        object->owner = owner;
        pthread_mutex_init(&object->queue_lock, NULL);
        object->next = shared_objects;
        shared_objects = object;
    }
    pthread_mutex_unlock(&shared_mutex);
    return object;
}

void bf_vk_drop_shared(uint64_t owner) {
    pthread_mutex_lock(&shared_mutex);
    for (struct shared_object **link = &shared_objects; *link;) {
        struct shared_object *object = *link;
        if (object->owner != owner) { link = &object->next; continue; }
        *link = object->next;
        pthread_mutex_destroy(&object->queue_lock);
        free(object);
    }
    pthread_mutex_unlock(&shared_mutex);
}

void bf_vk_lock_queue(VkQueue queue) {
    if (queue) pthread_mutex_lock(&((struct shared_object *)queue)->queue_lock);
}

void bf_vk_unlock_queue(VkQueue queue) {
    if (queue) pthread_mutex_unlock(&((struct shared_object *)queue)->queue_lock);
}

// Emitted by build-android-adapters.py from vk.xml: {loader name, host symbol,
// shim} triples sorted by name, and their number. The two names differ for aliases: the
// loader asks for `vkGetPhysicalDeviceFeatures2KHR`, the host exports only
// `vkGetPhysicalDeviceFeatures2`.
struct bf_vk_shim_entry {
    const char *name;
    const char *host_name;
    void (*function)(void);
};
extern const struct bf_vk_shim_entry bf_vk_shims[];
extern const uint64_t bf_vk_shim_count;

void *bf_vk_shim(const char *name, const char **host_name) {
    if (!name) return NULL;
    uint64_t low = 0, high = bf_vk_shim_count;
    while (low < high) {
        const uint64_t middle = (low + high) / 2;
        const struct bf_vk_shim_entry *entry = &bf_vk_shims[middle];
        const int order = strcmp(name, entry->name);
        if (!order) {
            if (host_name) *host_name = entry->host_name;
            return (void *)entry->function;
        }
        if (order < 0) high = middle;
        else low = middle + 1;
    }
    return NULL;
}

void bf_vk_missing(const char *name) {
    char line[192];
    int length = snprintf(line, sizeof line,
                          "vulkan.bifrost: host loader does not export %s\n",
                          name ? name : "?");
    if (length > 0) {
        if (length > (int)sizeof line - 1) length = (int)sizeof line - 1;
        (void)!write(2, line, (size_t)length);
    }
    _exit(126);
}
