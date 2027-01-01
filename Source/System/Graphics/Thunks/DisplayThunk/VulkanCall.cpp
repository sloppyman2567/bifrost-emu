// VulkanCall.cpp — one guest Vulkan command, from its registers to the host driver and back.
//
// The generated plan (VkCommandInfo::refs) says what every pointer argument is; VkMarshal turns it into host memory.
// Around the host call stand the few things a command means to the bridge itself: objects it has to remember, handles
// the driver would crash on, and memory maps that need copying. They are chosen by VkCmd, never by comparing names: a
// recording thread makes thousands of these calls per frame.
//
// Vulkan.cpp has the commands whose arguments the plans cannot express.
#include "System/Core/FrameTrace.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Graphics/Display/GraphicsCard.hpp"
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
namespace arm64emu {
using thunk::VkCmd;
using thunk::VkCommandInfo;
using thunk::VkCount;
using thunk::VkObject;
using thunk::VkPlanRef;
using thunk::VkRole;
namespace {
constexpr int kMaxArgs = 16;
template <typename T> T* host(uint64_t argument) { return reinterpret_cast<T*>(argument); }

// What the guest gets when the call cannot be made: an error where the command has one to give.
uint64_t refusal(const VkCommandInfo& info, VkResult result) {
    return info.returns_result ? static_cast<uint32_t>(result) : 0;
}

void note_refused(const char* command, const char* why, uint64_t value, const CPU& cpu) {
    // The first few in full, then every five hundredth: a broken frame loop must not read like four bad calls.
    static std::atomic<unsigned> refused{0};
    const unsigned n = refused.fetch_add(1, std::memory_order_relaxed);
    if (n >= 8 && n % 500) return;
    fprintf(stderr, "[vulkan] %s: %s 0x%llx (pc=0x%llx lr=0x%llx): call refused (%u so far)\n", command, why,
            static_cast<unsigned long long>(value), static_cast<unsigned long long>(cpu.pc),
            static_cast<unsigned long long>(cpu.regs[30]), n + 1);
}

// The elements an array argument has. `guest` are the arguments as the guest passed them.
uint64_t element_count(const VkPlanRef& ref, const uint64_t* guest, const thunk::VkCommandInfo& info, const Memory& mem) {
    switch (ref.count) {
    case VkCount::Fixed: return ref.value;
    case VkCount::Arg: return static_cast<uint32_t>(guest[ref.count_arg]);  // bits 32-63 of the register are junk
    case VkCount::Wide: return guest[ref.count_arg];
    case VkCount::Bits32: return (static_cast<uint64_t>(static_cast<uint32_t>(guest[ref.count_arg])) + 31) / 32;
    case VkCount::Member: {
        const uint8_t* at = guest[ref.count_arg] ? mem.guest_to_host_ptr(guest[ref.count_arg] + ref.value, Memory::GUEST_PROT_READ, 4)
                                                 : nullptr;
        uint32_t n = 0;
        if (at) std::memcpy(&n, at, 4);
        return n;
    }
    case VkCount::Pointer: {
        size_t size = 4;
        for (uint8_t i = 0; i < info.nrefs; i++)
            if (info.refs[i].arg == ref.count_arg) size = info.refs[i].elem_size;
        const uint8_t* at = guest[ref.count_arg] ? mem.guest_to_host_ptr(guest[ref.count_arg], Memory::GUEST_PROT_READ, size)
                                                 : nullptr;
        uint64_t n = 0;
        if (at) std::memcpy(&n, at, size);
        return n;
    }
    }
    return 0;
}

// Replaces the pointer arguments by host memory. False when the guest memory behind one is not accessible.
bool marshal_arguments(const VkCommandInfo& info, uint64_t* args, const Memory& mem, VkStage& stage, VkMarshal& marshal,
                       bool& deferred) {
    uint64_t guest[kMaxArgs];
    std::memcpy(guest, args, sizeof(guest));
    for (uint8_t i = 0; i < info.nrefs; i++) {
        const VkPlanRef& ref = info.refs[i];
        uint64_t& arg = args[ref.arg];
        if (!arg) continue;
        if (ref.role == VkRole::None || ref.role == VkRole::Deferred) {
            deferred |= ref.role == VkRole::Deferred;
            arg = 0;
            continue;
        }
        const void* p = nullptr;
        switch (ref.role) {
        case VkRole::String: p = marshal.string(arg); break;
        case VkRole::Address: p = marshal.address(arg); break;
        case VkRole::Count: p = marshal.data(arg, ref.elem_size, true); break;
        default: {
            const uint64_t count = element_count(ref, guest, info, mem);
            const bool out = ref.role == VkRole::Out;
            if (!count) {
                // An enumeration with room for nothing is not the count query a NULL array means.
                p = ref.count == VkCount::Pointer ? stage.bytes(16) : nullptr;
            } else if (count > ~uint64_t(0) / 65536) {
                return false;
            } else if (ref.role == VkRole::Pointers) {
                p = marshal.pointers(arg, count);
            } else {
                p = ref.desc ? marshal.structs(arg, *ref.desc, count, out) : marshal.data(arg, count * ref.elem_size, out);
            }
        }
        }
        if (!marshal.ok()) return false;
        arg = reinterpret_cast<uint64_t>(p);
    }
    return true;
}

// Integers and pointers fill x0-x7 and then the stack, floats fill v0-v7: the System V ABI separates them the same way, so
// passing both sets fits every signature.
uint64_t call_host(void* fn, size_t n_args, const uint64_t* a, const float* f) {
    using U = uint64_t;
    if (n_args <= 6)
        return reinterpret_cast<U (*)(U, U, U, U, U, U, float, float, float, float)>(fn)(a[0], a[1], a[2], a[3], a[4], a[5],
                                                                                       f[0], f[1], f[2], f[3]);
    if (n_args <= 8)
        return reinterpret_cast<U (*)(U, U, U, U, U, U, U, U, float, float, float, float)>(fn)(
            a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], f[0], f[1], f[2], f[3]);
    return reinterpret_cast<U (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, U, float, float, float, float)>(fn)(
        a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], f[0], f[1], f[2],
        f[3]);
}

// The name the user chose for the graphics card, in place of the driver's.
void rename_device(VkPhysicalDeviceProperties& properties) {
    const std::string& name = sys_dbg().gpu_name;
    if (!name.empty()) std::snprintf(properties.deviceName, sizeof(properties.deviceName), "%s", name.c_str());
}

// vkEnumeratePhysicalDevices and vkEnumeratePhysicalDeviceGroups with a graphics card chosen: that card alone, as a phone has
// one. False when nothing is chosen or the PC has no such card: the driver answers.
bool enumerate_chosen(void* library, VkCmd cmd, const uint64_t* args, uint64_t& result) {
    const auto choice = graphics_card::chosen();
    if (choice == graphics_card::Choice::Automatic) return false;
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(dlsym(library, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(dlsym(library, "vkGetPhysicalDeviceProperties"));
    const auto instance = host<VkInstance_T>(args[0]);
    uint32_t count = 0;
    if (!enumerate || !properties || !args[1] || enumerate(instance, &count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) != VK_SUCCESS) return false;
    std::vector<graphics_card::Card> cards(count);
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties device;
        properties(devices[i], &device);
        cards[i].dedicated = device.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        cards[i].integrated = device.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    }
    const int index = graphics_card::pick(cards, choice);
    if (index < 0) return false;
    uint32_t& room = *host<uint32_t>(args[1]);
    result = static_cast<uint64_t>(args[2] && !room ? VK_INCOMPLETE : VK_SUCCESS);
    if (args[2] && !room) return true;
    room = 1;
    if (args[2] && cmd == VkCmd::vkEnumeratePhysicalDevices) *host<VkPhysicalDevice>(args[2]) = devices[index];
    else if (args[2]) {
        auto& group = *host<VkPhysicalDeviceGroupProperties>(args[2]);
        group.physicalDeviceCount = 1; group.physicalDevices[0] = devices[index]; group.subsetAllocation = VK_FALSE;
    }
    return true;
}

// Whether the handles a begin-render-pass gives the driver are live: it reads both objects without a check (RADV faults
// at renderPass+0x48). Reports the one that is not.
bool can_begin_render_pass(const DisplayThunkImpl& d, const VkRenderPassBeginInfo* info, const char* command, const CPU& cpu) {
    const auto pass = info ? reinterpret_cast<uint64_t>(info->renderPass) : 0;
    const auto framebuffer = info ? reinterpret_cast<uint64_t>(info->framebuffer) : 0;
    const bool pass_ok = d.vk_render_passes_.find(pass);
    if (pass_ok && d.vk_framebuffers_.find(framebuffer)) return true;
    note_refused(command, pass_ok ? "null or destroyed framebuffer" : "null or destroyed render pass",
                 pass_ok ? framebuffer : pass, cpu);
    return false;
}
}  // namespace

void DisplayThunk::vk_call_(CPU& cpu, const SymbolEntry& entry, bool trace) {
    // Not the ones that only write into a command buffer: a game makes thousands of those in a frame.
    BIFROST_ZONE_DYNAMIC_IF(entry.name.compare(0, 5, "vkCmd") != 0, entry.name.c_str());
    frame_trace::name_call(entry.name.c_str());
    if (!entry.vk || !impl_->mem) { cpu.regs[0] = 0; return; }
    if (entry.vk_arm) return vk_arm_(cpu, entry, trace);
    const VkCommandInfo& info = *entry.vk;
    const VkCmd cmd = thunk::vk_cmd(info);
    DisplayThunkImpl& d = *impl_;

    // ── the object ──
    const uint64_t object = cpu.regs[0];
    VulkanDevice* device = nullptr;
    if (info.object == VkObject::CommandBuffer) {
        device = d.vk_device_of(info.object, object);
        if (!device) {
            // Freed, never allocated, or corrupted on its way here (an odd value is no driver's handle).
            note_refused(info.name, object & 7 ? "corrupt command buffer" : "unknown command buffer", object, cpu);
            static const bool trap = [] { const char* e = getenv("BIFROST_TRAP_CORRUPT"); return e && e[0] != '0'; }();
            if (trap && (object & 7)) raise(SIGTRAP);
            cpu.regs[0] = refusal(info, VK_ERROR_OUT_OF_HOST_MEMORY);
            return;
        }
        if (cmd == VkCmd::vkBeginCommandBuffer || cmd == VkCmd::vkResetCommandBuffer) d.vk_no_pass_clear(&object, 1);
        else if (cmd != VkCmd::vkEndCommandBuffer && d.vk_no_pass(object)) { cpu.regs[0] = 0; return; }
    }
    void* const fn = d.vk_host_function(entry, object, device);
    if (!fn) {
        if (trace) fprintf(stderr, "[vulkan] %s: no host function: refused\n", info.name);
        cpu.regs[0] = refusal(info, VK_ERROR_FEATURE_NOT_PRESENT);
        return;
    }

    // ── the arguments ──
    const size_t n_args = info.nargs;
    uint64_t args[kMaxArgs];
    std::memcpy(args, &cpu.regs[0], 8 * sizeof(uint64_t));
    for (size_t i = 8; i < kMaxArgs; i++) args[i] = 0;
    if (n_args > 8) {
        const uint8_t* stack = d.mem->guest_to_host_ptr(cpu.sp, Memory::GUEST_PROT_READ, (n_args - 8) * 8);
        if (stack) std::memcpy(args + 8, stack, (n_args - 8) * 8);
    }
    float floats[4];
    for (int i = 0; i < 4; i++) std::memcpy(&floats[i], &cpu.v[i].lo, sizeof(float));
    VkStage stage;
    VkMarshal marshal(*d.mem, stage, VulkanTextures::rewrites(entry.vk_hook));
    bool deferred = false;
    if (info.nrefs && !marshal_arguments(info, args, *d.mem, stage, marshal, deferred)) {
        note_refused(info.name, "guest memory is not accessible, first pointer", cpu.regs[info.refs[0].arg], cpu);
        cpu.regs[0] = refusal(info, VK_ERROR_OUT_OF_HOST_MEMORY);
        return;
    }

    // ── before ──
    VulkanTextures::Call texture_call;
    VulkanTextures* const textures = entry.vk_hook ? d.textures() : nullptr;
    if (textures && !textures->before(entry.vk_hook, args, texture_call)) { cpu.regs[0] = texture_call.result; return; }
    uint32_t instance_version = 0;
    DisplayThunkImpl::VkPlacedDeviceRequest placed;
    const uint64_t device_info = args[1];
    switch (cmd) {
    case VkCmd::vkCreateInstance: {
        const VkApplicationInfo* app = args[0] ? host<VkInstanceCreateInfo>(args[0])->pApplicationInfo : nullptr;
        const uint32_t version = app && app->apiVersion ? app->apiVersion : VK_API_VERSION_1_0;
        instance_version = (VK_API_VERSION_MAJOR(version) << 8) | VK_API_VERSION_MINOR(version);
        d.vk_instance_api_version_ = instance_version;
        break;
    }
    case VkCmd::vkCreateDevice:
        // Placed memory maps when the device has them (VulkanPlacedMemory.cpp); `placed` owns the longer create info.
        if (args[1]) d.vk_placed_prepare(args[0], args[1], placed);
        break;
    case VkCmd::vkDestroyDevice:
        // The swapchain an Android window has on it goes first (VulkanWindow.hpp).
        if (d.vk_android_frames_.load(std::memory_order_acquire))
            frost::AndroidSurfaceManager::instance().release_vulkan_device(host<VkDevice_T>(args[0]));
        // A device takes its memory with it: unmap placed ranges (keeping them reserved) before the driver can.
        d.vk_placed_release_device(args[0]);
        d.vk_device_released(args[0]);
        break;
    case VkCmd::vkDestroyInstance: d.vk_instance_released(args[0]); break;
    // Submitted work reads the host maps: bounced ones get the guest's bytes first.
    case VkCmd::vkQueueSubmit:
    case VkCmd::vkQueueSubmit2: d.vk_sync_push_all(); break;
    case VkCmd::vkFreeDescriptorSets: if (args[3]) d.vk_desc_sets_.erase(host<uint64_t>(args[3]), static_cast<uint32_t>(args[2])); break;
    case VkCmd::vkFreeCommandBuffers:
        if (args[3]) {
            d.vk_command_buffers_.erase(host<uint64_t>(args[3]), static_cast<uint32_t>(args[2]));
            d.vk_no_pass_clear(host<uint64_t>(args[3]), static_cast<uint32_t>(args[2]));
        }
        break;
    case VkCmd::vkDestroyRenderPass: d.vk_render_passes_.erase(&args[1], 1); break;
    case VkCmd::vkDestroyFramebuffer: d.vk_framebuffers_.erase(&args[1], 1); break;
    case VkCmd::vkBeginCommandBuffer:
        d.textures()->begin_command_buffer(args[0]);  // a reset: pending texture uploads end
        break;
    case VkCmd::vkCmdBindDescriptorSets:
        // Null sets are valid with graphics pipeline libraries; an unknown one crashes the driver.
        for (uint32_t i = 0; args[5] && i < static_cast<uint32_t>(args[4]); i++) {
            const uint64_t set = host<uint64_t>(args[5])[i];
            if (!set || d.vk_desc_sets_.find(set)) continue;
            note_refused(info.name, "unknown descriptor set", set, cpu);
            cpu.regs[0] = 0;
            return;
        }
        break;
    case VkCmd::vkCmdBeginRenderPass:
    case VkCmd::vkCmdBeginRenderPass2:
        if (!can_begin_render_pass(d, host<VkRenderPassBeginInfo>(args[1]), info.name, cpu)) {
            d.vk_no_pass_set(object);
            cpu.regs[0] = 0;
            return;
        }
        break;
    default: break;
    }

    if (trace)
        fprintf(stderr, "[vulkan] %s fn=%p a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx\n", info.name, fn,
                static_cast<unsigned long long>(args[0]), static_cast<unsigned long long>(args[1]),
                static_cast<unsigned long long>(args[2]), static_cast<unsigned long long>(args[3]));
    uint64_t ret = 0;
    const bool lists_cards = cmd == VkCmd::vkEnumeratePhysicalDevices || cmd == VkCmd::vkEnumeratePhysicalDeviceGroups;
    if (!lists_cards || !enumerate_chosen(d.vk_lib_, cmd, args, ret)) ret = call_host(fn, n_args, args, floats);
    if (cmd == VkCmd::vkCreateDevice && placed.active && static_cast<int32_t>(ret) != 0) {
        // A driver that refuses the longer create info gets the app's own.
        DisplayThunkImpl::vk_placed_note("device refused the placed-map extension: created without it");
        args[1] = device_info;
        placed.active = false;
        ret = call_host(fn, n_args, args, floats);
    }

    // ── after ──
    const bool ok = !info.returns_result || static_cast<int32_t>(ret) == 0;
    if (textures) textures->after(entry.vk_hook, args, ret, texture_call);
    if (ok) switch (cmd) {
    case VkCmd::vkCreateInstance: d.vk_instance_created(*host<uint64_t>(args[2]), instance_version); break;
    case VkCmd::vkEnumeratePhysicalDevices:
        if (args[2]) d.vk_physical_devices_noted(args[0], host<uint64_t>(args[2]), *host<uint32_t>(args[1]));
        break;
    case VkCmd::vkCreateDevice:
        if (placed.active) d.vk_placed_register(*host<uint64_t>(args[3]), placed.alignment);
        d.vk_device_created(*host<uint64_t>(args[3]), args[0], *host<VkDeviceCreateInfo>(device_info));
        window_stats::api(entry.name, args, ret);
        break;
    case VkCmd::vkDestroyDevice:
    case VkCmd::vkCreateSwapchainKHR:
    case VkCmd::vkDestroySwapchainKHR: window_stats::api(entry.name, args, ret); break;
    case VkCmd::vkGetDeviceQueue:
    case VkCmd::vkGetDeviceQueue2:
        if (const uint64_t out = args[cmd == VkCmd::vkGetDeviceQueue ? 3 : 2])
            d.vk_queues_.set(host<uint64_t>(out), 1, reinterpret_cast<uint64_t>(d.vk_device_of(VkObject::Device, args[0])));
        break;
    case VkCmd::vkAllocateCommandBuffers:
        d.vk_command_buffers_.set(host<uint64_t>(args[2]), host<VkCommandBufferAllocateInfo>(args[1])->commandBufferCount,
                                  reinterpret_cast<uint64_t>(d.vk_device_of(VkObject::Device, args[0])));
        break;
    case VkCmd::vkAllocateDescriptorSets:
        d.vk_desc_sets_.set(host<uint64_t>(args[2]), host<VkDescriptorSetAllocateInfo>(args[1])->descriptorSetCount);
        break;
    case VkCmd::vkCreateRenderPass:
    case VkCmd::vkCreateRenderPass2: d.vk_render_passes_.set(host<uint64_t>(args[3]), 1); break;
    case VkCmd::vkCreateFramebuffer: d.vk_framebuffers_.set(host<uint64_t>(args[3]), 1); break;
    case VkCmd::vkGetPhysicalDeviceProperties:
        if (args[1]) rename_device(*host<VkPhysicalDeviceProperties>(args[1]));
        break;
    case VkCmd::vkGetPhysicalDeviceProperties2:
        if (args[1]) rename_device(host<VkPhysicalDeviceProperties2>(args[1])->properties);
        break;
    case VkCmd::vkGetPhysicalDeviceFeatures2:
        for (auto* node = host<VkBaseOutStructure>(args[1]); node; node = node->pNext) {
            if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
                d.textures()->patch_features2(args[0], reinterpret_cast<uint8_t*>(node));
            // Acceleration structure work on the CPU reads host pointers from the guest's structs: not offered.
            else if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR)
                reinterpret_cast<VkPhysicalDeviceAccelerationStructureFeaturesKHR*>(node)->accelerationStructureHostCommands = VK_FALSE;
            else if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT)
                reinterpret_cast<VkPhysicalDeviceOpacityMicromapFeaturesEXT*>(node)->micromapHostCommands = VK_FALSE;
        }
        break;
    // Finished GPU work may have written memory the guest reads: bounced maps take it back.
    case VkCmd::vkDeviceWaitIdle:
    case VkCmd::vkQueueWaitIdle:
    case VkCmd::vkWaitForFences:
    case VkCmd::vkGetFenceStatus:
    case VkCmd::vkWaitSemaphores: d.vk_sync_pull_all(); break;
    default: break;
    }
    marshal.publish();
    if (trace && !ok) fprintf(stderr, "[vulkan] %s -> %d\n", info.name, static_cast<int32_t>(ret));
    // Nothing was deferred: the work is done, which has a success code of its own.
    if (deferred && ok) ret = VK_OPERATION_NOT_DEFERRED_KHR;
    cpu.regs[0] = info.returns_result ? static_cast<uint32_t>(ret) : ret;
}
}  // namespace arm64emu
