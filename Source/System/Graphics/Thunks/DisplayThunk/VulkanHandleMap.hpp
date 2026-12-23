// VulkanHandleMap.hpp — host Vulkan handles with a value each, looked up on every recorded command.
//
// Engines record command buffers on several threads at once, so a lookup takes no lock: it reads an open-addressing table
// between two reads of a sequence number and, when a writer was active or changed the table meanwhile, asks again under the
// writers' mutex. Handles come and go with objects, which is rare next to recording.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
namespace arm64emu {
class VulkanHandleMap {
public:
    // Whether `handle` is present, and its value.
    bool find(uint64_t handle, uint64_t* value = nullptr) const {
        if (!handle) return false;
        const uint32_t before = sequence_.load(std::memory_order_acquire);
        if (!(before & 1)) {
            uint64_t found = 0;
            const bool hit = lookup(table_.load(std::memory_order_acquire), handle, found);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (sequence_.load(std::memory_order_relaxed) == before) {
                if (hit && value) *value = found;
                return hit;
            }
        }
        std::lock_guard<std::mutex> g(mutex_);
        uint64_t found = 0;
        const bool hit = lookup(table_.load(std::memory_order_relaxed), handle, found);
        if (hit && value) *value = found;
        return hit;
    }
    // Adds handles; one the driver reused takes the new value. Null handles are skipped.
    void set(const uint64_t* handles, size_t count, uint64_t value = 0) {
        std::lock_guard<std::mutex> g(mutex_);
        const Write w(sequence_);
        for (size_t i = 0; i < count; i++)
            if (handles[i]) insert(handles[i], value);
    }
    void erase(const uint64_t* handles, size_t count) {
        std::lock_guard<std::mutex> g(mutex_);
        const Write w(sequence_);
        for (size_t i = 0; i < count; i++) remove(handles[i]);
    }
    // Drops every handle with this value (the objects of a destroyed device).
    void erase_value(uint64_t value) {
        std::lock_guard<std::mutex> g(mutex_);
        const Table* t = table_.load(std::memory_order_relaxed);
        if (!t) return;
        std::vector<uint64_t> gone;
        for (size_t i = 0; i <= t->mask; i++)
            if (t->slots[i].key.load(std::memory_order_relaxed) && t->slots[i].value.load(std::memory_order_relaxed) == value)
                gone.push_back(t->slots[i].key.load(std::memory_order_relaxed));
        const Write w(sequence_);
        for (uint64_t handle : gone) remove(handle);
    }

private:
    struct Slot { std::atomic<uint64_t> key{0}, value{0}; };
    struct Table {
        explicit Table(size_t slots_) : mask(slots_ - 1), slots(new Slot[slots_]) {}
        size_t mask;
        std::unique_ptr<Slot[]> slots;
    };
    struct Write {  // marks the table as changing (odd sequence number)
        explicit Write(std::atomic<uint32_t>& s) : sequence(s), start(s.load(std::memory_order_relaxed)) {
            sequence.store(start + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
        }
        ~Write() { sequence.store(start + 2, std::memory_order_release); }
        std::atomic<uint32_t>& sequence;
        uint32_t start;
    };
    static size_t home(uint64_t key, size_t mask) { return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & mask; }
    static bool lookup(const Table* t, uint64_t key, uint64_t& value) {
        if (!t) return false;
        size_t i = home(key, t->mask);
        for (size_t n = 0; n <= t->mask; n++, i = (i + 1) & t->mask) {  // bounded: a table being changed may show no gap
            const uint64_t k = t->slots[i].key.load(std::memory_order_relaxed);
            if (k == key) { value = t->slots[i].value.load(std::memory_order_relaxed); return true; }
            if (!k) return false;
        }
        return false;
    }
    void insert(uint64_t key, uint64_t value) {
        Table* t = table_.load(std::memory_order_relaxed);
        if (!t || (used_ + 1) * 2 > t->mask + 1) t = grow(t);
        size_t i = home(key, t->mask);
        for (;; i = (i + 1) & t->mask) {
            const uint64_t k = t->slots[i].key.load(std::memory_order_relaxed);
            if (k == key) break;
            if (!k) { used_++; break; }
        }
        t->slots[i].value.store(value, std::memory_order_relaxed);
        t->slots[i].key.store(key, std::memory_order_relaxed);
    }
    void remove(uint64_t key) {
        Table* t = table_.load(std::memory_order_relaxed);
        if (!t || !key) return;
        size_t i = home(key, t->mask);
        for (;; i = (i + 1) & t->mask) {
            const uint64_t k = t->slots[i].key.load(std::memory_order_relaxed);
            if (!k) return;
            if (k == key) break;
        }
        used_--;
        // Close the gap: move back every later entry of the run that may live there.
        for (size_t j = (i + 1) & t->mask;; j = (j + 1) & t->mask) {
            const uint64_t k = t->slots[j].key.load(std::memory_order_relaxed);
            if (!k) break;
            if (((j - home(k, t->mask)) & t->mask) < ((j - i) & t->mask)) continue;
            t->slots[i].value.store(t->slots[j].value.load(std::memory_order_relaxed), std::memory_order_relaxed);
            t->slots[i].key.store(k, std::memory_order_relaxed);
            i = j;
        }
        t->slots[i].key.store(0, std::memory_order_relaxed);
    }
    // A reader may still be in the old table, so old tables stay until the map goes; together they are smaller than the
    // current one.
    Table* grow(const Table* old) {
        tables_.push_back(std::make_unique<Table>(old ? (old->mask + 1) * 2 : 256));
        Table* t = tables_.back().get();
        used_ = 0;
        const Table* previous = old;
        table_.store(t, std::memory_order_release);
        for (size_t i = 0; previous && i <= previous->mask; i++)
            if (const uint64_t k = previous->slots[i].key.load(std::memory_order_relaxed))
                insert(k, previous->slots[i].value.load(std::memory_order_relaxed));
        return t;
    }

    std::atomic<Table*> table_{nullptr};
    std::atomic<uint32_t> sequence_{0};
    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Table>> tables_;
    size_t used_ = 0;
};
}  // namespace arm64emu
