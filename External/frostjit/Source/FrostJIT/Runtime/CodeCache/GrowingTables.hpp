// GrowingTables.hpp — containers for the JIT's tables. They reach hundreds of thousands of entries and grow under the
// exclusive table lock, where one std::unordered_map rehash or one std::vector copy stops every thread that translates for
// tens of milliseconds. These never move everything they hold at once.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace arm64emu {

// A map by guest pc whose entries lie side by side in the order they came, in blocks that never move: an entry keeps its address until it
// is erased, and adding one writes its own memory and one slot, no other entry. A fork child shares its parent's tables page by page, and
// a std::unordered_map, which links a new node to the ones beside it, would copy them all. The slots are open-addressing, 8 bytes each,
// and hold enough of the hash to grow without reading an entry, and to pass a wrong one.
template <class Value> class PackedMap {
public:
    using value_type = std::pair<const uint64_t, Value>;
private:
    static constexpr uint32_t kBlock = 32, kFirstSlots = 16;
    struct Slot { uint32_t entry = 0, hash = 0; };  // entry: an index plus one, 0 for none
    struct Block {
        alignas(sizeof(value_type) % 64 ? alignof(value_type) : 64) unsigned char bytes[kBlock * sizeof(value_type)];
        uint32_t live = 0;  // which entries there are, a bit each
    };
    std::unique_ptr<Slot[]> slots_;
    size_t mask_ = 0, used_ = 0;  // slots less one, a power of two
    std::vector<std::unique_ptr<Block>> blocks_;
    std::vector<uint32_t> free_;  // erased entries' indices, used again first
    uint32_t end_ = 0;            // one past the last index used so far

    // Mixes the whole key. Slots in address order look better for the caches, but the runs of busy pages then pile up on each other.
    static uint32_t hash_of(uint64_t key) { return static_cast<uint32_t>((key * 0xD6E8FEB86659FD93ull) >> 32); }
    value_type* entry(size_t i) const { return reinterpret_cast<value_type*>(blocks_[i / kBlock]->bytes) + i % kBlock; }
    bool live(size_t i) const { return blocks_[i / kBlock]->live >> (i % kBlock) & 1; }
    static constexpr size_t kNone = ~size_t{0};  // no slot; and the index of end(), which stays the same as the table grows
    size_t next(size_t i) const { while (i < end_ && !live(i)) ++i; return i < end_ ? i : kNone; }
    size_t slot_of(uint64_t key) const {
        if (!slots_) return kNone;
        const uint32_t hash = hash_of(key);
        for (size_t i = hash & mask_; slots_[i].entry; i = (i + 1) & mask_)
            if (slots_[i].hash == hash && entry(slots_[i].entry - 1)->first == key) return i;
        return kNone;
    }
    void put(const Slot& slot) {
        size_t i = slot.hash & mask_;
        while (slots_[i].entry) i = (i + 1) & mask_;
        slots_[i] = slot;
    }
    void grow() {
        const std::unique_ptr<Slot[]> old = std::move(slots_);
        const size_t count = old ? mask_ + 1 : 0;
        mask_ = count ? count * 2 - 1 : kFirstSlots - 1;
        slots_.reset(new Slot[mask_ + 1]);
        for (size_t i = 0; i < count; ++i) if (old[i].entry) put(old[i]);
    }
    template <class... Args> value_type* add(uint64_t key, Args&&... args) {
        if ((used_ + 1) * 4 > slot_count() * 3) grow();  // at most three quarters full
        uint32_t i = end_;
        if (!free_.empty()) { i = free_.back(); free_.pop_back(); }
        else {
            if (i / kBlock == blocks_.size()) blocks_.emplace_back(new Block);
            ++end_;
        }
        value_type* const at = new (entry(i)) value_type(std::piecewise_construct, std::forward_as_tuple(key),
                                                         std::forward_as_tuple(std::forward<Args>(args)...));
        blocks_[i / kBlock]->live |= 1u << (i % kBlock);
        put({i + 1, hash_of(key)});
        ++used_;
        return at;
    }
    // The slots after the hole move back to where a search still finds them, so none is marked as deleted.
    void erase_slot(size_t hole) {
        const uint32_t i = slots_[hole].entry - 1;
        entry(i)->~value_type();
        blocks_[i / kBlock]->live &= ~(1u << (i % kBlock));
        free_.push_back(i);
        for (size_t at = (hole + 1) & mask_; slots_[at].entry; at = (at + 1) & mask_) {
            if (((at - slots_[at].hash) & mask_) < ((at - hole) & mask_)) continue;
            slots_[hole] = slots_[at];
            hole = at;
        }
        slots_[hole] = Slot();
        --used_;
    }
    template <class Owner, class Entry> struct Iterator {
        Owner* owner = nullptr;
        size_t index = 0;
        Entry& operator*() const { return *owner->entry(index); }
        Entry* operator->() const { return owner->entry(index); }
        Iterator& operator++() { index = owner->next(index + 1); return *this; }
        bool operator==(const Iterator& o) const { return index == o.index; }
    };
public:
    using iterator = Iterator<PackedMap, value_type>;
    using const_iterator = Iterator<const PackedMap, const value_type>;
    PackedMap() = default;
    PackedMap(PackedMap&& o) noexcept { swap(o); }
    PackedMap& operator=(PackedMap&& o) noexcept { PackedMap(std::move(o)).swap(*this); return *this; }
    ~PackedMap() { clear(); }
    iterator begin() { return {this, next(0)}; }
    const_iterator begin() const { return {this, next(0)}; }
    iterator end() { return {this, kNone}; }
    const_iterator end() const { return {this, kNone}; }
    iterator find(uint64_t key) { const size_t s = slot_of(key); return {this, s == kNone ? kNone : slots_[s].entry - 1}; }
    const_iterator find(uint64_t key) const { const size_t s = slot_of(key); return {this, s == kNone ? kNone : slots_[s].entry - 1}; }
    size_t count(uint64_t key) const { return slot_of(key) != kNone; }
    Value& operator[](uint64_t key) { const size_t s = slot_of(key); return (s == kNone ? add(key) : entry(slots_[s].entry - 1))->second; }
    Value& at(uint64_t key) const { return entry(slots_[slot_of(key)].entry - 1)->second; }  // it must be there
    Value& insert_or_assign(uint64_t key, const Value& value) {
        const size_t s = slot_of(key);
        return s == kNone ? add(key, value)->second : entry(slots_[s].entry - 1)->second = value;
    }
    size_t erase(uint64_t key) { const size_t s = slot_of(key); if (s != kNone) erase_slot(s); return s != kNone; }
    void erase(const iterator& it) { erase_slot(slot_of(it->first)); }
    void clear() {
        for (size_t i = next(0); i != kNone; i = next(i + 1)) entry(i)->~value_type();
        slots_.reset();
        mask_ = used_ = end_ = 0;
        std::vector<std::unique_ptr<Block>>().swap(blocks_);
        std::vector<uint32_t>().swap(free_);
    }
    void swap(PackedMap& o) {
        slots_.swap(o.slots_);
        std::swap(mask_, o.mask_);
        std::swap(used_, o.used_);
        blocks_.swap(o.blocks_);
        free_.swap(o.free_);
        std::swap(end_, o.end_);
    }
    size_t size() const { return used_; }
    size_t slot_count() const { return slots_ ? mask_ + 1 : 0; }
    // visit(entry) for `step` indices from `at`, which moves on; false at the end. An entry keeps its index, so erasing and adding between
    // two calls skips none: what was added since may or may not be visited.
    template <class Visit> bool visit_from(size_t& at, size_t step, Visit&& visit) {
        for (const size_t end = std::min<size_t>(at + step, end_); at < end; ++at) if (live(at)) visit(*entry(at));
        return at < end_;
    }
    size_t bytes() const {
        return slot_count() * sizeof(Slot) + blocks_.size() * (sizeof(Block) + sizeof(blocks_[0])) + free_.capacity() * sizeof(uint32_t);
    }
};

// An unordered_map or unordered_set keyed by uint64_t, or a PackedMap, split by the key's page: one insertion rehashes one shard.
template <class Table> class Sharded {
    static constexpr size_t kShards = 64;
    Table shards_[kShards];
    // By guest page: keys near each other stay near each other, as a block's neighbours are looked up with it.
    static size_t shard_of(uint64_t key) { return ((key >> 12) * 0x9E3779B97F4A7C15ull) >> 58; }
    // The shard a key is inserted in. Shards fill evenly and grow by doubling, so equal ones would all grow at once: each
    // starts at its own size between n and 2n, and keeps that ratio.
    Table& shard_to_fill(uint64_t key) {
        const size_t i = shard_of(key);
        if constexpr (requires { shards_[i].rehash(1); })
            if (shards_[i].bucket_count() <= 1) shards_[i].rehash(kShards + i);
        return shards_[i];
    }
    template <class Owner, class Inner> struct Iterator {
        Owner* owner = nullptr;
        size_t shard = kShards;
        Inner at{};
        auto& operator*() const { return *at; }
        auto* operator->() const { return &*at; }
        Iterator& operator++() { ++at; skip_empty(); return *this; }
        bool operator==(const Iterator& o) const { return shard == o.shard && (shard == kShards || at == o.at); }
        bool operator!=(const Iterator& o) const { return !(*this == o); }
        void skip_empty() {
            while (at == owner->shards_[shard].end()) {
                if (++shard == kShards) { at = Inner{}; return; }
                at = owner->shards_[shard].begin();
            }
        }
    };
    template <class Owner, class Inner> static Iterator<Owner, Inner> first(Owner* owner) {
        Iterator<Owner, Inner> it{owner, 0, owner->shards_[0].begin()};
        it.skip_empty();
        return it;
    }
    template <class Owner, class Inner> static Iterator<Owner, Inner> locate(Owner* owner, uint64_t key) {
        const size_t shard = shard_of(key);
        const Inner at = owner->shards_[shard].find(key);
        if (at == owner->shards_[shard].end()) return {};
        return {owner, shard, at};
    }
public:
    static constexpr size_t shard_count = kShards;
    Table& shard(size_t i) { return shards_[i]; }
    using value_type = typename Table::value_type;
    using iterator = Iterator<Sharded, typename Table::iterator>;
    using const_iterator = Iterator<const Sharded, typename Table::const_iterator>;
    iterator begin() { return first<Sharded, typename Table::iterator>(this); }
    const_iterator begin() const { return first<const Sharded, typename Table::const_iterator>(this); }
    iterator end() { return {}; }
    const_iterator end() const { return {}; }
    iterator find(uint64_t key) { return locate<Sharded, typename Table::iterator>(this, key); }
    const_iterator find(uint64_t key) const { return locate<const Sharded, typename Table::const_iterator>(this, key); }
    size_t count(uint64_t key) const { return shards_[shard_of(key)].count(key); }
    auto& operator[](uint64_t key) { return shard_to_fill(key)[key]; }
    auto& at(uint64_t key) const { return shards_[shard_of(key)].at(key); }
    void insert(uint64_t key) { shard_to_fill(key).insert(key); }
    template <class Value> auto& insert_or_assign(uint64_t key, const Value& value) { return shard_to_fill(key).insert_or_assign(key, value); }
    size_t erase(uint64_t key) { return shards_[shard_of(key)].erase(key); }
    void erase(const iterator& it) { shards_[it.shard].erase(it.at); }
    void clear() { for (Table& shard : shards_) shard.clear(); }
    bool empty() const { return size() == 0; }
    size_t size() const { size_t n = 0; for (const Table& shard : shards_) n += shard.size(); return n; }
    size_t bytes() const { size_t n = 0; for (const Table& shard : shards_) n += shard.bytes(); return n; }
    size_t bucket_count() const { size_t n = 0; for (const Table& shard : shards_) n += shard.bucket_count(); return n; }
    void swap(Sharded& other) { std::swap_ranges(shards_, shards_ + kShards, other.shards_); }
};

// A PackedMap split as Sharded is, each shard behind a lock of its own: a thread that translates looks a value up, or makes it, without
// the table lock. A lookup that misses the CPU's caches, as most here do, waits for a slot and the entry.
template <class Value> class LockedMap {
    static constexpr size_t kShards = 64;
    struct alignas(64) Shard {
        std::mutex mutex;
        PackedMap<Value> map;
    };
    Shard shards_[kShards];
    Shard& shard_of(uint64_t key) { return shards_[((key >> 12) * 0x9E3779B97F4A7C15ull) >> 58]; }
public:
    std::mutex& mutex_of(uint64_t key) { return shard_of(key).mutex; }
    // The value of key, made if missing, after fn(value) under the shard's lock.
    template <class Fn> Value& at(uint64_t key, Fn&& fn) {
        Shard& shard = shard_of(key);
        std::lock_guard<std::mutex> lock(shard.mutex);
        Value& value = shard.map[key];
        fn(value);
        return value;
    }
    Value& at(uint64_t key) { return at(key, [](Value&) {}); }
    // fn(value) under the shard's lock, if there is one.
    template <class Fn> void with(uint64_t key, Fn&& fn) {
        Shard& shard = shard_of(key);
        std::lock_guard<std::mutex> lock(shard.mutex);
        if (const auto it = shard.map.find(key); it != shard.map.end()) fn(it->second);
    }
    // Sets every value to `empty`; they keep their addresses.
    void reset(const Value& empty = Value()) {
        for (Shard& shard : shards_) {
            std::lock_guard<std::mutex> lock(shard.mutex);
            for (auto& kv : shard.map) kv.second = empty;
        }
    }
    void clear() { for (Shard& shard : shards_) shard.map.clear(); }
    // Erases the values drop(key, value) answers true for; returns how many. It goes round the shards, kEraseStep entries of one under its
    // lock at a time, so that a thread that waits for a shard gets it during the others' turns.
    template <class Drop> size_t erase_if(Drop&& drop) {
        constexpr size_t kEraseStep = 256;
        size_t at[kShards] = {}, erased = 0;
        bool done[kShards] = {};
        for (size_t left = kShards; left;)
            for (size_t s = 0; s < kShards; ++s) {
                if (done[s]) continue;
                PackedMap<Value>& map = shards_[s].map;
                std::lock_guard<std::mutex> lock(shards_[s].mutex);
                done[s] = !map.visit_from(at[s], kEraseStep, [&](auto& kv) { if (drop(kv.first, kv.second)) { map.erase(uint64_t{kv.first}); ++erased; } });
                left -= done[s];
            }
        return erased;
    }
    void renew_locks() { for (Shard& shard : shards_) new (&shard.mutex) std::mutex(); }  // in a fork child
    size_t size() { size_t n = 0; for (Shard& s : shards_) { std::lock_guard<std::mutex> lock(s.mutex); n += s.map.size(); } return n; }
    // Without the allocator's overhead.
    size_t bytes() { size_t n = 0; for (Shard& s : shards_) { std::lock_guard<std::mutex> lock(s.mutex); n += s.map.bytes(); } return n; }
};

// An append-only array in segments: an element keeps its address and its index, and growing copies nothing.
template <class T, size_t kSegment = 1024> class SegmentedArray {
    std::vector<std::unique_ptr<T[]>> segments_;
    size_t size_ = 0;
    template <class Owner> struct Iterator {
        Owner* owner;
        size_t index;
        auto& operator*() const { return (*owner)[index]; }
        Iterator& operator++() { ++index; return *this; }
        bool operator!=(const Iterator& o) const { return index != o.index; }
    };
    void reach(size_t size) { while (segments_.size() * kSegment < size) segments_.emplace_back(new T[kSegment]); }
public:
    using value_type = T;
    static constexpr size_t kMaxRun = kSegment;
    T& operator[](size_t i) { return segments_[i / kSegment][i % kSegment]; }
    const T& operator[](size_t i) const { return segments_[i / kSegment][i % kSegment]; }
    Iterator<SegmentedArray> begin() { return {this, 0}; }
    Iterator<SegmentedArray> end() { return {this, size_}; }
    Iterator<const SegmentedArray> begin() const { return {this, 0}; }
    Iterator<const SegmentedArray> end() const { return {this, size_}; }
    size_t size() const { return size_; }
    size_t capacity() const { return segments_.size() * kSegment; }
    void push_back(T value) {
        reach(size_ + 1);
        (*this)[size_++] = std::move(value);
    }
    // Where a run of n elements (at most kMaxRun) that must lie side by side will start; the rest of a segment too short for it
    // stays unused.
    size_t run_start(size_t n) const { return size_ % kSegment + n > kSegment ? (size_ / kSegment + 1) * kSegment : size_; }
    // `source` need not be aligned. Returns the run's index.
    size_t append_run(const void* source, size_t n) {
        const size_t at = run_start(n);
        reach(at + n);
        if (n) std::memcpy(&(*this)[at], source, n * sizeof(T));
        size_ = at + n;
        return at;
    }
    void truncate(size_t size) {
        for (size_t i = size; i < size_; ++i) (*this)[i] = T();
        size_ = std::min(size_, size);
    }
    // A drained code chunk can leave entire segments of empty edge slots at the tail.
    void release_unused_segments() { segments_.resize((size_ + kSegment - 1) / kSegment); }
    // Keeps the first segment: a compiler empties its own arrays after every block.
    void clear() {
        truncate(0);
        if (segments_.size() > 1) segments_.resize(1);
    }
    void swap(SegmentedArray& other) { segments_.swap(other.segments_); std::swap(size_, other.size_); }
};

}  // namespace arm64emu
