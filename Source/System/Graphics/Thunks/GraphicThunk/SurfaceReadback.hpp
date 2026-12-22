#pragma once
#include <cstdint>
namespace arm64emu {
// Copies the frame in the calling thread's EGL read surface (its default framebuffer, `height` rows high) to RGBA_8888
// rows, the top row first: the top-left `columns` x `rows` pixels, `row_stride` bytes apart. The context's bindings and
// pack state are left as they were. 0, or -ENODEV without a current GLES context.
int read_surface_frame(uint8_t* out, int64_t row_stride, int columns, int rows, int height);
}
