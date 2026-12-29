#pragma once
// A row of Android's RGBA_8888 pixels (premultiplied, R in the lowest byte) as the 0xAARRGGBB words a window takes. `alpha` is
// put on top of every pixel's own: 0xFF000000 for an opaque layer, whose alpha SurfaceFlinger ignores, else 0.
#include <cstddef>
#include <cstdint>
#if defined(__x86_64__)
#include <immintrin.h>
#endif
namespace frost {
inline void rgba_row_scalar(uint32_t *out, const uint32_t *in, size_t n, uint32_t alpha) {
  for (size_t i = 0; i < n; ++i) {
    const uint32_t p = in[i];
    out[i] = alpha | (p & 0xff00ff00u) | ((p & 255) << 16) | ((p >> 16) & 255);
  }
}
#if defined(__x86_64__)
__attribute__((target("avx2"))) inline void rgba_row_avx2(uint32_t *out, const uint32_t *in, size_t n, uint32_t alpha) {
  const __m256i swap = _mm256_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
                                        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  const __m256i fill = _mm256_set1_epi32(static_cast<int>(alpha));
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + i));
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i), _mm256_or_si256(_mm256_shuffle_epi8(x, swap), fill));
  }
  rgba_row_scalar(out + i, in + i, n - i, alpha);
}
#endif
inline void rgba_row(uint32_t *out, const uint32_t *in, size_t n, uint32_t alpha) {
#if defined(__x86_64__)
  static const bool avx2 = __builtin_cpu_supports("avx2") != 0;
  if (avx2) return rgba_row_avx2(out, in, n, alpha);
#endif
  rgba_row_scalar(out, in, n, alpha);
}
}
