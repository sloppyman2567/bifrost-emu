#!/usr/bin/env python3
"""vkmarshalgen.py — how every Vulkan command crosses from the guest to the host driver, derived from vk.xml.

Emits Include/Generated/VulkanMarshal.hpp:

  - kVkStructs: size and pointer members of every struct that can cross, with the element count of each pointer;
  - kVkStypeIndex: sType -> struct, for walking pNext chains;
  - kVkCommands: per command its core version, the kind of its first argument and one VkPlanRef per pointer argument
    (which way the data goes, how many elements, which struct);
  - kVkAliases / kVkAliasTargets: other names of a command and the extensions that add them;
  - kVkHiddenExtensions: device extensions the thunk cannot serve completely.

There is no list of commands to keep: derive_refs() reads each parameter's type, const and len= attributes, so a new
vk.xml brings its commands along. A command it cannot express is reported with the reason, and either has a hand arm
(HAND_ARMS) or is not offered; the extensions that need it are then hidden. The runtime side is VulkanStaging.cpp
(structs) and VulkanCall.cpp (commands); vkcoverage.py writes the thunk_dp.txt rows from the same derivation.

Usage: python3 Tools/CodeGen/vkmarshalgen.py [--check] [vk.xml] [out.hpp]
"""
import re
import sys
import os
import xml.etree.ElementTree as ET
from collections import namedtuple
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vkxml import parse_registry, layout_all, pointer_target, member_offset

XML_DEFAULT = 'ThirdParty/VulkanHeaders/registry/vk.xml'
OUT_DEFAULT = 'Include/Generated/VulkanMarshal.hpp'

# Commands with code of their own in DisplayThunk/Vulkan.cpp; their thunk_dp.txt rows are written by hand.
HAND_ARMS = {
    'vkGetInstanceProcAddr': 'answers with trampolines',
    'vkGetDeviceProcAddr': 'answers with trampolines',
    'vkQueuePresentKHR': 'pushes bounced maps, counts frames',
    'vkAllocateMemory': 'keeps only the chained structs that survive the bridge, records the size',
    'vkFreeMemory': 'unmaps first',
    'vkMapMemory': 'maps into the guest window',
    'vkUnmapMemory': 'maps into the guest window',
    'vkMapMemory2': 'maps into the guest window',
    'vkUnmapMemory2': 'maps into the guest window',
    'vkFlushMappedMemoryRanges': 'copies bounced ranges',
    'vkInvalidateMappedMemoryRanges': 'copies bounced ranges',
    'vkEnumerateDeviceExtensionProperties': 'leaves out the hidden extensions',
    'vkCreateDebugUtilsMessengerEXT': 'the callback is guest code: accepted, never called',
    'vkDestroyDebugUtilsMessengerEXT': 'the callback is guest code: accepted, never called',
    'vkGetDescriptorEXT': 'the info holds a union of pointers its type selects',
    'vkCreateWaylandSurfaceKHR': 'the guest names its Wayland objects by ids',
    'vkGetPhysicalDeviceWaylandPresentationSupportKHR': 'the guest names its Wayland objects by ids',
    'vkCreateDebugReportCallbackEXT': 'the callback is guest code: accepted, never called',
    'vkDestroyDebugReportCallbackEXT': 'the callback is guest code: accepted, never called',
}

# Commands that could be derived but would be wrong, with the reason.
NOT_OFFERED = {
    'vkCmdSetCheckpointNV': 'the marker is an application pointer the driver hands back',
    'vkGetQueueCheckpointDataNV': 'the marker is an application pointer the driver hands back',
    'vkGetQueueCheckpointData2NV': 'the marker is an application pointer the driver hands back',
    'vkGetMemoryHostPointerPropertiesEXT': 'importing guest memory is not supported',
    'vkGetDescriptorSetHostMappingVALVE': 'returns a host pointer',
    'vkGetMemoryFdKHR': 'host file descriptor', 'vkGetMemoryFdPropertiesKHR': 'host file descriptor',
    'vkGetSemaphoreFdKHR': 'host file descriptor', 'vkImportSemaphoreFdKHR': 'host file descriptor',
    'vkGetFenceFdKHR': 'host file descriptor', 'vkImportFenceFdKHR': 'host file descriptor',
}

# Work on acceleration structures by the CPU reads host pointers from unions; Vulkan.cpp refuses it and reports the
# features that announce it as missing. The rest of the extensions works.
HOST_BUILDS = {
    'vkBuildAccelerationStructuresKHR', 'vkCopyAccelerationStructureToMemoryKHR', 'vkCopyMemoryToAccelerationStructureKHR',
    'vkBuildMicromapsEXT', 'vkCopyMicromapToMemoryEXT', 'vkCopyMemoryToMicromapEXT',
}
HAND_ARMS.update({name: 'refused: builds on the CPU are not offered' for name in HOST_BUILDS})

# Extensions hidden for a reason their commands do not show.
HIDDEN_EXTENSIONS = {
    'VK_EXT_map_memory_placed': 'the bridge uses it itself; a guest address is not a host placement address',
    'VK_EXT_device_memory_report': 'its callback is guest code',
    'VK_KHR_device_fault': 'its callback is guest code',
    'VK_EXT_layer_settings': 'untyped values',
}

# Structs whose pointers vk.xml does not type.
UNTYPED_STRUCTS = {'VkLayerSettingEXT': 'values of a type another member names'}

OBJECTS = {'VkInstance': 'INSTANCE', 'VkPhysicalDevice': 'PHYSICAL_DEVICE', 'VkDevice': 'DEVICE', 'VkQueue': 'QUEUE',
           'VkCommandBuffer': 'COMMAND_BUFFER'}

# One pointer argument: its index, VkRole, VkCount with the argument and value it uses, bytes per element of plain data
# and the struct name of struct data.
Ref = namedtuple('Ref', 'arg role count count_arg value elem_size struct')


class Underivable(Exception):
    pass


class Registry:
    def __init__(self, xml_path):
        self.reg = parse_registry(xml_path)
        self.layouts = layout_all(self.reg)
        self.root = ET.parse(xml_path).getroot()
        self.commands = self.reg['commands']
        for name, why in UNTYPED_STRUCTS.items():
            self.layouts[name].problem = why
        self._spread_problems()
        self._read_extensions()

    def _spread_problems(self):
        """A struct that points at one that cannot cross cannot cross either."""
        changed = True
        while changed:
            changed = False
            for lay in self.layouts.values():
                if lay.problem:
                    continue
                for p in lay.ptrs:
                    if p.elem and (p.elem not in self.layouts or self.layouts[p.elem].problem):
                        why = self.layouts[p.elem].problem if p.elem in self.layouts else 'no layout'
                        lay.problem = f'{p.name} -> {p.elem}: {why}'
                        changed = True
                        break

    def _read_extensions(self):
        def on_vulkan(attribute):
            return 'vulkan' in [a.strip() for a in (attribute or '').split(',')]
        self.core = set()
        for feature in self.root.findall('feature'):
            if on_vulkan(feature.get('api')):
                self.core |= {c.get('name') for r in feature.findall('require') for c in r.findall('command')}
        # Extension -> its commands, and what it depends on. Platform extensions (Win32, Metal, ...) name types the
        # Linux headers do not have; Wayland's commands have hand arms.
        self.extensions, self.extension_types, self.depends, self.device_extension = {}, {}, {}, set()
        for ext in self.root.find('extensions').iter('extension'):
            if not on_vulkan(ext.get('supported')) or ext.get('platform') not in (None, 'wayland'):
                continue
            name = ext.get('name')
            self.extensions[name] = [c.get('name') for r in ext.findall('require') for c in r.findall('command')]
            self.extension_types[name] = [t.get('name') for r in ext.findall('require') for t in r.findall('type')]
            self.depends[name] = ext.get('depends') or ''
            if ext.get('type') == 'device':
                self.device_extension.add(name)
        self.chained = {t.get('name') for t in self.root.iter('type') if t.get('structextends')}
        wanted = set(self.core)
        for names in self.extensions.values():
            wanted |= set(names)
        # Every command under its own name; the other names are aliases.
        self.wanted = sorted({self.canonical(n) for n in wanted})
        self.names = wanted

    def canonical(self, name):
        return self.commands[name].alias or name

    # ── the derivation ────────────────────────────────────────────────

    def derive_refs(self, name):
        """The VkPlanRefs of a command; raises Underivable with the reason."""
        if name in NOT_OFFERED:
            raise Underivable(NOT_OFFERED[name])
        cmd = self.commands[name]
        index = {p.name: i for i, p in enumerate(cmd.params)}
        lengths = {(p.len_ or '').split(',')[0]: p for p in cmd.params if p.is_ptr}
        refs = []
        for i, p in enumerate(cmd.params):
            if not p.is_ptr and not p.array_len:
                if p.type.startswith('PFN_') or p.type in self.reg['funcptrs']:
                    raise Underivable(f'{p.name}: function pointer')
                if p.type == 'VkDeferredOperationKHR' and i == 1 and p.optional:
                    refs.append(Ref(i, 'DEFERRED', 'FIXED', 0, 0, 0, ''))
                continue
            if p.type == 'VkAllocationCallbacks':
                refs.append(Ref(i, 'NONE', 'FIXED', 0, 0, 0, ''))
                continue
            if p.is_ptr == 1 and p.name in lengths and not p.const:
                refs.append(Ref(i, 'COUNT', 'FIXED', 0, 1, 8 if p.type == 'size_t' else 4, ''))
                continue
            refs.append(self._derive_data(name, cmd, i, p, index))
        return refs

    def _derive_data(self, name, cmd, i, p, index):
        role = 'IN' if p.const else 'OUT'
        if p.array_len:                       # const float blendConstants[4]: a pointer in the ABI
            _, _, size, _ = self._target(p)
            return Ref(i, role, 'FIXED', 0, p.array_len, size, '')
        ln = p.len_ or ''
        count, count_arg, value = 'FIXED', 0, 1
        first = ln.split(',')[0]
        mask = re.search(r'mathit\{(\w+)\} \\over 32', ln)
        if mask:
            count, count_arg = 'BITS32', index[mask.group(1)]
        elif '->' in first:                   # pAllocateInfo->descriptorSetCount
            owner, member = first.split('->')
            owner_param = cmd.params[index[owner]]
            count, count_arg = 'MEMBER', index[owner]
            value, _ = member_offset(owner_param.type, member, self.reg, {})
        elif first in index:
            q = cmd.params[index[first]]
            count_arg = index[first]
            count = 'POINTER' if q.is_ptr else 'WIDE' if q.type in ('size_t', 'VkDeviceSize') else 'ARG'
        elif first.isdigit():
            value = int(first)
        elif ln and 'null-terminated' not in ln:
            raise Underivable(f'{p.name}: length {ln}')
        kind, struct, size, _ = self._target(p)
        if kind == 'address':
            return Ref(i, 'ADDRESS', 'FIXED', 0, 1, 1, '')
        if kind == 'string':
            return Ref(i, 'STRING', 'FIXED', 0, 1, 1, '')
        if kind == 'pointers':
            return Ref(i, 'POINTERS', count, count_arg, value, 8, '')
        if kind != 'struct':
            return Ref(i, role, count, count_arg, value, size, '')
        lay = self.layouts.get(struct)
        if lay is None or lay.problem:
            raise Underivable(f'{p.name}: {struct}: {lay.problem if lay else "no layout"}')
        if role == 'OUT' and self._returns_strings(lay):
            raise Underivable(f'{p.name}: {struct} returns host strings')
        return Ref(i, role, count, count_arg, value, lay.size, struct)

    def _target(self, p):
        """The pointee of a parameter, with its count left to _derive_data."""
        if p.is_ptr == 2 and p.const:
            # const T* const* (ppBuildRangeInfos): every entry points at plain data of a length only the driver knows.
            lay = self.layouts.get(p.type)
            if (lay and not lay.problem and not lay.ptrs) or p.type == 'uint32_t':
                return 'pointers', '', 8, None
            raise Underivable(f'{p.name}: array of pointers to {p.type}')
        import copy
        q = copy.copy(p)
        q.is_ptr = q.is_ptr or 1
        if q.type != 'char':
            q.len_ = '1' if p.len_ and 'null-terminated' not in p.len_ else ''
        target = pointer_target(q, self.reg, {})
        if isinstance(target, str):
            raise Underivable(f'{p.name}: {target}')
        return target

    @staticmethod
    def _returns_strings(lay):
        return any(f.kind in ('string', 'strings') for f in lay.ptrs)

    # ── what is offered ───────────────────────────────────────────────

    def survey(self):
        """({command: refs}, {command: reason it is not served})."""
        plans, refused = {}, {}
        for name in self.wanted:
            if name in HAND_ARMS:
                continue
            try:
                plans[name] = self.derive_refs(name)
            except Underivable as e:
                refused[name] = str(e)
        return plans, refused

    def hidden_extensions(self, refused):
        """{device extension: reason}: a command or struct cannot cross, or it depends on a hidden one."""
        hidden = {n: w for n, w in HIDDEN_EXTENSIONS.items() if n in self.extensions}
        for ext in self.extensions:
            if ext not in self.device_extension or ext in hidden:
                continue
            for c in self.extensions[ext]:
                if self.canonical(c) in refused:
                    hidden[ext] = f'{c}: {refused[self.canonical(c)]}'
                    break
            if ext not in hidden:
                for t in self.extension_types[ext]:
                    # A chained struct that is left out would change what a command means.
                    if t in self.chained and (t not in self.layouts or self.layouts[t].problem):
                        hidden[ext] = f'{t}: {self.layouts[t].problem if t in self.layouts else "no layout"}'
                        break
        changed = True
        while changed:
            changed = False
            for ext in self.device_extension - set(hidden):
                if not self._depends_met(self.depends[ext], hidden):
                    hidden[ext] = 'depends on a hidden extension: ' + self.depends[ext]
                    changed = True
        return hidden

    @staticmethod
    def _depends_met(expression, hidden):
        """vk.xml depends=: names joined by + (and) and , (or), with parentheses."""
        if not expression:
            return True
        python = re.sub(r'\w[\w:]*', lambda m: str(m.group(0) not in hidden), expression)
        return eval(python.replace('+', ' and ').replace(',', ' or '), {'__builtins__': {}})


# ── the header ────────────────────────────────────────────────────────────

HEADER = r"""// VulkanMarshal.hpp — GENERATED. DO NOT EDIT.
//
// Generated by Tools/CodeGen/vkmarshalgen.py from the Khronos registry (ThirdParty/VulkanHeaders/registry/vk.xml):
// how every Vulkan command's pointers cross from the guest to the host driver.
#pragma once
#include <cstdint>
#include <cstddef>

namespace arm64emu {
namespace thunk {

enum class VkField : uint8_t {
    Chain,       // pNext: walked through vk_find_struct_by_stype
    Struct,      // `count` structs, kVkStructs[elem_struct]
    StructPtrs,  // `count` pointers to one such struct each
    Bytes,       // `count` elements of elem_size bytes without pointers (handles included)
    String,      // NUL-terminated
    Strings,     // `count` pointers to NUL-terminated strings
    Address,     // data of a size only the driver knows
};
enum : uint8_t {
    VKF_IGNORABLE = 1,  // the specification lets the application leave it dangling when it does not apply
    VKF_BITS32 = 2,     // the count member counts bits: ceil(count / 32) elements
    VKF_WRITTEN = 4,    // not a pointer to const: the driver may write there, also from a struct it only reads
};

struct VkFieldDesc {
    uint16_t off;          // byte offset of the pointer member
    VkField  kind;
    uint8_t  flags;        // VKF_*
    uint16_t elem_size;    // bytes per element (Bytes)
    int16_t  elem_struct;  // kVkStructs index (Struct, StructPtrs), else -1
    uint16_t count_off;    // offset of the count member, 0xFFFF for fixed_count
    uint8_t  count_size;   // 4 or 8 bytes
    uint8_t  fixed_count;
};

struct VkStructDesc {
    const char* name;
    uint16_t size;
    uint16_t nfields;            // ascending by offset
    const VkFieldDesc* fields;
};

// What the host call does with one pointer argument.
enum class VkRole : uint8_t {
    In,        // reads `count` elements
    Out,       // writes `count` elements (structs keep the pointers and chains the guest gave them)
    Count,     // reads and writes an element count of elem_size bytes
    None,      // the application's allocation callbacks: guest code, replaced by NULL
    Deferred,  // a deferred operation: replaced by NULL, the work is done before the call returns
    String,    // reads a NUL-terminated string
    Address,   // data of a size only the driver knows
    Pointers,  // reads `count` pointers, each to plain data of a size only the driver knows
};
enum class VkCount : uint8_t {
    Fixed,     // `value`
    Arg,       // the 32-bit argument count_arg
    Wide,      // the 64-bit argument count_arg
    Pointer,   // behind the Count argument count_arg
    Member,    // the 32-bit member at `value` of the struct argument count_arg points at
    Bits32,    // ceil(argument count_arg / 32)
};
struct VkPlanRef {
    uint8_t  arg;
    VkRole   role;
    VkCount  count;
    uint8_t  count_arg;
    uint16_t value;
    uint16_t elem_size;          // bytes per element
    const VkStructDesc* desc;    // nullptr for data without pointers
};

// The object a command's first argument names, which decides where its host function comes from.
enum class VkObject : uint8_t { None, Instance, PhysicalDevice, Device, Queue, CommandBuffer };

struct VkCommandInfo {
    const char* name;
    const VkPlanRef* refs;
    uint8_t  nrefs;
    uint8_t  nargs;
    VkObject object;
    uint16_t core;               // (major << 8) | minor of the core version that has it, 0 for an extension's command
    bool     returns_result;     // VkResult
};

// Every command the thunk serves by its plan or by a hand arm (which has no refs): the index into kVkCommands.
enum class VkCmd : uint16_t {
{COMMAND_NAMES}
};

// Another name of a command, and an extension that adds that name.
struct VkAlias {
    const char* command;
    const char* alias;
    const char* extension;
};

struct VkStypeEntry {
    int32_t stype;
    uint16_t desc;               // kVkStructs index
};

{FIELD_TABLES}

inline constexpr VkStructDesc kVkStructs[] = {
{STRUCT_ROWS}
};

{REF_TABLES}

// In VkCmd order, sorted by name.
inline constexpr VkCommandInfo kVkCommands[] = {
{COMMAND_ROWS}
};
inline constexpr size_t kVkCommandCount = sizeof(kVkCommands) / sizeof(kVkCommands[0]);

// Sorted by command.
inline constexpr VkAlias kVkAliases[] = {
{ALIAS_ROWS}
};
inline constexpr size_t kVkAliasCount = sizeof(kVkAliases) / sizeof(kVkAliases[0]);

// Every alias once, sorted by alias.
struct VkAliasTarget { const char* alias; const char* command; };
inline constexpr VkAliasTarget kVkAliasTargets[] = {
{TARGET_ROWS}
};
inline constexpr size_t kVkAliasTargetCount = sizeof(kVkAliasTargets) / sizeof(kVkAliasTargets[0]);

// Device extensions the guest is not told about, sorted. An application calls what an advertised extension adds without
// checking for NULL, so one with a missing command is not advertised.
inline constexpr const char* kVkHiddenExtensions[] = {
{HIDDEN_ROWS}
};

// Every struct that can cross and has an sType, sorted.
inline constexpr VkStypeEntry kVkStypeIndex[] = {
{STYPE_ROWS}
};

// First row of a name-sorted table whose name is not below `name`.
template <typename Row, size_t N>
constexpr size_t vk_lower_bound(const Row (&rows)[N], const char* Row::*key, const char* name) {
    size_t lo = 0, hi = N;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (__builtin_strcmp(rows[mid].*key, name) < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}
inline const VkCommandInfo* vk_find_command(const char* name) {
    const size_t i = vk_lower_bound(kVkCommands, &VkCommandInfo::name, name);
    return i < kVkCommandCount && !__builtin_strcmp(kVkCommands[i].name, name) ? &kVkCommands[i] : nullptr;
}
// The command `alias` is another name of, or nullptr.
inline const char* vk_alias_target(const char* alias) {
    const size_t i = vk_lower_bound(kVkAliasTargets, &VkAliasTarget::alias, alias);
    return i < kVkAliasTargetCount && !__builtin_strcmp(kVkAliasTargets[i].alias, alias) ? kVkAliasTargets[i].command
                                                                                         : nullptr;
}
constexpr VkCmd vk_cmd(const VkCommandInfo& info) { return static_cast<VkCmd>(&info - kVkCommands); }
inline bool vk_extension_hidden(const char* extension) {
    size_t lo = 0, hi = sizeof(kVkHiddenExtensions) / sizeof(kVkHiddenExtensions[0]);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const int c = __builtin_strcmp(kVkHiddenExtensions[mid], extension);
        if (!c) return true;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return false;
}
inline const VkStructDesc* vk_find_struct_by_stype(int32_t stype) {
    size_t lo = 0, hi = sizeof(kVkStypeIndex) / sizeof(kVkStypeIndex[0]);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (kVkStypeIndex[mid].stype == stype) return &kVkStructs[kVkStypeIndex[mid].desc];
        if (kVkStypeIndex[mid].stype < stype) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

}  // namespace thunk
}  // namespace arm64emu
"""


def field_row(r, struct, f, index):
    kinds = {'chain': 'Chain', 'struct': 'Struct', 'structptrs': 'StructPtrs', 'bytes': 'Bytes', 'string': 'String',
             'strings': 'Strings', 'address': 'Address'}
    flags = ((1 if f.ignorable else 0) | (2 if f.count[0] == 'bits32' else 0) |
             (4 if f.writable and f.kind != 'chain' else 0))
    count_off, count_size, fixed = '0xFFFF', 4, 1
    if f.count[0] == 'fixed':
        fixed = f.count[1]
    else:
        where = member_offset(struct, f.count[1], r.reg, {})
        if where is None:
            raise SystemExit(f'vkmarshalgen: {struct}.{f.name}: no member {f.count[1]}')
        count_off, count_size = where
        fixed = 0
    elem = index[f.elem] if f.elem else -1
    return (f'    {{{f.offset}, VkField::{kinds[f.kind]}, {flags}, {f.elem_size}, {elem}, {count_off}, {count_size}, '
            f'{fixed}}},')


def build(r):
    plans, refused = r.survey()
    hidden = r.hidden_extensions(refused)

    # Structs: what the plans name, everything that can hang off a chain, and what those point at.
    stypes = {}
    for name, members in r.reg['structs'].items():
        lay = r.layouts.get(name)
        if lay is None or lay.problem or name in r.reg['struct_aliases']:
            continue
        for m in members:
            if m.values and m.values in r.reg['stypes']:
                stypes.setdefault(r.reg['stypes'][m.values], name)
                break
    order = sorted({ref.struct for refs in plans.values() for ref in refs if ref.struct} | set(stypes.values()))
    seen = set(order)
    for name in order:                          # grows while it is walked
        for f in r.layouts[name].ptrs:
            if f.elem and f.elem not in seen:
                seen.add(f.elem)
                order.append(f.elem)
    index = {n: i for i, n in enumerate(order)}

    field_tables, struct_rows = [], []
    for name in order:
        lay = r.layouts[name]
        fields = sorted(lay.ptrs, key=lambda f: f.offset)
        table = 'nullptr'
        if fields:
            table = f'kFields_{name}'
            field_tables.append(f'inline constexpr VkFieldDesc {table}[] = {{\n' +
                                '\n'.join(field_row(r, name, f, index) for f in fields) + '\n};')
        struct_rows.append(f'    {{"{name}", {lay.size}, {len(fields)}, {table}}},')

    ref_tables, command_rows = [], []
    served = sorted(set(plans) | (set(HAND_ARMS) & set(r.wanted)))
    for name in served:
        refs = plans.get(name, [])
        table = 'nullptr'
        if refs:
            table = f'kRefs_{name}'
            rows = []
            for ref in refs:
                desc = f'&kVkStructs[{index[ref.struct]}]' if ref.struct and r.layouts[ref.struct].ptrs else 'nullptr'
                rows.append(f'    {{{ref.arg}, VkRole::{ref.role.capitalize()}, VkCount::{ref.count.capitalize()}, '
                            f'{ref.count_arg}, {ref.value}, {ref.elem_size}, {desc}}},')
            ref_tables.append(f'inline constexpr VkPlanRef {table}[] = {{\n' + '\n'.join(rows) + '\n};')
        cmd = r.commands[name]
        kind = OBJECTS.get(cmd.params[0].type if cmd.params and not cmd.params[0].is_ptr else '', 'NONE')
        kind = ''.join(w.capitalize() for w in kind.split('_'))
        major, minor = r.reg['core_versions'].get(name, (0, 0))
        command_rows.append(f'    {{"{name}", {table}, {len(refs)}, {len(cmd.params)}, VkObject::{kind}, 0x{major:02x}{minor:02x}, '
                            f'{str(cmd.ret == "VkResult").lower()}}},')

    alias_rows, targets = [], {}
    for ext in sorted(r.extensions):
        for c in r.extensions[ext]:
            target = r.canonical(c)
            if target != c and (target in plans or target in HAND_ARMS):
                alias_rows.append((target, c, ext))
                targets[c] = target
    alias_rows = sorted(set(alias_rows))

    out = HEADER
    for key, text in {
            'FIELD_TABLES': '\n\n'.join(field_tables),
            'STRUCT_ROWS': '\n'.join(struct_rows),
            'REF_TABLES': '\n\n'.join(ref_tables),
            'COMMAND_NAMES': '\n'.join(f'    {n},' for n in served),
            'COMMAND_ROWS': '\n'.join(command_rows),
            'ALIAS_ROWS': '\n'.join(f'    {{"{c}", "{a}", "{e}"}},' for c, a, e in alias_rows),
            'TARGET_ROWS': '\n'.join(f'    {{"{a}", "{targets[a]}"}},' for a in sorted(targets)),
            'HIDDEN_ROWS': '\n'.join(f'    "{e}",  // {hidden[e]}' for e in sorted(hidden)),
            'STYPE_ROWS': '\n'.join(f'    {{{v}, {index[stypes[v]]}}},' for v in sorted(stypes))}.items():
        out = out.replace('{' + key + '}', text)
    summary = (f'{len(order)} structs, {len(plans)} derived commands, {len(HAND_ARMS)} hand arms, '
               f'{len(hidden)} hidden extensions')
    return out, summary, refused, hidden


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    xml_path = args[0] if args else XML_DEFAULT
    out_path = args[1] if len(args) > 1 else OUT_DEFAULT
    out, summary, refused, hidden = build(Registry(xml_path))
    if '--check' in sys.argv[1:]:
        try:
            with open(out_path) as fh:
                current = fh.read()
        except OSError:
            current = ''
        if current != out:
            print(f'vkmarshalgen: {out_path} is OUT OF DATE — run `make vkmarshal`', file=sys.stderr)
            return 1
        print(f'vkmarshalgen: {out_path} is up to date ({summary})')
        return 0
    with open(out_path, 'w') as fh:
        fh.write(out)
    print(f'vkmarshalgen: wrote {out_path}: {summary}')
    if '--verbose' in sys.argv[1:]:
        for name, why in sorted(refused.items()):
            print(f'  not served {name}: {why}')
        for name, why in sorted(hidden.items()):
            print(f'  hidden {name}: {why}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
