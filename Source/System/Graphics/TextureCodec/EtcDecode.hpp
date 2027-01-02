// EtcDecode.hpp — decoder for ETC1, ETC2 and EAC 2D blocks (Khronos Data Format Specification, "ETC2").
//
// OpenGL ES 3 and Android's Vulkan profiles require ETC2, but few desktop GPUs sample it: a desktop OpenGL ES driver
// decodes each upload on the calling thread, and a Vulkan driver offers no ETC2. This decodes on the CPU and as a compute
// shader (Shaders/etc_decode.comp), run by GraphicThunk/CompressedTextures.hpp and DisplayThunk/VulkanTextures.hpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace arm64emu::texcodec {

// The values reach the shader as they are.
enum class EtcFormat : int {
    Rgb = 0, RgbA1 = 1, RgbaEac = 2,  // to RGBA8. ETC1 decodes as Rgb: ETC2 only adds modes to it
    R11 = 3, Rg11 = 4, R11Signed = 5, Rg11Signed = 6,  // EAC channels, to RG16 (UNORM or SNORM); G is 0 without one
};

constexpr int etc_block_bytes(EtcFormat format) {
    return format == EtcFormat::RgbaEac || format == EtcFormat::Rg11 || format == EtcFormat::Rg11Signed ? 16 : 8;
}
constexpr size_t etc_image_bytes(EtcFormat format, int width, int height) {
    return static_cast<size_t>((width + 3) / 4) * static_cast<size_t>((height + 3) / 4) * etc_block_bytes(format);
}

// Decodes a tightly packed image to `rgba` (row-major, R in the lowest bits, width * height texels). sRGB formats decode
// the same way: the result stays sRGB-encoded. Partial blocks at the right and bottom edges are cut.
void etc_decode_image(const uint8_t* blocks, int width, int height, EtcFormat format, uint32_t* rgba);

// Shaders/etc_decode.comp as an OpenGL ES 3.1 compute shader, one texel per invocation in 8x8 groups. Binding 0 is the block
// data, binding 1 the output; the ivec4 uniforms are `image` (location 0) and `place` (location 1) of the shader.
std::string etc_compute_source();

}  // namespace arm64emu::texcodec
