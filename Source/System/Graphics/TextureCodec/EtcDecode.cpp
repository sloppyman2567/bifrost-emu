// EtcDecode.cpp — see EtcDecode.hpp. Bit positions are those of the Khronos Data Format Specification's ETC2 chapter,
// with the 64-bit colour block read as two big-endian words: `hi` holds bits 63..32 and `lo` bits 31..0.
#include "System/Graphics/TextureCodec/EtcDecode.hpp"
#include <algorithm>
#include <cstdio>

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

void decode_alpha(const uint8_t* block, uint32_t out[16]) {
    const int base = block[0], multiplier = block[1] >> 4;
    const int8_t* modifiers = kEacModifiers[block[1] & 15];
    const uint64_t indices = static_cast<uint64_t>(block[2] << 8 | block[3]) << 32 | big_endian(block + 4);
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++) {
            const int modifier = modifiers[indices >> (45 - 3 * (x * 4 + y)) & 7];
            const uint32_t alpha = static_cast<uint32_t>(std::clamp(base + modifier * multiplier, 0, 255));
            out[y * 4 + x] = (out[y * 4 + x] & 0xFFFFFFu) | alpha << 24;
        }
}

constexpr const char* kShaderHead = R"(#version 310 es
// Bifrost: ETC2 to RGBA8. Must match EtcDecode.cpp.
layout(local_size_x = 8, local_size_y = 8) in;
precision highp int;
layout(std430, binding = 0) readonly buffer Blocks { uint blocks[]; };
layout(std430, binding = 1) writeonly buffer Texels { uint texels[]; };
layout(location = 0) uniform ivec4 image;  // width, height, format, 0
)";
constexpr const char* kShaderBody = R"(
uint big_endian(uint v) { return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24); }
int bits(uint v, int low, int count) { return int(bitfieldExtract(v, low, count)); }
uint opaque(ivec3 c) { uvec3 q = uvec3(clamp(c, 0, 255)); return 0xff000000u | q.b << 16 | q.g << 8 | q.r; }
uint colour(uint hi, uint lo, int x, int y, bool punch_through) {
    int texel = x * 4 + y, index = bits(lo, texel, 1) | bits(lo, texel + 16, 1) << 1;
    bool is_opaque = !punch_through || (hi & 2u) != 0u, differential = punch_through || (hi & 2u) != 0u;
    bool second = ((hi & 1u) != 0u ? y : x) > 1;
    ivec3 base;
    if (!differential) {
        base = (second ? ivec3(bits(hi, 24, 4), bits(hi, 16, 4), bits(hi, 8, 4))
                       : ivec3(bits(hi, 28, 4), bits(hi, 20, 4), bits(hi, 12, 4))) * 17;
    } else {
        ivec3 a = ivec3(bits(hi, 27, 5), bits(hi, 19, 5), bits(hi, 11, 5));
        ivec3 b = a + ((ivec3(bits(hi, 24, 3), bits(hi, 16, 3), bits(hi, 8, 3)) ^ 4) - 4);
        if ((b.r & ~31) != 0) {
            ivec3 c1 = ivec3(bits(hi, 27, 2) << 2 | bits(hi, 24, 2), bits(hi, 20, 4), bits(hi, 16, 4)) * 17;
            ivec3 c2 = ivec3(bits(hi, 12, 4), bits(hi, 8, 4), bits(hi, 4, 4)) * 17;
            int d = distances[bits(hi, 2, 2) << 1 | bits(hi, 0, 1)];
            if (index == 0) return opaque(c1);
            if (index == 2) return is_opaque ? opaque(c2) : 0u;
            return opaque(c2 + (index == 1 ? d : -d));
        }
        if ((b.g & ~31) != 0) {
            ivec3 c1 = ivec3(bits(hi, 27, 4), bits(hi, 24, 3) << 1 | bits(hi, 20, 1), bits(hi, 19, 1) << 3 | bits(hi, 15, 3));
            ivec3 c2 = ivec3(bits(hi, 11, 4), bits(hi, 7, 4), bits(hi, 3, 4));
            bool order = (c1.r << 8 | c1.g << 4 | c1.b) >= (c2.r << 8 | c2.g << 4 | c2.b);
            int d = distances[bits(hi, 2, 1) << 2 | bits(hi, 0, 1) << 1 | (order ? 1 : 0)];
            if (index == 2 && !is_opaque) return 0u;
            return opaque((index < 2 ? c1 : c2) * 17 + ((index & 1) == 0 ? d : -d));
        }
        if ((b.b & ~31) != 0) {
            ivec3 o = ivec3(bits(hi, 25, 6), bits(hi, 24, 1) << 6 | bits(hi, 17, 6),
                            bits(hi, 16, 1) << 5 | bits(hi, 11, 2) << 3 | bits(hi, 7, 3));
            ivec3 h = ivec3(bits(hi, 2, 5) << 1 | bits(hi, 0, 1), bits(lo, 25, 7), bits(lo, 19, 6));
            ivec3 v = ivec3(bits(lo, 13, 6), bits(lo, 6, 7), bits(lo, 0, 6));
            ivec3 left = ivec3(2, 1, 2), right = ivec3(4, 6, 4);
            o = (o << left) | (o >> right); h = (h << left) | (h >> right); v = (v << left) | (v >> right);
            return opaque((x * (h - o) + y * (v - o) + 4 * o + 2) >> 2);
        }
        base = second ? b : a;
        base = (base << 3) | (base >> 2);
    }
    if (!is_opaque && index == 2) return 0u;
    if (!is_opaque && index == 0) return opaque(base);
    int table = second ? bits(hi, 2, 3) : bits(hi, 5, 3), m = modifiers[table * 2 + (index & 1)];
    return opaque(base + (index >= 2 ? -m : m));
}
uint alpha(uint hi, uint lo, int x, int y) {
    int shift = 45 - 3 * (x * 4 + y);
    uint index = (shift >= 32 ? hi >> (shift - 32) : shift > 29 ? (lo >> shift) | (hi << (32 - shift)) : lo >> shift) & 7u;
    int m = bitfieldExtract(int(eac[bits(hi, 16, 4) * 2 + int(index >> 2)]), int(index & 3u) * 8, 8);
    return uint(clamp(bits(hi, 24, 8) + m * bits(hi, 20, 4), 0, 255));
}
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= image.x || p.y >= image.y) return;
    ivec2 b = p >> 2, t = p & 3;
    int words = image.z == 2 ? 4 : 2, at = (b.y * ((image.x + 3) >> 2) + b.x) * words;
    uint hi = big_endian(blocks[at]), lo = big_endian(blocks[at + 1]), c;
    if (image.z == 2) {
        c = colour(big_endian(blocks[at + 2]), big_endian(blocks[at + 3]), t.x, t.y, false);
        c = (c & 0xffffffu) | alpha(hi, lo, t.x, t.y) << 24;
    } else {
        c = colour(hi, lo, t.x, t.y, image.z == 1);
    }
    texels[p.y * image.x + p.x] = c;
}
)";

}  // namespace

void etc_decode_image(const uint8_t* blocks, int width, int height, EtcFormat format, uint32_t* rgba) {
    const int bytes = etc_block_bytes(format);
    for (int y = 0; y < height; y += 4)
        for (int x = 0; x < width; x += 4, blocks += bytes) {
            uint32_t texels[16];
            decode_colour(blocks + (bytes - 8), format == EtcFormat::RgbA1, texels);
            if (format == EtcFormat::RgbaEac) decode_alpha(blocks, texels);
            const int columns = std::min(4, width - x), rows = std::min(4, height - y);
            for (int row = 0; row < rows; row++)
                std::copy_n(texels + row * 4, columns, rgba + static_cast<size_t>(y + row) * width + x);
        }
}

std::string etc_compute_source() {
    // The tables come from the ones above, so the two decoders cannot drift apart there.
    std::string source = kShaderHead;
    const auto table = [&](const char* type, const char* name, int count, auto&& value) {
        char text[64];
        std::snprintf(text, sizeof(text), "const %s %s[%d] = %s[%d](", type, name, count, type, count);
        source += text;
        for (int i = 0; i < count; i++) source += (i ? ", " : "") + value(i);
        source += ");\n";
    };
    table("int", "modifiers", 16, [](int i) { return std::to_string(kModifiers[i / 2][i & 1]); });
    table("int", "distances", 8, [](int i) { return std::to_string(kDistances[i]); });
    table("uint", "eac", 32, [](int i) {  // four signed bytes a word
        uint32_t word = 0;
        for (int k = 0; k < 4; k++)
            word |= static_cast<uint32_t>(static_cast<uint8_t>(kEacModifiers[i / 2][(i & 1) * 4 + k])) << (8 * k);
        return std::to_string(word) + "u";
    });
    return source + kShaderBody;
}

}  // namespace arm64emu::texcodec
