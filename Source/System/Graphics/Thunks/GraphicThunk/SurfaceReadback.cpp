#include "System/Graphics/Thunks/GraphicThunk/SurfaceReadback.hpp"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <vector>
namespace arm64emu {
namespace {
constexpr unsigned kRgba = 0x1908, kUnsignedByte = 0x1401, kBack = 0x0405, kVersion = 0x1F02, kExtensions = 0x1F03,
                   kFramebuffer = 0x8D40, kFramebufferBinding = 0x8CA6, kReadFramebuffer = 0x8CA8,
                   kReadFramebufferBinding = 0x8CAA, kReadBuffer = 0x0C02, kPackBuffer = 0x88EB,
                   kPackBufferBinding = 0x88ED, kPackAlignment = 0x0D05, kPackRowLength = 0x0D02, kPackSkipRows = 0x0D03,
                   kPackSkipPixels = 0x0D04, kPackReverseRowOrder = 0x93A4;  // GL_ANGLE_pack_reverse_row_order

struct HostFns {
    void* (*get_current_context)() = nullptr;
    void (*get_integer)(unsigned, int*) = nullptr;
    const unsigned char* (*get_string)(unsigned) = nullptr;
    void (*pixel_store)(unsigned, int) = nullptr;
    void (*read_pixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
    void (*bind_framebuffer)(unsigned, unsigned) = nullptr;
    void (*bind_buffer)(unsigned, unsigned) = nullptr;
    void (*read_buffer)(unsigned) = nullptr;
    bool usable = false;
};
const HostFns& host() {
    static const HostFns fns = [] {
        HostFns f;
        auto core = [](const char* name) { return dlsym(RTLD_DEFAULT, name); };
        using Proc = void* (*)(const char*);
        auto proc = reinterpret_cast<Proc>(core("eglGetProcAddress"));
        auto ext = [&](const char* name) { return proc ? proc(name) : nullptr; };
        f.get_current_context = reinterpret_cast<decltype(f.get_current_context)>(core("eglGetCurrentContext"));
        f.get_integer = reinterpret_cast<decltype(f.get_integer)>(core("glGetIntegerv"));
        f.get_string = reinterpret_cast<decltype(f.get_string)>(core("glGetString"));
        f.pixel_store = reinterpret_cast<decltype(f.pixel_store)>(core("glPixelStorei"));
        f.read_pixels = reinterpret_cast<decltype(f.read_pixels)>(core("glReadPixels"));
        f.bind_framebuffer = reinterpret_cast<decltype(f.bind_framebuffer)>(ext("glBindFramebuffer"));
        f.bind_buffer = reinterpret_cast<decltype(f.bind_buffer)>(ext("glBindBuffer"));
        f.read_buffer = reinterpret_cast<decltype(f.read_buffer)>(ext("glReadBuffer"));
        f.usable = f.get_current_context && f.get_integer && f.get_string && f.pixel_store && f.read_pixels &&
                   f.bind_framebuffer && f.bind_buffer && f.read_buffer;
        return f;
    }();
    return fns;
}
int integer(unsigned name) { int value = 0; host().get_integer(name, &value); return value; }

// One pack parameter set for the read and put back after it.
class PackState {
public:
    PackState(unsigned name, int value) : name_(name), saved_(integer(name)) { host().pixel_store(name_, value); }
    ~PackState() { host().pixel_store(name_, saved_); }
    PackState(const PackState&) = delete;
    PackState& operator=(const PackState&) = delete;
private:
    unsigned name_; int saved_;
};
}

int read_surface_frame(uint8_t* out, int64_t row_stride, int columns, int rows, int height) {
    const HostFns& gl = host();
    if (!gl.usable || !gl.get_current_context()) return -ENODEV;
    const char* version = reinterpret_cast<const char*>(gl.get_string(kVersion));
    const char* extensions = reinterpret_cast<const char*>(gl.get_string(kExtensions));
    if (!version) return -ENODEV;
    // "OpenGL ES 3.2 ...": pack buffers, separate read framebuffers and row lengths came with 3.0.
    const char* digits = std::strpbrk(version, "0123456789");
    const bool es3 = digits && std::atoi(digits) >= 3;
    const bool reverse = es3 && row_stride % 4 == 0 && extensions && std::strstr(extensions, "GL_ANGLE_pack_reverse_row_order");
    const unsigned target = es3 ? kReadFramebuffer : kFramebuffer;
    const int framebuffer = integer(es3 ? kReadFramebufferBinding : kFramebufferBinding);
    const int pack_buffer = es3 ? integer(kPackBufferBinding) : 0;
    if (framebuffer) gl.bind_framebuffer(target, 0);
    if (pack_buffer) gl.bind_buffer(kPackBuffer, 0);
    const int read_buffer = es3 ? integer(kReadBuffer) : int(kBack);  // the default framebuffer's own
    if (read_buffer != int(kBack)) gl.read_buffer(kBack);
    {
        PackState alignment(kPackAlignment, 4);
        const int y = height - rows;  // GL counts rows from the bottom
        if (reverse) {
            PackState length(kPackRowLength, int(row_stride / 4)), skip_rows(kPackSkipRows, 0), skip_pixels(kPackSkipPixels, 0),
                      order(kPackReverseRowOrder, 1);
            gl.read_pixels(0, y, columns, rows, kRgba, kUnsignedByte, out);
        } else {
            static thread_local std::vector<uint8_t> pixels;
            const size_t tight = size_t(columns) * 4;
            pixels.resize(tight * size_t(rows));
            if (es3) {
                PackState length(kPackRowLength, 0), skip_rows(kPackSkipRows, 0), skip_pixels(kPackSkipPixels, 0);
                gl.read_pixels(0, y, columns, rows, kRgba, kUnsignedByte, pixels.data());
            } else {
                gl.read_pixels(0, y, columns, rows, kRgba, kUnsignedByte, pixels.data());
            }
            for (int row = 0; row < rows; ++row)
                std::memcpy(out + row * row_stride, pixels.data() + size_t(rows - 1 - row) * tight, tight);
        }
    }
    if (read_buffer != int(kBack)) gl.read_buffer(unsigned(read_buffer));
    if (pack_buffer) gl.bind_buffer(kPackBuffer, unsigned(pack_buffer));
    if (framebuffer) gl.bind_framebuffer(target, unsigned(framebuffer));
    return 0;
}
}
