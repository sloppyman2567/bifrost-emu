// DispatchCaches.cpp — storage and growth of the per-thread dispatch caches (DispatchCaches.hpp).
#include "FrostJIT/Runtime/Dispatch/DispatchCaches.hpp"
#include <pthread.h>
namespace arm64emu {
std::atomic<uint64_t> DispatchCaches::next_cache_generation_{1};
thread_local const DispatchCaches* DispatchCaches::tls_cache_owner_ = nullptr;
thread_local uint64_t DispatchCaches::tls_cache_generation_ = 0;
thread_local std::unique_ptr<DispatchCaches::IblTable> DispatchCaches::tls_ibl_;
DispatchCaches::IblEntry DispatchCaches::no_target_{~0ULL, 0};
DispatchCaches::IblTable DispatchCaches::no_targets_(&no_target_);
thread_local DispatchCaches::LastBlockCache DispatchCaches::tls_last_block_;
thread_local DispatchCaches::InlineCacheSet* DispatchCaches::tls_inline_cache_ = nullptr;
thread_local uint32_t DispatchCaches::tls_inline_cache_mask_ = 0;
thread_local uint32_t DispatchCaches::tls_inline_cache_evictions_ = 0;
std::atomic<size_t> DispatchCaches::inline_cache_bytes_{0};
std::atomic<uint64_t> DispatchCaches::dispatch_caches_{0};
std::atomic<uint64_t> DispatchCaches::cache_bumps_[6];
// The hot path reads a plain TLS pointer (no TLS-init call); a pthread key
// destructor frees the sets when a dispatching thread exits.
static pthread_key_t inline_cache_key() {
    static pthread_key_t key;
    static const int key_error = pthread_key_create(&key, [](void* sets) {
        // Key destructors run in the exiting thread, before its TLS is freed.
        DispatchCaches::inline_cache_bytes_.fetch_sub((DispatchCaches::tls_inline_cache_mask_ + 1) *
                                                sizeof(DispatchCaches::InlineCacheSet), std::memory_order_relaxed);
        delete[] static_cast<DispatchCaches::InlineCacheSet*>(sets);
    });
    (void)key_error;  // a failed key leaks the sets at thread exit, as before
    return key;
}
void DispatchCaches::IblTable::resize(uint32_t count) {
    if (entries) inline_cache_bytes_.fetch_sub((mask + 1) * sizeof(IblEntry), std::memory_order_relaxed);
    delete[] entries;
    entries = new IblEntry[count];
    std::fill_n(entries, count, IblEntry{~0ULL, 0});
    inline_cache_bytes_.fetch_add(count * sizeof(IblEntry), std::memory_order_relaxed);
    mask = count - 1;
    pc_mask = mask << 2;
    epoch = &g_jit_preempt_epoch;
    replaced = 0;
}

DispatchCaches::IblTable::~IblTable() {
    if (!mask) return;  // no_targets_
    inline_cache_bytes_.fetch_sub((mask + 1) * sizeof(IblEntry), std::memory_order_relaxed);
    delete[] entries;
}

void DispatchCaches::ensure_inline_cache() {
    if (tls_inline_cache_) return;
    tls_inline_cache_ = new InlineCacheSet[INLINE_CACHE_MIN_SETS];
    dispatch_caches_.fetch_add(1, std::memory_order_relaxed);  // rare: one per thread that dispatches
    tls_inline_cache_mask_ = INLINE_CACHE_MIN_SETS - 1;
    tls_inline_cache_evictions_ = 0;
    inline_cache_bytes_.fetch_add(INLINE_CACHE_MIN_SETS * sizeof(InlineCacheSet), std::memory_order_relaxed);
    pthread_setspecific(inline_cache_key(), tls_inline_cache_);
}
// Entries are only a cache of the block table, so growth starts empty.
void DispatchCaches::grow_inline_cache() {
    const uint32_t sets = std::min<uint32_t>((tls_inline_cache_mask_ + 1) * 4, INLINE_CACHE_SETS);
    InlineCacheSet* grown = new InlineCacheSet[sets];
    inline_cache_bytes_.fetch_add((sets - (tls_inline_cache_mask_ + 1)) * sizeof(InlineCacheSet),
                                  std::memory_order_relaxed);
    delete[] tls_inline_cache_;
    tls_inline_cache_ = grown;
    tls_inline_cache_mask_ = sets - 1;
    tls_inline_cache_evictions_ = 0;
    pthread_setspecific(inline_cache_key(), tls_inline_cache_);
}
thread_local DispatchCaches::DispatchStats DispatchCaches::tls_dispatch_stats_;
void* jit_no_targets() { return &DispatchCaches::no_targets_; }
} // namespace arm64emu
