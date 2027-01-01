// Vulkan.cpp — the Vulkan commands whose meaning, not only whose pointers, changes between guest and host: proc-address
// lookups, memory maps, presents, the extension list and the callbacks that must never reach a driver. Everything else is
// VulkanCall.cpp's. vkmarshalgen.HAND_ARMS lists these commands with the reason for each.
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
#include <algorithm>
struct wl_display;
struct wl_surface;
#include <vulkan/vulkan_wayland.h>
namespace arm64emu {
using thunk::VkCmd;
using thunk::VkObject;
namespace {
uint64_t error(VkResult result) { return static_cast<uint32_t>(result); }

// A guest struct by value; zeroes where it cannot be read.
template <typename T> T read_struct(const Memory& mem, uint64_t guest) {
    T value{};
    if (guest) try { mem.read(guest, &value, sizeof(value)); } catch (...) { value = T{}; }
    return value;
}
template <typename T> bool write_value(Memory& mem, uint64_t guest, const T& value) {
    if (!guest) return false;
    try { mem.write(guest, &value, sizeof(value)); } catch (...) { return false; }
    return true;
}

// One range of vkFlush/InvalidateMappedMemoryRanges inside a bounced map: the guest and host addresses, size 0 for none
// (placed maps are the real memory).
struct BouncedRange { uint8_t* guest = nullptr; uint8_t* host = nullptr; uint8_t* baseline = nullptr; uint64_t size = 0; };
BouncedRange bounced_range(DisplayThunkImpl& d, const VkMappedMemoryRange& r) {
    auto it = d.vk_maps_.find(reinterpret_cast<uint64_t>(r.memory));
    if (it == d.vk_maps_.end() || it->second.placed || r.offset < it->second.map_offset) return {};
    DisplayThunkImpl::VkMapped& m = it->second;
    const uint64_t at = r.offset - m.map_offset;
    if (at >= m.map_size) return {};
    const uint64_t size = r.size == VK_WHOLE_SIZE ? m.map_size - at : r.size;
    if (size > m.map_size - at) return {};
    // A bounce that is no longer tracked was handed back and may hold another allocation now.
    if (!d.tracked_room(m.bounce + at, static_cast<size_t>(size))) return {};
    uint8_t* guest = d.mem->guest_to_host_ptr(m.bounce + at);
    if (!guest) return {};
    return {guest, reinterpret_cast<uint8_t*>(m.host_ptr) + at, m.baseline.data() + at, size};
}

void get_proc_addr(DisplayThunkImpl& d, CPU& cpu, bool from_device, bool trace) {
    VkStage stage;
    VkMarshal marshal(*d.mem, stage);
    const char* name = marshal.string(cpu.regs[1]);
    const SymbolEntry* entry = name ? d.vk_symbol(name) : nullptr;
    uint64_t found = 0;
    if (entry) {
        // NULL where the host has nothing, as the loader answers: an app checks the pointer to choose its path. The loader is
        // asked for the guest's own name: 1.3 has vkMapMemory2KHR and no vkMapMemory2.
        const VkObject object = entry->vk->object;
        const bool device_command =
            object == VkObject::Device || object == VkObject::Queue || object == VkObject::CommandBuffer;
        VulkanDevice* device = from_device ? d.vk_device_of(VkObject::Device, cpu.regs[0]) : nullptr;
        bool has;
        if (device && device_command) has = d.vk_host_function(*entry, cpu.regs[0], device) != nullptr;
        else has = entry->host_fn || (cpu.regs[0] && !from_device && d.vk_ask_instance(name, cpu.regs[0], false));
        found = has ? entry->guest_addr : 0;
    }
    if (trace)
        fprintf(stderr, "[vulkan] vkGet%sProcAddr('%s') -> 0x%llx\n", from_device ? "Device" : "Instance",
                name ? name : "(null)", static_cast<unsigned long long>(found));
    cpu.regs[0] = found;
}

void queue_present(DisplayThunkImpl& d, CPU& cpu, PFN_vkQueuePresentKHR present) {
    static const thunk::VkStructDesc& desc = *thunk::vk_find_struct_by_stype(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    VkStage stage;
    VkMarshal marshal(*d.mem, stage);
    const auto* info = static_cast<const VkPresentInfoKHR*>(marshal.structs(cpu.regs[1], desc, 1, false));
    if (!info) { cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY); return; }
    d.vk_sync_push_all();  // the frame may read mapped memory
    const VkResult ret = present(reinterpret_cast<VkQueue>(cpu.regs[0]), info);
    if (sys_dbg().frame_trace)
        fprintf(stderr, "[window-stats] present ret=%d count=%u chain=%llx\n", ret, info->swapchainCount,
                info->swapchainCount ? reinterpret_cast<unsigned long long>(info->pSwapchains[0]) : 0);
    const auto shown = [](VkResult r) { return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR; };
    for (uint32_t i = 0; shown(ret) && i < info->swapchainCount; ++i)
        if (!info->pResults || shown(info->pResults[i]))
            window_stats::vk_present(reinterpret_cast<uint64_t>(info->pSwapchains[i]));
    cpu.regs[0] = error(ret);
}

// Whether a dedicated allocation the application asked for can be an ordinary one: memory it can map, for a buffer or image
// that the driver doesn't require one for. Most ask because the driver, or their allocator, prefers it.
bool can_share_allocation(DisplayThunkImpl& d, uint64_t device_handle, uint32_t memory_type,
                          const VkMemoryDedicatedAllocateInfo& dedicated) {
    VulkanDevice* const device = d.vk_device_of(VkObject::Device, device_handle);
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        dlsym(d.vk_lib_, "vkGetPhysicalDeviceMemoryProperties"));
    if (!device || !properties) return false;
    VkPhysicalDeviceMemoryProperties memory;
    properties(reinterpret_cast<VkPhysicalDevice>(device->physical), &memory);
    if (memory_type >= memory.memoryTypeCount ||
        !(memory.memoryTypes[memory_type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return false;
    VkMemoryDedicatedRequirements needs{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, nullptr, VK_FALSE, VK_TRUE};
    VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &needs, {}};
    const auto host_device = reinterpret_cast<VkDevice>(device_handle);
    const SymbolEntry* entry = d.vk_symbol(dedicated.buffer ? "vkGetBufferMemoryRequirements2" : "vkGetImageMemoryRequirements2");
    void* const fn = entry ? d.vk_host_function(*entry, device_handle, device) : nullptr;
    if (!fn) return false;
    if (dedicated.buffer) {
        const VkBufferMemoryRequirementsInfo2 query{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2, nullptr, dedicated.buffer};
        reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(fn)(host_device, &query, &requirements);
    } else {
        const VkImageMemoryRequirementsInfo2 query{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, dedicated.image};
        reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(fn)(host_device, &query, &requirements);
    }
    return !needs.requiresDedicatedAllocation;
}

void allocate_memory(DisplayThunkImpl& d, CPU& cpu, PFN_vkAllocateMemory allocate, bool trace) {
    VkMemoryAllocateInfo info = read_struct<VkMemoryAllocateInfo>(*d.mem, cpu.regs[1]);
    // Of the chain only what survives the bridge is passed on: a dedicated image or buffer (host handles), the allocate
    // flags (device addresses), priority and capture address. Import and export structs carry guest descriptor numbers,
    // guest pointers or Android handle types; a driver would take a guest descriptor for one of its own.
    VkStage stage;
    VkMarshal marshal(*d.mem, stage, true);
    auto* node = static_cast<VkBaseOutStructure*>(marshal.chain(reinterpret_cast<uint64_t>(info.pNext), false));
    if (!marshal.ok()) { cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY); return; }
    const bool whole_pages = info.allocationSize % Memory::PAGE_SIZE == 0;
    bool dedicated = false;
    VkBaseOutStructure head{};
    VkBaseOutStructure* last = &head;
    for (; node; node = node->pNext) {
        const VkStructureType type = node->sType;
        if (type != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO && type != VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO &&
            type != VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT &&
            type != VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO)
            continue;
        if (type == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
            const auto& asked = *reinterpret_cast<const VkMemoryDedicatedAllocateInfo*>(node);
            if (!asked.buffer && !asked.image) continue;
            if (!whole_pages && can_share_allocation(d, cpu.regs[0], info.memoryTypeIndex, asked)) continue;
            dedicated = true;
        }
        last->pNext = node;
        last = node;
    }
    last->pNext = nullptr;
    info.pNext = head.pNext;
    // Placed maps cover whole pages, so a byte-exact size (a swapchain staging buffer of stride*height*4) would keep the
    // bounce and its copy on every fence wait. Allocating more than the requirements is valid, except that a dedicated
    // allocation must match them exactly: above, one that only prefers to be dedicated became an ordinary one (Honkai: Star
    // Rail ran at 4 FPS with a single such buffer).
    if (!dedicated && !whole_pages)
        info.allocationSize += Memory::PAGE_SIZE - info.allocationSize % Memory::PAGE_SIZE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const VkResult ret = allocate(reinterpret_cast<VkDevice>(cpu.regs[0]), &info, nullptr, &memory);
    if (ret == VK_SUCCESS) {
        write_value(*d.mem, cpu.regs[3], memory);
        std::lock_guard<std::mutex> g(d.vk_maps_mu);
        d.vk_allocs_[reinterpret_cast<uint64_t>(memory)] = {info.allocationSize, cpu.regs[0]};
    }
    if (trace)
        fprintf(stderr, "[vulkan] vkAllocateMemory (%llu bytes) -> %d\n",
                static_cast<unsigned long long>(info.allocationSize), ret);
    cpu.regs[0] = error(ret);
}

// vkFlushMappedMemoryRanges and vkInvalidateMappedMemoryRanges: a bounced range is copied to the host mapping before the
// flush, and back from it after the invalidate. What the guest wrote and did not flush stays: coherent memory may be
// invalidated at any time.
void sync_ranges(DisplayThunkImpl& d, CPU& cpu, void* fn, bool flush) {
    const uint32_t count = static_cast<uint32_t>(cpu.regs[1]);
    if (!count) { cpu.regs[0] = 0; return; }
    std::vector<VkMappedMemoryRange> ranges;
    try {
        if (!d.mem->guest_to_host_ptr(cpu.regs[2], Memory::GUEST_PROT_READ, uint64_t(count) * sizeof(VkMappedMemoryRange)))
            throw std::bad_alloc();
        ranges.resize(count);
        d.mem->read(cpu.regs[2], ranges.data(), count * sizeof(VkMappedMemoryRange));
    } catch (...) {
        cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY);
        return;
    }
    for (VkMappedMemoryRange& r : ranges) r.pNext = nullptr;
    const auto call = [&] {
        return reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(fn)(reinterpret_cast<VkDevice>(cpu.regs[0]), count, ranges.data());
    };
    VkResult ret = flush ? VK_SUCCESS : call();
    if (ret == VK_SUCCESS) {
        std::lock_guard<std::mutex> g(d.vk_maps_mu);
        for (const VkMappedMemoryRange& range : ranges) {
            const BouncedRange r = bounced_range(d, range);
            if (!r.size) continue;
            if (!flush) {
                vk_mapped::mapped_pull(r.host, r.guest, r.baseline, r.size);
                continue;
            }
            std::memcpy(r.host, r.guest, r.size);
            std::memcpy(r.baseline, r.guest, r.size);
        }
    }
    if (flush) ret = call();
    cpu.regs[0] = error(ret);
}

void enumerate_device_extensions(DisplayThunkImpl& d, CPU& cpu, PFN_vkEnumerateDeviceExtensionProperties enumerate) {
    VkStage stage;
    VkMarshal marshal(*d.mem, stage);
    const char* layer = cpu.regs[1] ? marshal.string(cpu.regs[1]) : nullptr;
    auto* guest_count = static_cast<uint32_t*>(marshal.data(cpu.regs[2], sizeof(uint32_t), true));
    if (!marshal.ok()) { cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY); return; }
    const auto physical = reinterpret_cast<VkPhysicalDevice>(cpu.regs[0]);
    std::vector<VkExtensionProperties> list;
    uint32_t count = 0;
    VkResult ret = enumerate(physical, layer, &count, nullptr);
    if (ret == VK_SUCCESS && count) {
        list.resize(count);
        ret = enumerate(physical, layer, &count, list.data());
        list.resize(ret >= 0 ? count : 0);
    }
    if (ret < 0) { cpu.regs[0] = error(ret); return; }
    // The same list for the count query and the fill, without what the thunk cannot serve.
    list.erase(std::remove_if(list.begin(), list.end(),
                              [](const VkExtensionProperties& e) { return thunk::vk_extension_hidden(e.extensionName); }),
               list.end());
    const auto total = static_cast<uint32_t>(list.size());
    uint32_t written = total;
    if (cpu.regs[3]) {
        written = std::min(*guest_count, total);
        void* out = written ? marshal.data(cpu.regs[3], uint64_t(written) * sizeof(VkExtensionProperties), true) : nullptr;
        if (!marshal.ok()) { cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY); return; }
        if (written) std::memcpy(out, list.data(), written * sizeof(VkExtensionProperties));
    }
    *guest_count = written;
    cpu.regs[0] = error(written < total ? VK_INCOMPLETE : VK_SUCCESS);
}

// vkGetDescriptorEXT(device, info, size, descriptor): the info's union holds a device address for an acceleration structure
// and a pointer for every other type.
void get_descriptor(DisplayThunkImpl& d, CPU& cpu, PFN_vkGetDescriptorEXT get) {
    VkDescriptorGetInfoEXT info = read_struct<VkDescriptorGetInfoEXT>(*d.mem, cpu.regs[1]);
    VkStage stage;
    VkMarshal marshal(*d.mem, stage);
    info.pNext = marshal.chain(reinterpret_cast<uint64_t>(info.pNext), false);
    static const thunk::VkStructDesc& address = *thunk::vk_find_struct_by_stype(VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT);
    const auto pointer = reinterpret_cast<uint64_t>(info.data.pSampler);
    switch (info.type) {
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_NV: break;
    case VK_DESCRIPTOR_TYPE_SAMPLER:
        info.data.pSampler = pointer ? static_cast<VkSampler*>(marshal.data(pointer, sizeof(VkSampler), false)) : nullptr;
        break;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        info.data.pSampledImage =
            pointer ? static_cast<VkDescriptorImageInfo*>(marshal.data(pointer, sizeof(VkDescriptorImageInfo), false)) : nullptr;
        break;
    default:
        info.data.pUniformBuffer =
            pointer ? static_cast<VkDescriptorAddressInfoEXT*>(marshal.structs(pointer, address, 1, false)) : nullptr;
    }
    void* out = marshal.data(cpu.regs[3], cpu.regs[2], true);
    if (marshal.ok()) get(reinterpret_cast<VkDevice>(cpu.regs[0]), &info, cpu.regs[2], out);
}

// The guest's Wayland objects are ids of the Wayland bridge (DisplayProxy), also inside a struct.
void create_wayland_surface(DisplayThunkImpl& d, CPU& cpu, PFN_vkCreateWaylandSurfaceKHR create) {
    auto info = read_struct<VkWaylandSurfaceCreateInfoKHR>(*d.mem, cpu.regs[1]);
    info.pNext = nullptr;
    info.display = static_cast<wl_display*>(d.proxy_->wl_host(reinterpret_cast<uint64_t>(info.display)));
    info.surface = static_cast<wl_surface*>(d.proxy_->wl_host(reinterpret_cast<uint64_t>(info.surface)));
    if (!info.display || !info.surface) {  // no compositor behind the guest's connection
        cpu.regs[0] = error(VK_ERROR_INITIALIZATION_FAILED);
        return;
    }
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    const VkResult ret = create(reinterpret_cast<VkInstance>(cpu.regs[0]), &info, nullptr, &surface);
    if (ret == VK_SUCCESS) write_value(*d.mem, cpu.regs[3], surface);
    cpu.regs[0] = error(ret);
}
}  // namespace

void DisplayThunk::vk_arm_(CPU& cpu, const SymbolEntry& entry, bool trace) {
    DisplayThunkImpl& d = *impl_;
    const VkCmd cmd = thunk::vk_cmd(*entry.vk);
    switch (cmd) {
    case VkCmd::vkGetInstanceProcAddr: return get_proc_addr(d, cpu, false, trace);
    case VkCmd::vkGetDeviceProcAddr: return get_proc_addr(d, cpu, true, trace);
    // The callback in these create infos is guest code: a driver must never call it. The messenger is accepted and stays
    // silent.
    case VkCmd::vkCreateDebugUtilsMessengerEXT:
    case VkCmd::vkCreateDebugReportCallbackEXT: {
        static std::atomic<uint64_t> made{0xD6C0FFEE00000000ull};
        const uint64_t handle = ++made;
        cpu.regs[0] = error(write_value(*d.mem, cpu.regs[3], handle) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY);
        return;
    }
    case VkCmd::vkDestroyDebugUtilsMessengerEXT:
    case VkCmd::vkDestroyDebugReportCallbackEXT: cpu.regs[0] = 0; return;
    default: break;
    }
    void* const fn = d.vk_host_function(entry, cpu.regs[0]);
    if (!fn) {
        cpu.regs[0] = entry.vk->returns_result ? error(VK_ERROR_FEATURE_NOT_PRESENT) : 0;
        return;
    }
    switch (cmd) {
    case VkCmd::vkQueuePresentKHR: return queue_present(d, cpu, reinterpret_cast<PFN_vkQueuePresentKHR>(fn));
    case VkCmd::vkAllocateMemory: return allocate_memory(d, cpu, reinterpret_cast<PFN_vkAllocateMemory>(fn), trace);
    case VkCmd::vkFreeMemory: return vk_free_memory_(cpu, fn);
    case VkCmd::vkMapMemory: return vk_map_memory_(cpu, fn, false, trace);
    case VkCmd::vkMapMemory2: return vk_map_memory_(cpu, fn, true, trace);
    case VkCmd::vkUnmapMemory: return vk_unmap_memory_(cpu, fn, false);
    case VkCmd::vkUnmapMemory2: return vk_unmap_memory_(cpu, fn, true);
    case VkCmd::vkFlushMappedMemoryRanges: return sync_ranges(d, cpu, fn, true);
    case VkCmd::vkInvalidateMappedMemoryRanges: return sync_ranges(d, cpu, fn, false);
    case VkCmd::vkEnumerateDeviceExtensionProperties:
        return enumerate_device_extensions(d, cpu, reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(fn));
    case VkCmd::vkGetDescriptorEXT: return get_descriptor(d, cpu, reinterpret_cast<PFN_vkGetDescriptorEXT>(fn));
    case VkCmd::vkCreateWaylandSurfaceKHR:
        return create_wayland_surface(d, cpu, reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(fn));
    case VkCmd::vkGetPhysicalDeviceWaylandPresentationSupportKHR: {
        void* const display = d.proxy_->wl_host(cpu.regs[2]);
        cpu.regs[0] = display ? reinterpret_cast<PFN_vkGetPhysicalDeviceWaylandPresentationSupportKHR>(fn)(
                                    reinterpret_cast<VkPhysicalDevice>(cpu.regs[0]), static_cast<uint32_t>(cpu.regs[1]),
                                    static_cast<wl_display*>(display))
                              : VK_FALSE;
        return;
    }
    // Acceleration structure work on the CPU (vkmarshalgen.HOST_BUILDS): the features that announce it read as missing.
    default: cpu.regs[0] = error(VK_ERROR_FEATURE_NOT_PRESENT);
    }
}

// (device, memory, allocator). Memory freed while mapped is unmapped first: a bounce is pushed and released.
void DisplayThunk::vk_free_memory_(CPU& cpu, void* host_fn) {
    Memory* mem = impl_->mem;
    const uint64_t mem_handle = cpu.regs[1];
    std::lock_guard<std::mutex> calls(impl_->vk_map_calls_mu);
    bool was_mapped = false;
    DisplayThunkImpl::VkMapped placed{};
    {
        std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
        auto it = impl_->vk_maps_.find(mem_handle);
        if (it != impl_->vk_maps_.end() && it->second.placed) {
            placed = std::move(it->second);
            impl_->vk_maps_.erase(it);
        } else if (it != impl_->vk_maps_.end()) {
            uint8_t* src = mem->guest_to_host_ptr(it->second.bounce);
            if (src && it->second.host_ptr && it->second.map_size)
                vk_mapped::mapped_push(reinterpret_cast<uint8_t*>(it->second.host_ptr), src,
                                       it->second.baseline.data(), it->second.map_size);
            mem->untrack_allocation(it->second.bounce,
                                    (it->second.map_size + 0xFFFu) & ~0xFFFull);
            impl_->vk_maps_.erase(it);
            was_mapped = true;
        }
        impl_->vk_allocs_.erase(mem_handle);
    }
    // A placed map is unmapped with its range kept reserved before the
    // free; freeing it mapped would let the driver munmap guest memory.
    if (placed.placed)
        impl_->vk_placed_unmap(placed.device, mem_handle, placed.bounce, placed.map_size);
    // Spec requires unmap-before-free; do the host unmap first when a
    // live mapping existed (else the host mapping leaks / driver UB).
    if (was_mapped && impl_->vk_unmap_host_)
        reinterpret_cast<uint64_t (*)(uint64_t, uint64_t)>(
            impl_->vk_unmap_host_)(cpu.regs[0], mem_handle);
    reinterpret_cast<uint64_t (*)(uint64_t, uint64_t, const void*)>(host_fn)(cpu.regs[0], mem_handle, nullptr);
    cpu.regs[0] = 0;
}

// vkMapMemory  (device, memory, offset, size, flags, ppData)
// vkMapMemory2 (device, pMemoryMapInfo, ppData)
//
// The driver's address means nothing to the guest. A placed map puts the memory itself into the guest window
// (VulkanPlacedMemory.cpp). Otherwise the guest gets a bounce at a guest address, seeded from the host mapping, which
// submits, presents and waits keep in step with it (and flush and invalidate, for their ranges).
void DisplayThunk::vk_map_memory_(CPU& cpu, void* host_fn, bool map2, bool trace) {
    Memory* mem = impl_->mem;
    const auto device = reinterpret_cast<VkDevice>(cpu.regs[0]);
    uint64_t mem_handle = cpu.regs[1], offset = cpu.regs[2], size = cpu.regs[3], flags = cpu.regs[4], ppdata_arg = cpu.regs[5];
    if (map2) {
        const auto info = read_struct<VkMemoryMapInfo>(*mem, cpu.regs[1]);
        if (info.flags & VK_MEMORY_MAP_PLACED_BIT_EXT) {  // of an extension the guest is not told about
            cpu.regs[0] = error(VK_ERROR_FEATURE_NOT_PRESENT);
            return;
        }
        mem_handle = reinterpret_cast<uint64_t>(info.memory);
        offset = info.offset;
        size = info.size;
        flags = info.flags;
        ppdata_arg = cpu.regs[2];
    }
    // Through vkUnmapMemory itself: this command's host_fn is vkMapMemory's.
    const auto unmap_on_host = [&] {
        if (impl_->vk_unmap_host_)
            reinterpret_cast<PFN_vkUnmapMemory>(impl_->vk_unmap_host_)(device, reinterpret_cast<VkDeviceMemory>(mem_handle));
    };
    std::lock_guard<std::mutex> calls(impl_->vk_map_calls_mu);
    // Resolve VK_WHOLE_SIZE from the recorded allocation size.
    uint64_t alloc_size = 0;
    uint64_t alloc_device = cpu.regs[0];
    {
        std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
        auto ai = impl_->vk_allocs_.find(mem_handle);
        if (ai != impl_->vk_allocs_.end()) {
            alloc_size = ai->second.size;
            alloc_device = ai->second.device;
        }
    }
    if (size == ~0ull) {
        if (alloc_size == 0 || offset >= alloc_size) {
            cpu.regs[0] = error(VK_ERROR_MEMORY_MAP_FAILED);
            return;
        }
        size = alloc_size - offset;
    }
    // Placed: the whole allocation is mapped at one guest range and the
    // guest's offset selects inside it, so any in-range shape is served
    // from the existing map.
    const bool in_allocation = alloc_size && offset < alloc_size && size <= alloc_size - offset;
    bool bounce_mapped = false;
    {
        std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
        auto it = impl_->vk_maps_.find(mem_handle);
        if (it != impl_->vk_maps_.end() && it->second.placed) {
            if (!in_allocation) { cpu.regs[0] = error(VK_ERROR_MEMORY_MAP_FAILED); return; }
            write_value(*mem, ppdata_arg, it->second.bounce + offset);
            cpu.regs[0] = 0;
            return;
        }
        bounce_mapped = it != impl_->vk_maps_.end();
    }
    if (!in_allocation)
        DisplayThunkImpl::vk_placed_note("map of an allocation the bridge did not record, or out of its range: bounce");
    if (in_allocation && !bounce_mapped) {
        if (const uint64_t base = impl_->vk_placed_map(alloc_device, mem_handle, alloc_size)) {
            DisplayThunkImpl::VkMapped mapping{
                reinterpret_cast<uint64_t>(mem->guest_to_host_ptr(base)), base, 0,
                alloc_size, alloc_size, {}, true, alloc_device};
            {
                std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
                impl_->vk_maps_.emplace(mem_handle, std::move(mapping));
            }
            write_value(*mem, ppdata_arg, base + offset);
            cpu.regs[0] = 0;
            if (trace) fprintf(stderr, "[vulkan] vkMapMemory (off=0x%llx sz=%llu) → 0 (placed at 0x%llx)\n",
                               (unsigned long long)offset, (unsigned long long)size,
                               (unsigned long long)base);
            return;
        }
    }
    // Remap of an already-mapped object: only an IDENTICAL
    // offset/size shape returns the existing bounce (what real drivers
    // do). A different shape must NOT reuse the old bounce — the guest
    // would index the OLD (possibly smaller) tracked range with the
    // NEW offset+size and overrun the bounce allocation into
    // neighboring window memory (guest-heap stomp). Treat it as an
    // implicit unmap+remap: push the old bounce back to the host,
    // release its window range, host-unmap, then fall through and
    // build a fresh mapping.
    {
        uint64_t s_host = 0, s_bounce = 0, s_size = 0;
        std::vector<uint8_t> s_baseline;
        bool had_stale = false;
        {
            std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
            auto it = impl_->vk_maps_.find(mem_handle);
            if (it != impl_->vk_maps_.end()) {
                if (it->second.map_offset == offset &&
                    it->second.map_size == size) {
                    write_value(*mem, ppdata_arg, it->second.bounce);
                    cpu.regs[0] = 0;
                    return;
                }
                s_host = it->second.host_ptr;
                s_bounce = it->second.bounce;
                s_size = it->second.map_size;
                s_baseline = std::move(it->second.baseline);
                impl_->vk_maps_.erase(it);
                had_stale = true;
            }
        }
        if (had_stale) {
            uint8_t* src = mem->guest_to_host_ptr(s_bounce);
            if (src && s_host && s_size)
                vk_mapped::mapped_push(reinterpret_cast<uint8_t*>(s_host), src,
                                       s_baseline.data(), s_size);
            mem->untrack_allocation(s_bounce,
                                    (s_size + 0xFFFu) & ~0xFFFull);
            unmap_on_host();
        }
    }
    if (size == 0 || size > (1ull << 30)) {  // sanity cap: 1 GiB per map
        cpu.regs[0] = error(VK_ERROR_MEMORY_MAP_FAILED);
        return;
    }
    void* host_ptr = nullptr;
    VkResult ret;
    if (map2) {
        VkMemoryMapInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO;
        info.flags = static_cast<VkMemoryMapFlags>(flags);
        info.memory = reinterpret_cast<VkDeviceMemory>(mem_handle);
        info.offset = offset;
        info.size = size;
        ret = reinterpret_cast<PFN_vkMapMemory2>(host_fn)(device, &info, &host_ptr);
    } else {
        ret = reinterpret_cast<PFN_vkMapMemory>(host_fn)(device, reinterpret_cast<VkDeviceMemory>(mem_handle), offset, size,
                                                         static_cast<VkMemoryMapFlags>(flags), &host_ptr);
    }
    if (ret != VK_SUCCESS || !host_ptr) {
        cpu.regs[0] = error(ret);
        if (trace) fprintf(stderr, "[vulkan] vkMapMemory -> %d\n", ret);
        return;
    }
    uint64_t bounce = mem->mmap_alloc(size);
    if (bounce == 0 || bounce == ~0ull) {
        // No window space — unmap on the host and report failure.
        unmap_on_host();
        cpu.regs[0] = error(VK_ERROR_MEMORY_MAP_FAILED);
        return;
    }
    uint8_t* dst = mem->guest_to_host_ptr(bounce);
    if (!dst) {
        // The bounce is not writable as one host range: release it
        // and fail like a failed alloc instead of memcpy through null.
        mem->untrack_allocation(bounce, (size + 0xFFFu) & ~0xFFFull);
        unmap_on_host();
        cpu.regs[0] = error(VK_ERROR_MEMORY_MAP_FAILED);
        return;
    }
    std::memcpy(dst, host_ptr, size);  // seed: host → bounce
    DisplayThunkImpl::VkMapped mapping{
        reinterpret_cast<uint64_t>(host_ptr), bounce, offset, size, alloc_size, {}};
    try {
        mapping.baseline.assign(dst, dst + size);
        std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
        impl_->vk_maps_.emplace(mem_handle, std::move(mapping));
    } catch (const std::bad_alloc&) {
        mem->untrack_allocation(bounce, (size + 0xFFFu) & ~0xFFFull);
        unmap_on_host();
        cpu.regs[0] = error(VK_ERROR_OUT_OF_HOST_MEMORY);
        return;
    }
    write_value(*mem, ppdata_arg, bounce);
    cpu.regs[0] = 0;
    if (trace) fprintf(stderr, "[vulkan] vkMapMemory (off=0x%llx sz=%llu) → 0 (guest ptr=0x%llx)\n",
                       (unsigned long long)offset, (unsigned long long)size,
                       (unsigned long long)bounce);
}

// vkUnmapMemory  (device, memory)
// vkUnmapMemory2 (device, pMemoryUnmapInfo)
void DisplayThunk::vk_unmap_memory_(CPU& cpu, void* host_fn, bool unmap2) {
    Memory* mem = impl_->mem;
    const auto device = reinterpret_cast<VkDevice>(cpu.regs[0]);
    uint64_t mem_handle = cpu.regs[1];
    if (unmap2) {
        const auto info = read_struct<VkMemoryUnmapInfo>(*mem, cpu.regs[1]);
        if (info.flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT) {
            cpu.regs[0] = error(VK_ERROR_FEATURE_NOT_PRESENT);
            return;
        }
        mem_handle = reinterpret_cast<uint64_t>(info.memory);
    }
    std::lock_guard<std::mutex> calls(impl_->vk_map_calls_mu);
    DisplayThunkImpl::VkMapped placed{};
    {
        std::lock_guard<std::mutex> g(impl_->vk_maps_mu);
        auto it = impl_->vk_maps_.find(mem_handle);
        if (it != impl_->vk_maps_.end() && it->second.placed) {
            placed = std::move(it->second);
            impl_->vk_maps_.erase(it);
        } else if (it != impl_->vk_maps_.end()) {
            uint8_t* src = mem->guest_to_host_ptr(it->second.bounce);
            if (src && it->second.host_ptr && it->second.map_size)
                vk_mapped::mapped_push(reinterpret_cast<uint8_t*>(it->second.host_ptr), src,
                                       it->second.baseline.data(), it->second.map_size);
            mem->untrack_allocation(it->second.bounce,
                                    (it->second.map_size + 0xFFFu) & ~0xFFFull);
            impl_->vk_maps_.erase(it);
        }
    }
    if (placed.placed) {
        // Unmapped through vkUnmapMemory2KHR with the range reserved.
        impl_->vk_placed_unmap(placed.device, mem_handle, placed.bounce, placed.map_size);
        cpu.regs[0] = 0;
        return;
    }
    VkResult ret = VK_SUCCESS;
    if (unmap2) {
        VkMemoryUnmapInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO;
        info.memory = reinterpret_cast<VkDeviceMemory>(mem_handle);
        ret = reinterpret_cast<PFN_vkUnmapMemory2>(host_fn)(device, &info);
    } else {
        reinterpret_cast<PFN_vkUnmapMemory>(host_fn)(device, reinterpret_cast<VkDeviceMemory>(mem_handle));
    }
    cpu.regs[0] = error(ret);
}
}  // namespace arm64emu
