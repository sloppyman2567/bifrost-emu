// VulkanHostFunctions.cpp — which host function a guest Vulkan command reaches.
//
// A 1.0 command goes to the entry the host loader exports. Everything else is asked for: an extension's command exists only
// through vkGetDeviceProcAddr (or vkGetInstanceProcAddr for instance and physical device commands), and a core command newer
// than the device's instance may have no entry under its core name.
//
// Rules this file keeps:
//   * "Newer" is measured against the instance the device was created from, not the latest vkCreateInstance: a probe
//     instance asking for 1.3 must not make a device of a 1.1 instance call vkCreateRenderPass2 by its core name (a null
//     loader slot, pc=0). A device whose instance is not known uses the latest create's version.
//   * An instance created for Vulkan 1.1 may still use vkCreateRenderPass2: it enables VK_KHR_create_renderpass2 and calls
//     vkCreateRenderPass2KHR, which Android's loader and vkGet*ProcAddr here turn into the core command. The call then goes
//     to the extension's entry, vkGetDeviceProcAddr(device, "vkCreateRenderPass2KHR"), when the device enabled it.
//   * The version bound is a prediction; the driver's own answer decides last. A command it has no entry for is refused,
//     so a miss of the prediction is an error code, not a dead game.
//   * Without a route a newer VkDevice command is refused; a command-buffer or queue command keeps its core entry when
//     the driver has one.
//   * A call's device is its first argument, or the device a command buffer was allocated from or a queue was fetched
//     from. Each device remembers the answer per command.
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
namespace arm64emu {
using thunk::VkCommandInfo;
using thunk::VkObject;
namespace {
void* const kNoFunction = reinterpret_cast<void*>(1);  // VulkanDevice::functions: asked, there is none

using GetProcAddr = void* (*)(uint64_t, const char*);
GetProcAddr loader_function(void* library, const char* name) {
    return reinterpret_cast<GetProcAddr>(library ? dlsym(library, name) : nullptr);
}

// Calls fn(alias) for every other name of `command` until it returns true.
template <typename Fn> void for_each_alias(const char* command, Fn fn) {
    for (size_t i = thunk::vk_lower_bound(thunk::kVkAliases, &thunk::VkAlias::command, command);
         i < thunk::kVkAliasCount && !std::strcmp(thunk::kVkAliases[i].command, command); i++)
        if (fn(thunk::kVkAliases[i])) return;
}
}  // namespace

void DisplayThunkImpl::vk_instance_created(uint64_t instance, uint32_t version) {
    if (!instance) return;
    std::lock_guard<std::mutex> g(vk_objects_mu);
    vk_instance_versions_[instance] = version;
}

void DisplayThunkImpl::vk_physical_devices_noted(uint64_t instance, const uint64_t* devices, uint32_t count) {
    std::lock_guard<std::mutex> g(vk_objects_mu);
    for (uint32_t i = 0; i < count; ++i)
        if (devices[i]) vk_physical_owner_[devices[i]] = instance;  // a reused handle takes its new instance
}

void DisplayThunkImpl::vk_instance_released(uint64_t instance) {
    std::lock_guard<std::mutex> g(vk_objects_mu);
    vk_instance_versions_.erase(instance);
    for (auto it = vk_physical_owner_.begin(); it != vk_physical_owner_.end();)
        it = it->second == instance ? vk_physical_owner_.erase(it) : std::next(it);
}

void DisplayThunkImpl::vk_device_created(uint64_t handle, uint64_t physical_device, const VkDeviceCreateInfo& info) {
    auto device = std::make_unique<VulkanDevice>();
    device->handle = handle;
    device->physical = physical_device;
    for (uint32_t i = 0; i < info.enabledExtensionCount; ++i)
        if (info.ppEnabledExtensionNames[i]) device->extensions.insert(info.ppEnabledExtensionNames[i]);
    std::lock_guard<std::mutex> g(vk_objects_mu);
    device->version = vk_instance_api_version_;
    auto owner = vk_physical_owner_.find(physical_device);
    if (owner != vk_physical_owner_.end()) {
        device->instance = owner->second;
        auto version = vk_instance_versions_.find(owner->second);
        if (version != vk_instance_versions_.end()) device->version = version->second;
    }
    if (sys_dbg().thunk_trace)
        fprintf(stderr, "[vulkan] device 0x%llx of a Vulkan %u.%u instance, %zu extensions\n",
                static_cast<unsigned long long>(handle), device->version >> 8, device->version & 0xFFu,
                device->extensions.size());
    const auto value = reinterpret_cast<uint64_t>(device.get());
    vk_devices_[handle] = std::move(device);
    vk_device_handles_.set(&handle, 1, value);
}

void DisplayThunkImpl::vk_device_released(uint64_t handle) {
    std::lock_guard<std::mutex> g(vk_objects_mu);
    auto it = vk_devices_.find(handle);
    if (it == vk_devices_.end()) return;
    const auto value = reinterpret_cast<uint64_t>(it->second.get());
    vk_device_handles_.erase(&handle, 1);
    vk_command_buffers_.erase_value(value);
    vk_queues_.erase_value(value);
    vk_devices_.erase(it);
}

VulkanDevice* DisplayThunkImpl::vk_device_of(VkObject kind, uint64_t object) const {
    const VulkanHandleMap* map = kind == VkObject::Device          ? &vk_device_handles_
                                 : kind == VkObject::Queue         ? &vk_queues_
                                 : kind == VkObject::CommandBuffer ? &vk_command_buffers_
                                                                   : nullptr;
    uint64_t device = 0;
    return map && map->find(object, &device) ? reinterpret_cast<VulkanDevice*>(device) : nullptr;
}

void* DisplayThunkImpl::vk_ask_device(const SymbolEntry& entry, const VulkanDevice& device) const {
    const VkCommandInfo& info = *entry.vk;
    const GetProcAddr proc = loader_function(vk_lib_, "vkGetDeviceProcAddr");
    if (!proc) return entry.host_fn;
    void* const own = proc(device.handle, info.name);
    const bool newer = info.core > device.version;
    // The loader's own entry when it has one: it also prepares the queues and command buffers it returns.
    void* const core = own && entry.host_fn ? entry.host_fn : own;
    if (core && !newer) return core;
    void* found = nullptr;
    for_each_alias(info.name, [&](const thunk::VkAlias& alias) {
        if (newer && !device.extensions.count(alias.extension)) return false;
        found = proc(device.handle, alias.alias);
        return found != nullptr;
    });
    if (found) return found;
    return newer && info.object != VkObject::Device ? core : nullptr;
}

void* DisplayThunkImpl::vk_ask_instance(const char* command, uint64_t instance, bool aliases) const {
    const GetProcAddr proc = loader_function(vk_lib_, "vkGetInstanceProcAddr");
    if (!proc) return nullptr;
    void* found = proc(instance, command);
    if (!found && aliases)
        for_each_alias(command, [&](const thunk::VkAlias& alias) {
            found = proc(instance, alias.alias);
            return found != nullptr;
        });
    return found;
}

void* DisplayThunkImpl::vk_host_function(const SymbolEntry& entry, uint64_t object, VulkanDevice* device) {
    const VkCommandInfo& info = *entry.vk;
    if (info.core == 0x0100 && entry.host_fn) return entry.host_fn;
    if (info.object == VkObject::None || info.object == VkObject::Instance || info.object == VkObject::PhysicalDevice) {
        if (entry.host_fn) return entry.host_fn;
        uint64_t instance = object;
        if (info.object == VkObject::PhysicalDevice) {
            std::lock_guard<std::mutex> g(vk_objects_mu);
            auto owner = vk_physical_owner_.find(object);
            instance = owner != vk_physical_owner_.end() ? owner->second
                       : vk_instance_versions_.size() == 1 ? vk_instance_versions_.begin()->first : 0;
        }
        return instance ? vk_ask_instance(info.name, instance) : nullptr;
    }
    if (!device) device = vk_device_of(info.object, object);
    if (!device)  // a handle not made through the thunk: only the version can say
        return info.core > vk_instance_api_version_ && info.object == VkObject::Device ? nullptr : entry.host_fn;
    std::atomic<void*>& slot = device->functions[static_cast<size_t>(thunk::vk_cmd(info))];
    void* fn = slot.load(std::memory_order_acquire);
    if (!fn) {
        fn = vk_ask_device(entry, *device);
        if (!fn) {
            fn = kNoFunction;
            if (sys_dbg().thunk_trace)
                fprintf(stderr, "[vulkan] %s: the device (Vulkan %u.%u) has no such command\n", info.name,
                        device->version >> 8, device->version & 0xFFu);
        }
        slot.store(fn, std::memory_order_release);
    }
    return fn == kNoFunction ? nullptr : fn;
}
}  // namespace arm64emu
