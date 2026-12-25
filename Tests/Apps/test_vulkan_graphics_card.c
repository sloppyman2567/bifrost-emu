/* test_vulkan_graphics_card.c — the cards a Vulkan guest finds with BIFROST_GRAPHICS_CARD (test_graphics_card.sh).
 *
 * Prints one line: the devices listed, the kinds in order, and what the short and the group queries say.
 * Headless. Exit 0 = the queries agree, 1 = they do not, 77 = no Vulkan 1.1 driver.
 */
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

static void* load_lib(const char* path) { return (void*)syscall(0x1002, path, 1L); }
static void* load_sym(void* lib, const char* name) { return (void*)syscall(0x1003, lib, name); }

int main(void) {
    void* vk = load_lib("libvulkan.so.1");
    PFN_vkCreateInstance vkCreateInstance = vk ? (PFN_vkCreateInstance)load_sym(vk, "vkCreateInstance") : NULL;
    PFN_vkGetInstanceProcAddr gipa = vk ? (PFN_vkGetInstanceProcAddr)load_sym(vk, "vkGetInstanceProcAddr") : NULL;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    if (!gipa || !vkCreateInstance || vkCreateInstance(&info, NULL, &instance) != VK_SUCCESS) { printf("SKIP: no Vulkan driver\n"); return 77; }
    PFN_vkEnumeratePhysicalDevices list = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkEnumeratePhysicalDeviceGroups groups = (PFN_vkEnumeratePhysicalDeviceGroups)gipa(instance, "vkEnumeratePhysicalDeviceGroups");
    PFN_vkGetPhysicalDeviceProperties get = (PFN_vkGetPhysicalDeviceProperties)gipa(instance, "vkGetPhysicalDeviceProperties");
    uint32_t count = 0, room = 8, none = 0, group_count = 0, group_room = 8, in_groups = 0;
    VkPhysicalDevice cards[8];
    if (list(instance, &count, NULL) != VK_SUCCESS || !count) { printf("SKIP: no Vulkan device\n"); return 77; }
    int good = list(instance, &room, cards) == VK_SUCCESS && room == count;
    good &= list(instance, &none, cards + 7) == VK_INCOMPLETE && none == 0;     /* no room: nothing written, and it says so */
    VkPhysicalDeviceGroupProperties found[8];
    for (int i = 0; i < 8; i++) found[i] = (VkPhysicalDeviceGroupProperties){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES};
    good &= groups(instance, &group_count, NULL) == VK_SUCCESS && groups(instance, &group_room, found) == VK_SUCCESS && group_room == group_count;
    printf("cards:");
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties card;
        get(cards[i], &card);
        printf(" %s", card.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "dedicated"
                    : card.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated" : "other");
        for (uint32_t g = 0; g < group_count; g++)
            for (uint32_t m = 0; m < found[g].physicalDeviceCount; m++) in_groups += found[g].physicalDevices[m] == cards[i];
    }
    /* A device can be made from what was listed. */
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo wanted = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
    VkDevice device = VK_NULL_HANDLE;
    good &= in_groups == count && ((PFN_vkCreateDevice)gipa(instance, "vkCreateDevice"))(cards[0], &wanted, NULL, &device) == VK_SUCCESS;
    if (device) ((PFN_vkDestroyDevice)gipa(instance, "vkDestroyDevice"))(device, NULL);
    ((PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance"))(instance, NULL);
    printf("\n%s\n", good ? "the queries agree" : "FAIL: the queries disagree");
    return !good;
}
