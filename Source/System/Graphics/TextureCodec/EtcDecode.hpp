// EtcDecode.hpp — decoder for ETC1, ETC2 and ETC2+EAC 2D colour blocks (Khronos Data Format Specification, "ETC2").
//
// OpenGL ES 3 requires ETC2, but few desktop GPUs sample it, so a desktop driver decodes each upload on the calling
// thread. This decodes to RGBA8 faster, on the CPU and as a compute shader (GraphicThunk/EtcTextures.hpp runs it).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace arm64emu::texcodec {

// The values reach the shader as they are.
enum class EtcFormat : int { Rgb = 0, RgbA1 = 1, RgbaEac = 2 };  // ETC1 decodes as Rgb: ETC2 only adds modes to it

constexpr int etc_block_bytes(EtcFormat format) { return format == EtcFormat::RgbaEac ? 16 : 8; }
constexpr size_t etc_image_bytes(EtcFormat format, int width, int height) {
    return static_cast<size_t>((width + 3) / 4) * static_cast<size_t>((height + 3) / 4) * etc_block_bytes(format);
}

// Decodes a tightly packed image to `rgba` (row-major, R in the lowest byte, width * height texels). sRGB formats decode
// the same way: the result stays sRGB-encoded. Partial blocks at the right and bottom edges are cut.
void etc_decode_image(const uint8_t* blocks, int width, int height, EtcFormat format, uint32_t* rgba);

// The same decoder as an OpenGL ES 3.1 compute shader, one texel per invocation in 8x8 groups. Binding 0 is the block
// data, binding 1 the RGBA8 output, and the ivec4 uniform at location 0 is width, height, EtcFormat, 0.
std::string etc_compute_source();

}  // namespace arm64emu::texcodec
