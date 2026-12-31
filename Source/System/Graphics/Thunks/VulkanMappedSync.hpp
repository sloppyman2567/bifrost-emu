#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace arm64emu::vk_mapped {

// Staging memory is usually a host-visible type without HOST_CACHED (write-combined system memory, or VRAM through the
// BAR), where every ordinary load is uncached: hashing a texture in place read 86 MB/s (7 MB/s from the BAR) on an
// RX 7600, and the decoder then read it all again. Streaming loads (MOVNTDQA) fetch whole lines from such memory:
// one copy into cached memory ran at 5.1 GB/s (371 MB/s from the BAR). On cached memory they are ordinary loads.
__attribute__((target("sse4.1"))) inline void stream_copy_sse41(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t head = (16 - (reinterpret_cast<uintptr_t>(src) & 15)) & 15;
    head = std::min(head, n);
    std::memcpy(dst, src, head);
    size_t i = head;
    for (; i + 64 <= n; i += 64) {
        const __m128i x0 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i)));
        const __m128i x1 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 16)));
        const __m128i x2 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 32)));
        const __m128i x3 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i + 48)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), x0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 16), x1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 32), x2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 48), x3);
    }
    std::memcpy(dst + i, src + i, n - i);
}

inline void copy_from_mapping(uint8_t* dst, const uint8_t* src, size_t n) {
    static const bool sse41 = __builtin_cpu_supports("sse4.1");
    if (sse41) stream_copy_sse41(dst, src, n);
    else std::memcpy(dst, src, n);
}

// The baseline records the last synchronized value of each byte. A fence
// for one allocation must not erase CPU writes prepared in another one.
// Conversely, a submit must not overwrite GPU readback with an unchanged
// guest copy. Only changed guest bytes are published; readback merges into
// bytes the guest has not changed. Concurrent access to the same bytes still
// requires the application's normal Vulkan synchronization.
inline void mapped_push(uint8_t* host, const uint8_t* guest,
                        uint8_t* baseline, size_t size) {
    constexpr size_t chunk = 4096;
    for (size_t off = 0; off < size; off += chunk) {
        const size_t n = std::min(chunk, size - off);
        if (std::memcmp(guest + off, baseline + off, n) == 0) continue;
        for (size_t i = off; i < off + n; ++i) {
            if (guest[i] == baseline[i]) continue;
            host[i] = guest[i];
            baseline[i] = guest[i];
        }
    }
}

inline void mapped_pull(const uint8_t* host, uint8_t* guest,
                        uint8_t* baseline, size_t size) {
    constexpr size_t chunk = 4096;
    alignas(64) uint8_t now[chunk];  // read once: the mapping may be the graphics card's memory
    _mm_mfence();                    // streaming loads may not use a line fetched before the GPU wrote it
    for (size_t off = 0; off < size; off += chunk) {
        const size_t n = std::min(chunk, size - off);
        copy_from_mapping(now, host + off, n);
        if (std::memcmp(guest + off, baseline + off, n) == 0) {
            std::memcpy(guest + off, now, n);
        } else {
            for (size_t i = 0; i < n; ++i) {
                if (guest[off + i] == baseline[off + i]) guest[off + i] = now[i];
            }
        }
        std::memcpy(baseline + off, now, n);
    }
}

} // namespace arm64emu::vk_mapped
