// AstcDecode.hpp — decoder for ASTC LDR 2D blocks (Khronos Data Format Specification, "ASTC").
//
// Android apps (Unity, Unreal) upload ASTC when the device reports textureCompressionASTC_LDR; most desktop GPUs have
// no ASTC. This decodes to RGBA8, which is re-encoded to a format the host does have for Vulkan (AstcToBc7.hpp) and kept as it is
// for OpenGL ES (GraphicThunk/CompressedTextures.hpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace arm64emu::texcodec {

constexpr int ASTC_MAX_BLOCK_DIM = 12;

// True for the 14 footprints of the LDR profile (4x4 ... 12x12), the ones VK_FORMAT_ASTC_*_BLOCK names.
bool astc_footprint_valid(int block_w, int block_h);

// Decodes one 16-byte block of a `block_w` x `block_h` footprint to `rgba` (row-major, block_w*block_h*4 bytes).
// `srgb` selects the sRGB operation mode (8-bit endpoint precision; the result stays sRGB-encoded, as the sampler
// expects for an sRGB format). Returns false for an illegal encoding or an HDR-only feature: `rgba` then holds the
// error colour (opaque magenta) for the affected texels, which is what the specification asks of an LDR decoder.
bool astc_decode_block(const uint8_t* block, int block_w, int block_h, bool srgb, uint8_t* rgba);

// Bytes of a tightly packed image, and its texels (row-major, width * height of them, R in the lowest bits). Partial blocks at the
// right and bottom edges are cut.
constexpr size_t astc_image_bytes(int block_w, int block_h, int width, int height) {
    return static_cast<size_t>((width + block_w - 1) / block_w) * static_cast<size_t>((height + block_h - 1) / block_h) * 16;
}
void astc_decode_image(const uint8_t* blocks, int block_w, int block_h, bool srgb, int width, int height, uint32_t* rgba);

// The decoder's unquantization tables, for the GPU decoder (Shaders/astc_decode.comp): `color` gets 21 rows of 256
// endpoint values (0..255) and `weight` 21 rows of 32 weights (0..64), a row per range of the specification's range
// table (ascending by its largest value), indexed by the encoded value. Unused entries are zero.
constexpr int ASTC_RANGE_COUNT = 21;
constexpr int ASTC_COLOR_TABLE = ASTC_RANGE_COUNT * 256, ASTC_WEIGHT_TABLE = ASTC_RANGE_COUNT * 32;
void astc_unquantization_tables(uint32_t* color, uint32_t* weight);

// Shaders/astc_decode.comp as an OpenGL ES 3.1 compute shader, one texel per invocation in 8x8 groups. Binding 0 is the block data,
// 1 the two tables one after the other, 2 the output; the ivec4 uniforms are `image` (location 0) and `place` (location 1).
std::string astc_compute_source();

}  // namespace arm64emu::texcodec
