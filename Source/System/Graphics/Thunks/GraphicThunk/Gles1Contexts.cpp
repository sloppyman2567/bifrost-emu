#include "System/Graphics/Thunks/GraphicThunk/Gles1Contexts.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <iterator>
#include <string>

namespace arm64emu::gles1 {
namespace {
// Tools/Android/build-android-adapters.py reads both lists. ES 1 and desktop GL share these commands, name and arguments:
constexpr std::string_view kShared[] = {
    "glAlphaFunc", "glColor4f", "glColor4ub", "glFogf", "glFogfv", "glGetLightfv", "glGetMaterialfv", "glGetTexEnvfv",
    "glGetTexEnviv", "glLightModelf", "glLightModelfv", "glLightf", "glLightfv", "glLoadIdentity", "glLoadMatrixf",
    "glLogicOp", "glMaterialf", "glMaterialfv", "glMatrixMode", "glMultMatrixf", "glMultiTexCoord4f", "glNormal3f",
    "glPointParameterf", "glPointParameterfv", "glPointSize", "glPopMatrix", "glPushMatrix", "glRotatef", "glScalef",
    "glShadeModel", "glTexEnvf", "glTexEnvfv", "glTexEnvi", "glTexEnviv", "glTranslatef",
};
// and these the guest library calls from its own versions:
constexpr std::string_view kWrapped[] = {
    "glBegin", "glClientActiveTexture", "glClipPlane", "glColorPointer", "glDisableClientState", "glEnableClientState",
    "glEnd", "glFrustum", "glGetBufferSubData", "glGetClipPlane", "glNormalPointer", "glOrtho", "glPopAttrib",
    "glPushAttrib", "glTexCoordPointer", "glVertex3f", "glVertexPointer",
};
static_assert(std::ranges::is_sorted(kShared) && std::ranges::is_sorted(kWrapped));

constexpr int32_t kNone = 0x3038;
constexpr unsigned kOpenGl = 0x30A2, kOpenGlEs = 0x30A0;

struct Egl {
    unsigned (*query_api)() = nullptr;
    unsigned (*bind_api)(unsigned) = nullptr;
    void* (*create_context)(void*, void*, void*, const int32_t*) = nullptr;
    int32_t (*get_error)() = nullptr;
    Egl() {
        auto find = [](const char* name) { return dlsym(RTLD_DEFAULT, name); };
        query_api = reinterpret_cast<decltype(query_api)>(find("eglQueryAPI"));
        bind_api = reinterpret_cast<decltype(bind_api)>(find("eglBindAPI"));
        create_context = reinterpret_cast<decltype(create_context)>(find("eglCreateContext"));
        get_error = reinterpret_cast<decltype(get_error)>(find("eglGetError"));
    }
    bool usable() const { return query_api && bind_api && create_context && get_error; }
};
const Egl& egl() {
    static const Egl functions;
    return functions;
}
bool asks_for_es1(const int32_t* attributes) {
    for (int i = 0; attributes && i < 64 && attributes[i] != kNone; i += 2)
        if (attributes[i] == kClientVersion) return attributes[i + 1] == 1;
    return true;  // EGL's default client version
}
}  // namespace

uint64_t create_context(uint64_t display, uint64_t config, uint64_t share, const int32_t* attributes) {
    const Egl& f = egl();
    if (!f.usable() || f.query_api() != kOpenGlEs || !asks_for_es1(attributes)) return 0;
    if (!f.bind_api(kOpenGl)) { f.get_error(); return 0; }
    // Without attributes this is the legacy kind of context, which keeps the fixed-function pipeline.
    void* context = f.create_context(reinterpret_cast<void*>(display), reinterpret_cast<void*>(config),
                                     reinterpret_cast<void*>(share), nullptr);
    if (!context) f.get_error();  // the ES call that follows reports its own
    f.bind_api(kOpenGlEs);
    return reinterpret_cast<uint64_t>(context);
}

bool fixed_function(std::string_view name) {
    return std::ranges::binary_search(kShared, name) || std::ranges::binary_search(kWrapped, name);
}

void report_no_context(const char* name) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true))
        fprintf(stderr, "[gles1] %s needs an OpenGL ES 1 context, and this one is not: nothing is drawn\n", name);
}

const char* version(const char* host) {
    thread_local std::string text;
    text = "OpenGL ES-CM 1.1 ";
    text += host ? host : "";
    return text.c_str();
}

const char* extensions(const char* host) {
    // The guest library has the first eight, and CompressedTextures decodes ETC1.
    thread_local std::string list;
    list = "GL_OES_blend_equation_separate GL_OES_blend_func_separate GL_OES_blend_subtract GL_OES_draw_texture "
           "GL_OES_fixed_point GL_OES_framebuffer_object GL_OES_single_precision GL_OES_byte_coordinates "
           "GL_OES_compressed_ETC1_RGB8_texture GL_OES_element_index_uint GL_OES_point_sprite GL_OES_read_format "
           "GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_packed_depth_stencil GL_OES_texture_npot "
           "GL_OES_texture_mirrored_repeat";
    // What the host may lack, under the name both have.
    const std::string_view names = host ? host : "";
    for (const std::string_view name : {"GL_EXT_blend_minmax", "GL_EXT_texture_compression_dxt1",
                                        "GL_EXT_texture_compression_s3tc", "GL_EXT_texture_filter_anisotropic"}) {
        const size_t at = names.find(name);
        if (at == std::string_view::npos) continue;
        const size_t end = at + name.size();
        if ((at == 0 || names[at - 1] == ' ') && (end == names.size() || names[end] == ' ')) (list += ' ') += name;
    }
    return list.c_str();
}
}  // namespace arm64emu::gles1
