// VulkanStaging.hpp — hands guest Vulkan structures to the host driver.
//
// Guest memory is host memory at another address, so plain data (handle arrays, regions, shader code, uploads) is given
// to the driver where it is. Only a structure with a pointer that is not null has to change: it is copied into the call's
// VkStage with its pointers translated, and when the driver writes to it, copied back without them. The layouts are
// generated from vk.xml (Generated/VulkanMarshal.hpp).
#pragma once
#include "Generated/VulkanMarshal.hpp"
#include "System/Memory/Memory.hpp"
#include <cstdint>
#include <memory>
#include <vector>
namespace arm64emu {

// The host memory of one call. Blocks never move, so pointers into them stay good until the call returns.
class VkStage {
public:
    VkStage() {}  // leaves first_ as it is: clearing it on every call would cost more than most calls
    VkStage(const VkStage&) = delete;
    VkStage& operator=(const VkStage&) = delete;
    // Uninitialized, 16-byte aligned.
    void* bytes(size_t size) {
        size = (size + 15) & ~size_t(15);
        if (size > static_cast<size_t>(end_ - next_)) grow(size);
        void* p = next_;
        next_ += size;
        return p;
    }

private:
    void grow(size_t size);
    alignas(16) uint8_t first_[2048];
    uint8_t* next_ = first_;
    uint8_t* end_ = first_ + sizeof(first_);
    std::vector<std::unique_ptr<uint8_t[]>> blocks_;
};

class VkMarshal {
public:
    // `rewrite`: the caller changes what it gets, so nothing may be guest memory.
    VkMarshal(const Memory& mem, VkStage& stage, bool rewrite = false) : mem_(mem), stage_(stage), rewrite_(rewrite) {}

    // Each returns host memory for the driver, or nullptr with ok() false when the guest memory is not accessible. `out`:
    // the driver writes there too, and publish() completes that.
    void* structs(uint64_t guest, const thunk::VkStructDesc& desc, uint64_t count, bool out, int depth = 0);
    void* data(uint64_t guest, uint64_t size, bool out);
    void* pointers(uint64_t guest, uint64_t count);
    // Data of a size only the driver knows, for it to read or write.
    void* address(uint64_t guest);
    const char* string(uint64_t guest);
    // A pNext chain without the structs the registry does not know or that cannot cross.
    void* chain(uint64_t guest, bool out, int depth = 0);

    // After the host call: gives the guest what the driver wrote into copies. The guest's own pointers stay.
    void publish();
    bool ok() const { return ok_; }

private:
    struct Written { const uint8_t* host; uint8_t* guest; const thunk::VkStructDesc* desc; };
    std::nullptr_t fail() { ok_ = false; return nullptr; }
    uint8_t* direct(uint64_t guest, uint64_t size, bool out) const {
        return mem_.guest_to_host_ptr(guest, out ? Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE : Memory::GUEST_PROT_READ,
                                      static_cast<size_t>(size));
    }
    void* copy(const uint8_t* from, uint64_t size);
    void element(uint8_t* host, uint8_t* guest, const thunk::VkStructDesc& desc, bool out, int depth, bool chained);
    void* pointee(uint64_t guest, const thunk::VkFieldDesc& field, uint64_t count, bool chain_out, int depth);

    const Memory& mem_;
    VkStage& stage_;
    bool rewrite_;
    bool ok_ = true;
    uint64_t copied_ = 0;
    std::vector<Written> written_;
};
}  // namespace arm64emu
