// Checksums.cpp — what zlib's inflate() calls besides its own files: Adler-32, CRC-32 and the default allocator.
#define ZLIB_HEADERS_ONLY
#include "System/Core/Inflate/Zlib.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
namespace {
// kCrc[k][b]: the CRC-32 of byte b followed by k zero bytes.
constexpr auto kCrc = [] {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t b = 0; b < 256; ++b) {
        uint32_t c = b;
        for (int i = 0; i < 8; ++i) c = c & 1 ? 0xedb88320u ^ c >> 1 : c >> 1;
        t[0][b] = c;
    }
    for (size_t k = 1; k < 8; ++k)
        for (size_t b = 0; b < 256; ++b) t[k][b] = t[k - 1][b] >> 8 ^ t[0][t[k - 1][b] & 255];
    return t;
}();
}  // namespace

extern "C" uLong ZEXPORT adler32(uLong adler, const Bytef* buf, uInt len) {
    if (!buf) return 1;
    uint32_t a = adler & 0xffff, b = adler >> 16 & 0xffff;
    while (len) {
        uInt n = std::min<uInt>(len, 5552);  // the most bytes before b can pass 32 bits
        len -= n;
        while (n--) b += a += *buf++;
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

extern "C" uLong ZEXPORT crc32(uLong crc, const Bytef* buf, uInt len) {
    if (!buf) return 0;
    uint32_t c = ~static_cast<uint32_t>(crc);
    for (; len >= 8; len -= 8, buf += 8) {
        uint64_t w;
        std::memcpy(&w, buf, 8);
        w ^= c;
        c = 0;
        for (int k = 0; k < 8; ++k) c ^= kCrc[7 - k][w >> 8 * k & 255];
    }
    while (len--) c = kCrc[0][(c ^ *buf++) & 255] ^ c >> 8;
    return static_cast<uint32_t>(~c);
}

// Only inflateInit2_ and inflateEnd use these, and the guest runs its own.
voidpf ZLIB_INTERNAL zcalloc(voidpf, unsigned, unsigned) { return nullptr; }
void ZLIB_INTERNAL zcfree(voidpf, voidpf) {}
