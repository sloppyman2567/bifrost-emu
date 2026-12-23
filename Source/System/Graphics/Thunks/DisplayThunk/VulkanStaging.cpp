// VulkanStaging.cpp — see VulkanStaging.hpp.
#include "System/Graphics/Thunks/DisplayThunk/VulkanStaging.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
namespace arm64emu {
using thunk::VkField;
using thunk::VkFieldDesc;
using thunk::VkStructDesc;
namespace {
// Bounds for corrupt input only. A chain longer than this is a cycle; the deepest real nesting (a render pass's subpass
// attachments' chains) is far below the depth; copies hold structures, not bulk data.
constexpr int kMaxChain = 1024;
constexpr int kMaxDepth = 16;
constexpr uint64_t kMaxCopied = 1ull << 30;
constexpr uint64_t kMaxElements = 1ull << 40;  // times an element's size it still fits 64 bits
constexpr size_t kMaxString = 1u << 20;

uint64_t load_pointer(const uint8_t* at) {
    uint64_t p;
    std::memcpy(&p, at, sizeof(p));
    return p;
}
void store_pointer(uint8_t* at, const void* p) { std::memcpy(at, &p, sizeof(p)); }

uint64_t field_count(const uint8_t* element, const VkFieldDesc& f) {
    if (f.count_off == 0xFFFF) return f.fixed_count;
    uint64_t n = 0;
    std::memcpy(&n, element + f.count_off, f.count_size);  // little endian
    return f.flags & thunk::VKF_BITS32 ? (n + 31) / 32 : n;
}

// Whether the driver can use the structs where they are: no pointer in them needs translating.
bool has_no_pointers(const uint8_t* structs, const VkStructDesc& d, uint64_t count) {
    for (uint64_t i = 0; i < count; i++, structs += d.size)
        for (uint16_t f = 0; f < d.nfields; f++)
            if (load_pointer(structs + d.fields[f].off)) return false;
    return true;
}

void note_left_out(int32_t stype) {
    static std::atomic<int> notes{8};
    if (notes.load(std::memory_order_relaxed) > 0 && notes.fetch_sub(1) > 0)
        fprintf(stderr, "[vulkan] a chained struct with sType %d cannot be passed on: left out\n", stype);
}
}  // namespace

void VkStage::grow(size_t size) {
    const size_t block = std::max<size_t>(size, 64u << 10);
    blocks_.emplace_back(new uint8_t[block]);  // operator new aligns to 16
    next_ = blocks_.back().get();
    end_ = next_ + block;
}

void* VkMarshal::copy(const uint8_t* from, uint64_t size) {
    copied_ += size;
    if (copied_ > kMaxCopied) return fail();
    void* to = stage_.bytes(static_cast<size_t>(size));
    std::memcpy(to, from, static_cast<size_t>(size));
    return to;
}

void* VkMarshal::data(uint64_t guest, uint64_t size, bool out) {
    uint8_t* at = direct(guest, size, out);
    if (!at) return fail();
    return rewrite_ && !out ? copy(at, size) : at;
}

void* VkMarshal::pointers(uint64_t guest, uint64_t count) {
    const uint8_t* at = direct(guest, count * 8, false);
    if (!at) return fail();
    auto* host = static_cast<uint8_t*>(copy(at, count * 8));
    if (!host) return nullptr;
    for (uint64_t i = 0; i < count; i++) {
        const uint64_t p = load_pointer(host + i * 8);
        if (!p) continue;
        const uint8_t* q = direct(p, 1, false);
        if (!q) return fail();
        store_pointer(host + i * 8, q);
    }
    return host;
}

void* VkMarshal::address(uint64_t guest) {
    uint8_t* at = direct(guest, 1, true);
    if (!at) at = direct(guest, 1, false);  // read-only data
    return at ? at : fail();
}

const char* VkMarshal::string(uint64_t guest) {
    const uint8_t* start = direct(guest, 1, false);
    if (!start) return fail();
    // The end is found page by page: the page after the string may not exist.
    for (size_t n = 0; n < kMaxString;) {
        const size_t part = Memory::PAGE_SIZE - ((guest + n) & (Memory::PAGE_SIZE - 1));
        if (!direct(guest + n, part, false)) return fail();
        if (std::memchr(start + n, 0, part)) return reinterpret_cast<const char*>(start);
        n += part;
    }
    return fail();
}

void* VkMarshal::structs(uint64_t guest, const VkStructDesc& d, uint64_t count, bool out, int depth) {
    uint8_t* at = depth <= kMaxDepth && count <= kMaxElements ? direct(guest, count * d.size, out) : nullptr;
    if (!at) return fail();
    if ((!rewrite_ || out) && has_no_pointers(at, d, count)) return at;
    auto* host = static_cast<uint8_t*>(copy(at, count * d.size));
    if (!host) return nullptr;
    for (uint64_t i = 0; i < count && ok_; i++) element(host + i * d.size, at + i * d.size, d, out, depth, false);
    return ok_ ? host : nullptr;
}

// Translates the pointers of one copied struct. `chained`: its own pNext is chain()'s to link.
void VkMarshal::element(uint8_t* host, uint8_t* guest, const VkStructDesc& d, bool out, int depth, bool chained) {
    for (uint16_t i = 0; i < d.nfields; i++) {
        const VkFieldDesc& f = d.fields[i];
        if (chained && f.kind == VkField::Chain && f.off == 8) continue;
        const uint64_t p = load_pointer(host + f.off);
        const uint64_t count = p ? field_count(host, f) : 0;
        void* q = nullptr;
        if (count) {
            const size_t written = written_.size();
            q = pointee(p, f, count, out, depth + 1);
            // A pointer the specification tells the driver to ignore here (pTessellationState without tessellation) may
            // be anything. One that cannot be read is certainly not used.
            if (!ok_ && (f.flags & thunk::VKF_IGNORABLE)) {
                ok_ = true;
                written_.resize(written);
                q = nullptr;
            }
            if (!ok_) return;
        }
        store_pointer(host + f.off, q);
    }
    if (out) written_.push_back({host, guest, &d});
}

void* VkMarshal::pointee(uint64_t guest, const VkFieldDesc& f, uint64_t count, bool chain_out, int depth) {
    if (count > kMaxElements) return fail();
    // Not const does not mean written: an application may keep an input the header forgot to mark in read-only memory.
    const bool out = f.flags & thunk::VKF_WRITTEN && direct(guest, 1, true);
    switch (f.kind) {
    case VkField::Chain: return chain(guest, chain_out, depth);
    case VkField::Struct: return structs(guest, thunk::kVkStructs[f.elem_struct], count, out, depth);
    case VkField::Bytes: return data(guest, count * f.elem_size, out);
    case VkField::String: return const_cast<char*>(string(guest));
    case VkField::Address: return address(guest);
    case VkField::StructPtrs:
    case VkField::Strings: {
        const uint8_t* at = direct(guest, count * 8, false);
        auto* host = at ? static_cast<uint8_t*>(copy(at, count * 8)) : nullptr;
        if (!host) return fail();
        for (uint64_t i = 0; i < count && ok_; i++) {
            const uint64_t p = load_pointer(host + i * 8);
            if (!p) continue;
            store_pointer(host + i * 8, f.kind == VkField::Strings
                                            ? static_cast<const void*>(string(p))
                                            : structs(p, thunk::kVkStructs[f.elem_struct], 1, out, depth));
        }
        return ok_ ? host : nullptr;
    }
    }
    return fail();
}

void* VkMarshal::chain(uint64_t guest, bool out, int depth) {
    void* head = nullptr;
    uint8_t* last = nullptr;
    for (int nodes = 0; guest; nodes++) {
        const uint8_t* start = nodes < kMaxChain ? direct(guest, 16, false) : nullptr;
        if (!start) return fail();
        int32_t stype;
        std::memcpy(&stype, start, sizeof(stype));
        const uint64_t next = load_pointer(start + 8);
        const VkStructDesc* d = thunk::vk_find_struct_by_stype(stype);
        if (!d) {
            note_left_out(stype);
            guest = next;
            continue;
        }
        uint8_t* at = direct(guest, d->size, out);
        if (!at) return fail();
        uint8_t* host = at;
        if ((rewrite_ && !out) || !has_no_pointers(at, *d, 1)) {
            host = static_cast<uint8_t*>(copy(at, d->size));
            if (!host) return nullptr;
            store_pointer(host + 8, nullptr);
            element(host, at, *d, out, depth, true);
            if (!ok_) return nullptr;
        }
        if (last) store_pointer(last + 8, host);
        else head = host;
        last = host;
        guest = next;
    }
    return head;
}

void VkMarshal::publish() {
    for (const Written& w : written_) {
        size_t at = 0;
        for (uint16_t i = 0; i < w.desc->nfields; i++) {
            const size_t pointer = w.desc->fields[i].off;
            std::memcpy(w.guest + at, w.host + at, pointer - at);
            at = pointer + 8;
        }
        std::memcpy(w.guest + at, w.host + at, w.desc->size - at);
    }
}
}  // namespace arm64emu
