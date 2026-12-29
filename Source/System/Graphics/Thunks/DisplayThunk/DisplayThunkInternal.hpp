// DisplayThunkInternal.hpp — DisplayThunk private state and Vulkan staging
// helpers shared by the files in Source/System/Graphics/Thunks/DisplayThunk/.
#pragma once
#include "System/Graphics/Display/WindowStats.hpp"
#include "System/Graphics/Thunks/DisplayThunk.hpp"
#include "System/Graphics/Thunks/VulkanMappedSync.hpp"
#include "System/Graphics/Thunks/DisplayThunk/VulkanTextures.hpp"
#include <vulkan/vulkan_core.h>
#include "System/Graphics/Thunks/GraphicThunk.hpp"  // for SYSCALL_NUMBER
#include "System/Graphics/Display/DisplayProxy.hpp"
#include "System/Android/Surface/Surface.hpp"
#include "System/Graphics/Thunks/ThunkCommon.hpp" // shared SymbolEntry (single definition — see header)
#include "Generated/ThunkTable.hpp"  // symbol signature table (single source of truth)
#include "Generated/WaylandTable.hpp"     // wayland protocol message signatures (wlgen)
#include "System/Graphics/Thunks/DisplayThunk/VulkanHandleMap.hpp"
#include "System/Graphics/Thunks/DisplayThunk/VulkanStaging.hpp"
#include "System/Core/DebugFlags.hpp"    // dbg() — cached trace gates (BIFROST_THUNK_TRACE)
#include "System/Core/CPU.hpp"
#include "System/Memory/Memory.hpp"
#include <climits>
#include <limits>
#include <dlfcn.h>
#include <unistd.h>
#include <csignal>
#include <atomic>
#include <mutex>
#include <string>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace arm64emu {
// A host VkDevice the guest created.
struct VulkanDevice {
    uint64_t handle = 0;
    uint64_t instance = 0, physical = 0;        // what it was created from; the instance is 0 when the thunk did not see it
    uint32_t version = 0x0100;                  // of the instance it was created from, (major << 8) | minor
    std::unordered_set<std::string> extensions; // enabled
    std::atomic<void*> functions[thunk::kVkCommandCount] = {};  // vk_host_function's answers, by VkCmd
};
struct DisplayThunkImpl {
    bool   enabled = false;
    Memory* mem    = nullptr;
    bool   initialized = false;
    uint64_t trampoline_base = 0;
    static constexpr uint64_t TRAMPOLINE_PAGE_SIZE =
        DisplayThunk::TRAMPOLINE_SIZE * DisplayThunk::MAX_SYMBOLS;  // 32 KiB
    struct LibTable {
        std::string lib;
        std::vector<SymbolEntry> entries;
        std::unordered_map<std::string, uint32_t> by_name;  // index into entries
        const SymbolEntry* find(const std::string& name) const {
            const auto it = by_name.find(name);
            return it == by_name.end() ? nullptr : &entries[it->second];
        }
    };
    std::vector<LibTable> libs_;
    std::vector<std::pair<uint32_t, uint32_t>> id_to_idx_;
    // DisplayProxy for X11/Wayland fallback.
    std::unique_ptr<DisplayProxy> proxy_;
    // Wayland guest listeners (wl_proxy_add_listener): proxy handle ->
    // {guest fn addrs per event, data}. Delivered after dispatch via
    // the borrow-CPU runner (queue-then-deliver, never re-entrant).
    struct WlListener {
        std::vector<uint64_t> fns;
        uint64_t data = 0;
    };
    std::unordered_map<uint64_t, WlListener> wl_listeners_;
    DisplayThunk::WlCbRunner wl_cb_runner_;
    DisplayThunk::WlFdPublisher wl_fd_publisher_;
    // Guest-visible scratch page for host→guest string returns
    // (XGetAtomName, glGetString, …). Ring-allocated.
    uint64_t string_cache_base = 0;
    static constexpr uint64_t STRING_CACHE_SIZE = 4096;
    uint32_t string_cache_off = 0;
    std::mutex mu;
    // ── vkMapMemory guest-window bounce bookkeeping (2026-08-21) ──────
    // The host mapping address is meaningless in the guest (a host heap
    // address, outside the guest reservation), so vkMapMemory allocates a
    // bounce in the guest and returns ITS guest address; the guest
    // reads/writes it at full JIT speed. Publish changed guest bytes before
    // GPU-consuming calls, and merge readback after completion waits without
    // erasing unsubmitted guest writes. Explicit flush/invalidate refresh
    // the synchronization baseline for their specified ranges.
    struct VkMapped {
        uint64_t host_ptr;    // host mapping base (a HOST address)
        uint64_t bounce;      // guest address of the window bounce
        uint64_t map_offset;  // offset passed to vkMapMemory
        uint64_t map_size;    // bytes mapped (resolved from VK_WHOLE_SIZE)
        uint64_t alloc_size;  // total VkDeviceMemory allocation size
        std::vector<uint8_t> baseline; // last synchronized host/guest bytes
        // Placed (VK_EXT_map_memory_placed): the driver mapped the whole
        // allocation at `bounce` inside the guest window, so the guest uses
        // the real memory. No baseline and no push/pull; map_offset is 0 and
        // map_size the allocation size, whatever range the guest asked for.
        bool placed = false;
        uint64_t device = 0;  // host VkDevice (placed unmaps need it)
    };
    struct VkAlloc { uint64_t size; uint64_t device; };
    std::unordered_map<uint64_t, VkMapped> vk_maps_;    // memory handle → map
    std::unordered_map<uint64_t, VkAlloc> vk_allocs_;   // handle → allocation
    std::mutex vk_maps_mu;
    // Held for the whole of every step that maps or unmaps guest memory objects on the host: the guest's map, unmap and
    // free, and the ASTC transcoder's own map of staging memory. A driver keeps one mapping per memory object, so an
    // unmap that crosses another thread's map takes that one away. Taken before vk_maps_mu, never inside it.
    std::mutex vk_map_calls_mu;
    // ── Placed memory maps (VulkanPlacedMemory.cpp) ──────────────────
    // Devices created with VK_EXT_map_memory_placed + memoryUnmapReserve,
    // with their vkMapMemory2KHR/vkUnmapMemory2KHR. Guarded by vk_maps_mu.
    struct VkPlacedDevice { void* map2; void* unmap2; uint64_t alignment; };
    std::unordered_map<uint64_t, VkPlacedDevice> vk_placed_devices_;
    void* vk_lib_ = nullptr;  // host libvulkan handle (resolved at registration)
    // ASTC and ETC2 textures for hosts without them (VulkanTextures.cpp), made on first use.
    std::once_flag vk_textures_once_;
    std::unique_ptr<VulkanTextures> vk_textures_;
    VulkanTextures* textures() {
        std::call_once(vk_textures_once_, [this] { vk_textures_ = std::make_unique<VulkanTextures>(*this); });
        return vk_textures_.get();
    }
    // Storage for a vkCreateDevice create info extended with the placed
    // extension; it must outlive the host call.
    struct VkPlacedDeviceRequest {
        struct Features { int32_t sType; const void* pNext; uint32_t placed, range, reserve; } features{};
        uint8_t info[72] = {};  // VkDeviceCreateInfo (LP64)
        std::vector<const char*> extensions;
        uint64_t alignment = 0;
        bool active = false;
    };
    // Rewrites `info_arg` (a host VkDeviceCreateInfo*) when the physical
    // device supports placed maps; false leaves it untouched.
    bool vk_placed_prepare(uint64_t physical, uint64_t& info_arg, VkPlacedDeviceRequest& req);
    void vk_placed_register(uint64_t device, uint64_t alignment);
    // Maps a whole allocation at a fresh guest range; 0 when it cannot.
    uint64_t vk_placed_map(uint64_t device, uint64_t memory, uint64_t alloc_size);
    // Unmaps (keeping the range reserved), restores guest memory there and
    // releases the range. Called without vk_maps_mu.
    void vk_placed_unmap(uint64_t device, uint64_t memory, uint64_t base, uint64_t size);
    void vk_placed_release_device(uint64_t device);
    // Says once per distinct reason why a map keeps its bounce.
    static void vk_placed_note(const char* reason);
    // Handles a driver dereferences without a check: a null, destroyed or corrupt one would end the host process, so the
    // calls that use them look here first (VulkanCall.cpp). Every such handle is made by a command the thunk serves.
    VulkanHandleMap vk_desc_sets_;
    VulkanHandleMap vk_render_passes_;
    VulkanHandleMap vk_framebuffers_;
    // The objects a command's device is found from; the value is the VulkanDevice.
    VulkanHandleMap vk_device_handles_;
    VulkanHandleMap vk_queues_;
    VulkanHandleMap vk_command_buffers_;
    // Command buffers whose vkCmdBeginRenderPass was refused (null render pass or framebuffer): they have no pass to end
    // or draw into, and the driver faults on the matching end or draw. Nothing more is recorded on them until
    // vkBeginCommandBuffer, a reset or a free. The count spares the common case the lock.
    std::unordered_set<uint64_t> vk_cmd_no_pass_;
    std::atomic<size_t> vk_no_pass_count_{0};
    std::mutex vk_no_pass_mu;
    void vk_no_pass_set(uint64_t command_buffer) {
        std::lock_guard<std::mutex> g(vk_no_pass_mu);
        vk_cmd_no_pass_.insert(command_buffer);
        vk_no_pass_count_.store(vk_cmd_no_pass_.size(), std::memory_order_relaxed);
    }
    void vk_no_pass_clear(const uint64_t* command_buffers, size_t count) {
        if (!vk_no_pass_count_.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> g(vk_no_pass_mu);
        for (size_t i = 0; i < count; i++) vk_cmd_no_pass_.erase(command_buffers[i]);
        vk_no_pass_count_.store(vk_cmd_no_pass_.size(), std::memory_order_relaxed);
    }
    bool vk_no_pass(uint64_t command_buffer) {
        if (!vk_no_pass_count_.load(std::memory_order_relaxed)) return false;
        std::lock_guard<std::mutex> g(vk_no_pass_mu);
        return vk_cmd_no_pass_.count(command_buffer) != 0;
    }
    // Cached host vkUnmapMemory (resolved in register_known_symbols_ from
    // the VK family handle). The map/unmap/free arms need it directly:
    // calling the MAP arm's own entry.host_fn as a 2-arg unmap invokes
    // vkMapMemory with garbage regs (ppData write through a garbage
    // pointer). Written once before initialized=true; never rewritten.
    void* vk_unmap_host_ = nullptr;
    std::atomic<bool> vk_android_frames_{false};  // AndroidFrame.cpp has put a swapchain on an Android window
    // Instances, physical devices and devices (VulkanHostFunctions.cpp), under vk_objects_mu.
    std::mutex vk_objects_mu;
    std::atomic<uint32_t> vk_instance_api_version_{0x0100};        // what the latest vkCreateInstance asked for
    std::unordered_map<uint64_t, uint32_t> vk_instance_versions_;  // instance -> what it asked for
    std::unordered_map<uint64_t, uint64_t> vk_physical_owner_;     // physical device -> the instance that enumerated it
    std::unordered_map<uint64_t, std::unique_ptr<VulkanDevice>> vk_devices_;
    void vk_instance_created(uint64_t instance, uint32_t version);
    void vk_physical_devices_noted(uint64_t instance, const uint64_t* devices, uint32_t count);
    void vk_instance_released(uint64_t instance);
    void vk_device_created(uint64_t device, uint64_t physical_device, const VkDeviceCreateInfo& info);
    void vk_device_released(uint64_t device);
    // The device of a VkDevice, VkQueue or VkCommandBuffer; nullptr when the thunk did not see it made.
    VulkanDevice* vk_device_of(thunk::VkObject kind, uint64_t object) const;
    // The host function for a command on `object`, its first argument; `device` is that object's when already known.
    // nullptr: the command must be refused.
    void* vk_host_function(const SymbolEntry& entry, uint64_t object, VulkanDevice* device = nullptr);
    void* vk_ask_device(const SymbolEntry& entry, const VulkanDevice& device) const;
    void* vk_ask_instance(const char* command, uint64_t instance, bool aliases = true) const;
    // The row that serves a command or one of its aliases; nullptr for neither.
    size_t vk_table_ = 0;  // libvulkan's place in libs_
    const SymbolEntry* vk_symbol(const char* name) const {
        const LibTable& table = libs_[vk_table_];
        if (const SymbolEntry* entry = table.find(name)) return entry;
        const char* target = thunk::vk_alias_target(name);
        return target ? table.find(target) : nullptr;
    }
    // Live bytes available at guest addr inside a tracked allocation.
    // Untracked bases (stack/brk/elf via map_range) are allowed up to the
    // next tracked neighbor so a write never sprays into tracked heap.
    // 0 = nothing safe (must not touch).
    size_t live_room(uint64_t g, size_t want) const {
        return mem ? mem->allocation_room(g, want, true) : 0;
    }
    // Strict variant for mmap_alloc'd bounces: an address that is NOT inside
    // ANY tracked allocation (freed / untracked / reused) is never safe to
    // touch — return 0. live_room's untracked allowance exists only for
    // guest stack/brk structs (pNext writeback), which are never bounces; a
    // stale bounce is always mmap_alloc'd, so "not tracked" means the range
    // was handed back and may now hold a live guest allocation. Mirrors the
    // gl safe_writeback_all skip-untracked rule (GraphicThunk/Dispatch.cpp).
    size_t tracked_room(uint64_t g, size_t want) const {
        return mem ? mem->allocation_room(g, want, false) : 0;
    }
    // Placed maps need no synchronization: only bounces make push/pull worth
    // doing.
    bool has_bounce_maps_locked() const {
        for (const auto& kv : vk_maps_)
            if (!kv.second.placed) return true;
        return false;
    }
    // Publish changed guest bytes to host mappings before submits/presents.
    // With placed maps the common case has no bounce and returns at once.
    void vk_sync_push_all() {
        std::lock_guard<std::mutex> g(vk_maps_mu);
        if (!has_bounce_maps_locked()) return;
        for (auto& kv : vk_maps_) {
            VkMapped& m = kv.second;
            if (m.placed || !m.map_size || !m.host_ptr) continue;
            if (!tracked_room(m.bounce, static_cast<size_t>(m.map_size)))
                continue;  // stale bounce: never push from reused heap
            uint8_t* src = mem->guest_to_host_ptr(m.bounce);
            if (src)
                vk_mapped::mapped_push(reinterpret_cast<uint8_t*>(m.host_ptr), src,
                                       m.baseline.data(), m.map_size);
        }
    }
    // Merge host readback after completion waits, preserving guest writes
    // prepared for later submits (including writes in other allocations).
    // Same no-bounce fast path as the push side.
    void vk_sync_pull_all() {
        std::lock_guard<std::mutex> g(vk_maps_mu);
        if (!has_bounce_maps_locked()) return;
        for (auto& kv : vk_maps_) {
            VkMapped& m = kv.second;
            if (m.placed || !m.map_size || !m.host_ptr) continue;
            if (!tracked_room(m.bounce, static_cast<size_t>(m.map_size)))
                continue;  // stale bounce: never pull into reused heap
            uint8_t* dst = mem->guest_to_host_ptr(m.bounce);
            if (dst)
                vk_mapped::mapped_pull(reinterpret_cast<const uint8_t*>(m.host_ptr), dst,
                                       m.baseline.data(), m.map_size);
        }
    }
    uint64_t cache_host_string_(const char* host_str) {
        if (!mem || !string_cache_base || !host_str) return 0;
        size_t len = std::strlen(host_str) + 1;
        if (len > STRING_CACHE_SIZE) len = STRING_CACHE_SIZE;
        if (string_cache_off + len > STRING_CACHE_SIZE)
            string_cache_off = 0;
        uint64_t guest = string_cache_base + string_cache_off;
        mem->write(guest, host_str, len);
        string_cache_off = static_cast<uint32_t>(
            (string_cache_off + len + 7u) & ~7u);
        return guest;
    }
};

// Proxy symbols that need an SDL window (Proxy.cpp).
bool proxy_symbol_needs_sdl(const std::string& sym_name);
}  // namespace arm64emu
