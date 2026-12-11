// Extension routes for Vulkan core commands newer than the guest instance.
//
// An instance created for Vulkan 1.1 may still use vkCreateRenderPass2: it
// enables VK_KHR_create_renderpass2 on the device and calls
// vkCreateRenderPass2KHR. Android's loader resolves that alias to the host's
// core symbol, so the thunk sees vkCreateRenderPass2, a name the app may not
// call on that instance: vkGetDeviceProcAddr may answer NULL for a core
// command beyond the instance apiVersion, and a pointer it does return must
// not be called (Vulkan spec, vkGetDeviceProcAddr, note 2). The command of an
// enabled extension is always answered, so the alias is the legal route.
//
// Rules this file keeps:
//   * "Newer" is measured against the instance the device was created from, not the
//     latest vkCreateInstance: a probe instance asking for 1.3 must not make a device
//     of a 1.1 instance call vkCreateRenderPass2 by its core name (a null loader slot,
//     pc=0). A device whose instance is not known uses the latest create's version.
//   * Each device keeps, for every newer core command one of its enabled
//     extensions adds, the host entry by the alias name, resolved once at
//     vkCreateDevice through the host vkGetDeviceProcAddr.
//   * A call's device is its first argument, or the device a command buffer
//     was allocated from or a queue was fetched from (vk_route_owner_).
//   * Without a route a VkDevice command is refused, as it always was; a
//     command-buffer or queue command keeps its core entry (never gated).
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
namespace arm64emu {
namespace {
// VkDeviceCreateInfo field offsets (LP64).
constexpr size_t kInfoExtCount = 48, kInfoExtNames = 56;
using GetDeviceProcAddr = void* (*)(uint64_t, const char*);

uint32_t encoded_core_version(const char* command, bool* device_command) {
    uint8_t major = 0, minor = 0;
    bool device = false;
    if (!thunk::vk_core_version(command, &major, &minor, &device)) return 0;
    if (device_command) *device_command = device;
    return (static_cast<uint32_t>(major) << 8) | minor;
}
} // namespace

void DisplayThunkImpl::vk_routes_register(uint64_t device, uint64_t physical_device, const uint8_t* info) {
    if (!device) return;
    uint32_t have;
    {
        std::lock_guard<std::mutex> g(vk_routes_mu);
        have = vk_instance_api_version_;
        auto owner = vk_physical_owner_.find(physical_device);
        if (owner != vk_physical_owner_.end()) {
            auto version = vk_instance_versions_.find(owner->second);
            if (version != vk_instance_versions_.end()) have = version->second;
        }
        vk_device_versions_[device] = have;
    }
    auto proc = reinterpret_cast<GetDeviceProcAddr>(vk_lib_ ? dlsym(vk_lib_, "vkGetDeviceProcAddr") : nullptr);
    if (!info || !proc) return;
    uint32_t count;
    const char* const* names;
    std::memcpy(&count, info + kInfoExtCount, sizeof(count));
    std::memcpy(&names, info + kInfoExtNames, sizeof(names));
    auto enabled = [&](const char* extension) {
        for (uint32_t i = 0; i < count && names; ++i)
            if (names[i] && !std::strcmp(names[i], extension)) return true;
        return false;
    };
    std::unordered_map<std::string, void*> routes;
    for (size_t i = 0; i < thunk::kVkExtensionAliasCount; ++i) {
        const thunk::VkExtensionAlias& row = thunk::kVkExtensionAliases[i];
        if (encoded_core_version(row.command, nullptr) <= have || routes.count(row.command) ||
            !enabled(row.extension))
            continue;
        if (void* fn = proc(device, row.alias)) routes.emplace(row.command, fn);
    }
    if (dbg().thunk_trace)
        fprintf(stderr, "[vk-route] device 0x%llx (instance Vulkan %u.%u): %zu newer core commands through enabled extensions\n",
                static_cast<unsigned long long>(device), have >> 8, have & 0xFFu, routes.size());
    std::lock_guard<std::mutex> g(vk_routes_mu);
    if (routes.empty())
        vk_routes_.erase(device);
    else
        vk_routes_[device] = std::move(routes);
}

void DisplayThunkImpl::vk_instance_created(uint64_t instance, uint32_t version) {
    if (!instance) return;
    std::lock_guard<std::mutex> g(vk_routes_mu);
    vk_instance_versions_[instance] = version;
}

void DisplayThunkImpl::vk_physical_devices_noted(uint64_t instance, const uint64_t* devices, uint32_t count) {
    std::lock_guard<std::mutex> g(vk_routes_mu);
    for (uint32_t i = 0; i < count; ++i)
        if (devices[i]) vk_physical_owner_[devices[i]] = instance;  // a reused handle takes its new instance
}

void DisplayThunkImpl::vk_instance_released(uint64_t instance) {
    std::lock_guard<std::mutex> g(vk_routes_mu);
    vk_instance_versions_.erase(instance);
    for (auto it = vk_physical_owner_.begin(); it != vk_physical_owner_.end();)
        it = it->second == instance ? vk_physical_owner_.erase(it) : std::next(it);
}

void DisplayThunkImpl::vk_routes_release(uint64_t device) {
    std::lock_guard<std::mutex> g(vk_routes_mu);
    vk_routes_.erase(device);
    vk_device_versions_.erase(device);
    for (auto it = vk_route_owner_.begin(); it != vk_route_owner_.end();)
        it = it->second == device ? vk_route_owner_.erase(it) : std::next(it);
}

void DisplayThunkImpl::vk_routes_note_owned(uint64_t device, const uint64_t* objects, uint32_t count) {
    std::lock_guard<std::mutex> g(vk_routes_mu);
    for (uint32_t i = 0; i < count; ++i)
        if (objects[i]) vk_route_owner_[objects[i]] = device;  // a reused handle takes its new device
}

void DisplayThunkImpl::vk_routes_forget_owned(const uint64_t* objects, uint32_t count) {
    std::lock_guard<std::mutex> g(vk_routes_mu);
    for (uint32_t i = 0; i < count; ++i) vk_route_owner_.erase(objects[i]);
}

bool DisplayThunkImpl::vk_version_allows(const std::string& command, uint64_t object, void** host_fn,
                                         bool trace) {
    bool device_command = false;
    const uint32_t need = encoded_core_version(command.c_str(), &device_command);
    if (need <= 0x0100u) return true;  // Vulkan 1.0: nothing to bound
    // The device the call is for (a command buffer or queue belongs to one) and the version it was created under.
    uint64_t device = object;
    uint32_t have;
    {
        std::lock_guard<std::mutex> g(vk_routes_mu);
        auto owner = vk_route_owner_.find(object);
        if (owner != vk_route_owner_.end()) device = owner->second;
        auto version = vk_device_versions_.find(device);
        have = version != vk_device_versions_.end() ? version->second : vk_instance_api_version_;
    }
    if (need <= have) return true;
    const size_t first = thunk::vk_extension_alias_first(command.c_str());
    if (first < thunk::kVkExtensionAliasCount) {
        std::lock_guard<std::mutex> g(vk_routes_mu);
        auto routes = vk_routes_.find(device);
        if (routes != vk_routes_.end()) {
            auto route = routes->second.find(command);
            if (route != routes->second.end()) {
                *host_fn = route->second;
                return true;
            }
        }
    }
    if (!device_command) return true;
    if (trace)
        fprintf(stderr, "[display-thunk] %s needs Vulkan %u.%u, instance is %u.%u and no enabled "
                "extension adds it — rejected (VK_ERROR_FEATURE_NOT_PRESENT)\n",
                command.c_str(), need >> 8, need & 0xFFu, have >> 8, have & 0xFFu);
    return false;
}

} // namespace arm64emu
