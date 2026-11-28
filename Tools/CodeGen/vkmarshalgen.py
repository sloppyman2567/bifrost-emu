#!/usr/bin/env python3
"""vkmarshalgen.py — generate Vulkan deep-marshal descriptors from vk.xml.

For an allowlist of commands whose dynamically-sized/nested parameters are
currently dispatched as plain 'p' (a host-driver crash waiting for a
multi-element array), emit:

  - per-struct descriptor tables (size + pointer-field map), where every
    pointer field records how to find its element count (same-struct u32
    count member offset, or fixed);
  - per-command "plans": which argument indices hold arrays of which
    struct descriptor, and which register holds the element count.

The runtime consumer lives in DisplayThunk.cpp (policy VK_CMD_DEEP):
a two-pass staging marshal (dry size pass, then fill) into a VkStage
arena, replacing guest pointers with host pointers before the host call.
All covered vkCmd*/device commands are INPUT-ONLY, so there is no
writeback.

Layouts come from vkxml.layout_all(), already validated byte-for-byte
against the vendored vulkan_core.h (see vk_layout validation).

Usage: python3 Tools/CodeGen/vkmarshalgen.py <vk.xml> <out.hpp>
       python3 Tools/CodeGen/vkmarshalgen.py --check <vk.xml> <out.hpp>
"""
import sys
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vkxml import parse_registry, layout_all

# Commands converted to VK_CMD_DEEP / VK_CMD_DEEP_OUT. The count parameter
# for each dynamic array is derived AUTOMATICALLY from the registry's
# len="..." attribute (matched against sibling parameter names) — no
# hand-maintained indices. RAW = byte-counted void* handled specially.
#
# Direction is derived per pointer parameter ("auto"):
#   - count sibling in a REGISTER            → plain IN staging (out=0)
#   - count sibling is a POINTER (u32*)      → enumeration: the host
#     writes the actual count through it; staged array + count are
#     copied back after the call (out=1)
#   - no counted sibling but the param is non-const (void* pData) →
#     copyback-only raw staging (out=2)
CMD_PLANS = {
    'vkCmdSetViewport': None, 'vkCmdSetScissor': None,
    'vkCmdPipelineBarrier': None, 'vkCmdClearAttachments': None,
    'vkCmdClearColorImage': None, 'vkCmdClearDepthStencilImage': None,
    'vkCmdCopyBuffer': None, 'vkCmdCopyImage': None,
    'vkCmdCopyBufferToImage': None, 'vkCmdCopyImageToBuffer': None,
    'vkCmdExecuteCommands': None, 'vkCmdWaitEvents': None,
    'vkResetFences': None,
    # A2: enumerations (OUT) + IN arrays dispatched as plain 'p' before
    'vkEnumeratePhysicalDevices': None,
    'vkGetSwapchainImagesKHR': None,
    'vkGetPhysicalDeviceSurfaceFormatsKHR': None,
    'vkGetPhysicalDeviceSurfacePresentModesKHR': None,
    'vkGetPhysicalDeviceQueueFamilyProperties': None,
    'vkGetQueryPoolResults': None,
    'vkFreeCommandBuffers': None, 'vkFreeDescriptorSets': None,
    'vkCmdBindDescriptorSets': None, 'vkCmdBindVertexBuffers': None,
    'vkCmdUpdateBuffer': None, 'vkCmdPushConstants': None,
    # C1 modern rows (flat top-level arrays only). NOTE: the WithCount /
    # BindVertexBuffers2 aliases are EXT (extended_dynamic_state), not KHR.
    'vkCmdBindVertexBuffers2': None,
    'vkCmdBindVertexBuffers2EXT': None,
    'vkCmdSetViewportWithCount': None, 'vkCmdSetViewportWithCountEXT': None,
    'vkCmdSetScissorWithCount': None, 'vkCmdSetScissorWithCountEXT': None,
    # Phase B batch 4: submit + descriptor-update batches (auto-derived
    # struct arrays)
    'vkQueueSubmit': None,
    'vkQueueSubmit2': None, 'vkQueueSubmit2KHR': None,
    'vkUpdateDescriptorSets': None,
    # Phase B batch 5: fence waits
    'vkWaitForFences': None,
    # Registry-wide pass (vkcoverage.py): flat/nested arrays whose count
    # is a sibling parameter, plus layer/device-group enumerations.
    'vkBindBufferMemory2': None, 'vkBindImageMemory2': None,
    'vkEnumerateInstanceLayerProperties': None,
    'vkEnumerateDeviceLayerProperties': None,
    'vkEnumeratePhysicalDeviceGroups': None,
    'vkMergePipelineCaches': None, 'vkGetPipelineCacheData': None,
    'vkCmdWaitEvents2': None, 'vkCmdPushDescriptorSet': None,
    'vkCmdResolveImage': None,
}

# Create-style commands (Phase B batches 1–3): create/record shape with
# pCreateInfo-style params. Ref roles are DERIVED per parameter:
#   - const pointer to a described struct        -> out=4 STRUCT_IN
#     (count from the param's len= sibling when present, else single)
#   - const VkAllocationCallbacks*               -> out=3 NULLIFY
#   - non-const handle-typed pointer             -> out=5 OUT_HANDLE(S)
CMD_CREATE_PLANS = {
    'vkCreateShaderModule', 'vkCreatePipelineLayout',
    'vkCreateDescriptorPool', 'vkCreateFramebuffer',
    # Phase B batch 2: nested attachment/subpass/binding trees — the
    # generated recursion consumes them wholesale
    'vkCreateRenderPass', 'vkCreateDescriptorSetLayout',
    # Phase B batch 3: pipeline trees (pName strings, specialization
    # blobs, state sub-structs) + OUT handle arrays
    'vkCreateGraphicsPipelines', 'vkCreateComputePipelines',
    # Phase B batch 4: OUT array whose count lives INSIDE the staged
    # struct (pDescriptorSets count = pAllocateInfo->descriptorSetCount)
    'vkAllocateDescriptorSets',
    # Phase B batch 5
    'vkCreateInstance', 'vkCreateDevice',
    'vkAllocateCommandBuffers',
    # Registry-wide pass (vkcoverage.py): input-only commands whose whole
    # payload is one const struct (or two) with interior arrays, plus the
    # SDK-style create/query shapes.
    'vkCmdBeginRendering', 'vkCmdPipelineBarrier2', 'vkCmdSetEvent2',
    'vkCmdPushConstants2', 'vkCmdPushDescriptorSet2',
    'vkCmdBeginRenderPass2', 'vkCmdEndRenderPass2', 'vkCmdNextSubpass2',
    'vkCmdCopyBuffer2', 'vkCmdCopyImage2', 'vkCmdBlitImage2',
    'vkCmdResolveImage2', 'vkCmdCopyBufferToImage2',
    'vkCmdCopyImageToBuffer2',
    'vkCmdBindDescriptorSets2',
    'vkCmdSetRenderingAttachmentLocations',
    'vkCmdSetRenderingInputAttachmentIndices',
    # Images carry a pNext chain once the app knows the driver takes
    # external (Android hardware buffer) memory: VkExternalMemoryImageCreateInfo
    # and friends are guest pointers RADV would dereference (Zenless Zone Zero
    # faulted inside libvulkan_radeon vkCreateImage, 2026-11-06).
    'vkCreateImage',
    'vkCreateRenderPass2', 'vkCreateSamplerYcbcrConversion',
    'vkCreateDescriptorUpdateTemplate', 'vkCreatePrivateDataSlot',
    'vkGetDeviceQueue2', 'vkWaitSemaphores',
    # Create infos that carry a pNext chain (and, for swapchains, a queue
    # family array). These were plain VULKAN rows, which copied only the top
    # struct: Zenless Zone Zero's VkImageViewCreateInfo chain reached RADV as
    # a guest pointer (host fault in libvulkan_radeon, 2026-11-06).
    # vkxmlcheck.py now rejects such a row unless it names a hand arm.
    'vkCreateImageView', 'vkCreateBuffer', 'vkCreateBufferView',
    'vkCreateSampler', 'vkCreateFence', 'vkCreateSemaphore', 'vkCreateEvent',
    'vkCreateQueryPool', 'vkCreateCommandPool', 'vkCreatePipelineCache',
    'vkCreateSwapchainKHR', 'vkCreateHeadlessSurfaceEXT',
    'vkCreateAccelerationStructureKHR',
}

# Destroy/free entry points whose only pointer parameter is the guest's
# VkAllocationCallbacks. That struct carries GUEST function pointers, so the
# host call gets nullptr — the same rule the create plans apply (out=3).
CMD_NULLIFY_PLANS = {
    'vkDestroyBufferView', 'vkDestroyDescriptorUpdateTemplate',
    'vkDestroyPrivateDataSlot', 'vkDestroySamplerYcbcrConversion',
    'vkDestroyInstance', 'vkDestroyDevice', 'vkDestroySwapchainKHR',
    'vkDestroyCommandPool', 'vkDestroyImage', 'vkDestroyImageView',
    'vkDestroyBuffer', 'vkDestroyRenderPass', 'vkDestroyFramebuffer',
    'vkDestroyShaderModule', 'vkDestroyPipelineCache', 'vkDestroyPipeline',
    'vkDestroyPipelineLayout', 'vkDestroyDescriptorSetLayout',
    'vkDestroyDescriptorPool', 'vkDestroyFence', 'vkDestroySemaphore',
    'vkDestroyEvent', 'vkDestroyQueryPool', 'vkDestroySampler',
    'vkDestroySurfaceKHR', 'vkDestroyAccelerationStructureKHR',
}

# Vulkan 1.1 query/create shapes: a const input struct (staged, out=4), an
# optional allocator (nulled, out=3) and a struct the driver FILLS (out=6),
# or a struct array whose count lives behind a guest u32* (out=7). The
# runtime publishes those results field-wise, restoring the guest's own
# pointer values (see Dispatch.cpp vk_out_struct_back).
CMD_STRUCT_IO_PLANS = {
    'vkGetBufferMemoryRequirements2', 'vkGetImageMemoryRequirements2',
    'vkGetDeviceBufferMemoryRequirements', 'vkGetDeviceImageMemoryRequirements',
    'vkGetDeviceImageSparseMemoryRequirements',
    'vkGetImageSparseMemoryRequirements', 'vkGetImageSparseMemoryRequirements2',
    'vkGetPhysicalDeviceMemoryProperties2',
    'vkGetPhysicalDeviceFormatProperties2',
    'vkGetPhysicalDeviceImageFormatProperties2',
    'vkGetPhysicalDeviceExternalBufferProperties',
    'vkGetPhysicalDeviceExternalFenceProperties',
    'vkGetPhysicalDeviceExternalSemaphoreProperties',
    'vkGetPhysicalDeviceQueueFamilyProperties2',
    'vkGetPhysicalDeviceSparseImageFormatProperties',
    'vkGetPhysicalDeviceSparseImageFormatProperties2',
    'vkGetPhysicalDeviceToolProperties',
    'vkGetImageSubresourceLayout2', 'vkGetRenderingAreaGranularity',
    'vkGetDescriptorSetLayoutSupport',
    'vkGetBufferDeviceAddress', 'vkGetBufferOpaqueCaptureAddress',
    'vkGetDeviceMemoryOpaqueCaptureAddress',
    'vkCopyImageToImage', 'vkCopyImageToMemory', 'vkCopyMemoryToImage',
    'vkTransitionImageLayout', 'vkQueueBindSparse',
    # Info structs with pNext chains, formerly plain VULKAN rows.
    'vkSignalSemaphore', 'vkAcquireNextImage2KHR',
    'vkGetPhysicalDeviceSurfaceCapabilities2KHR',
    'vkGetDeviceGroupPresentCapabilitiesKHR',
    # Debug labels and object names carry a string Mesa copies.
    'vkCmdBeginDebugUtilsLabelEXT', 'vkSetDebugUtilsObjectNameEXT',
    'vkGetBufferDeviceAddressKHR',
}
# vkQueuePresentKHR STAYS a hand arm by design (plan Phase B item 5):
# pResults needs FIELD-level OUT semantics inside the staged struct,
# which plans do not express — plus present-mode/PCWFC behavior.

# For out=5 refs whose count comes from a member of the staged STRUCT_IN
# struct (count_arg=0xFE): command -> count-member name. The offset is
# resolved against that plan's STRUCT_IN descriptor.
CMD_OUT_COUNT_MEMBER = {
    'vkAllocateDescriptorSets': 'descriptorSetCount',
    'vkAllocateCommandBuffers': 'commandBufferCount',
}

HEADER = r"""// VulkanMarshal.hpp — GENERATED. DO NOT EDIT.
//
// Generated by Tools/CodeGen/vkmarshalgen.py from the Khronos vk.xml
// registry (ThirdParty/VulkanHeaders/registry/vk.xml). Struct sizes/layouts
// are validated against vulkan_core.h by the generator self-test.
//
// Consumed by DisplayThunk's VK_CMD_DEEP policy: a two-pass staging
// deep-marshal for command-batch parameters (barrier arrays, copy
// regions, clears, handle arrays...) that plain pointer translation
// cannot express.
#pragma once
#include <cstdint>
#include <cstddef>

namespace arm64emu {
namespace thunk {

enum : uint8_t {
    VKM_NONE = 0,
    VKM_STRUCT = 1,     // pointee is another descriptor
    VKM_HANDLE = 2,     // opaque handle(s) — copy verbatim
    VKM_RAW = 3,        // untyped bytes (void*)

    VKM_PNEXT = 0x80,   // FLAG (OR'd into elem): this field is a pNext
                        // chain link — walk it via vk_find_struct_by_stype
    VKM_STR = 0x40,     // FLAG: NUL-terminated char* — stage strlen+1
    VKM_STRARR = 0x20,  // FLAG: array of NUL-terminated char* — stage the
                        // pointer array PLUS every string (elem_size 8)
};

struct VkFieldDesc {
    uint16_t off;          // byte offset of the pointer member
    uint8_t  elem;         // VKM_* (+ flag bits)
    uint16_t elem_size;    // bytes per element (struct elems can exceed 255)
    int16_t  elem_struct;  // descriptor index when elem == VKM_STRUCT
    uint16_t count_off;    // offset of u32 count member in THIS struct
                           // (0xFFFF = use fixed_count)
    uint32_t fixed_count;  // element count when count_off == 0xFFFF
};

struct VkStructDesc {
    const char* name;
    uint16_t size;
    const VkFieldDesc* fields;
    uint16_t nfields;
};

struct VkPlanRef {
    uint8_t arg;           // register/args index of the array pointer
    uint8_t count_arg;     // register/args index holding the count
                           // (0xFF = single element; 0xFE = count is a
                           // u32 member of the staged struct at aux)
    uint8_t count_in_bytes;// 1 = count is a BYTE count (raw buffers)
    uint8_t out;           // 0 = input staging
                           // 1 = enumeration: count_arg is a guest u32*
                           //     pointer — host writes the actual count;
                           //     copy back min(staged, actual) elements
                           //     AND the count after the host call
                           // 2 = copyback-only (non-const raw pData)
                           // 3 = NULLIFY: write nullptr into this arg
                           // 4 = STRUCT_IN: stage struct(s) of `desc` at
                           //     args[arg] — count = args[count_arg]
                           //     (count_arg 0xFF = exactly one)
                           // 5 = OUT_HANDLE: zeroed bounce; host writes
                           //     handle(s); copied back to the guest
                           //     pointer after a successful call
                           //     (count_arg 0xFF = single handle,
                           //      0xFE = count from staged struct aux)
    uint8_t elem_size;     // bytes per element for desc==nullptr arrays
    uint8_t aux;           // role-specific: byte offset of the count
                           // member for out=5/count_arg=0xFE
    const VkStructDesc* desc;   // nullptr for verbatim byte staging
};

struct VkStypeEntry {
    int32_t stype;         // numeric VK_STRUCTURE_TYPE_* value
    uint16_t desc;         // kVkStructs[] index of the struct layout
};

struct VkCmdPlan {
    const char* name;
    uint8_t nrefs;
    const VkPlanRef* refs;
};

{STRUCT_TABLES}

// sentinel: opaque 8-byte element (handle arrays) copied verbatim
inline constexpr VkStructDesc kVkHandleElem = {
    "<handle>", 8, nullptr, 0};

inline constexpr VkStructDesc kVkStructs[] = {
{STRUCT_ROWS}
};

inline constexpr size_t kVkStructCount =
    sizeof(kVkStructs) / sizeof(kVkStructs[0]);

inline const VkStructDesc* vk_find_struct(const char* name) {
    for (size_t i = 0; i < kVkStructCount; i++)
        if (__builtin_strcmp(kVkStructs[i].name, name) == 0)
            return &kVkStructs[i];
    return nullptr;
}

{PLAN_TABLES}

inline constexpr VkCmdPlan kVkCmdPlans[] = {
{PLAN_ROWS}
};

inline constexpr size_t kVkCmdPlanCount =
    sizeof(kVkCmdPlans) / sizeof(kVkCmdPlans[0]);

inline const VkCmdPlan* vk_find_cmd_plan(const char* name) {
    for (size_t i = 0; i < kVkCmdPlanCount; i++)
        if (__builtin_strcmp(kVkCmdPlans[i].name, name) == 0)
            return &kVkCmdPlans[i];
    return nullptr;
}

// sType → struct-descriptor index for EVERY chainable struct in the
// registry (sorted ascending; binary search). Unknown sTypes are not
// present — callers truncate the chain there.
{VERSION_TABLE}

{STYPE_TABLE}

inline constexpr size_t kVkStypeCount =
    sizeof(kVkStypeIndex) / sizeof(kVkStypeIndex[0]);

inline const VkStructDesc* vk_find_struct_by_stype(int32_t stype) {
    size_t lo = 0, hi = kVkStypeCount;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (kVkStypeIndex[mid].stype < stype) lo = mid + 1;
        else hi = mid;
    }
    if (lo < kVkStypeCount && kVkStypeIndex[lo].stype == stype)
        return &kVkStructs[kVkStypeIndex[lo].desc];
    return nullptr;
}

} // namespace thunk
} // namespace arm64emu
"""


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    check = '--check' in sys.argv[1:]
    xml_path = args[0] if len(args) > 0 else \
        'ThirdParty/VulkanHeaders/registry/vk.xml'
    out_path = args[1] if len(args) > 1 else \
        'Include/Generated/VulkanMarshal.hpp'
    reg = parse_registry(xml_path)
    layouts = layout_all(reg)
    # Structs with C bitfields have no computable natural-alignment
    # layout here (vk.xml models them as separate members) — remove them
    # so plans never reference them and the sType map omits them (guest
    # pNext chains truncate at unknown entries: safe).
    for n in reg.get('bitfield_structs', set()):
        layouts.pop(n, None)

    # ── collect needed structs (closure over plans) ──────────────────
    needed = {}       # struct name -> list of (offset, FieldPtr-like info)
    order = []
    def member_offset(lay, mname):
        # recompute offsets to find the count member's byte position.
        # mname may be a dotted path ('stage.dataSize') addressing a
        # member inside a BY-VALUE embedded struct — flattened ptr
        # fields (vkxml.layout_struct) emit counts in that form.
        def au(v, a):
            return (v + a - 1) & ~(a - 1)

        def walk(l, parts):
            off = 0
            for m in reg['structs'][l.name]:
                cnt = m.array_len
                if m.is_ptr:
                    off = au(off, 8)
                    o = off
                    off += 8 * (cnt or 1)
                    if not parts[1:] and m.name == parts[0]:
                        return o
                    continue
                if m.type in layouts:
                    sub = layouts[m.type]
                    esz, eal = sub.size, sub.align
                else:
                    from vkxml import SCALAR_SIZES
                    esz = SCALAR_SIZES.get(m.type)
                    if esz is None and m.type in reg['handles']:
                        esz = 8
                    if esz is None and m.type in reg['enum_names']:
                        esz = 4
                    if esz is None and m.type in reg['bitmask_names']:
                        esz = 8 if m.type in reg['bitmask64'] else 4
                    eal = min(esz or 1, 8)
                if esz is None:
                    return None
                off = au(off, eal)
                o = off
                off += esz * (cnt or 1)
                if m.name == parts[0]:
                    if parts[1:]:
                        if m.type not in layouts:
                            return None
                        inner = walk(layouts[m.type], parts[1:])
                        return None if inner is None else o + inner
                    return o
            return None

        return walk(lay, mname.split('.'))

    def want_struct(name):
        if name in needed:
            return True
        lay = layouts.get(name)
        if lay is None:
            return False
        needed[name] = True
        order.append(name)
        return True

    plans = {}
    for cmd in CMD_PLANS:
        c = reg['commands'].get(cmd)
        if c is None:
            print(f'WARN: {cmd} not in registry', file=sys.stderr)
            continue
        plist = []
        ok = True
        for pidx, p in enumerate(c.params):
            if not p.is_ptr:
                continue
            ln = p.len_ or ''
            # resolve len expression to a sibling parameter (the count
            # may itself be a pointer for enumeration-style commands)
            cidx = None
            count_is_ptr = False
            base = ln.split(',')[0].strip()
            for j, q in enumerate(c.params):
                if q.name == base:
                    cidx = j
                    count_is_ptr = q.is_ptr > 0
                    break
            # direction ("auto", see CMD_PLANS comment)
            if cidx is not None and count_is_ptr:
                out = 1     # enumeration: count written through a pointer
            elif not p.const:
                out = 2     # non-const data pointer: copy back after call
            else:
                out = 0     # plain input staging
            byte_count = False
            if out == 2 and cidx is not None:
                # byte counts arrive directly (dataSize); element counts
                # multiply by the element size (pResults)
                cq = c.params[cidx]
                byte_count = cq.type in ('size_t', 'VkDeviceSize')
            if cidx is None:
                if out == 2 and p.type == 'void':
                    # uncounted OUT void* cannot be staged safely — leave
                    # it on the generic bounce path
                    print(f'WARN: {cmd} param {p.name}: uncounted OUT '
                          f'pointer left generic', file=sys.stderr)
                continue
            if p.type == 'void':
                plist.append((pidx, cidx, ('raw', 1, True), out))
                continue
            if p.type in reg['handles']:
                plist.append((pidx, cidx, ('raw', 8, byte_count), out))
                continue
            # NOTE: the struct-layouts check MUST come before the scalar
            # type_size fallback — type_size() resolves struct names too,
            # and a struct staged as flat raw bytes would hand the host
            # driver untranslated interior guest pointers.
            if p.type in layouts:
                want_struct(p.type)
                plist.append((pidx, cidx, p.type, out))
                continue
            from vkxml import type_size
            tsz = type_size(p.type, reg, {})
            if tsz is not None:
                # scalar/enum/bitmask array — stage verbatim
                plist.append((pidx, cidx, ('raw', tsz, byte_count), out))
                continue
            print(f'WARN: {cmd} param {p.name}: no layout for '
                  f'{p.type}', file=sys.stderr)
            ok = False
            break
        if ok:
            plans[cmd] = plist

    CMD_CREATE_PLANS.add('vkCmdBeginRenderPass')

    # ── create-style plans (see CMD_CREATE_PLANS comment) ─────────────
    out_aux = {}   # cmd -> byte offset of count member (count_arg=0xFE)
    # Batch 3 extension: len-carrying params are supported —
    #   - const Struct* WITH len  -> out=4 staging an ARRAY of structs
    #     (count = sibling param named by len; count_arg=0xFF = single)
    #   - Handle* WITH len        -> out=6 OUT handle array written by
    #     the host, copied back after a successful call
    for cmd in sorted(CMD_CREATE_PLANS):
        c = reg['commands'].get(cmd)
        if c is None:
            print(f'WARN: {cmd} not in registry', file=sys.stderr)
            continue
        plist = []
        ok = True
        def sibling_index(name):
            for j, q in enumerate(c.params):
                if q.name == name:
                    return j
            return None
        for pidx, p in enumerate(c.params):
            if not p.is_ptr:
                continue
            ln = (p.len_ or '').split(',')[0].strip()
            cidx = sibling_index(ln) if ln else None
            if not p.const and p.type in reg['handles']:
                plist.append((pidx, cidx if cidx is not None else 0xFF,
                              ('hnd',), 5))          # OUT handle(s)
                continue
            if p.const and p.type == 'VkAllocationCallbacks':
                plist.append((pidx, 0, ('hnd',), 3))       # NULLIFY
                continue
            if p.const and p.type in layouts and \
                    (not p.len_ or cidx is not None):
                want_struct(p.type)
                plist.append((pidx,
                              cidx if cidx is not None else 0xFF,
                              p.type, 4))              # STRUCT_IN (1..n)
                continue
            # anything else on a create-style command is unexpected —
            # fail loudly rather than half-marshal
            print(f'WARN: {cmd} param {p.name} ({p.type}): no create-'
                  f'plan role — command left generic', file=sys.stderr)
            ok = False
            break
        if ok and any(r[3] == 4 for r in plist):
            # count-from-staged-member OUT arrays (count_arg=0xFE):
            # resolve the count member offset against this plan's
            # STRUCT_IN descriptor
            member = CMD_OUT_COUNT_MEMBER.get(cmd)
            if member:
                struct_name = next(r[2] for r in plist if r[3] == 4)
                co = member_offset(layouts[struct_name], member)
                if co is None:
                    print(f'WARN: {cmd}: cannot locate out-count member '
                          f'{member} in {struct_name}', file=sys.stderr)
                    continue
                plist = [r if r[3] != 5 else
                         (r[0], 0xFE, r[2], r[3]) for r in plist]
                out_aux[cmd] = co
            plans[cmd] = plist

    # ── allocator-only destroy/free plans (out=3 NULLIFY) ────────────
    for cmd in sorted(CMD_NULLIFY_PLANS):
        c = reg['commands'].get(cmd)
        if c is None:
            print(f'WARN: {cmd} not in registry', file=sys.stderr)
            continue
        plist = [(pidx, 0, ('hnd',), 3)
                 for pidx, p in enumerate(c.params)
                 if p.is_ptr and p.type == 'VkAllocationCallbacks']
        if plist:
            plans[cmd] = plist

    # ── struct-in / struct-out query plans (out=6/7, see set docs) ────
    for cmd in sorted(CMD_STRUCT_IO_PLANS):
        c = reg['commands'].get(cmd)
        if c is None:
            print(f'WARN: {cmd} not in registry', file=sys.stderr)
            continue
        def sib(name):
            for j, q in enumerate(c.params):
                if q.name == name:
                    return j
            return None
        plist = []
        ok = True
        for pidx, p in enumerate(c.params):
            if not p.is_ptr:
                continue
            ln = (p.len_ or '').split(',')[0].strip()
            cidx = sib(ln) if ln else None
            # scalar/enum count or result pointer (uint32_t* pCount,
            # VkResult* ...) — leave on the generic translate path
            if p.type in ('uint32_t', 'size_t') or \
                    p.type in reg['enum_names']:
                continue
            if p.type == 'VkAllocationCallbacks' and p.const:
                plist.append((pidx, 0, ('hnd',), 3))          # NULLIFY
                continue
            if p.type in layouts and p.const:
                want_struct(p.type)
                plist.append((pidx, cidx if cidx is not None else 0xFF,
                              p.type, 4))                     # STRUCT_IN
                continue
            if p.type in layouts and not p.const:
                want_struct(p.type)
                count_ptr = cidx is not None and c.params[cidx].is_ptr
                plist.append((pidx, cidx if cidx is not None else 0xFF,
                              p.type, 7 if count_ptr else 6))
                continue
            if p.type == 'void' and p.const:
                continue          # generic 'p' translation reads it only
            print(f'WARN: {cmd} param {p.name} ({p.type}): no struct-io '
                  f'role — command left generic', file=sys.stderr)
            ok = False
            break
        if ok and plist:
            plans[cmd] = plist

    # ── chainable structs: EVERY struct with a resolvable sType member
    # gets a descriptor so generated pNext-chain walking covers the full
    # registry, not just the plan closure.
    stype_of = {}     # struct name -> numeric sType value
    for name, members in reg['structs'].items():
        for m in members:
            if m.values and m.values in reg['stypes']:
                stype_of[name] = reg['stypes'][m.values]
                break
    n_chain_added = 0
    for name in sorted(stype_of):
        if want_struct(name):
            n_chain_added += 1

    # closure: recurse into struct-typed pointer fields (covers nested
    # refs of both plan structs and newly-added chainable structs)
    i = 0
    while i < len(order):
        name = order[i]
        i += 1
        lay = layouts[name]
        for pf in lay.ptrs:
            if pf.elem.startswith('struct:'):
                want_struct(pf.elem.split(':', 1)[1])

    # A pointer FIELD doesn't require its pointee to have a computable
    # layout (vk.xml LUNARG funcptr members etc.) — but our descriptors
    # must be complete. Drop any struct whose nested struct refs never
    # registered (iterate: dropping may orphan others). Such structs are
    # also excluded from the sType map below, so the runtime truncates
    # guest chains at them (the safe, documented behavior).
    pruned = []
    changed = True
    while changed:
        changed = False
        for name in list(order):
            bad_ref = False
            for pf in layouts[name].ptrs:
                if pf.elem.startswith('struct:') and \
                        pf.elem.split(':', 1)[1] not in needed:
                    bad_ref = True
                    break
            if bad_ref:
                order.remove(name)
                needed.pop(name, None)
                pruned.append(name)
                changed = True
    for name in pruned:
        print(f'WARN: {name}: pruned (nested struct has no layout)',
              file=sys.stderr)
    stype_of = {k: v for k, v in stype_of.items() if k in needed}

    # ── field descriptors ────────────────────────────────────────────
    struct_index = {n: i for i, n in enumerate(order)}
    tables = []
    rows = []
    for name in order:
        lay = layouts[name]
        fields = []
        for pf in lay.ptrs:
            elem = {'struct': 1, 'handle': 2, 'ptr': 3,
                    'char': 3}.get(pf.elem.split(':')[0], 3)
            elem_struct = 0
            elem_size = 8
            if pf.elem.startswith('struct:'):
                elem_struct = struct_index[pf.elem.split(':', 1)[1]]
                elem = 1
                elem_size = layouts[pf.elem.split(':', 1)[1]].size
            elif pf.elem == 'handle':
                elem, elem_size = 2, 8
            elif pf.elem == 'char':
                elem, elem_size = 3, 1   # treated as verbatim bytes
            elif pf.elem.startswith('scalar:'):
                # typed scalar array (uint32_t*, VkDeviceSize*, ...)
                elem, elem_size = 3, int(pf.elem.split(':', 1)[1])
            if getattr(pf, 'name', '') == 'pNext':
                # chain-link field — runtime walks the guest chain via
                # vk_find_struct_by_stype instead of staging raw bytes
                elem |= 0x80
            elif pf.elem == 'char' and pf.count == 'nullterm':
                # NUL-terminated string — runtime stages strlen+1 bytes
                elem |= 0x40
            elif pf.elem == 'char' and pf.count.startswith('member:'):
                # counted array of strings (ppEnabledExtensionNames &
                # friends) — runtime stages the pointer array AND every
                # string; elem_size stays 8 (slot stride)
                elem, elem_size = 0x60, 8    # STR|STRARR
            if pf.count == 'fixed:1':
                count_off, fixed = 0xFFFF, 1
            elif pf.count == 'nullterm':
                count_off, fixed = 0xFFFF, 1   # single element; NUL-safe
            else:
                mname = pf.count.split(':', 1)[1]
                latex = 'latexmath' in mname
                co = member_offset(lay, mname.split('.')[0])
                if co is None and latex:
                    # len="latexmath:[\textrm{codeSize} \over 4]" etc.:
                    # recover the referenced member name and stage the
                    # buffer BYTE-granular (elem_size=1) so the full
                    # byte count is staged regardless of the divisor
                    import re as _re
                    for ident in _re.findall(r'[A-Za-z_]\w*', mname):
                        co = member_offset(lay, ident)
                        if co is not None:
                            elem, elem_size = 3, 1
                            break
                if co is None:
                    print(f'WARN: {name}: cannot locate count member '
                          f'{mname}', file=sys.stderr)
                    continue
                count_off, fixed = co, 0
            fields.append((pf.offset, elem, elem_size, elem_struct,
                           count_off, fixed))
        if fields:
            arr_name = f'kFields_{name}'
            tables.append(
                f'inline constexpr VkFieldDesc {arr_name}[] = {{\n' +
                ''.join(
                    f'    {{{off},{el},{esz},{est},'
                    f'{("0x%04X" % co) if co != 0xFFFF else str(co)},{fx}}},\n'
                    for (off, el, esz, est, co, fx) in fields) +
                '};')
            rows.append(f'    {{"{name}", {lay.size}, {arr_name}, '
                        f'{len(fields)}}},')
        else:
            rows.append(f'    {{"{name}", {lay.size}, nullptr, 0}},')

    plan_tables, plan_rows = [], []
    for cmd, plist in plans.items():
        refs = []
        for (pidx, cidx, sname, out) in plist:
            if out == 3:
                # NULLIFY: no descriptor, no count
                refs.append(f'    {{{pidx},0,0,{out},8,0,nullptr}},')
                continue
            if out == 5:
                # OUT_HANDLE(S): count_arg = len sibling (0xFF = single,
                # 0xFE = count member inside the staged struct at aux)
                aux = out_aux.get(cmd, 0)
                refs.append(f'    {{{pidx},{cidx},0,{out},8,{aux},nullptr}},')
                continue
            if isinstance(sname, tuple):
                if sname[0] == 'hnd':
                    refs.append(f'    {{{pidx},{cidx},0,{out},8,0,nullptr}},')
                    continue
                _, esz, bc = sname
                refs.append(f'    {{{pidx},{cidx},{1 if bc else 0},'
                            f'{out},{esz},0,nullptr}},')
                continue
            desc = f'&kVkStructs[{struct_index[sname]}]' if sname else 'nullptr'
            refs.append(f'    {{{pidx},{cidx},0,{out},8,0,{desc}}},')
        arr = f'kRefs_{cmd}'
        plan_tables.append(
            f'inline constexpr VkPlanRef {arr}[] = {{\n' +
            '\n'.join(refs) + '\n};')
        plan_rows.append(f'    {{"{cmd}", {len(plist)}, {arr}}},')

    # sType → descriptor index (sorted ascending for binary search;
    # duplicate values deduped — keep the first struct alphabetically)
    stype_rows = sorted(
        ((v, k) for k, v in stype_of.items() if k in struct_index),
        key=lambda t: (t[0], t[1]))
    seen_st = {}
    entries = []
    for v, k in stype_rows:
        if v in seen_st:
            continue
        seen_st[v] = k
        entries.append((v, struct_index[k]))
    stype_table = (
        'inline constexpr VkStypeEntry kVkStypeIndex[] = {\n' +
        ''.join(f'    {{{v},{i}}},\n' for (v, i) in entries) +
        '};')

    cmds = reg.get('commands', {})

    def _device_level(cname):
        c = cmds.get(cname)
        return bool(c and c.params and c.params[0].type == 'VkDevice')

    version_rows = sorted((k, v[0], v[1], _device_level(k))
                          for k, v in reg.get('core_versions', {}).items())
    # Extension names of promoted device-level commands: (core name, alias,
    # extension, owner). Owner is the first parameter, the object the call's
    # device is found from.
    owners = {'VkDevice': 0, 'VkCommandBuffer': 1, 'VkQueue': 2}
    ext_cmds = reg.get('extension_commands', {})
    alias_rows = []
    for aname, c in cmds.items():
        target = c.alias
        if not target or aname not in ext_cmds:
            continue
        ver = reg.get('core_versions', {}).get(target)
        if not ver or ver <= (1, 0) or not c.params or \
                c.params[0].type not in owners:
            continue
        for ext in ext_cmds[aname]:
            alias_rows.append((target, aname, ext, owners[c.params[0].type]))
    alias_rows.sort()

    version_table = (
        '// Minimum core API version of each command (extension-only commands\n'
        '// are absent). A device-level core command newer than the instance\n'
        '// apiVersion must not be called by that name: vkGetDeviceProcAddr may\n'
        '// answer NULL for it, and the loader slot is then null (the host dies\n'
        '// at pc=0). `device` marks the VkDevice commands that are refused\n'
        '// unless an enabled extension adds them (kVkExtensionAliases).\n'
        '// Instance commands are resolved from the ICD directly and are never\n'
        '// gated.\n'
        'struct VkCoreVersion {\n'
        '    const char* name;\n'
        '    uint8_t major;\n'
        '    uint8_t minor;\n'
        '    bool device;\n'
        '};\n\n'
        'inline constexpr VkCoreVersion kVkCoreVersions[] = {\n' +
        ''.join(f'    {{"{n}", {maj}, {mi}, {str(dev).lower()}}},\n'
                for n, maj, mi, dev in version_rows) +
        '};\n\n'
        'inline constexpr size_t kVkCoreVersionCount =\n'
        '    sizeof(kVkCoreVersions) / sizeof(kVkCoreVersions[0]);\n\n'
        'inline bool vk_core_version(const char* name, uint8_t* major,\n'
        '                            uint8_t* minor, bool* device) {\n'
        '    size_t lo = 0, hi = kVkCoreVersionCount;\n'
        '    while (lo < hi) {\n'
        '        size_t mid = (lo + hi) / 2;\n'
        '        int c = __builtin_strcmp(kVkCoreVersions[mid].name, name);\n'
        '        if (c < 0) lo = mid + 1; else hi = mid;\n'
        '    }\n'
        '    if (lo < kVkCoreVersionCount &&\n'
        '        __builtin_strcmp(kVkCoreVersions[lo].name, name) == 0) {\n'
        '        *major = kVkCoreVersions[lo].major;\n'
        '        *minor = kVkCoreVersions[lo].minor;\n'
        '        *device = kVkCoreVersions[lo].device;\n'
        '        return true;\n'
        '    }\n'
        '    return false;\n'
        '}\n\n'
        '// The extension names of device-level commands promoted to core after\n'
        '// 1.0, sorted by core name (a command can come from more than one\n'
        '// extension). An instance older than the promotion reaches the command\n'
        '// only through an enabled extension, by the alias name, so the host\n'
        '// entry is vkGetDeviceProcAddr(device, alias).\n'
        'enum : uint8_t {\n'
        '    VK_OWNER_DEVICE = 0,           // first parameter is the VkDevice\n'
        '    VK_OWNER_COMMAND_BUFFER = 1,\n'
        '    VK_OWNER_QUEUE = 2,\n'
        '};\n\n'
        'struct VkExtensionAlias {\n'
        '    const char* command;    // core name\n'
        '    const char* alias;      // the extension\'s name for it\n'
        '    const char* extension;  // device extension that adds `alias`\n'
        '    uint8_t owner;          // VK_OWNER_*\n'
        '};\n\n'
        'inline constexpr VkExtensionAlias kVkExtensionAliases[] = {\n' +
        ''.join(f'    {{"{n}", "{a}", "{e}", {o}}},\n'
                for n, a, e, o in alias_rows) +
        '};\n\n'
        'inline constexpr size_t kVkExtensionAliasCount =\n'
        '    sizeof(kVkExtensionAliases) / sizeof(kVkExtensionAliases[0]);\n\n'
        '// First row for `command`, or kVkExtensionAliasCount.\n'
        'inline size_t vk_extension_alias_first(const char* command) {\n'
        '    size_t lo = 0, hi = kVkExtensionAliasCount;\n'
        '    while (lo < hi) {\n'
        '        size_t mid = (lo + hi) / 2;\n'
        '        int c = __builtin_strcmp(kVkExtensionAliases[mid].command, command);\n'
        '        if (c < 0) lo = mid + 1; else hi = mid;\n'
        '    }\n'
        '    if (lo < kVkExtensionAliasCount &&\n'
        '        __builtin_strcmp(kVkExtensionAliases[lo].command, command) == 0)\n'
        '        return lo;\n'
        '    return kVkExtensionAliasCount;\n'
        '}\n')

    out = HEADER
    out = out.replace('{VERSION_TABLE}', version_table)
    out = out.replace('{STRUCT_TABLES}', '\n\n'.join(tables))
    out = out.replace('{STRUCT_ROWS}', '\n'.join(rows))
    out = out.replace('{PLAN_TABLES}', '\n\n'.join(plan_tables))
    out = out.replace('{PLAN_ROWS}', '\n'.join(plan_rows))
    out = out.replace('{STYPE_TABLE}', stype_table)
    if check:
        try:
            with open(out_path) as fh:
                current = fh.read()
        except (IOError, OSError):
            current = ""
        if current != out:
            print(f'vkmarshalgen: {out_path} is OUT OF DATE — run '
                  f'`make vkmarshal` (vk.xml changed, generated header '
                  f'not synced)', file=sys.stderr)
            return 1
        print(f'vkmarshalgen: {out_path} is up to date '
              f'({len(order)} structs, {len(plans)} plans)')
        return 0
    with open(out_path, 'w') as fh:
        fh.write(out)
    print(f'wrote {out_path}: {len(order)} struct descriptors '
          f'({n_chain_added} chainable), {len(plans)} command plans, '
          f'{len(entries)} sType entries')
    return 0


if __name__ == '__main__':
    sys.exit(main())
