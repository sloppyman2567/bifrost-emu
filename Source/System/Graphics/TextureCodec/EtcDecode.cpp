// EtcDecode.cpp — see EtcDecode.hpp. Bit positions are those of the Khronos Data Format Specification's ETC2 chapter,
// with the 64-bit colour block read as two big-endian words: `hi` holds bits 63..32 and `lo` bits 31..0.
#include "System/Graphics/TextureCodec/EtcDecode.hpp"
#include "Generated/TextureCodecSpirv.hpp"
#include <algorithm>
#include <cstdlib>

namespace arm64emu::texcodec {
namespace {

constexpr int kModifiers[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
constexpr int kDistances[8] = {3, 6, 11, 16, 23, 32, 41, 64};  // T and H modes
constexpr int8_t kEacModifiers[16][8] = {
    {-3, -6, -9, -15, 2, 5, 8, 14}, {-3, -7, -10, -13, 2, 6, 9, 12}, {-2, -5, -8, -13, 1, 4, 7, 12},
    {-2, -4, -6, -13, 1, 3, 5, 12}, {-3, -6, -8, -12, 2, 5, 7, 11},  {-3, -7, -9, -11, 2, 6, 8, 10},
    {-4, -7, -8, -11, 3, 6, 7, 10}, {-3, -5, -8, -11, 2, 4, 7, 10},  {-2, -6, -8, -10, 1, 5, 7, 9},
    {-2, -5, -8, -10, 1, 4, 7, 9},  {-2, -4, -8, -10, 1, 3, 7, 9},   {-2, -5, -7, -10, 1, 4, 6, 9},
    {-3, -4, -7, -10, 2, 3, 6, 9},  {-1, -2, -3, -10, 0, 1, 2, 9},   {-4, -6, -8, -9, 3, 5, 7, 8},
    {-3, -5, -7, -9, 2, 4, 6, 8}};

struct Rgb { int r, g, b; };

uint32_t big_endian(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
}
int bits(uint32_t word, int low, int count) { return static_cast<int>(word >> low & ((1u << count) - 1)); }
uint32_t opaque(Rgb c, int add = 0) {
    const auto clamp8 = [](int v) { return static_cast<uint32_t>(std::clamp(v, 0, 255)); };
    return 0xFF000000u | clamp8(c.b + add) << 16 | clamp8(c.g + add) << 8 | clamp8(c.r + add);
}
Rgb expand4(int r, int g, int b) { return {r * 17, g * 17, b * 17}; }
int expand5(int v) { return v << 3 | v >> 2; }
int expand6(int v) { return v << 2 | v >> 4; }
int expand7(int v) { return v << 1 | v >> 6; }
int signed3(int v) { return (v ^ 4) - 4; }

void planar(uint32_t hi, uint32_t lo, uint32_t out[16]) {
    const Rgb o = {expand6(bits(hi, 25, 6)), expand7(bits(hi, 24, 1) << 6 | bits(hi, 17, 6)),
                   expand6(bits(hi, 16, 1) << 5 | bits(hi, 11, 2) << 3 | bits(hi, 7, 3))};
    const Rgb h = {expand6(bits(hi, 2, 5) << 1 | bits(hi, 0, 1)), expand7(bits(lo, 25, 7)), expand6(bits(lo, 19, 6))};
    const Rgb v = {expand6(bits(lo, 13, 6)), expand7(bits(lo, 6, 7)), expand6(bits(lo, 0, 6))};
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            const auto at = [&](int co, int ch, int cv) { return (x * (ch - co) + y * (cv - co) + 4 * co + 2) >> 2; };
            out[y * 4 + x] = opaque({at(o.r, h.r, v.r), at(o.g, h.g, v.g), at(o.b, h.b, v.b)});
        }
}

// Four paint colours for the block, or for each half of it, then two index bits a texel (column-major).
void decode_colour(const uint8_t* block, bool punch_through, uint32_t out[16]) {
    const uint32_t hi = big_endian(block), lo = big_endian(block + 4);
    // With punch-through alpha the "differential" bit says instead that the block is opaque.
    const bool is_opaque = !punch_through || (hi & 2), differential = punch_through || (hi & 2);
    uint32_t paint[2][4];
    bool halves = true;
    Rgb base[2];
    if (!differential) {
        base[0] = expand4(bits(hi, 28, 4), bits(hi, 20, 4), bits(hi, 12, 4));
        base[1] = expand4(bits(hi, 24, 4), bits(hi, 16, 4), bits(hi, 8, 4));
    } else {
        const Rgb a = {bits(hi, 27, 5), bits(hi, 19, 5), bits(hi, 11, 5)};
        const Rgb b = {a.r + signed3(bits(hi, 24, 3)), a.g + signed3(bits(hi, 16, 3)), a.b + signed3(bits(hi, 8, 3))};
        // A sum outside 0..31 selects one of the modes ETC2 added.
        if (b.r & ~31) {  // T
            const Rgb c1 = expand4(bits(hi, 27, 2) << 2 | bits(hi, 24, 2), bits(hi, 20, 4), bits(hi, 16, 4));
            const Rgb c2 = expand4(bits(hi, 12, 4), bits(hi, 8, 4), bits(hi, 4, 4));
            const int d = kDistances[bits(hi, 2, 2) << 1 | bits(hi, 0, 1)];
            paint[0][0] = opaque(c1);
            paint[0][1] = opaque(c2, d);
            paint[0][2] = opaque(c2);
            paint[0][3] = opaque(c2, -d);
            halves = false;
        } else if (b.g & ~31) {  // H
            const Rgb c1 = {bits(hi, 27, 4), bits(hi, 24, 3) << 1 | bits(hi, 20, 1), bits(hi, 19, 1) << 3 | bits(hi, 15, 3)};
            const Rgb c2 = {bits(hi, 11, 4), bits(hi, 7, 4), bits(hi, 3, 4)};
            const bool order = (c1.r << 8 | c1.g << 4 | c1.b) >= (c2.r << 8 | c2.g << 4 | c2.b);
            const int d = kDistances[bits(hi, 2, 1) << 2 | bits(hi, 0, 1) << 1 | (order ? 1 : 0)];
            paint[0][0] = opaque(expand4(c1.r, c1.g, c1.b), d);
            paint[0][1] = opaque(expand4(c1.r, c1.g, c1.b), -d);
            paint[0][2] = opaque(expand4(c2.r, c2.g, c2.b), d);
            paint[0][3] = opaque(expand4(c2.r, c2.g, c2.b), -d);
            halves = false;
        } else if (b.b & ~31) {
            return planar(hi, lo, out);  // always opaque
        }
        base[0] = {expand5(a.r), expand5(a.g), expand5(a.b)};
        base[1] = {expand5(b.r & 31), expand5(b.g & 31), expand5(b.b & 31)};
    }
    if (halves)
        for (int s = 0; s < 2; s++) {
            const int* m = kModifiers[bits(hi, s ? 2 : 5, 3)];
            paint[s][0] = opaque(base[s], is_opaque ? m[0] : 0);
            paint[s][1] = opaque(base[s], m[1]);
            paint[s][2] = opaque(base[s], -m[0]);
            paint[s][3] = opaque(base[s], -m[1]);
        }
    if (!is_opaque) paint[0][2] = paint[1][2] = 0;
    const bool flip = hi & 1;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            const int texel = x * 4 + y, half = halves ? (flip ? y : x) >> 1 : 0;
            out[y * 4 + x] = paint[half][bits(lo, texel, 1) | bits(lo, texel + 16, 1) << 1];
        }
}

// The 16 table modifiers of an EAC block, row-major.
void eac_modifiers(const uint8_t* block, int out[16]) {
    const int8_t* modifiers = kEacModifiers[block[1] & 15];
    const uint64_t indices = static_cast<uint64_t>(block[2] << 8 | block[3]) << 32 | big_endian(block + 4);
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++) out[y * 4 + x] = modifiers[indices >> (45 - 3 * (x * 4 + y)) & 7];
}

void decode_alpha(const uint8_t* block, uint32_t out[16]) {
    const int base = block[0], multiplier = block[1] >> 4;
    int modifiers[16];
    eac_modifiers(block, modifiers);
    for (int i = 0; i < 16; i++) {
        const uint32_t alpha = static_cast<uint32_t>(std::clamp(base + modifiers[i] * multiplier, 0, 255));
        out[i] = (out[i] & 0xFFFFFFu) | alpha << 24;
    }
}

// An 11-bit channel, widened to 16 bits (UNORM or SNORM), into the bits of each texel from `shift` up.
void decode_channel(const uint8_t* block, bool is_signed, int shift, uint32_t out[16]) {
    const int multiplier = block[1] >> 4, scale = multiplier ? multiplier * 8 : 1;
    const int base = is_signed ? std::max<int>(static_cast<int8_t>(block[0]), -127) * 8 : block[0] * 8 + 4;
    int modifiers[16];
    eac_modifiers(block, modifiers);
    for (int i = 0; i < 16; i++) {
        int v = base + modifiers[i] * scale;
        if (is_signed) {
            v = std::clamp(v, -1023, 1023);
            const int magnitude = std::abs(v) << 5 | std::abs(v) >> 5;
            v = v < 0 ? -magnitude : magnitude;
        } else {
            v = std::clamp(v, 0, 2047);
            v = v << 5 | v >> 6;
        }
        out[i] |= static_cast<uint32_t>(static_cast<uint16_t>(v)) << shift;
    }
}

void decode_block(const uint8_t* block, EtcFormat format, uint32_t out[16]) {
    switch (format) {
    case EtcFormat::Rgb: case EtcFormat::RgbA1: return decode_colour(block, format == EtcFormat::RgbA1, out);
    case EtcFormat::RgbaEac: decode_colour(block + 8, false, out); return decode_alpha(block, out);
    case EtcFormat::R11: case EtcFormat::Rg11: case EtcFormat::R11Signed: case EtcFormat::Rg11Signed: break;
    }
    const bool is_signed = format == EtcFormat::R11Signed || format == EtcFormat::Rg11Signed;
    std::fill_n(out, 16, 0u);
    decode_channel(block, is_signed, 0, out);
    if (etc_block_bytes(format) == 16) decode_channel(block + 8, is_signed, 16, out);
}

}  // namespace

void etc_decode_image(const uint8_t* blocks, int width, int height, EtcFormat format, uint32_t* rgba) {
    const int bytes = etc_block_bytes(format);
    for (int y = 0; y < height; y += 4)
        for (int x = 0; x < width; x += 4, blocks += bytes) {
            uint32_t texels[16];
            decode_block(blocks, format, texels);
            const int columns = std::min(4, width - x), rows = std::min(4, height - y);
            for (int row = 0; row < rows; row++)
                std::copy_n(texels + row * 4, columns, rgba + static_cast<size_t>(y + row) * width + x);
        }
}

std::string etc_compute_source() {
    return std::string("#version 310 es\nprecision highp int;\n") + spirv::kEtcDecodeGlsl;
}

}  // namespace arm64emu::texcodec
